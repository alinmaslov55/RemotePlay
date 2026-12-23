#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/StoppableWorker.hpp"
#include "remoteplay/core/ThreadUtils.hpp"
#include "remoteplay/media/AudioJitterSyncBuffer.hpp"
#include "remoteplay/media/AudioRendererFactory.hpp"
#include "remoteplay/media/AudioSampleConverter.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// clang-format off
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

class ScopedComInit final {
public:
    ScopedComInit() noexcept {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() {
        if (shouldUninit_) {
            ::CoUninitialize();
        }
    }
    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

private:
    bool shouldUninit_{false};
};

enum class RenderWireEncoding : std::uint8_t {
    Float32 = 0,
    Pcm16,
    Pcm24Packed,
    Pcm24In32,
    Pcm32,
};

struct RenderDeviceFormat {
    RenderWireEncoding encoding{RenderWireEncoding::Float32};
    std::uint32_t sampleRateHz{48000U};
    std::uint8_t channels{2U};
    std::uint16_t blockAlign{8U};
};

[[nodiscard]] RenderDeviceFormat inspectRenderFormat(const WAVEFORMATEX* fmt) noexcept {
    RenderDeviceFormat out{};
    if (fmt == nullptr || fmt->nChannels == 0U || fmt->nSamplesPerSec == 0U) {
        return out;
    }
    out.sampleRateHz = fmt->nSamplesPerSec;
    out.channels = static_cast<std::uint8_t>(std::min<WORD>(fmt->nChannels, 8U));
    out.blockAlign = fmt->nBlockAlign;

    if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        out.encoding = RenderWireEncoding::Float32;
        return out;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_PCM) {
        if (fmt->wBitsPerSample == 16U) {
            out.encoding = RenderWireEncoding::Pcm16;
        } else if (fmt->wBitsPerSample == 24U) {
            out.encoding = RenderWireEncoding::Pcm24Packed;
        } else if (fmt->wBitsPerSample == 32U) {
            out.encoding = RenderWireEncoding::Pcm32;
        }
        return out;
    }
    if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        fmt->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
        if (::IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
            out.encoding = RenderWireEncoding::Float32;
        } else if (::IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
            if (fmt->wBitsPerSample == 16U) {
                out.encoding = RenderWireEncoding::Pcm16;
            } else if (fmt->wBitsPerSample == 24U) {
                out.encoding = RenderWireEncoding::Pcm24Packed;
            } else if (fmt->wBitsPerSample == 32U) {
                out.encoding = (ext->Samples.wValidBitsPerSample == 24U)
                                   ? RenderWireEncoding::Pcm24In32
                                   : RenderWireEncoding::Pcm32;
            }
        }
    }
    return out;
}

[[nodiscard]] WAVEFORMATEXTENSIBLE buildWaveFormat(std::uint32_t sampleRateHz,
                                                   std::uint16_t channels,
                                                   RenderWireEncoding enc) noexcept {
    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = channels;
    wf.Format.nSamplesPerSec = sampleRateHz;

    switch (enc) {
    case RenderWireEncoding::Float32:
        wf.Format.wBitsPerSample = 32U;
        wf.Samples.wValidBitsPerSample = 32U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
        break;
    case RenderWireEncoding::Pcm24In32:
        wf.Format.wBitsPerSample = 32U;
        wf.Samples.wValidBitsPerSample = 24U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    case RenderWireEncoding::Pcm24Packed:
        wf.Format.wBitsPerSample = 24U;
        wf.Samples.wValidBitsPerSample = 24U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    case RenderWireEncoding::Pcm32:
        wf.Format.wBitsPerSample = 32U;
        wf.Samples.wValidBitsPerSample = 32U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    case RenderWireEncoding::Pcm16:
        wf.Format.wBitsPerSample = 16U;
        wf.Samples.wValidBitsPerSample = 16U;
        wf.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
        break;
    }

    wf.Format.nBlockAlign = static_cast<WORD>(channels * (wf.Format.wBitsPerSample / 8U));
    wf.Format.nAvgBytesPerSec = sampleRateHz * wf.Format.nBlockAlign;
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.dwChannelMask =
        (channels == 1U) ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    return wf;
}

