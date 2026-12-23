#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/ThreadUtils.hpp"
#include "remoteplay/media/AudioCaptureFactory.hpp"
#include "remoteplay/media/AudioSampleConverter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

// clang-format off
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <ksmedia.h>
#include <propidl.h>
#include <wrl/client.h>
#include <wrl/implements.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::FtmBase;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
constexpr DWORD kStreamFlagAutoConvertPcm = 0x80000000U;
#else
constexpr DWORD kStreamFlagAutoConvertPcm = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
#endif

#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
constexpr DWORD kStreamFlagSrcDefaultQuality = 0x08000000U;
#else
constexpr DWORD kStreamFlagSrcDefaultQuality = AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
#endif

class ScopedComInit final {
public:
    explicit ScopedComInit(DWORD coinit = COINIT_MULTITHREADED) noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, coinit);
        shouldUninit_ = (hr == S_OK || hr == S_FALSE);
        ok_ = shouldUninit_ || (hr == RPC_E_CHANGED_MODE);
    }
    ~ScopedComInit() noexcept {
        if (shouldUninit_) {
            ::CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    [[nodiscard]] bool ok() const noexcept {
        return ok_;
    }

private:
    bool ok_{false};
    bool shouldUninit_{false};
};

[[nodiscard]] std::size_t bytesPerSampleFor(core::AudioSampleFormat fmt) noexcept {
    switch (fmt) {
    case core::AudioSampleFormat::Int16:
        return 2U;
    case core::AudioSampleFormat::Int24Packed:
        return 3U;
    case core::AudioSampleFormat::Float32:
        return 4U;
    }
    return 4U;
}

[[nodiscard]] std::wstring utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed =
        ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    (void)::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(),
                                needed);
    return wide;
}

[[nodiscard]] std::string wideToUtf8(const wchar_t* wide) {
    if (wide == nullptr || *wide == L'\0') {
        return {};
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, wide, -1, out.data(), needed - 1, nullptr, nullptr);
    return out;
}

enum class WasapiSampleEncoding : std::uint8_t {
    Unsupported = 0,
    Float32,
    Pcm16,
    Pcm24Packed,
    Pcm24In32,
    Pcm32,
};

struct SourceWaveInfo {
    WasapiSampleEncoding encoding{WasapiSampleEncoding::Unsupported};
    std::uint32_t sampleRateHz{48000U};
    std::uint16_t channels{2U};
    std::uint16_t blockAlign{8U};
    std::uint16_t validBits{32U};
};

[[nodiscard]] SourceWaveInfo inspectWaveFormat(const WAVEFORMATEX* fmt) noexcept {
    SourceWaveInfo info{};
    if (fmt == nullptr || fmt->nChannels == 0U || fmt->nSamplesPerSec == 0U) {
        return info;
    }
    info.sampleRateHz = fmt->nSamplesPerSec;
    info.channels = fmt->nChannels;
    info.blockAlign = fmt->nBlockAlign;
    info.validBits = fmt->wBitsPerSample;

    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && fmt->wBitsPerSample == 32U) {
        info.encoding = WasapiSampleEncoding::Float32;
        return info;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_PCM) {
        if (fmt->wBitsPerSample == 16U) {
            info.encoding = WasapiSampleEncoding::Pcm16;
        } else if (fmt->wBitsPerSample == 24U) {
            info.encoding = WasapiSampleEncoding::Pcm24Packed;
        } else if (fmt->wBitsPerSample == 32U) {
            info.encoding = WasapiSampleEncoding::Pcm32;
        }
        return info;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        fmt->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        info.validBits = ext->Samples.wValidBitsPerSample;
        if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) &&
            fmt->wBitsPerSample == 32U) {
            info.encoding = WasapiSampleEncoding::Float32;
        } else if (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (fmt->wBitsPerSample == 16U) {
                info.encoding = WasapiSampleEncoding::Pcm16;
            } else if (fmt->wBitsPerSample == 24U) {
                info.encoding = WasapiSampleEncoding::Pcm24Packed;
            } else if (fmt->wBitsPerSample == 32U) {
                info.encoding = (info.validBits == 24U) ? WasapiSampleEncoding::Pcm24In32
                                                        : WasapiSampleEncoding::Pcm32;
            }
        }
    }
    return info;
}

[[nodiscard]] WAVEFORMATEXTENSIBLE buildPcmFormat(std::uint32_t sampleRateHz,
                                                  std::uint16_t channels,
                                                  core::AudioSampleFormat fmt) noexcept {
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = channels;
    wf.Format.nSamplesPerSec = sampleRateHz;

    if (fmt == core::AudioSampleFormat::Float32) {
        wf.Format.wBitsPerSample = 32U;
        wf.Samples.wValidBitsPerSample = 32U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    } else if (fmt == core::AudioSampleFormat::Int24Packed) {
        wf.Format.wBitsPerSample = 24U;
        wf.Samples.wValidBitsPerSample = 24U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    } else {
        wf.Format.wBitsPerSample = 16U;
        wf.Samples.wValidBitsPerSample = 16U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    }

    wf.Format.nBlockAlign = static_cast<WORD>(channels * (wf.Format.wBitsPerSample / 8U));
    wf.Format.nAvgBytesPerSec = sampleRateHz * wf.Format.nBlockAlign;
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.dwChannelMask =
        (channels == 1U) ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    return wf;
}

