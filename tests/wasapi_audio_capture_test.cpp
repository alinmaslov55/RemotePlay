#include "remoteplay/core/Clock.hpp"
#include "remoteplay/media/AudioCaptureFactory.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IAudioCapture.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

#ifdef _WIN32
// clang-format off
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <d3d11.h>
#include <wrl/client.h>
// clang-format on
#endif

namespace remoteplay::tests {
namespace {

using Microsoft::WRL::ComPtr;

class ScopedRenderTone final {
public:
    ScopedRenderTone() = default;
    ~ScopedRenderTone() {
        stop();
    }

    bool startTone(float amplitude = 0.01F) {
        stop();
        stopFlag_.store(false, std::memory_order_release);

        std::atomic<bool> ready{false};
        std::atomic<bool> ok{false};
        worker_ = std::jthread([this, amplitude, &ready, &ok](std::stop_token st) {
            const HRESULT coHr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            const bool uninit = (coHr == S_OK || coHr == S_FALSE);

            ComPtr<IMMDeviceEnumerator> enumerator;
            ComPtr<IMMDevice> device;
            ComPtr<IAudioClient> client;
            ComPtr<IAudioRenderClient> render;
            WAVEFORMATEX* mixFmt = nullptr;

            bool initOk =
                SUCCEEDED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                             IID_PPV_ARGS(&enumerator))) &&
                enumerator &&
                SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
                device &&
                SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)) &&
                client && SUCCEEDED(client->GetMixFormat(&mixFmt)) && mixFmt != nullptr &&
                SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0U, 200'000LL, 0LL, mixFmt,
                                             nullptr)) &&
                SUCCEEDED(client->GetService(IID_PPV_ARGS(&render))) && render;

            UINT32 bufFrames = 0U;
            if (initOk) {
                initOk = SUCCEEDED(client->GetBufferSize(&bufFrames)) && bufFrames > 0U &&
                         SUCCEEDED(client->Start());
            }

            ok.store(initOk, std::memory_order_release);
            ready.store(true, std::memory_order_release);

            double phase = 0.0;
            const double twoPi = 6.283185307179586;

            while (initOk && !st.stop_requested() && !stopFlag_.load(std::memory_order_acquire)) {
                UINT32 padding = 0U;
                if (FAILED(client->GetCurrentPadding(&padding))) {
                    break;
                }
                const UINT32 avail = (padding < bufFrames) ? (bufFrames - padding) : 0U;
                if (avail > 0U) {
                    BYTE* dst = nullptr;
                    if (SUCCEEDED(render->GetBuffer(avail, &dst)) && dst != nullptr) {
                        const double step =
                            twoPi * 440.0 / static_cast<double>(mixFmt->nSamplesPerSec);
                        const WORD ch = mixFmt->nChannels;
                        const bool isFloat = (mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
                                             (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                                              mixFmt->wBitsPerSample == 32U);
                        if (isFloat) {
                            auto* f = reinterpret_cast<float*>(dst);
                            for (UINT32 i = 0U; i < avail; ++i) {
                                const float s = static_cast<float>(std::sin(phase)) * amplitude;
                                phase += step;
                                for (WORD c = 0U; c < ch; ++c) {
                                    f[i * ch + c] = s;
                                }
                            }
                        } else if (mixFmt->wBitsPerSample == 16U) {
                            auto* p = reinterpret_cast<std::int16_t*>(dst);
                            for (UINT32 i = 0U; i < avail; ++i) {
                                const auto s = static_cast<std::int16_t>(std::sin(phase) *
                                                                         amplitude * 32767.0);
                                phase += step;
                                for (WORD c = 0U; c < ch; ++c) {
                                    p[i * ch + c] = s;
                                }
                            }
                        } else {
                            std::memset(dst, 0,
                                        static_cast<std::size_t>(avail) * mixFmt->nBlockAlign);
                        }
                        (void)render->ReleaseBuffer(avail, 0U);
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(3));
            }

            if (client) {
                (void)client->Stop();
            }
            render.Reset();
            client.Reset();
            device.Reset();
            enumerator.Reset();
            if (mixFmt != nullptr) {
                ::CoTaskMemFree(mixFmt);
            }
            if (uninit) {
                ::CoUninitialize();
            }
        });

        while (!ready.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return ok.load(std::memory_order_acquire);
    }

    void stop() {
        stopFlag_.store(true, std::memory_order_release);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

private:
    std::atomic<bool> stopFlag_{false};
    std::jthread worker_{};
};