void writeFloatToRenderBuffer(const float* srcFloat, BYTE* dstBytes, std::uint32_t frameCount,
                              const RenderDeviceFormat& fmt) noexcept {
    const std::size_t totalSamples = static_cast<std::size_t>(frameCount) * fmt.channels;
    switch (fmt.encoding) {
    case RenderWireEncoding::Float32:
        std::memcpy(dstBytes, srcFloat, totalSamples * sizeof(float));
        break;
    case RenderWireEncoding::Pcm16: {
        auto* out = reinterpret_cast<std::byte*>(dstBytes);
        for (std::size_t i = 0U; i < totalSamples; ++i) {
            writeAudioSampleFromFloat(out + i * 2U, core::AudioSampleFormat::Int16, srcFloat[i]);
        }
        break;
    }
    case RenderWireEncoding::Pcm24Packed: {
        auto* out = reinterpret_cast<std::byte*>(dstBytes);
        for (std::size_t i = 0U; i < totalSamples; ++i) {
            writeAudioSampleFromFloat(out + i * 3U, core::AudioSampleFormat::Int24Packed,
                                      srcFloat[i]);
        }
        break;
    }
    case RenderWireEncoding::Pcm24In32: {
        auto* out = reinterpret_cast<std::int32_t*>(dstBytes);
        for (std::size_t i = 0U; i < totalSamples; ++i) {
            const float clamped = std::clamp(srcFloat[i], -1.0F, 1.0F);
            const double scaled =
                std::clamp(static_cast<double>(clamped) * 8388608.0, -8388608.0, 8388607.0);
            const auto s24 = static_cast<std::int32_t>(std::llround(scaled));
            out[i] = static_cast<std::int32_t>(static_cast<std::uint32_t>(s24) << 8U);
        }
        break;
    }
    case RenderWireEncoding::Pcm32: {
        auto* out = reinterpret_cast<std::int32_t*>(dstBytes);
        for (std::size_t i = 0U; i < totalSamples; ++i) {
            const float clamped = std::clamp(srcFloat[i], -1.0F, 1.0F);
            const double scaled = std::clamp(static_cast<double>(clamped) * 2147483648.0,
                                             -2147483648.0, 2147483647.0);
            out[i] = static_cast<std::int32_t>(std::llround(scaled));
        }
        break;
    }
    }
}

class DefaultRenderNotifier final : public IMMNotificationClient {
public:
    DefaultRenderNotifier(std::atomic<bool>& flag, HANDLE reopenEvent) noexcept
        : flag_(flag), reopenEvent_(reopenEvent) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0U) {
            delete this;
        }
        return n;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override {
        if (ppvObject == nullptr) {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppvObject = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObject = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            flag_.store(true, std::memory_order_release);
            if (reopenEvent_ != nullptr) {
                ::SetEvent(reopenEvent_);
            }
        }
        return S_OK;
    }

private:
    ~DefaultRenderNotifier() = default;

    std::atomic<LONG> refCount_{1};
    std::atomic<bool>& flag_;
    HANDLE reopenEvent_{nullptr};
};

class WasapiAudioRenderer final : public IAudioRenderer {
public:
    WasapiAudioRenderer() = default;
    ~WasapiAudioRenderer() override {
        shutdown();
    }

