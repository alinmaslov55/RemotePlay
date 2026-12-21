#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/media/AudioCodecFactory.hpp"
#include "remoteplay/media/AudioJitterSyncBuffer.hpp"
#include "remoteplay/media/AudioRendererFactory.hpp"
#include "remoteplay/media/AudioSampleConverter.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/network/RtpMediaTransport.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

namespace remoteplay::tests {
namespace {

using namespace std::chrono_literals;

TEST(WasapiAudioRendererTest, JitterSync_AdaptiveLanDepth_5To15ms_ZeroUnderruns_And_ZeroAllocs) {
    media::AudioJitterSyncBuffer sync;
    ASSERT_TRUE(sync.configure(48000U, 2U,
                               media::JitterSyncConfig{
                                   .minTargetUs = 5000U,
                                   .defaultTargetUs = 8000U,
                                   .maxTargetUs = 15000U,
                                   .hardMaxBufferUs = 45000U,
                               })
                    .has_value());

    core::AudioProfile fmt{};
    fmt.codec = core::AudioCodec::RawPcm;
    fmt.sampleRateHz = 48000U;
    fmt.channels = 2U;
    fmt.sampleFormat = core::AudioSampleFormat::Float32;
    fmt.frameDurationUs = 2500U;

    constexpr std::uint32_t kSliceFrames = 120U; // 2.5 ms @ 48 kHz
    std::vector<float> txSlice(kSliceFrames * 2U);
    std::vector<float> rxPull(kSliceFrames * 2U);

    double phase = 0.0;
    const double step = 2.0 * 3.141592653589793 * 440.0 / 48000.0;
    auto fillSlice = [&]() {
        for (std::uint32_t i = 0U; i < kSliceFrames; ++i) {
            const float s = static_cast<float>(0.25 * std::sin(phase));
            phase += step;
            txSlice[static_cast<std::size_t>(i) * 2U] = s;
            txSlice[static_cast<std::size_t>(i) * 2U + 1U] = s;
        }
    };

    std::int64_t hostUs = 1'000'000LL;
    std::int64_t guestUs = 2'000'000LL;

    // Prime buffer cleanly with 8 frames (20 ms? 4 frames = 10 ms)
    for (int i = 0; i < 4; ++i) {
        fillSlice();
        core::AudioFrameView v{std::as_bytes(std::span<const float>(txSlice)), fmt, kSliceFrames,
                               hostUs};
        ASSERT_TRUE(sync.pushFrame(v, guestUs).has_value());
        hostUs += 2500LL;
        guestUs += 2500LL;
    }

    // Pull once to complete prime fade-in before allocation counter begins
    sync.pullFrames(rxPull, kSliceFrames, 96U, guestUs);
    sync.notifyVideoPresentation(hostUs - 2500LL, guestUs + 8000LL);

    std::size_t steadyAllocs = 0U;
    {
        test::ScopedAllocationCounter allocCounter;
        for (int iter = 0; iter < 400; ++iter) {
            fillSlice();
            // Inject realistic +/- 1.2 ms LAN jitter pattern
            const std::int64_t jitter = ((iter % 4) - 1) * 400LL;
            core::AudioFrameView v{std::as_bytes(std::span<const float>(txSlice)), fmt,
                                   kSliceFrames, hostUs};
            ASSERT_TRUE(sync.pushFrame(v, guestUs + jitter).has_value());
            if ((iter % 6) == 0) {
                sync.notifyVideoPresentation(hostUs, guestUs + 8000LL + (jitter / 2));
            }
            sync.pullFrames(rxPull, kSliceFrames, 96U, guestUs);
            hostUs += 2500LL;
            guestUs += 2500LL;
        }
        steadyAllocs = allocCounter.allocations();
    }

    const auto m = sync.metrics();
    std::cout << "[AUD-003 JitterSync LAN] target_us=" << m.targetJitterBufferUs
              << " queued_us=" << m.queuedAudioUs << " underruns=" << m.underrunCount
              << " skew_ms=" << m.estimatedSkewMs << " allocs=" << steadyAllocs << "\n";

    EXPECT_EQ(steadyAllocs, 0U);
    EXPECT_EQ(m.underrunCount, 0U);
    EXPECT_GE(m.targetJitterBufferUs, 5000U);
    EXPECT_LE(m.targetJitterBufferUs, 15000U);
    EXPECT_LE(m.queuedAudioUs, 15000U);
    EXPECT_LE(std::abs(m.estimatedSkewMs), 8.0);
}

TEST(WasapiAudioRendererTest, AvDriftSync_FourHourCrystalDriftSimulation_StaysWithinPlusMinus8ms) {
#if !defined(__SANITIZE_ADDRESS__)
    constexpr double kSimHours = 4.0;
#else
    constexpr double kSimHours = 0.5;
#endif

    for (const double crystalPpm : {+250.0, -250.0}) {
        media::AudioJitterSyncBuffer sync;
        ASSERT_TRUE(sync.configure(48000U, 2U,
                                   media::JitterSyncConfig{
                                       .minTargetUs = 5000U,
                                       .defaultTargetUs = 9000U,
                                       .maxTargetUs = 15000U,
                                       .hardMaxBufferUs = 45000U,
                                   })
                        .has_value());

        core::AudioProfile fmt{};
        fmt.codec = core::AudioCodec::RawPcm;
        fmt.sampleRateHz = 48000U;
        fmt.channels = 2U;
        fmt.sampleFormat = core::AudioSampleFormat::Float32;
        fmt.frameDurationUs = 5000U;

        constexpr std::uint32_t kPushFrames = 480U; // 10 ms push
        constexpr std::uint32_t kPullFrames = 240U; // 5 ms WASAPI IAudioClient3 pull period
        std::vector<float> txSlice(kPushFrames * 2U, 0.1F);
        std::vector<float> rxPull(kPullFrames * 2U, 0.0F);

        std::int64_t hostUs = 10'000'000LL;
        std::int64_t guestQpcUs = 50'000'000LL; // Deliberate 40s initial wall-clock offset!
        const double dacCrystalScale = 1.0 + (crystalPpm * 1.0e-6);
        constexpr std::int64_t kVideoTransitUs = 11'000LL; // 11 ms LAN video capture->present

        // Prime initial 10 ms audio cleanly
        {
            core::AudioFrameView primeView{std::as_bytes(std::span<const float>(txSlice)), fmt,
                                           kPushFrames, hostUs};
            ASSERT_TRUE(sync.pushFrame(primeView, guestQpcUs).has_value());
            hostUs += 10'000LL;
            guestQpcUs += 10'000LL;
            sync.notifyVideoPresentation(hostUs, guestQpcUs + kVideoTransitUs);
        }

        const auto totalSteps = static_cast<std::uint64_t>((kSimHours * 3600.0) / 0.010);
        double maxAbsSkewMs = 0.0;
        double pullAccumUs = 0.0;

        for (std::uint64_t step = 0U; step < totalSteps; ++step) {
            core::AudioFrameView pushView{std::as_bytes(std::span<const float>(txSlice)), fmt,
                                          kPushFrames, hostUs};
            ASSERT_TRUE(sync.pushFrame(pushView, guestQpcUs).has_value());

            if ((step % 2U) == 0U) {
                sync.notifyVideoPresentation(hostUs, guestQpcUs + kVideoTransitUs);
            }

            // Guest audio DAC crystal drifts +/- 250 ppm relative to Guest QPC / Host video
            pullAccumUs += 10'000.0 * dacCrystalScale;
            while (pullAccumUs >= 5'000.0) {
                pullAccumUs -= 5'000.0;
                sync.pullFrames(rxPull, kPullFrames, 96U, guestQpcUs);
            }

            if (step > 100U && (step % 50U) == 0U) {
                const auto m = sync.metrics();
                maxAbsSkewMs = std::max(maxAbsSkewMs, std::abs(m.estimatedSkewMs));
            }

            hostUs += 10'000LL;
            guestQpcUs += 10'000LL;
        }

        const auto finalMetrics = sync.metrics();
        std::cout << "[AUD-003 Crystal Drift " << kSimHours << "h @" << crystalPpm
                  << "ppm] max_abs_skew_ms=" << maxAbsSkewMs
                  << " final_skew_ms=" << finalMetrics.estimatedSkewMs
                  << " learned_ppm=" << finalMetrics.clockDriftPpm
                  << " underruns=" << finalMetrics.underrunCount
                  << " overruns=" << finalMetrics.overrunDrops << "\n";

        EXPECT_LE(maxAbsSkewMs, 8.0) << "A/V lip-sync skew exceeded +/- 8 ms gate!";
        EXPECT_LE(std::abs(finalMetrics.estimatedSkewMs), 2.5);
        EXPECT_EQ(finalMetrics.underrunCount, 0U);
        EXPECT_EQ(finalMetrics.overrunDrops, 0U);
    }
}

TEST(WasapiAudioRendererTest, WasapiRenderer_SharedIAudioClient3_LowLatency_And_ZeroSteadyAllocs) {
    auto renderer = media::createPlatformAudioRenderer();
    ASSERT_TRUE(renderer);

    core::AudioProfile profile{};
    profile.codec = core::AudioCodec::RawPcm;
    profile.sampleRateHz = 48000U;
    profile.channels = 2U;
    profile.sampleFormat = core::AudioSampleFormat::Float32;
    profile.frameDurationUs = 2500U;

    const auto initSt = renderer->initialize(profile, false);
    if (!initSt.has_value() && initSt.error().code == core::ErrorCode::DeviceNotFound) {
        GTEST_SKIP() << "No active Windows WASAPI render device present on this machine.";
    }
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

    const auto initStats = renderer->stats();
    EXPECT_TRUE(initStats.eventDriven);
    EXPECT_GT(initStats.bufferCapacityFrames, 0U);

    constexpr std::uint32_t kSliceFrames = 120U; // 2.5 ms
    std::vector<float> quietTone(kSliceFrames * 2U, 0.0F);
    double phase = 0.0;
    const double step = 2.0 * 3.141592653589793 * 440.0 / 48000.0;
    for (std::uint32_t i = 0U; i < kSliceFrames; ++i) {
        const float s = static_cast<float>(0.005 * std::sin(phase));
        phase += step;
        quietTone[static_cast<std::size_t>(i) * 2U] = s;
        quietTone[static_cast<std::size_t>(i) * 2U + 1U] = s;
    }

    // Warm up 10 frames before allocation & latency check
    for (int i = 0; i < 10; ++i) {
        const std::int64_t nowUs = core::nowUs();
        core::AudioFrameView v{std::as_bytes(std::span<const float>(quietTone)), profile,
                               kSliceFrames, nowUs};
        ASSERT_TRUE(renderer->submitFrame(v).has_value());
        renderer->notifyVideoPresentation(nowUs, nowUs + 12000LL);
        std::this_thread::sleep_for(2500us);
    }

    std::size_t submitAllocs = 0U;
    for (int i = 0; i < 60; ++i) {
        const std::int64_t nowUs = core::nowUs();
        core::AudioFrameView v{std::as_bytes(std::span<const float>(quietTone)), profile,
                               kSliceFrames, nowUs};
        {
            test::ScopedAllocationCounter allocCounter;
            ASSERT_TRUE(renderer->submitFrame(v).has_value());
            submitAllocs += allocCounter.allocations();
        }
        renderer->notifyVideoPresentation(nowUs, nowUs + 12000LL);
        std::this_thread::sleep_for(2500us);
    }

    const auto endStats = renderer->stats();
    std::cout << "[AUD-003 Live WASAPI] iaudioClient3=" << endStats.usingIAudioClient3
              << " period_frames=" << endStats.devicePeriodFrames
              << " cap_frames=" << endStats.bufferCapacityFrames
              << " queued_us=" << endStats.queuedAudioUs
              << " avg_cb_ms=" << endStats.avgRenderLatencyMs
              << " rendered_frames=" << endStats.renderedFrames
              << " skew_ms=" << endStats.estimatedSkewMs << " allocs=" << submitAllocs << "\n";

    EXPECT_EQ(submitAllocs, 0U);
    EXPECT_GT(endStats.renderedFrames, 0U);
    EXPECT_LE(renderer->bufferedDurationUs(), 20000U);

    renderer->shutdown();
}

TEST(WasapiAudioRendererTest, WasapiRenderer_ExclusiveModeAttemptAndHotSwapWithin300ms) {
    auto renderer = media::createPlatformAudioRenderer();
    ASSERT_TRUE(renderer);

    core::AudioProfile profile{};
    profile.codec = core::AudioCodec::RawPcm;
    profile.sampleRateHz = 48000U;
    profile.channels = 2U;
    profile.sampleFormat = core::AudioSampleFormat::Int24Packed;
    profile.frameDurationUs = 2500U;

    // Request exclusive mode (succeeds directly or falls back cleanly to shared IAudioClient3)
    const auto initSt = renderer->initialize(profile, true);
    if (!initSt.has_value() && initSt.error().code == core::ErrorCode::DeviceNotFound) {
        GTEST_SKIP() << "No active Windows WASAPI render device present on this machine.";
    }
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

    constexpr std::uint32_t kSliceFrames = 120U;
    std::vector<std::byte> pcm24(media::audioFrameByteSize(profile, kSliceFrames), std::byte{0});

    for (int i = 0; i < 12; ++i) {
        core::AudioFrameView v{pcm24, profile, kSliceFrames, core::nowUs()};
        ASSERT_TRUE(renderer->submitFrame(v).has_value());
        std::this_thread::sleep_for(2500us);
    }

    const std::uint64_t beforeFrames = renderer->stats().renderedFrames;
    const std::int64_t tSwapStartUs = core::nowUs();
    renderer->triggerEndpointRefresh();

    const auto deadline = std::chrono::steady_clock::now() + 300ms;
    while (std::chrono::steady_clock::now() < deadline) {
        core::AudioFrameView v{pcm24, profile, kSliceFrames, core::nowUs()};
        (void)renderer->submitFrame(v);
        if (renderer->stats().renderedFrames > beforeFrames + kSliceFrames * 4U) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    }

    const double recoveryMs = static_cast<double>(core::nowUs() - tSwapStartUs) / 1000.0;
    const auto afterStats = renderer->stats();
    std::cout << "[AUD-003 Exclusive+HotSwap] exclusive_active=" << afterStats.exclusiveModeActive
              << " recovery_ms=" << recoveryMs << " rendered_frames=" << afterStats.renderedFrames
              << "\n";

    EXPECT_LT(recoveryMs, 300.0);
    EXPECT_GT(afterStats.renderedFrames, beforeFrames);

    renderer->shutdown();
}

TEST(WasapiAudioRendererTest, RtpTimestampUnwrap_VideoAndAudioAlignedAcrossWrap) {
    network::MediaTransportSender sender;
    network::MediaTransportReceiver receiver;

    std::atomic<std::int64_t> lastVideoTs{0};
    std::atomic<std::int64_t> lastAudioTs{0};

    network::MediaTransportReceiverConfig rxCfg{};
    rxCfg.mtuBytes = 1200U;
    rxCfg.maxFrameBytes = 64U * 1024U;
    rxCfg.enableFastNack = false;

    ASSERT_TRUE(receiver
                    .initialize(
                        rxCfg,
                        [&](const core::EncodedVideoPacket& v) {
                            lastVideoTs.store(v.captureTimestampUs, std::memory_order_release);
                        },
                        [&](const core::AudioFrameView& a) {
                            lastAudioTs.store(a.captureTimestampUs, std::memory_order_release);
                        },
                        nullptr)
                    .has_value());

    network::MediaTransportSenderConfig txCfg{};
    txCfg.mtuBytes = 1200U;

    ASSERT_TRUE(sender
                    .initialize(txCfg,
                                [&](std::span<const std::byte> pkt, network::TrafficClass) {
                                    receiver.onIncomingPacket(pkt);
                                    return true;
                                })
                    .has_value());

    std::array<std::byte, 512> dummyVideo{};
    std::array<std::byte, 720> dummyAudio{};

    // Step across 50,000 seconds (> 47,721 s 90kHz 32-bit wrap!) in 10,000 s jumps
    std::int64_t prevVideoTs = 0;
    std::int64_t prevAudioTs = 0;
    const std::int64_t baseTs = 1'000'000LL;
    for (int step = 0; step <= 5; ++step) {
        const std::int64_t simHostUs = baseTs + static_cast<std::int64_t>(step) * 10'000'000'000LL;

        core::EncodedVideoPacket v{};
        v.payload = dummyVideo;
        v.codec = core::VideoCodec::Hevc;
        v.frameIndex = static_cast<std::uint64_t>(step + 1);
        v.captureTimestampUs = simHostUs;
        v.isIdr = (step == 0);
        ASSERT_TRUE(sender.sendVideoFrame(v).has_value());

        core::EncodedAudioPacket a{};
        a.payload = dummyAudio;
        a.format.codec = core::AudioCodec::RawPcm;
        a.format.sampleFormat = core::AudioSampleFormat::Int24Packed;
        a.sampleFrames = 120U;
        a.captureTimestampUs = simHostUs;
        ASSERT_TRUE(sender.sendAudioPacket(a).has_value());

        sender.flushPacer(1000U);

        const std::int64_t vTs = lastVideoTs.load(std::memory_order_acquire);
        const std::int64_t aTs = lastAudioTs.load(std::memory_order_acquire);
        EXPECT_GT(vTs, prevVideoTs);
        EXPECT_GT(aTs, prevAudioTs);
        EXPECT_LE(std::llabs(vTs - aTs), 100LL)
            << "Video & audio unwrapped RTP timelines diverged at step=" << step;
        prevVideoTs = vTs;
        prevAudioTs = aTs;
    }

    sender.shutdown();
    receiver.shutdown();
}

} // namespace
} // namespace remoteplay::tests