[[nodiscard]] float readSampleAsFloat(const std::byte* base, WasapiSampleEncoding enc) noexcept {
    switch (enc) {
    case WasapiSampleEncoding::Float32: {
        float v = 0.0F;
        std::memcpy(&v, base, sizeof(v));
        return std::clamp(v, -1.0F, 1.0F);
    }
    case WasapiSampleEncoding::Pcm16: {
        std::int16_t v = 0;
        std::memcpy(&v, base, sizeof(v));
        return static_cast<float>(v) / 32768.0F;
    }
    case WasapiSampleEncoding::Pcm24Packed: {
        const auto b0 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(base[0]));
        const auto b1 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(base[1]));
        const auto b2 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(base[2]));
        std::uint32_t u = b0 | (b1 << 8U) | (b2 << 16U);
        if ((b2 & 0x80U) != 0U) {
            u |= 0xFF000000U;
        }
        return static_cast<float>(static_cast<std::int32_t>(u)) / 8388608.0F;
    }
    case WasapiSampleEncoding::Pcm24In32: {
        std::int32_t v = 0;
        std::memcpy(&v, base, sizeof(v));
        return static_cast<float>(v >> 8) / 8388608.0F;
    }
    case WasapiSampleEncoding::Pcm32: {
        std::int32_t v = 0;
        std::memcpy(&v, base, sizeof(v));
        return static_cast<float>(static_cast<double>(v) / 2147483648.0);
    }
    case WasapiSampleEncoding::Unsupported:
        break;
    }
    return 0.0F;
}

void writeSampleFromFloat(std::byte* dst, core::AudioSampleFormat outFmt, float sample) noexcept {
    writeAudioSampleFromFloat(dst, outFmt, sample);
}

class ProcessLoopbackCompletionHandler final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase,
                          IActivateAudioInterfaceCompletionHandler> {
public:
    ProcessLoopbackCompletionHandler() noexcept {
        doneEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~ProcessLoopbackCompletionHandler() override {
        if (doneEvent_ != nullptr) {
            ::CloseHandle(doneEvent_);
            doneEvent_ = nullptr;
        }
    }

    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
        if (operation == nullptr) {
            activateHr_ = E_POINTER;
        } else {
            HRESULT opHr = E_FAIL;
            ComPtr<IUnknown> iface;
            const HRESULT resHr = operation->GetActivateResult(&opHr, &iface);
            if (FAILED(resHr)) {
                activateHr_ = resHr;
            } else if (FAILED(opHr)) {
                activateHr_ = opHr;
            } else if (!iface) {
                activateHr_ = E_NOINTERFACE;
            } else {
                activateHr_ = iface.As(&audioClient_);
            }
        }
        if (doneEvent_ != nullptr) {
            ::SetEvent(doneEvent_);
        }
        return S_OK;
    }

    [[nodiscard]] core::Result<ComPtr<IAudioClient>> waitAndTake(DWORD timeoutMs) {
        if (doneEvent_ == nullptr) {
            return core::makeError(core::ErrorCode::InternalError,
                                   "Failed to create process-loopback completion event");
        }
        const DWORD waitRes = ::WaitForSingleObject(doneEvent_, timeoutMs);
        if (waitRes != WAIT_OBJECT_0) {
            return core::makeError(core::ErrorCode::Timeout,
                                   "Timed out waiting for ActivateAudioInterfaceAsync");
        }
        if (FAILED(activateHr_) || !audioClient_) {
            if (activateHr_ == E_INVALIDARG || activateHr_ == E_NOTIMPL ||
                activateHr_ == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)) {
                return core::makeError(
                    core::ErrorCode::Unsupported,
                    "Per-process WASAPI loopback requires Windows 10 2004+ (Build 19041+)");
            }
            return core::makeError(core::ErrorCode::AudioError,
                                   "ActivateAudioInterfaceAsync(ProcessLoopback) failed (hr=0x" +
                                       std::to_string(static_cast<std::uint32_t>(activateHr_)) +
                                       ")");
        }
        return audioClient_;
    }

private:
    HANDLE doneEvent_{nullptr};
    HRESULT activateHr_{E_FAIL};
    ComPtr<IAudioClient> audioClient_{};
};

class DefaultEndpointNotifier final
    : public RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IMMNotificationClient> {
public:
    DefaultEndpointNotifier(std::atomic<bool>& reopenFlag, HANDLE wakeEvent) noexcept
        : reopenFlag_(reopenFlag), wakeEvent_(wakeEvent) {}

    void setActiveEndpointId(std::wstring id) {
        std::lock_guard<std::mutex> lock(idMutex_);
        activeEndpointId_ = std::move(id);
    }

    STDMETHODIMP OnDeviceStateChanged(LPCWSTR pwstrDeviceId, DWORD dwNewState) override {
        if (pwstrDeviceId != nullptr && dwNewState != DEVICE_STATE_ACTIVE) {
            std::lock_guard<std::mutex> lock(idMutex_);
            if (!activeEndpointId_.empty() && activeEndpointId_ == pwstrDeviceId) {
                reopenFlag_.store(true, std::memory_order_release);
                if (wakeEvent_ != nullptr) {
                    ::SetEvent(wakeEvent_);
                }
            }
        }
        return S_OK;
    }

    STDMETHODIMP OnDeviceAdded(LPCWSTR) override {
        return S_OK;
    }

    STDMETHODIMP OnDeviceRemoved(LPCWSTR pwstrDeviceId) override {
        if (pwstrDeviceId != nullptr) {
            std::lock_guard<std::mutex> lock(idMutex_);
            if (!activeEndpointId_.empty() && activeEndpointId_ == pwstrDeviceId) {
                reopenFlag_.store(true, std::memory_order_release);
                if (wakeEvent_ != nullptr) {
                    ::SetEvent(wakeEvent_);
                }
            }
        }
        return S_OK;
    }

    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                        LPCWSTR pwstrDefaultDeviceId) override {
        if (flow == eRender && (role == eConsole || role == eMultimedia)) {
            std::lock_guard<std::mutex> lock(idMutex_);
            if (pwstrDefaultDeviceId == nullptr || activeEndpointId_ != pwstrDefaultDeviceId) {
                reopenFlag_.store(true, std::memory_order_release);
                if (wakeEvent_ != nullptr) {
                    ::SetEvent(wakeEvent_);
                }
            }
        }
        return S_OK;
    }

    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