    core::Status initialize(const core::AudioProfile& profile, bool exclusiveMode) override {
        if (profile.sampleRateHz == 0U || profile.channels == 0U || profile.channels > 8U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Invalid AudioProfile passed to WasapiAudioRenderer");
        }

        shutdown();

        std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
        streamProfile_ = profile;
        requestedExclusive_ = exclusiveMode;

        if (auto st = jitterSync_.configure(profile.sampleRateHz, profile.channels);
            !st.has_value()) {
            return st;
        }

        stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        reopenEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (stopEvent_ == nullptr || reopenEvent_ == nullptr) {
            closeHandles();
            return core::makeError(core::ErrorCode::AudioError,
                                   "Failed to create WASAPI render lifecycle events");
        }

        std::mutex startupMutex;
        std::condition_variable startupCv;
        bool startupDone = false;
        core::Status startupStatus{};

        running_.store(true, std::memory_order_release);
        renderThread_.start(
            "RP-WasapiRender", core::ThreadRole::Audio,
            [this, &startupMutex, &startupCv, &startupDone, &startupStatus](std::stop_token st) {
                renderLoop(std::move(st), startupMutex, startupCv, startupDone, startupStatus);
            });

        {
            std::unique_lock<std::mutex> lk(startupMutex);
            startupCv.wait(lk, [&]() { return startupDone; });
        }

        if (!startupStatus.has_value()) {
            running_.store(false, std::memory_order_release);
            if (stopEvent_ != nullptr) {
                ::SetEvent(stopEvent_);
            }
            renderThread_.stopAndJoin();
            closeHandles();
            return startupStatus;
        }

        initialized_.store(true, std::memory_order_release);
        return {};
    }

    core::Status submitFrame(const core::AudioFrameView& frame) override {
        if (!initialized_.load(std::memory_order_acquire) ||
            !running_.load(std::memory_order_acquire)) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "WasapiAudioRenderer is not running");
        }
        return jitterSync_.pushFrame(frame, core::nowUs());
    }

    std::uint32_t bufferedDurationUs() const noexcept override {
        return jitterSync_.queuedDurationUs();
    }

    void notifyVideoPresentation(std::int64_t hostCaptureTimestampUs,
                                 std::int64_t guestPresentTimestampUs) noexcept override {
        jitterSync_.notifyVideoPresentation(hostCaptureTimestampUs, guestPresentTimestampUs);
    }

    void setTargetJitterBufferRangeUs(std::uint32_t minUs, std::uint32_t maxUs) noexcept override {
        jitterSync_.setTargetRangeUs(minUs, maxUs);
    }

    AudioRendererStats stats() const noexcept override {
        const auto m = jitterSync_.metrics();
        AudioRendererStats s{};
        s.eventDriven = eventDrivenActive_.load(std::memory_order_relaxed);
        s.exclusiveModeActive = exclusiveActive_.load(std::memory_order_relaxed);
        s.usingIAudioClient3 = usingClient3_.load(std::memory_order_relaxed);
        s.devicePeriodFrames = devicePeriodFrames_.load(std::memory_order_relaxed);
        s.bufferCapacityFrames = bufferCapacityFrames_.load(std::memory_order_relaxed);
        s.targetJitterBufferUs = m.targetJitterBufferUs;
        s.queuedAudioUs = m.queuedAudioUs;
        s.renderedFrames = m.renderedFrames;
        s.underrunCount = m.underrunCount;
        s.overrunDrops = m.overrunDrops;
        s.driftAdjustmentCount = m.driftAdjustmentCount;
        s.estimatedSkewMs = m.estimatedSkewMs;
        s.clockDriftPpm = m.clockDriftPpm;

        const std::uint64_t cnt = callbackCount_.load(std::memory_order_relaxed);
        const std::uint64_t ns = callbackTimeNs_.load(std::memory_order_relaxed);
        s.avgRenderLatencyMs =
            (cnt > 0U) ? (static_cast<double>(ns) / (static_cast<double>(cnt) * 1'000'000.0)) : 0.0;
        return s;
    }

    void triggerEndpointRefresh() noexcept override {
        reopenRequested_.store(true, std::memory_order_release);
        if (reopenEvent_ != nullptr) {
            ::SetEvent(reopenEvent_);
        }
    }

    void shutdown() noexcept override {
        std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
        if (!running_.exchange(false, std::memory_order_acq_rel) && !initialized_.load()) {
            closeHandles();
            return;
        }
        initialized_.store(false, std::memory_order_release);
        if (stopEvent_ != nullptr) {
            ::SetEvent(stopEvent_);
        }
        renderThread_.stopAndJoin();
        closeHandles();
        jitterSync_.reset();
        pullScratch_.clear();
        pullScratch_.shrink_to_fit();
    }