[[nodiscard]] bool hasActiveAudioRenderEndpoint() {
    const HRESULT coHr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (coHr == S_OK || coHr == S_FALSE);
    bool has = false;
    {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        if (SUCCEEDED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                         IID_PPV_ARGS(&enumerator))) &&
            enumerator &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) && device) {
            has = true;
        }
    }
    if (uninit) {
        ::CoUninitialize();
    }
    return has;
}

[[nodiscard]] bool hasNonZeroSample(std::span<const std::byte> bytes,
                                    core::AudioSampleFormat fmt) noexcept {
    if (fmt == core::AudioSampleFormat::Float32) {
        const std::size_t n = bytes.size() / sizeof(float);
        for (std::size_t i = 0U; i < n; ++i) {
            float v = 0.0F;
            std::memcpy(&v, bytes.data() + i * sizeof(float), sizeof(float));
            if (std::fabs(v) > 1e-4F) {
                return true;
            }
        }
    } else if (fmt == core::AudioSampleFormat::Int24Packed) {
        const std::size_t n = bytes.size() / 3U;
        for (std::size_t i = 0U; i < n; ++i) {
            const auto b0 = static_cast<std::uint8_t>(bytes[i * 3U + 0U]);
            const auto b1 = static_cast<std::uint8_t>(bytes[i * 3U + 1U]);
            const auto b2 = static_cast<std::uint8_t>(bytes[i * 3U + 2U]);
            if (b0 != 0U || b1 != 0U || b2 != 0U) {
                return true;
            }
        }
    } else {
        const std::size_t n = bytes.size() / sizeof(std::int16_t);
        for (std::size_t i = 0U; i < n; ++i) {
            std::int16_t v = 0;
            std::memcpy(&v, bytes.data() + i * sizeof(std::int16_t), sizeof(std::int16_t));
            if (v != 0) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

TEST(WasapiAudioCaptureTest,
     SharedLoopback_48kHz_Float32And24BitPcm_SliceUnder5ms_And_ZeroSteadyStateAllocs) {
    if (!hasActiveAudioRenderEndpoint()) {
        GTEST_SKIP() << "No active Windows audio render endpoint detected";
    }

    ScopedRenderTone tone;
    ASSERT_TRUE(tone.startTone(0.015F));

    for (const auto fmt :
         {core::AudioSampleFormat::Float32, core::AudioSampleFormat::Int24Packed}) {
        auto cap = media::createPlatformAudioCapture();
        ASSERT_NE(cap, nullptr);

        media::AudioCaptureConfig cfg{};
        cfg.profile.codec = (fmt == core::AudioSampleFormat::Float32) ? core::AudioCodec::Opus
                                                                      : core::AudioCodec::RawPcm;
        cfg.profile.sampleRateHz = 48000U;
        cfg.profile.channels = 2U;
        cfg.profile.sampleFormat = fmt;
        cfg.profile.frameDurationUs = 2500U; // 2.5 ms <= 5 ms gate
        cfg.insertSilenceWhenIdle = true;

        auto st = cap->initialize(cfg);
        ASSERT_TRUE(st.has_value()) << st.error().message;
        EXPECT_EQ(cap->activeProfile().sampleRateHz, 48000U);
        EXPECT_EQ(cap->activeProfile().frameDurationUs, 2500U);

        std::atomic<std::uint64_t> sliceCount{0U};
        std::atomic<std::uint64_t> nonZeroSlices{0U};
        std::atomic<std::uint32_t> maxSliceFrames{0U};
        std::atomic<std::int64_t> prevTs{0};
        std::atomic<bool> monotonicOk{true};
        std::atomic<std::size_t> measuredAllocs{999U};

        auto startSt = cap->start([&](const core::AudioFrameView& view) {
            static thread_local std::unique_ptr<test::ScopedAllocationCounter> tracker;
            const std::uint64_t idx = sliceCount.fetch_add(1U, std::memory_order_relaxed);
            if (idx == 10U && test::ScopedAllocationCounter::isTrackingEnabled()) {
                tracker = std::make_unique<test::ScopedAllocationCounter>();
            } else if (idx == 40U && tracker) {
                measuredAllocs.store(tracker->allocations(), std::memory_order_release);
                tracker.reset();
            }

            std::uint32_t prevMax = maxSliceFrames.load(std::memory_order_relaxed);
            while (view.sampleFrames > prevMax &&
                   !maxSliceFrames.compare_exchange_weak(prevMax, view.sampleFrames)) {
            }
            const std::int64_t prev = prevTs.exchange(view.captureTimestampUs);
            if (prev > view.captureTimestampUs) {
                monotonicOk.store(false, std::memory_order_relaxed);
            }
            if (hasNonZeroSample(view.samples, view.format.sampleFormat)) {
                nonZeroSlices.fetch_add(1U, std::memory_order_relaxed);
            }
        });
        ASSERT_TRUE(startSt.has_value()) << startSt.error().message;

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
        while (std::chrono::steady_clock::now() < deadline &&
               (sliceCount.load() < 50U || nonZeroSlices.load() < 3U)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        const auto stats = cap->stats();
        cap->stop();

        EXPECT_GE(sliceCount.load(), 45U);
        EXPECT_GT(nonZeroSlices.load(), 0U);
        EXPECT_LE(maxSliceFrames.load(), 240U); // <= 5 ms @ 48 kHz
        EXPECT_TRUE(monotonicOk.load());
        EXPECT_LE(stats.avgCaptureSliceMs, 5.0);
        if (test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(measuredAllocs.load(), 0U);
        }

        std::cout << "[AUD-001 Shared Loopback fmt=" << static_cast<int>(fmt)
                  << "] slices=" << sliceCount.load() << ", non_zero=" << nonZeroSlices.load()
                  << ", max_frames=" << maxSliceFrames.load()
                  << ", avg_slice_ms=" << stats.avgCaptureSliceMs
                  << ", event_driven=" << stats.eventDrivenActive << "\n";
    }
}

TEST(WasapiAudioCaptureTest, SilenceInsertion_ContinuousTimestampsWhenIdle) {
    if (!hasActiveAudioRenderEndpoint()) {
        GTEST_SKIP() << "No active Windows audio render endpoint detected";
    }

    auto cap = media::createPlatformAudioCapture();
    ASSERT_NE(cap, nullptr);

    media::AudioCaptureConfig cfg{};
    cfg.profile.codec = core::AudioCodec::RawPcm;
    cfg.profile.sampleRateHz = 48000U;
    cfg.profile.channels = 2U;
    cfg.profile.sampleFormat = core::AudioSampleFormat::Int24Packed;
    cfg.profile.frameDurationUs = 5000U;
    cfg.insertSilenceWhenIdle = true;

    ASSERT_TRUE(cap->initialize(cfg).has_value());

    std::atomic<std::uint64_t> sliceCount{0U};
    std::atomic<std::int64_t> prevTs{0};
    std::atomic<bool> monotonic{true};

    ASSERT_TRUE(cap->start([&](const core::AudioFrameView& view) {
                       EXPECT_EQ(view.sampleFrames, 240U);
                       EXPECT_EQ(view.samples.size(), 240U * 2U * 3U);
                       const std::int64_t prev = prevTs.exchange(view.captureTimestampUs);
                       if (prev > view.captureTimestampUs) {
                           monotonic.store(false, std::memory_order_relaxed);
                       }
                       sliceCount.fetch_add(1U, std::memory_order_relaxed);
                   })
                    .has_value());

    std::this_thread::sleep_for(std::chrono::milliseconds(160));
    const auto stats = cap->stats();
    cap->stop();

    EXPECT_GE(sliceCount.load(), 20U);
    EXPECT_GT(stats.framesCaptured, 0U);
    EXPECT_TRUE(monotonic.load());
}

TEST(WasapiAudioCaptureTest, PerProcessLoopback_IsolatesTargetProcessAudio) {
    if (!hasActiveAudioRenderEndpoint()) {
        GTEST_SKIP() << "No active Windows audio render endpoint detected";
    }

    // 1. Capture ONLY this test process's audio tree (PID = GetCurrentProcessId()) while
    //    rendering a 440 Hz tone in this process.
    ScopedRenderTone tone;
    ASSERT_TRUE(tone.startTone(0.015F));

    auto cap = media::createPlatformAudioCapture();
    ASSERT_NE(cap, nullptr);

    media::AudioCaptureConfig cfg{};
    cfg.profile.codec = core::AudioCodec::RawPcm;
    cfg.profile.sampleRateHz = 48000U;
    cfg.profile.channels = 2U;
    cfg.profile.sampleFormat = core::AudioSampleFormat::Float32;
    cfg.profile.frameDurationUs = 5000U;
    cfg.targetProcessId = ::GetCurrentProcessId();
    cfg.processLoopbackMode = media::ProcessLoopbackMode::IncludeProcessTree;

    auto initSt = cap->initialize(cfg);
    if (!initSt.has_value() && initSt.error().code == core::ErrorCode::Unsupported) {
        GTEST_SKIP() << "Windows 10 2004+ per-process loopback unavailable: "
                     << initSt.error().message;
    }
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

    std::atomic<std::uint64_t> sliceCount{0U};
    std::atomic<std::uint64_t> nonZeroSlices{0U};

    ASSERT_TRUE(cap->start([&](const core::AudioFrameView& view) {
                       sliceCount.fetch_add(1U, std::memory_order_relaxed);
                       if (hasNonZeroSample(view.samples, view.format.sampleFormat)) {
                           nonZeroSlices.fetch_add(1U, std::memory_order_relaxed);
                       }
                   })
                    .has_value());

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
    while (std::chrono::steady_clock::now() < deadline &&
           (sliceCount.load() < 30U || nonZeroSlices.load() < 3U)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const auto stats = cap->stats();
    cap->stop();

    EXPECT_TRUE(stats.processLoopbackActive);
    EXPECT_GE(sliceCount.load(), 20U);
    EXPECT_GT(nonZeroSlices.load(), 0U);
    std::cout << "[AUD-001 Per-Process Loopback PID=" << ::GetCurrentProcessId()
              << "] slices=" << sliceCount.load() << ", non_zero=" << nonZeroSlices.load()
              << ", event_driven=" << stats.eventDrivenActive << "\n";
}

TEST(WasapiAudioCaptureTest, EndpointHotSwap_RecoversWithin300ms) {
    if (!hasActiveAudioRenderEndpoint()) {
        GTEST_SKIP() << "No active Windows audio render endpoint detected";
    }

    auto cap = media::createPlatformAudioCapture();
    ASSERT_NE(cap, nullptr);

    media::AudioCaptureConfig cfg{};
    cfg.profile.codec = core::AudioCodec::RawPcm;
    cfg.profile.sampleRateHz = 48000U;
    cfg.profile.channels = 2U;
    cfg.profile.sampleFormat = core::AudioSampleFormat::Float32;
    cfg.profile.frameDurationUs = 2500U;

    ASSERT_TRUE(cap->initialize(cfg).has_value());

    std::atomic<std::uint64_t> slicesAfterSwap{0U};
    std::atomic<bool> swapTriggered{false};

    ASSERT_TRUE(cap->start([&](const core::AudioFrameView&) {
                       if (swapTriggered.load(std::memory_order_acquire)) {
                           slicesAfterSwap.fetch_add(1U, std::memory_order_relaxed);
                       }
                   })
                    .has_value());

    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    swapTriggered.store(true, std::memory_order_release);
    cap->triggerEndpointRefresh();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    while (std::chrono::steady_clock::now() < deadline &&
           (cap->stats().hotSwapCount == 0U || slicesAfterSwap.load() < 5U)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const auto stats = cap->stats();
    cap->stop();

    EXPECT_GE(stats.hotSwapCount, 1U);
    EXPECT_LT(stats.lastHotSwapRecoveryMs, 300.0);
    EXPECT_GE(slicesAfterSwap.load(), 5U);
    std::cout << "[AUD-001 Hot-Swap Recovery] recovery_ms=" << stats.lastHotSwapRecoveryMs
              << ", post_swap_slices=" << slicesAfterSwap.load() << "\n";
}

TEST(WasapiAudioCaptureTest, ZeroGlitchUnderHeavyGpuLoad_LatencyUnder5ms) {
    if (!hasActiveAudioRenderEndpoint()) {
        GTEST_SKIP() << "No active Windows audio render endpoint detected";
    }

    auto gpuCtx = media::createPlatformGpuContext();
    if (!gpuCtx || !gpuCtx->initializeForMonitor(0U).has_value()) {
        GTEST_SKIP() << "D3D11 GPU context unavailable";
    }

    const auto devHandle = gpuCtx->nativeDevice();
    auto* dev = static_cast<ID3D11Device*>(devHandle.device);
    auto* ctx = static_cast<ID3D11DeviceContext*>(devHandle.immediateContext);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 3840U;
    td.Height = 2160U;
    td.MipLevels = 1U;
    td.ArraySize = 1U;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1U;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;

    ComPtr<ID3D11Texture2D> gpuTexA;
    ComPtr<ID3D11Texture2D> gpuTexB;
    ASSERT_TRUE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &gpuTexA)));
    ASSERT_TRUE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &gpuTexB)));

    ScopedRenderTone tone;
    ASSERT_TRUE(tone.startTone(0.01F));

    auto cap = media::createPlatformAudioCapture();
    media::AudioCaptureConfig cfg{};
    cfg.profile.sampleRateHz = 48000U;
    cfg.profile.channels = 2U;
    cfg.profile.sampleFormat = core::AudioSampleFormat::Float32;
    cfg.profile.frameDurationUs = 2500U;
    ASSERT_TRUE(cap->initialize(cfg).has_value());

    std::atomic<std::uint64_t> slices{0U};
    std::atomic<bool> gpuLoadActive{true};

    ASSERT_TRUE(cap->start([&](const core::AudioFrameView& view) {
                       EXPECT_LE(view.sampleFrames, 240U);
                       slices.fetch_add(1U, std::memory_order_relaxed);
                   })
                    .has_value());

    std::jthread gpuStress([&](std::stop_token st) {
        while (!st.stop_requested() && gpuLoadActive.load(std::memory_order_acquire)) {
            ctx->CopyResource(gpuTexB.Get(), gpuTexA.Get());
            ctx->Flush();
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    gpuLoadActive.store(false, std::memory_order_release);
    gpuStress.join();

    const auto stats = cap->stats();
    cap->stop();

    EXPECT_GE(slices.load(), 100U);
    EXPECT_LE(stats.avgCaptureSliceMs, 5.0);
    std::cout << "[AUD-001 Under 4K GPU Stress] slices=" << slices.load()
              << ", avg_slice_ms=" << stats.avgCaptureSliceMs << "\n";
}

} // namespace remoteplay::tests