private:
    std::atomic<bool>& reopenFlag_;
    HANDLE wakeEvent_{nullptr};
    std::mutex idMutex_{};
    std::wstring activeEndpointId_{};
};

class WasapiAudioCapture final : public IAudioCapture {
public:
    WasapiAudioCapture() = default;
    ~WasapiAudioCapture() override {
        stop();
    }

    core::Status initialize(const AudioCaptureConfig& config) override {
        stop();

        config_ = config;
        core::AudioProfile prof = config.profile;
        prof.codec = (prof.codec == core::AudioCodec::Opus) ? core::AudioCodec::Opus
                                                            : core::AudioCodec::RawPcm;
        prof.sampleRateHz = (prof.sampleRateHz >= 8000U) ? 48000U : 48000U;
        prof.channels = std::clamp<std::uint8_t>(prof.channels == 0U ? 2U : prof.channels, 1U, 2U);
        if (prof.frameDurationUs == 0U || prof.frameDurationUs > 5000U) {
            prof.frameDurationUs = (prof.frameDurationUs == 0U) ? 2500U : 5000U;
        }
        activeProfile_ = prof;

        sliceFrames_ = std::max<std::uint32_t>(
            1U, static_cast<std::uint32_t>(
                    (static_cast<std::uint64_t>(prof.sampleRateHz) * prof.frameDurationUs) /
                    1'000'000ULL));
        outBytesPerSample_ = bytesPerSampleFor(prof.sampleFormat);
        outBlockAlign_ = static_cast<std::uint32_t>(prof.channels) *
                         static_cast<std::uint32_t>(outBytesPerSample_);
        sliceByteCount_ = static_cast<std::size_t>(sliceFrames_) * outBlockAlign_;

        // Pre-allocate zero-alloc steady-state ring & silence slices (~120 ms headroom).
        ringCapacityFrames_ = std::max<std::size_t>(sliceFrames_ * 32U, 4800U);
        ringBuffer_.assign(ringCapacityFrames_ * outBlockAlign_, std::byte{0});
        emitScratch_.assign(sliceByteCount_, std::byte{0});
        silenceSlice_.assign(sliceByteCount_, std::byte{0});
        ringReadFrame_ = 0U;
        ringWriteFrame_ = 0U;
        ringCountFrames_ = 0U;

        // Validate endpoint or process-loopback activation eagerly during initialize() so
        // unsupported configurations fail immediately with a deterministic Status.
        ScopedComInit comInit{};
        if (!comInit.ok()) {
            return core::makeError(core::ErrorCode::AudioError, "CoInitializeEx(MTA) failed");
        }

        OpenedClient testClient;
        if (auto st = openAudioClient(testClient); !st.has_value()) {
            closeAudioClient(testClient);
            return st;
        }
        eventDrivenActive_.store(testClient.eventDriven, std::memory_order_release);
        processLoopbackActive_.store(config_.targetProcessId != 0U, std::memory_order_release);
        closeAudioClient(testClient);

        initialized_ = true;
        RP_LOG_INFO(core::LogCategory::Audio,
                    "WASAPI AudioCapture initialized ({} Hz, {} ch, fmt={}, slice={} us / {} "
                    "frames, pid={}, mode={}, event={})",
                    activeProfile_.sampleRateHz, static_cast<unsigned>(activeProfile_.channels),
                    static_cast<int>(activeProfile_.sampleFormat), activeProfile_.frameDurationUs,
                    sliceFrames_, config_.targetProcessId,
                    config_.processLoopbackMode == ProcessLoopbackMode::ExcludeProcessTree
                        ? "exclude"
                        : "include",
                    eventDrivenActive_.load(std::memory_order_acquire));
        return {};
    }

    core::Status start(AudioFrameCallback onFrame) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "WasapiAudioCapture must be initialized before start()");
        }
        if (!onFrame) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "WasapiAudioCapture::start requires a valid callback");
        }
        if (running_.load(std::memory_order_acquire)) {
            return core::makeError(core::ErrorCode::AlreadyInitialized,
                                   "WasapiAudioCapture is already running");
        }

        stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        reopenEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (stopEvent_ == nullptr || reopenEvent_ == nullptr) {
            closeControlEvents();
            return core::makeError(core::ErrorCode::AudioError,
                                   "Failed to create WASAPI capture control events");
        }

        reopenRequested_.store(false, std::memory_order_release);
        framesCaptured_.store(0U, std::memory_order_relaxed);
        silenceFramesInserted_.store(0U, std::memory_order_relaxed);
        hotSwapCount_.store(0U, std::memory_order_relaxed);
        lastHotSwapRecoveryUs_.store(0, std::memory_order_relaxed);
        totalSliceProcessUs_.store(0, std::memory_order_relaxed);
        emittedSlices_.store(0U, std::memory_order_relaxed);
        ringReadFrame_ = 0U;
        ringWriteFrame_ = 0U;
        ringCountFrames_ = 0U;

        onFrame_ = std::move(onFrame);

        std::mutex startupMutex;
        std::condition_variable startupCv;
        bool startupDone = false;
        core::Status startupStatus{};

        running_.store(true, std::memory_order_release);
        captureThread_ = std::jthread(
            [this, &startupMutex, &startupCv, &startupDone, &startupStatus](std::stop_token st) {
                captureLoop(std::move(st), startupMutex, startupCv, startupDone, startupStatus);
            });

        {
            std::unique_lock<std::mutex> lock(startupMutex);
            startupCv.wait(lock, [&]() { return startupDone; });
        }

        if (!startupStatus.has_value()) {
            stop();
            return startupStatus;
        }
        return {};
    }

    void stop() noexcept override {
        running_.store(false, std::memory_order_release);
        if (stopEvent_ != nullptr) {
            ::SetEvent(stopEvent_);
        }
        if (captureThread_.joinable()) {
            captureThread_.request_stop();
            captureThread_.join();
        }
        closeControlEvents();
        onFrame_ = nullptr;
    }

    core::AudioProfile activeProfile() const noexcept override {
        return activeProfile_;
    }

    AudioCaptureStats stats() const noexcept override {
        AudioCaptureStats s{};
        s.framesCaptured = framesCaptured_.load(std::memory_order_relaxed);
        s.silenceFramesInserted = silenceFramesInserted_.load(std::memory_order_relaxed);
        s.hotSwapCount = hotSwapCount_.load(std::memory_order_relaxed);
        s.lastHotSwapRecoveryMs =
            static_cast<double>(lastHotSwapRecoveryUs_.load(std::memory_order_relaxed)) / 1000.0;
        const std::uint64_t slices = emittedSlices_.load(std::memory_order_relaxed);
        if (slices > 0U) {
            s.avgCaptureSliceMs =
                (static_cast<double>(totalSliceProcessUs_.load(std::memory_order_relaxed)) /
                 static_cast<double>(slices)) /
                1000.0;
        }
        s.eventDrivenActive = eventDrivenActive_.load(std::memory_order_acquire);
        s.processLoopbackActive = processLoopbackActive_.load(std::memory_order_acquire);
        return s;
    }

    void triggerEndpointRefresh() noexcept override {
        reopenRequested_.store(true, std::memory_order_release);
        if (reopenEvent_ != nullptr) {
            ::SetEvent(reopenEvent_);
        }
    }