private:
    struct OpenedRenderClient {
        ComPtr<IMMDevice> device{};
        ComPtr<IAudioClient> client{};
        ComPtr<IAudioRenderClient> renderClient{};
        HANDLE renderEvent{nullptr};
        RenderDeviceFormat format{};
        UINT32 bufferFrames{0U};
        UINT32 periodFrames{0U};
        bool eventDriven{false};
        bool exclusive{false};
        bool usedClient3{false};
        bool started{false};

        OpenedRenderClient() = default;
        ~OpenedRenderClient() {
            reset();
        }
        OpenedRenderClient(const OpenedRenderClient&) = delete;
        OpenedRenderClient& operator=(const OpenedRenderClient&) = delete;
        OpenedRenderClient(OpenedRenderClient&& other) noexcept {
            *this = std::move(other);
        }
        OpenedRenderClient& operator=(OpenedRenderClient&& other) noexcept {
            if (this != &other) {
                reset();
                device = std::move(other.device);
                client = std::move(other.client);
                renderClient = std::move(other.renderClient);
                renderEvent = std::exchange(other.renderEvent, nullptr);
                format = other.format;
                bufferFrames = std::exchange(other.bufferFrames, 0U);
                periodFrames = std::exchange(other.periodFrames, 0U);
                eventDriven = std::exchange(other.eventDriven, false);
                exclusive = std::exchange(other.exclusive, false);
                usedClient3 = std::exchange(other.usedClient3, false);
                started = std::exchange(other.started, false);
            }
            return *this;
        }

        void reset() noexcept {
            if (client && started) {
                (void)client->Stop();
                started = false;
            }
            renderClient.Reset();
            client.Reset();
            device.Reset();
            if (renderEvent != nullptr) {
                ::CloseHandle(renderEvent);
                renderEvent = nullptr;
            }
        }
    };

    void closeHandles() noexcept {
        if (stopEvent_ != nullptr) {
            ::CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
        if (reopenEvent_ != nullptr) {
            ::CloseHandle(reopenEvent_);
            reopenEvent_ = nullptr;
        }
    }

    [[nodiscard]] core::Result<OpenedRenderClient>
    openExclusiveClient(IMMDevice* device) const noexcept {
        std::array<RenderWireEncoding, 4> candidates{
            RenderWireEncoding::Pcm24In32,
            RenderWireEncoding::Pcm24Packed,
            RenderWireEncoding::Float32,
            RenderWireEncoding::Pcm16,
        };
        if (streamProfile_.sampleFormat == core::AudioSampleFormat::Float32) {
            candidates = {RenderWireEncoding::Float32, RenderWireEncoding::Pcm24In32,
                          RenderWireEncoding::Pcm24Packed, RenderWireEncoding::Pcm16};
        } else if (streamProfile_.sampleFormat == core::AudioSampleFormat::Int16) {
            candidates = {RenderWireEncoding::Pcm16, RenderWireEncoding::Pcm24In32,
                          RenderWireEncoding::Pcm24Packed, RenderWireEncoding::Float32};
        }

        for (const RenderWireEncoding enc : candidates) {
            ComPtr<IAudioClient> client;
            if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                        reinterpret_cast<void**>(client.GetAddressOf()))) ||
                !client) {
                continue;
            }

            WAVEFORMATEXTENSIBLE wf =
                buildWaveFormat(streamProfile_.sampleRateHz, streamProfile_.channels, enc);
            if (client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE, &wf.Format, nullptr) !=
                S_OK) {
                continue;
            }

            REFERENCE_TIME defPeriod = 0;
            REFERENCE_TIME minPeriod = 0;
            (void)client->GetDevicePeriod(&defPeriod, &minPeriod);
            REFERENCE_TIME reqPeriod = (minPeriod > 0) ? minPeriod : 30'000;

            HRESULT hr =
                client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                   reqPeriod, reqPeriod, &wf.Format, nullptr);
            if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
                UINT32 alignedFrames = 0U;
                if (SUCCEEDED(client->GetBufferSize(&alignedFrames)) && alignedFrames > 0U) {
                    reqPeriod = static_cast<REFERENCE_TIME>(
                        std::llround(10'000'000.0 * static_cast<double>(alignedFrames) /
                                     static_cast<double>(streamProfile_.sampleRateHz)));
                    client.Reset();
                    if (SUCCEEDED(
                            device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                             reinterpret_cast<void**>(client.GetAddressOf()))) &&
                        client) {
                        hr = client->Initialize(AUDCLNT_SHAREMODE_EXCLUSIVE,
                                                AUDCLNT_STREAMFLAGS_EVENTCALLBACK, reqPeriod,
                                                reqPeriod, &wf.Format, nullptr);
                    }
                }
            }
            if (FAILED(hr)) {
                continue;
            }

            OpenedRenderClient out{};
            out.device = device;
            out.client = client;
            out.renderEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (out.renderEvent == nullptr || FAILED(out.client->SetEventHandle(out.renderEvent)) ||
                FAILED(out.client->GetBufferSize(&out.bufferFrames)) || out.bufferFrames == 0U ||
                FAILED(out.client->GetService(IID_PPV_ARGS(&out.renderClient))) ||
                !out.renderClient) {
                continue;
            }

            out.format = inspectRenderFormat(&wf.Format);
            out.periodFrames = out.bufferFrames;
            out.eventDriven = true;
            out.exclusive = true;
            out.usedClient3 = false;
            return out;
        }

        return core::makeError(core::ErrorCode::AudioError,
                               "No supported WASAPI exclusive format accepted by endpoint");
    }

    [[nodiscard]] core::Result<OpenedRenderClient>
    openSharedLowLatencyClient(IMMDeviceEnumerator* enumerator) const noexcept {
        ComPtr<IMMDevice> device;
        HRESULT hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(hr) || !device) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "No default WASAPI render endpoint available");
        }

        if (requestedExclusive_) {
            auto exRes = openExclusiveClient(device.Get());
            if (exRes.has_value()) {
                return exRes;
            }
            RP_LOG_WARN(core::LogCategory::Audio,
                        "Exclusive WASAPI audio mode unavailable ({}); falling back to shared "
                        "IAudioClient3",
                        exRes.error().message);
        }

        // 1) Preferred path: IAudioClient3::InitializeSharedAudioStream with minimum device period
        ComPtr<IAudioClient3> client3;
        hr = device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client3.GetAddressOf()));
        if (SUCCEEDED(hr) && client3) {
            WAVEFORMATEX* mixFmt = nullptr;
            if (SUCCEEDED(client3->GetMixFormat(&mixFmt)) && mixFmt != nullptr) {
                UINT32 defPeriod = 0U;
                UINT32 fundPeriod = 0U;
                UINT32 minPeriod = 0U;
                UINT32 maxPeriod = 0U;
                const HRESULT pHr = client3->GetSharedModeEnginePeriod(
                    mixFmt, &defPeriod, &fundPeriod, &minPeriod, &maxPeriod);
                if (SUCCEEDED(pHr) && minPeriod > 0U &&
                    mixFmt->nSamplesPerSec == streamProfile_.sampleRateHz &&
                    mixFmt->nChannels == streamProfile_.channels) {
                    const HRESULT initHr = client3->InitializeSharedAudioStream(
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK, minPeriod, mixFmt, nullptr);
                    if (SUCCEEDED(initHr)) {
                        OpenedRenderClient out{};
                        out.device = device;
                        out.client = client3;
                        out.format = inspectRenderFormat(mixFmt);
                        ::CoTaskMemFree(mixFmt);
                        mixFmt = nullptr;

                        out.renderEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
                        if (out.renderEvent != nullptr &&
                            SUCCEEDED(out.client->SetEventHandle(out.renderEvent)) &&
                            SUCCEEDED(out.client->GetBufferSize(&out.bufferFrames)) &&
                            out.bufferFrames > 0U &&
                            SUCCEEDED(out.client->GetService(IID_PPV_ARGS(&out.renderClient))) &&
                            out.renderClient) {
                            out.periodFrames = minPeriod;
                            out.eventDriven = true;
                            out.exclusive = false;
                            out.usedClient3 = true;
                            return out;
                        }
                    }
                }
                if (mixFmt != nullptr) {
                    ::CoTaskMemFree(mixFmt);
                }
            }
        }

        // 2) Fallback path: standard IAudioClient shared mode (event-driven + optional
        // AUTOCONVERTPCM)
        ComPtr<IAudioClient> client;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr) || !client) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "Failed to activate WASAPI IAudioClient render interface");
        }

        WAVEFORMATEX* mixFmt = nullptr;
        hr = client->GetMixFormat(&mixFmt);
        if (FAILED(hr) || mixFmt == nullptr) {
            return core::makeError(core::ErrorCode::AudioError, "GetMixFormat failed");
        }

        WAVEFORMATEXTENSIBLE streamWf = buildWaveFormat(
            streamProfile_.sampleRateHz, streamProfile_.channels, RenderWireEncoding::Float32);
        const bool useStreamConvert = (mixFmt->nSamplesPerSec != streamProfile_.sampleRateHz ||
                                       mixFmt->nChannels != streamProfile_.channels);
        const WAVEFORMATEX* initFmt = useStreamConvert ? &streamWf.Format : mixFmt;
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (useStreamConvert) {
            flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        }

        REFERENCE_TIME defPeriod = 0;
        REFERENCE_TIME minPeriod = 0;
        (void)client->GetDevicePeriod(&defPeriod, &minPeriod);
        const REFERENCE_TIME reqDur = (minPeriod > 0) ? minPeriod : 30'000;

        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, reqDur, 0, initFmt, nullptr);
        const RenderDeviceFormat devFmt = inspectRenderFormat(initFmt);
        ::CoTaskMemFree(mixFmt);

        if (FAILED(hr)) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "IAudioClient::Initialize(shared render) failed");
        }

        OpenedRenderClient out{};
        out.device = device;
        out.client = client;
        out.format = devFmt;
        out.renderEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (out.renderEvent == nullptr || FAILED(out.client->SetEventHandle(out.renderEvent)) ||
            FAILED(out.client->GetBufferSize(&out.bufferFrames)) || out.bufferFrames == 0U ||
            FAILED(out.client->GetService(IID_PPV_ARGS(&out.renderClient))) || !out.renderClient) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "Failed to bind WASAPI render event or IAudioRenderClient");
        }

        out.periodFrames = std::max<UINT32>(
            1U, static_cast<UINT32>((reqDur * out.format.sampleRateHz) / 10'000'000LL));
        out.eventDriven = true;
        out.exclusive = false;
        out.usedClient3 = false;
        return out;
    }

    [[nodiscard]] core::Status prefillAndStart(OpenedRenderClient& client) {
        pullScratch_.resize(static_cast<std::size_t>(client.bufferFrames) * client.format.channels);
        BYTE* dst = nullptr;
        if (SUCCEEDED(client.renderClient->GetBuffer(client.bufferFrames, &dst)) &&
            dst != nullptr) {
            std::memset(dst, 0,
                        static_cast<std::size_t>(client.bufferFrames) * client.format.blockAlign);
            (void)client.renderClient->ReleaseBuffer(client.bufferFrames,
                                                     AUDCLNT_BUFFERFLAGS_SILENT);
        }
        const HRESULT hr = client.client->Start();
        if (FAILED(hr)) {
            return core::makeError(core::ErrorCode::AudioError, "IAudioClient::Start failed");
        }
        client.started = true;
        return {};
    }

    void publishClientTelemetry(const OpenedRenderClient& client) noexcept {
        eventDrivenActive_.store(client.eventDriven, std::memory_order_release);
        exclusiveActive_.store(client.exclusive, std::memory_order_release);
        usingClient3_.store(client.usedClient3, std::memory_order_release);
        devicePeriodFrames_.store(client.periodFrames, std::memory_order_release);
        bufferCapacityFrames_.store(client.bufferFrames, std::memory_order_release);
    }

    void renderLoop(std::stop_token st, std::mutex& startupMutex,
                    std::condition_variable& startupCv, bool& startupDone,
                    core::Status& startupStatus) {
        ScopedComInit comInit;

        ComPtr<IMMDeviceEnumerator> enumerator;
        const HRESULT enumHr = ::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                  IID_PPV_ARGS(&enumerator));
        if (FAILED(enumHr) || !enumerator) {
            {
                std::lock_guard<std::mutex> lk(startupMutex);
                startupStatus = core::makeError(core::ErrorCode::AudioError,
                                                "CoCreateInstance(MMDeviceEnumerator) failed");
                startupDone = true;
            }
            startupCv.notify_one();
            return;
        }

        ComPtr<DefaultRenderNotifier> notifier;
        notifier.Attach(new DefaultRenderNotifier(reopenRequested_, reopenEvent_));
        (void)enumerator->RegisterEndpointNotificationCallback(notifier.Get());

        OpenedRenderClient client;
        core::Status initSt{};
        auto openRes = openSharedLowLatencyClient(enumerator.Get());
        if (!openRes.has_value()) {
            initSt = std::unexpected(openRes.error());
        } else {
            client = std::move(*openRes);
            initSt = prefillAndStart(client);
        }

        {
            std::lock_guard<std::mutex> lk(startupMutex);
            startupStatus = initSt;
            startupDone = true;
        }
        startupCv.notify_one();

        if (!initSt.has_value()) {
            (void)enumerator->UnregisterEndpointNotificationCallback(notifier.Get());
            return;
        }

        publishClientTelemetry(client);
        RP_LOG_INFO(core::LogCategory::Audio,
                    "WasapiAudioRenderer started (iaudioClient3={}, exclusive={}, rate={}Hz, "
                    "period={}f, buffer={}f)",
                    client.usedClient3, client.exclusive, client.format.sampleRateHz,
                    client.periodFrames, client.bufferFrames);

        while (!st.stop_requested() && running_.load(std::memory_order_acquire)) {
            std::array<HANDLE, 3> handles{};
            DWORD count = 0U;
            handles[count++] = stopEvent_;
            handles[count++] = reopenEvent_;
            if (client.renderEvent != nullptr) {
                handles[count++] = client.renderEvent;
            }

            const DWORD waitRes = ::WaitForMultipleObjects(count, handles.data(), FALSE, 10U);
            if (st.stop_requested() || !running_.load(std::memory_order_acquire) ||
                waitRes == WAIT_OBJECT_0) {
                break;
            }

            bool needReopen = reopenRequested_.exchange(false, std::memory_order_acq_rel) ||
                              (waitRes == WAIT_OBJECT_0 + 1);

            const bool canRenderNow = !needReopen && client.client && client.renderClient &&
                                      (!client.exclusive || waitRes == WAIT_OBJECT_0 + 2);
            if (canRenderNow) {
                UINT32 padding = 0U;
                HRESULT padHr = S_OK;
                if (!client.exclusive) {
                    padHr = client.client->GetCurrentPadding(&padding);
                }
                if (padHr == AUDCLNT_E_DEVICE_INVALIDATED ||
                    padHr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                    needReopen = true;
                } else if (SUCCEEDED(padHr)) {
                    const UINT32 avail =
                        (padding < client.bufferFrames) ? (client.bufferFrames - padding) : 0U;
                    if (avail > 0U) {
                        const std::int64_t tStartUs = core::nowUs();
                        BYTE* dst = nullptr;
                        const HRESULT getHr = client.renderClient->GetBuffer(avail, &dst);
                        if (getHr == AUDCLNT_E_DEVICE_INVALIDATED ||
                            getHr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                            needReopen = true;
                        } else if (SUCCEEDED(getHr) && dst != nullptr) {
                            const std::size_t needFloats =
                                static_cast<std::size_t>(avail) * client.format.channels;
                            if (pullScratch_.size() >= needFloats) {
                                jitterSync_.pullFrames(
                                    std::span<float>(pullScratch_.data(), needFloats), avail,
                                    padding, tStartUs);
                                writeFloatToRenderBuffer(pullScratch_.data(), dst, avail,
                                                         client.format);
                            } else {
                                std::memset(dst, 0,
                                            static_cast<std::size_t>(avail) *
                                                client.format.blockAlign);
                            }
                            (void)client.renderClient->ReleaseBuffer(avail, 0U);
                            const std::int64_t elapsedUs =
                                std::max<std::int64_t>(0, core::nowUs() - tStartUs);
                            callbackTimeNs_.fetch_add(static_cast<std::uint64_t>(elapsedUs) *
                                                          1000ULL,
                                                      std::memory_order_relaxed);
                            callbackCount_.fetch_add(1U, std::memory_order_relaxed);
                        }
                    }
                }
            }

            if (needReopen && !st.stop_requested() && running_.load(std::memory_order_acquire)) {
                client.reset();
                for (int attempt = 0; attempt < 5 && !st.stop_requested() &&
                                      running_.load(std::memory_order_acquire);
                     ++attempt) {
                    auto reopened = openSharedLowLatencyClient(enumerator.Get());
                    if (reopened.has_value() && prefillAndStart(*reopened).has_value()) {
                        client = std::move(*reopened);
                        publishClientTelemetry(client);
                        RP_LOG_INFO(core::LogCategory::Audio,
                                    "WasapiAudioRenderer recovered after endpoint change "
                                    "(iaudioClient3={}, period={}f)",
                                    client.usedClient3, client.periodFrames);
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                }
            }
        }

        client.reset();
        (void)enumerator->UnregisterEndpointNotificationCallback(notifier.Get());
    }

    std::mutex lifecycleMutex_{};
    core::AudioProfile streamProfile_{};
    bool requestedExclusive_{false};

    AudioJitterSyncBuffer jitterSync_{};
    std::vector<float> pullScratch_{};

    core::StoppableWorker renderThread_{};
    HANDLE stopEvent_{nullptr};
    HANDLE reopenEvent_{nullptr};
    std::atomic<bool> running_{false};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> reopenRequested_{false};

    std::atomic<bool> eventDrivenActive_{false};
    std::atomic<bool> exclusiveActive_{false};
    std::atomic<bool> usingClient3_{false};
    std::atomic<std::uint32_t> devicePeriodFrames_{0U};
    std::atomic<std::uint32_t> bufferCapacityFrames_{0U};
    std::atomic<std::uint64_t> callbackCount_{0U};
    std::atomic<std::uint64_t> callbackTimeNs_{0U};
};

} // namespace

std::unique_ptr<IAudioRenderer> createPlatformAudioRenderer() {
    return std::make_unique<WasapiAudioRenderer>();
}

} // namespace remoteplay::media