private:
    struct OpenedClient {
        ComPtr<IMMDevice> device{};
        ComPtr<IAudioClient> audioClient{};
        ComPtr<IAudioCaptureClient> captureClient{};
        HANDLE sampleEvent{nullptr};
        SourceWaveInfo srcInfo{};
        std::wstring endpointId{};
        bool eventDriven{false};
        bool started{false};

        OpenedClient() = default;
        ~OpenedClient() = default;
        OpenedClient(const OpenedClient&) = delete;
        OpenedClient& operator=(const OpenedClient&) = delete;
        OpenedClient(OpenedClient&& other) noexcept
            : device(std::move(other.device)), audioClient(std::move(other.audioClient)),
              captureClient(std::move(other.captureClient)),
              sampleEvent(std::exchange(other.sampleEvent, nullptr)), srcInfo(other.srcInfo),
              endpointId(std::move(other.endpointId)), eventDriven(other.eventDriven),
              started(std::exchange(other.started, false)) {}
        OpenedClient& operator=(OpenedClient&& other) noexcept {
            if (this != &other) {
                device = std::move(other.device);
                audioClient = std::move(other.audioClient);
                captureClient = std::move(other.captureClient);
                sampleEvent = std::exchange(other.sampleEvent, nullptr);
                srcInfo = other.srcInfo;
                endpointId = std::move(other.endpointId);
                eventDriven = other.eventDriven;
                started = std::exchange(other.started, false);
            }
            return *this;
        }
    };

    void closeControlEvents() noexcept {
        if (stopEvent_ != nullptr) {
            ::CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
        if (reopenEvent_ != nullptr) {
            ::CloseHandle(reopenEvent_);
            reopenEvent_ = nullptr;
        }
    }

    void closeAudioClient(OpenedClient& client) noexcept {
        if (client.started && client.audioClient) {
            (void)client.audioClient->Stop();
        }
        client.started = false;
        client.captureClient.Reset();
        client.audioClient.Reset();
        client.device.Reset();
        if (client.sampleEvent != nullptr) {
            ::CloseHandle(client.sampleEvent);
            client.sampleEvent = nullptr;
        }
        client.endpointId.clear();
        client.eventDriven = false;
    }

    [[nodiscard]] core::Status openProcessLoopbackClient(OpenedClient& out) {
        AUDIOCLIENT_ACTIVATION_PARAMS params{};
        params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        params.ProcessLoopbackParams.TargetProcessId = config_.targetProcessId;
        params.ProcessLoopbackParams.ProcessLoopbackMode =
            (config_.processLoopbackMode == ProcessLoopbackMode::ExcludeProcessTree)
                ? PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE
                : PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

        PROPVARIANT activateParams{};
        ::PropVariantInit(&activateParams);
        activateParams.vt = VT_BLOB;
        activateParams.blob.cbSize = sizeof(params);
        activateParams.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        auto handler = Make<ProcessLoopbackCompletionHandler>();
        ComPtr<IActivateAudioInterfaceAsyncOperation> asyncOp;
        const HRESULT hr = ::ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                                         __uuidof(IAudioClient), &activateParams,
                                                         handler.Get(), &asyncOp);
        if (FAILED(hr)) {
            if (hr == E_INVALIDARG || hr == E_NOTIMPL ||
                hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)) {
                return core::makeError(
                    core::ErrorCode::Unsupported,
                    "Per-process audio loopback unavailable on this Windows version");
            }
            return core::makeError(core::ErrorCode::AudioError,
                                   "ActivateAudioInterfaceAsync failed (hr=0x" +
                                       std::to_string(static_cast<std::uint32_t>(hr)) + ")");
        }

        auto clientRes = handler->waitAndTake(2000U);
        if (!clientRes.has_value()) {
            return std::unexpected(std::move(clientRes.error()));
        }
        out.audioClient = std::move(*clientRes);

        // Process loopback virtual IAudioClient does not support GetMixFormat(); initialize
        // directly at 48 kHz IEEE Float32 matching activeProfile_.
        WAVEFORMATEXTENSIBLE wf = buildPcmFormat(
            activeProfile_.sampleRateHz, activeProfile_.channels, core::AudioSampleFormat::Float32);
        const REFERENCE_TIME bufDur =
            static_cast<REFERENCE_TIME>(activeProfile_.frameDurationUs) * 10LL * 4LL;

        HRESULT initHr = out.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                     AUDCLNT_STREAMFLAGS_LOOPBACK |
                                                         AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                                     bufDur, 0, &wf.Format, nullptr);
        if (SUCCEEDED(initHr)) {
            out.sampleEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (out.sampleEvent == nullptr ||
                FAILED(out.audioClient->SetEventHandle(out.sampleEvent))) {
                closeAudioClient(out);
                return core::makeError(core::ErrorCode::AudioError,
                                       "SetEventHandle failed on process loopback IAudioClient");
            }
            out.eventDriven = true;
        } else {
            initHr =
                out.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                            bufDur, 0, &wf.Format, nullptr);
            if (FAILED(initHr)) {
                return core::makeError(core::ErrorCode::AudioError,
                                       "IAudioClient::Initialize(ProcessLoopback) failed");
            }
            out.eventDriven = false;
        }

        out.srcInfo = inspectWaveFormat(&wf.Format);
        const HRESULT capHr = out.audioClient->GetService(IID_PPV_ARGS(&out.captureClient));
        if (FAILED(capHr) || !out.captureClient) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "GetService(IAudioCaptureClient) failed on process loopback");
        }
        return {};
    }

    [[nodiscard]] core::Status openDeviceLoopbackClient(OpenedClient& out,
                                                        IMMDeviceEnumerator* enumerator) {
        if (enumerator == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized, "IMMDeviceEnumerator is null");
        }

        HRESULT hr = S_OK;
        if (!config_.endpointDeviceId.empty()) {
            const std::wstring wid = utf8ToWide(config_.endpointDeviceId);
            hr = enumerator->GetDevice(wid.c_str(), &out.device);
        } else {
            hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &out.device);
        }
        if (FAILED(hr) || !out.device) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "No active WASAPI audio render endpoint found for loopback");
        }

        LPWSTR rawId = nullptr;
        if (SUCCEEDED(out.device->GetId(&rawId)) && rawId != nullptr) {
            out.endpointId = rawId;
            ::CoTaskMemFree(rawId);
        }

        hr = out.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &out.audioClient);
        if (FAILED(hr) || !out.audioClient) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "IMMDevice::Activate(IAudioClient) failed");
        }

        WAVEFORMATEX* mixFmt = nullptr;
        hr = out.audioClient->GetMixFormat(&mixFmt);
        if (FAILED(hr) || mixFmt == nullptr) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "IAudioClient::GetMixFormat failed");
        }
        struct MixGuard {
            WAVEFORMATEX* p;
            ~MixGuard() noexcept {
                if (p != nullptr) {
                    ::CoTaskMemFree(p);
                }
            }
        } mixGuard{mixFmt};

        const SourceWaveInfo nativeInfo = inspectWaveFormat(mixFmt);
        const bool exactMatch = (nativeInfo.encoding != WasapiSampleEncoding::Unsupported) &&
                                (nativeInfo.sampleRateHz == activeProfile_.sampleRateHz) &&
                                (nativeInfo.channels == activeProfile_.channels);

        WAVEFORMATEXTENSIBLE desiredWf = buildPcmFormat(
            activeProfile_.sampleRateHz, activeProfile_.channels, core::AudioSampleFormat::Float32);
        const WAVEFORMATEX* chosenFmt = exactMatch ? mixFmt : &desiredWf.Format;
        DWORD autoConvFlags =
            exactMatch ? 0U : (kStreamFlagAutoConvertPcm | kStreamFlagSrcDefaultQuality);

        const REFERENCE_TIME bufDur =
            static_cast<REFERENCE_TIME>(activeProfile_.frameDurationUs) * 10LL * 4LL;

        // Prefer AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK
        hr = out.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                         AUDCLNT_STREAMFLAGS_LOOPBACK |
                                             AUDCLNT_STREAMFLAGS_EVENTCALLBACK | autoConvFlags,
                                         bufDur, 0, chosenFmt, nullptr);
        if (SUCCEEDED(hr)) {
            out.sampleEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (out.sampleEvent == nullptr ||
                FAILED(out.audioClient->SetEventHandle(out.sampleEvent))) {
                closeAudioClient(out);
                return core::makeError(core::ErrorCode::AudioError,
                                       "IAudioClient::SetEventHandle failed on shared loopback");
            }
            out.eventDriven = true;
        } else {
            // Driver fallback: non-event shared loopback + high-res waitable pacing
            out.audioClient.Reset();
            hr =
                out.device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &out.audioClient);
            if (FAILED(hr) || !out.audioClient) {
                return core::makeError(core::ErrorCode::AudioError,
                                       "IMMDevice::Activate fallback failed");
            }
            hr = out.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                             AUDCLNT_STREAMFLAGS_LOOPBACK | autoConvFlags, bufDur,
                                             0, chosenFmt, nullptr);
            if (FAILED(hr)) {
                // Final fallback to exact mix format with conversion in software loop
                chosenFmt = mixFmt;
                hr = out.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                                 AUDCLNT_STREAMFLAGS_LOOPBACK, bufDur, 0, chosenFmt,
                                                 nullptr);
                if (FAILED(hr)) {
                    return core::makeError(core::ErrorCode::AudioError,
                                           "IAudioClient::Initialize(LOOPBACK) failed");
                }
            }
            out.eventDriven = false;
        }

        out.srcInfo = inspectWaveFormat(chosenFmt);
        if (out.srcInfo.encoding == WasapiSampleEncoding::Unsupported) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported WASAPI endpoint sample format");
        }

        hr = out.audioClient->GetService(IID_PPV_ARGS(&out.captureClient));
        if (FAILED(hr) || !out.captureClient) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "GetService(IAudioCaptureClient) failed");
        }
        return {};
    }

    [[nodiscard]] core::Status openAudioClient(OpenedClient& out,
                                               IMMDeviceEnumerator* optEnumerator = nullptr) {
        if (config_.targetProcessId != 0U) {
            return openProcessLoopbackClient(out);
        }

        ComPtr<IMMDeviceEnumerator> localEnum;
        IMMDeviceEnumerator* enumPtr = optEnumerator;
        if (enumPtr == nullptr) {
            const HRESULT hr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                  IID_PPV_ARGS(&localEnum));
            if (FAILED(hr) || !localEnum) {
                return core::makeError(core::ErrorCode::AudioError,
                                       "CoCreateInstance(MMDeviceEnumerator) failed");
            }
            enumPtr = localEnum.Get();
        }
        return openDeviceLoopbackClient(out, enumPtr);
    }

    void appendSamplesToRing(const std::byte* srcBytes, UINT32 frameCount, bool silent,
                             const SourceWaveInfo& srcInfo) noexcept {
        if (frameCount == 0U) {
            return;
        }
        const std::uint16_t srcCh = srcInfo.channels;
        const std::size_t srcStride = srcInfo.blockAlign;
        const std::size_t srcBps = (srcCh > 0U) ? (srcStride / srcCh) : 4U;
        const std::uint8_t dstCh = activeProfile_.channels;
        const core::AudioSampleFormat dstFmt = activeProfile_.sampleFormat;

        auto pushZeroFrame = [&]() noexcept {
            if (ringCountFrames_ >= ringCapacityFrames_) {
                ringReadFrame_ = (ringReadFrame_ + 1U) % ringCapacityFrames_;
                --ringCountFrames_;
            }
            std::byte* dstBase = ringBuffer_.data() + ringWriteFrame_ * outBlockAlign_;
            std::memset(dstBase, 0, outBlockAlign_);
            ringWriteFrame_ = (ringWriteFrame_ + 1U) % ringCapacityFrames_;
            ++ringCountFrames_;
        };

        // Exact 1:1 rate path (zero resampling)
        if (srcInfo.sampleRateHz == 0U || srcInfo.sampleRateHz == activeProfile_.sampleRateHz) {
            for (UINT32 f = 0U; f < frameCount; ++f) {
                if (silent) {
                    pushZeroFrame();
                    continue;
                }
                if (ringCountFrames_ >= ringCapacityFrames_) {
                    ringReadFrame_ = (ringReadFrame_ + 1U) % ringCapacityFrames_;
                    --ringCountFrames_;
                }
                std::byte* dstBase = ringBuffer_.data() + ringWriteFrame_ * outBlockAlign_;
                const std::byte* srcFrame = srcBytes + static_cast<std::size_t>(f) * srcStride;
                for (std::uint8_t ch = 0U; ch < dstCh; ++ch) {
                    const std::uint16_t mappedCh = (ch < srcCh) ? ch : 0U;
                    const float val = readSampleAsFloat(
                        srcFrame + static_cast<std::size_t>(mappedCh) * srcBps, srcInfo.encoding);
                    writeSampleFromFloat(
                        dstBase + static_cast<std::size_t>(ch) * outBytesPerSample_, dstFmt, val);
                }
                ringWriteFrame_ = (ringWriteFrame_ + 1U) % ringCapacityFrames_;
                ++ringCountFrames_;
            }
            return;
        }

        // Software linear resampler fallback when driver rejected AUTOCONVERTPCM on loopback
        // (e.g. 44.1 kHz or 96 kHz endpoint -> 48 kHz activeProfile_).
        auto readSrc = [&](std::size_t frameIdx, std::uint8_t ch) noexcept -> float {
            const std::byte* srcFrame = srcBytes + frameIdx * srcStride;
            const std::uint16_t mappedCh = (ch < srcCh) ? ch : 0U;
            return readSampleAsFloat(srcFrame + static_cast<std::size_t>(mappedCh) * srcBps,
                                     srcInfo.encoding);
        };
        auto emitDst = [&](std::span<const float> chValues) noexcept {
            if (ringCountFrames_ >= ringCapacityFrames_) {
                ringReadFrame_ = (ringReadFrame_ + 1U) % ringCapacityFrames_;
                --ringCountFrames_;
            }
            std::byte* dstBase = ringBuffer_.data() + ringWriteFrame_ * outBlockAlign_;
            for (std::uint8_t ch = 0U; ch < chValues.size(); ++ch) {
                writeSampleFromFloat(dstBase + static_cast<std::size_t>(ch) * outBytesPerSample_,
                                     dstFmt, chValues[ch]);
            }
            ringWriteFrame_ = (ringWriteFrame_ + 1U) % ringCapacityFrames_;
            ++ringCountFrames_;
        };
        resampler_.process(frameCount, srcInfo.sampleRateHz, activeProfile_.sampleRateHz, dstCh,
                           silent, readSrc, emitDst);
    }

    void emitPendingSlices(std::int64_t captureTsUs) {
        while (ringCountFrames_ >= sliceFrames_) {
            if (ringReadFrame_ + sliceFrames_ <= ringCapacityFrames_) {
                // Contiguous zero-copy slice view directly into pre-allocated ringBuffer_
                const std::byte* ptr = ringBuffer_.data() + ringReadFrame_ * outBlockAlign_;
                core::AudioFrameView view{};
                view.samples = std::span<const std::byte>(ptr, sliceByteCount_);
                view.format = activeProfile_;
                view.sampleFrames = sliceFrames_;
                view.captureTimestampUs = captureTsUs;
                if (onFrame_) {
                    onFrame_(view);
                }
            } else {
                // Wrap-around copy into pre-allocated emitScratch_ (zero allocations)
                const std::size_t firstFrames = ringCapacityFrames_ - ringReadFrame_;
                const std::size_t firstBytes = firstFrames * outBlockAlign_;
                const std::size_t secondBytes = sliceByteCount_ - firstBytes;
                std::memcpy(emitScratch_.data(),
                            ringBuffer_.data() + ringReadFrame_ * outBlockAlign_, firstBytes);
                std::memcpy(emitScratch_.data() + firstBytes, ringBuffer_.data(), secondBytes);

                core::AudioFrameView view{};
                view.samples = std::span<const std::byte>(emitScratch_.data(), sliceByteCount_);
                view.format = activeProfile_;
                view.sampleFrames = sliceFrames_;
                view.captureTimestampUs = captureTsUs;
                if (onFrame_) {
                    onFrame_(view);
                }
            }

            ringReadFrame_ = (ringReadFrame_ + sliceFrames_) % ringCapacityFrames_;
            ringCountFrames_ -= sliceFrames_;
            framesCaptured_.fetch_add(sliceFrames_, std::memory_order_relaxed);
            emittedSlices_.fetch_add(1U, std::memory_order_relaxed);
            lastEmitUs_ = captureTsUs;
        }
    }

    void emitSilenceSlice(std::int64_t nowUs) {
        core::AudioFrameView view{};
        view.samples = std::span<const std::byte>(silenceSlice_.data(), sliceByteCount_);
        view.format = activeProfile_;
        view.sampleFrames = sliceFrames_;
        view.captureTimestampUs = nowUs;
        if (onFrame_) {
            onFrame_(view);
        }
        framesCaptured_.fetch_add(sliceFrames_, std::memory_order_relaxed);
        silenceFramesInserted_.fetch_add(sliceFrames_, std::memory_order_relaxed);
        emittedSlices_.fetch_add(1U, std::memory_order_relaxed);
        lastEmitUs_ = nowUs;
    }

    void captureLoop(std::stop_token st, std::mutex& startupMutex,
                     std::condition_variable& startupCv, bool& startupDone,
                     core::Status& startupStatus) {
        core::ScopedThreadPriority mmcss(core::ThreadRole::Audio, "RP-WasapiCapture");
        ScopedComInit comInit{};

        ComPtr<IMMDeviceEnumerator> enumerator;
        if (config_.targetProcessId == 0U && comInit.ok()) {
            (void)::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                     IID_PPV_ARGS(&enumerator));
        }

        ComPtr<DefaultEndpointNotifier> notifier;
        if (enumerator && config_.enableHotSwap && config_.endpointDeviceId.empty()) {
            notifier = Make<DefaultEndpointNotifier>(reopenRequested_, reopenEvent_);
            if (notifier) {
                (void)enumerator->RegisterEndpointNotificationCallback(notifier.Get());
            }
        }

        OpenedClient client{};
        core::Status initSt = openAudioClient(client, enumerator.Get());
        if (initSt.has_value()) {
            if (notifier) {
                notifier->setActiveEndpointId(client.endpointId);
            }
            const HRESULT startHr = client.audioClient->Start();
            if (FAILED(startHr)) {
                initSt = core::makeError(core::ErrorCode::AudioError, "IAudioClient::Start failed");
                closeAudioClient(client);
            } else {
                client.started = true;
            }
        }

        {
            std::lock_guard<std::mutex> lock(startupMutex);
            startupStatus = initSt;
            startupDone = true;
        }
        startupCv.notify_one();

        if (!initSt.has_value()) {
            if (enumerator && notifier) {
                (void)enumerator->UnregisterEndpointNotificationCallback(notifier.Get());
            }
            return;
        }

        eventDrivenActive_.store(client.eventDriven, std::memory_order_release);
        processLoopbackActive_.store(config_.targetProcessId != 0U, std::memory_order_release);
        lastEmitUs_ = core::nowUs();

        const DWORD waitTimeoutMs = std::clamp<DWORD>(
            static_cast<DWORD>(std::max<std::uint32_t>(1U, activeProfile_.frameDurationUs / 1000U)),
            1U, 5U);

        while (!st.stop_requested() && running_.load(std::memory_order_acquire)) {
            std::array<HANDLE, 3> handles{};
            DWORD handleCount = 0U;
            handles[handleCount++] = stopEvent_;
            handles[handleCount++] = reopenEvent_;
            if (client.eventDriven && client.sampleEvent != nullptr) {
                handles[handleCount++] = client.sampleEvent;
            }

            const DWORD waitRes =
                ::WaitForMultipleObjects(handleCount, handles.data(), FALSE, waitTimeoutMs);
            if (st.stop_requested() || !running_.load(std::memory_order_acquire) ||
                waitRes == WAIT_OBJECT_0) {
                break;
            }

            bool needReopen = reopenRequested_.exchange(false, std::memory_order_acq_rel) ||
                              (waitRes == WAIT_OBJECT_0 + 1);

            if (!needReopen && client.captureClient) {
                UINT32 nextPacketFrames = 0U;
                HRESULT pktHr = client.captureClient->GetNextPacketSize(&nextPacketFrames);
                if (pktHr == AUDCLNT_E_DEVICE_INVALIDATED ||
                    pktHr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                    needReopen = true;
                } else {
                    const std::int64_t tDrainStartUs = core::nowUs();
                    const std::uint64_t beforeSlices =
                        emittedSlices_.load(std::memory_order_relaxed);
                    while (SUCCEEDED(pktHr) && nextPacketFrames > 0U &&
                           running_.load(std::memory_order_acquire)) {
                        BYTE* dataPtr = nullptr;
                        UINT32 numFrames = 0U;
                        DWORD flags = 0U;
                        const HRESULT getHr = client.captureClient->GetBuffer(
                            &dataPtr, &numFrames, &flags, nullptr, nullptr);
                        if (getHr == AUDCLNT_E_DEVICE_INVALIDATED ||
                            getHr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                            needReopen = true;
                            break;
                        }
                        if (FAILED(getHr)) {
                            break;
                        }

                        const bool isSilent =
                            (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0U || dataPtr == nullptr;
                        appendSamplesToRing(reinterpret_cast<const std::byte*>(dataPtr), numFrames,
                                            isSilent, client.srcInfo);
                        (void)client.captureClient->ReleaseBuffer(numFrames);

                        emitPendingSlices(core::nowUs());
                        pktHr = client.captureClient->GetNextPacketSize(&nextPacketFrames);
                    }
                    const std::int64_t tDrainEndUs = core::nowUs();
                    const std::uint64_t afterSlices =
                        emittedSlices_.load(std::memory_order_relaxed);
                    if (tDrainEndUs >= tDrainStartUs && afterSlices > beforeSlices) {
                        totalSliceProcessUs_.fetch_add(tDrainEndUs - tDrainStartUs,
                                                       std::memory_order_relaxed);
                    }
                }
            }

            if (needReopen) {
                const std::int64_t tSwap0 = core::nowUs();
                closeAudioClient(client);
                ringReadFrame_ = 0U;
                ringWriteFrame_ = 0U;
                ringCountFrames_ = 0U;

                if (config_.insertSilenceWhenIdle) {
                    emitSilenceSlice(core::nowUs());
                }

                // Attempt rapid < 300 ms endpoint re-open with tiny backoff retries
                bool reopened = false;
                for (int attempt = 0; attempt < 6 && !st.stop_requested() &&
                                      running_.load(std::memory_order_acquire);
                     ++attempt) {
                    if (attempt > 0) {
                        ::Sleep(20U);
                    }
                    OpenedClient nextClient;
                    if (openAudioClient(nextClient, enumerator.Get()).has_value() &&
                        SUCCEEDED(nextClient.audioClient->Start())) {
                        nextClient.started = true;
                        client = std::move(nextClient);
                        if (notifier) {
                            notifier->setActiveEndpointId(client.endpointId);
                        }
                        eventDrivenActive_.store(client.eventDriven, std::memory_order_release);
                        resampler_.reset();
                        reopened = true;
                        break;
                    }
                    closeAudioClient(nextClient);
                }

                const std::int64_t recoveryUs = std::max<std::int64_t>(0, core::nowUs() - tSwap0);
                if (reopened) {
                    hotSwapCount_.fetch_add(1U, std::memory_order_relaxed);
                    lastHotSwapRecoveryUs_.store(recoveryUs, std::memory_order_relaxed);
                    RP_LOG_INFO(core::LogCategory::Audio,
                                "WASAPI endpoint hot-swap recovered in {:.2f} ms",
                                static_cast<double>(recoveryUs) / 1000.0);
                }
                continue;
            }

            const std::int64_t nowUs = core::nowUs();
            const auto sliceDurUs = static_cast<std::int64_t>(activeProfile_.frameDurationUs);
            if (config_.insertSilenceWhenIdle && sliceDurUs > 0 &&
                (nowUs - lastEmitUs_) >= sliceDurUs) {
                int catchup = 0;
                while ((nowUs - lastEmitUs_) >= sliceDurUs && catchup < 4 &&
                       running_.load(std::memory_order_acquire)) {
                    const std::int64_t nextTs = lastEmitUs_ + sliceDurUs;
                    emitSilenceSlice(nextTs);
                    ++catchup;
                }
                if ((nowUs - lastEmitUs_) > sliceDurUs * 4) {
                    lastEmitUs_ = nowUs;
                }
            }
        }

        if (enumerator && notifier) {
            (void)enumerator->UnregisterEndpointNotificationCallback(notifier.Get());
        }
        closeAudioClient(client);
    }

    AudioCaptureConfig config_{};
    core::AudioProfile activeProfile_{};
    bool initialized_{false};

    std::uint32_t sliceFrames_{120U};
    std::size_t outBytesPerSample_{3U};
    std::uint32_t outBlockAlign_{6U};
    std::size_t sliceByteCount_{720U};

    // Pre-allocated steady-state conversion ring and silence slice (0 heap allocs in captureLoop)
    std::vector<std::byte> ringBuffer_{};
    std::vector<std::byte> emitScratch_{};
    std::vector<std::byte> silenceSlice_{};
    std::size_t ringCapacityFrames_{0U};
    std::size_t ringReadFrame_{0U};
    std::size_t ringWriteFrame_{0U};
    std::size_t ringCountFrames_{0U};
    std::int64_t lastEmitUs_{0};
    StreamingLinearResampler resampler_{};

    AudioFrameCallback onFrame_{};
    std::jthread captureThread_{};
    HANDLE stopEvent_{nullptr};
    HANDLE reopenEvent_{nullptr};
    std::atomic<bool> running_{false};
    std::atomic<bool> reopenRequested_{false};
    std::atomic<bool> eventDrivenActive_{false};
    std::atomic<bool> processLoopbackActive_{false};

    std::atomic<std::uint64_t> framesCaptured_{0U};
    std::atomic<std::uint64_t> silenceFramesInserted_{0U};
    std::atomic<std::uint64_t> hotSwapCount_{0U};
    std::atomic<std::int64_t> lastHotSwapRecoveryUs_{0};
    std::atomic<std::int64_t> totalSliceProcessUs_{0};
    std::atomic<std::uint64_t> emittedSlices_{0U};
};

} // namespace

std::unique_ptr<IAudioCapture> createPlatformAudioCapture() {
    return std::make_unique<WasapiAudioCapture>();
}

} // namespace remoteplay::media
