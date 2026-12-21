#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/media/AudioCodecFactory.hpp"
#include "remoteplay/media/AudioSampleConverter.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioDecoder.hpp"
#include "remoteplay/media/IAudioEncoder.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"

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

inline void writeInt24Sample(std::byte* dst, std::int32_t s24) noexcept {
    const std::int32_t clamped = std::clamp<std::int32_t>(s24, -8388608, 8388607);
    const auto u = static_cast<std::uint32_t>(clamped);
    dst[0] = static_cast<std::byte>(u & 0xFFU);
    dst[1] = static_cast<std::byte>((u >> 8U) & 0xFFU);
    dst[2] = static_cast<std::byte>((u >> 16U) & 0xFFU);
}

[[nodiscard]] inline std::int32_t readInt24Sample(const std::byte* src) noexcept {
    const auto b0 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[0]));
    const auto b1 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[1]));
    const auto b2 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[2]));
    std::uint32_t u = b0 | (b1 << 8U) | (b2 << 16U);
    if ((b2 & 0x80U) != 0U) {
        u |= 0xFF000000U;
    }
    return static_cast<std::int32_t>(u);
}

// ---------------------------------------------------------------------------
// Minimal deterministic synthetic video + audio pipeline helpers for E2E test
// ---------------------------------------------------------------------------

class NoOpVideoCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        return {};
    }
    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        std::this_thread::sleep_for(5ms);
        return std::optional<core::GpuVideoFrame>{};
    }
    void releaseFrame() noexcept override {}
    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {}
};

class NoOpColorProcessor final : public media::IGpuColorProcessor {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::ColorProcessConfig&) override {
        return {};
    }
    core::Result<media::ProcessedGpuFrame> process(const core::GpuVideoFrame& in) override {
        media::ProcessedGpuFrame out{};
        out.frame = in;
        return out;
    }
    core::Status reconfigure(const media::ColorProcessConfig&) override {
        return {};
    }
    double lastGpuExecutionTimeUs() const noexcept override {
        return 0.0;
    }
    void shutdown() noexcept override {}
};

class NoOpVideoEncoder final : public media::IVideoEncoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, const core::VideoProfile&) override {
        return {};
    }
    media::EncoderCapabilities capabilities() const noexcept override {
        media::EncoderCapabilities c{};
        c.hevc.supported = true;
        c.hevc.supports444 = true;
        c.hevc.supports10Bit = true;
        c.hevc.supportsBitExactLossless = true;
        c.hevc.maxWidth = 3840U;
        c.hevc.maxHeight = 2160U;
        c.hevc.maxFps = 120U;
        c.syncAggregatesFromCodecs();
        return c;
    }
    core::Status encode(const core::GpuVideoFrame&, const media::EncodeHints&,
                        media::EncodedPacketCallback) override {
        return {};
    }
    core::Status reconfigure(const core::VideoProfile&) override {
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}
};

class NoOpVideoDecoder final : public media::IVideoDecoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo&) override {
        return {};
    }
    media::DecoderCapabilities capabilities() const noexcept override {
        media::DecoderCapabilities c{};
        c.isHardwareAccelerated = true;
        c.supportsHevc = true;
        c.supportsHevc_444 = true;
        c.supports444 = true;
        c.supports10Bit = true;
        c.supportsBitExactLossless = true;
        return c;
    }
    core::Status decode(const core::EncodedVideoPacket&, media::DecodedFrameCallback) override {
        return {};
    }
    void reset() noexcept override {}
    void shutdown() noexcept override {}
};

class NoOpVideoRenderer final : public media::IVideoRenderer {
public:
    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }
    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }
    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        return {};
    }
    void updateCursor(const core::CursorMetadata&) noexcept override {}
    void shutdown() noexcept override {}
};

class DeterministicAudioCapture final : public media::IAudioCapture {
public:
    core::Status initialize(const media::AudioCaptureConfig& config) override {
        profile_ = config.profile;
        return {};
    }

    core::Status start(media::AudioFrameCallback onFrame) override {
        stop();
        const std::uint32_t sampleFrames =
            core::audioSamplesPerFrame(profile_.sampleRateHz, profile_.frameDurationUs);
        const std::size_t frameBytes = media::audioFrameByteSize(profile_, sampleFrames);
        std::vector<std::byte> pattern(frameBytes);

        if (profile_.sampleFormat == core::AudioSampleFormat::Int24Packed) {
            for (std::uint32_t f = 0U; f < sampleFrames; ++f) {
                for (std::uint8_t ch = 0U; ch < profile_.channels; ++ch) {
                    const std::int32_t val =
                        static_cast<std::int32_t>(((f * 131071U + ch * 500001U) % 16777215U)) -
                        8388608;
                    writeInt24Sample(pattern.data() +
                                         (static_cast<std::size_t>(f) * profile_.channels + ch) *
                                             3U,
                                     val);
                }
            }
        } else {
            for (std::uint32_t f = 0U; f < sampleFrames; ++f) {
                const float s = 0.35F * std::sin(2.0F * 3.14159265F * 440.0F *
                                                 static_cast<float>(f) / 48000.0F);
                for (std::uint8_t ch = 0U; ch < profile_.channels; ++ch) {
                    media::writeAudioSampleFromFloat(
                        pattern.data() + (static_cast<std::size_t>(f) * profile_.channels + ch) *
                                             core::audioBytesPerSample(profile_.sampleFormat),
                        profile_.sampleFormat, (ch == 0U) ? s : -s);
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(expectedMutex_);
            expectedPattern_ = pattern;
        }

        worker_ = std::jthread([this, cb = std::move(onFrame), sampleFrames,
                                pattern = std::move(pattern)](std::stop_token st) {
            std::int64_t ts = core::nowUs();
            while (!st.stop_requested()) {
                core::AudioFrameView view{};
                view.samples = pattern;
                view.format = profile_;
                view.sampleFrames = sampleFrames;
                view.captureTimestampUs = ts;
                ts += static_cast<std::int64_t>(profile_.frameDurationUs);
                if (cb) {
                    cb(view);
                }
                std::this_thread::sleep_for(std::chrono::microseconds(profile_.frameDurationUs));
            }
        });
        return {};
    }

    void stop() noexcept override {
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

    core::AudioProfile activeProfile() const noexcept override {
        return profile_;
    }

    [[nodiscard]] std::vector<std::byte> expectedPattern() const {
        std::lock_guard<std::mutex> lock(expectedMutex_);
        return expectedPattern_;
    }

private:
    core::AudioProfile profile_{};
    mutable std::mutex expectedMutex_{};
    std::vector<std::byte> expectedPattern_{};
    std::jthread worker_{};
};

class RecordingAudioRenderer final : public media::IAudioRenderer {
public:
    core::Status initialize(const core::AudioProfile& profile, bool) override {
        std::lock_guard<std::mutex> lock(mutex_);
        activeProfile_ = profile;
        return {};
    }

    core::Status submitFrame(const core::AudioFrameView& frame) override {
        std::lock_guard<std::mutex> lock(mutex_);
        frames_.push_back(std::vector<std::byte>(frame.samples.begin(), frame.samples.end()));
        formats_.push_back(frame.format);
        return {};
    }

    std::uint32_t bufferedDurationUs() const noexcept override {
        return 0U;
    }

    void shutdown() noexcept override {}

    void resetRecorded() {
        std::lock_guard<std::mutex> lock(mutex_);
        frames_.clear();
        formats_.clear();
    }

    [[nodiscard]] std::size_t frameCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_.size();
    }

    [[nodiscard]] std::vector<std::byte> frameAt(std::size_t idx) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return frames_.at(idx);
    }

    [[nodiscard]] core::AudioProfile formatAt(std::size_t idx) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return formats_.at(idx);
    }

private:
    mutable std::mutex mutex_{};
    core::AudioProfile activeProfile_{};
    std::vector<std::vector<std::byte>> frames_{};
    std::vector<core::AudioProfile> formats_{};
};

TEST(AudioCodecEngineTest, RawPcm_24Bit48kHz_BitExactRoundTrip_ZeroDelta_ZeroDelay_And_ZeroAllocs) {
    for (const std::uint32_t frameDurUs : {2500U, 5000U}) {
        core::AudioProfile profile{};
        profile.codec = core::AudioCodec::RawPcm;
        profile.sampleRateHz = 48000U;
        profile.channels = 2U;
        profile.sampleFormat = core::AudioSampleFormat::Int24Packed;
        profile.frameDurationUs = frameDurUs;
        profile.bitrateKbps = 0U;

        auto encoder = media::createAudioEncoder(core::AudioCodec::RawPcm);
        auto decoder = media::createAudioDecoder(core::AudioCodec::RawPcm);
        ASSERT_TRUE(encoder && decoder);
        ASSERT_TRUE(encoder->initialize(profile).has_value());
        ASSERT_TRUE(decoder->initialize(profile).has_value());

        const auto encCaps = encoder->capabilities();
        const auto decCaps = decoder->capabilities();
        EXPECT_EQ(encCaps.codec, core::AudioCodec::RawPcm);
        EXPECT_EQ(encCaps.algorithmicDelaySamples, 0U);
        EXPECT_EQ(encCaps.algorithmicDelayUs, 0U);
        EXPECT_EQ(decCaps.algorithmicDelaySamples, 0U);
        EXPECT_EQ(decCaps.outputFormat, core::AudioSampleFormat::Int24Packed);

        const std::uint32_t sampleFrames =
            core::audioSamplesPerFrame(profile.sampleRateHz, profile.frameDurationUs);
        const std::size_t byteCount = media::audioFrameByteSize(profile, sampleFrames);
        std::vector<std::byte> inBytes(byteCount);
        std::vector<std::byte> outBytes(byteCount);

        // Populate exact boundary extremes + multi-tone content.
        for (std::uint32_t f = 0U; f < sampleFrames; ++f) {
            for (std::uint8_t ch = 0U; ch < profile.channels; ++ch) {
                std::int32_t val = 0;
                if (f == 0U && ch == 0U) {
                    val = -8388608;
                } else if (f == 0U && ch == 1U) {
                    val = 8388607;
                } else if (f == 1U) {
                    val = 0;
                } else {
                    const double s =
                        0.75 * std::sin(2.0 * 3.141592653589793 * 997.0 * f / 48000.0 + ch) +
                        0.15 * std::sin(2.0 * 3.141592653589793 * 18000.0 * f / 48000.0);
                    val = static_cast<std::int32_t>(std::llround(s * 8388607.0));
                }
                writeInt24Sample(inBytes.data() +
                                     (static_cast<std::size_t>(f) * profile.channels + ch) * 3U,
                                 val);
            }
        }

        // Warm-up 1 frame before allocation tracking.
        core::AudioFrameView warmup{};
        warmup.samples = inBytes;
        warmup.format = profile;
        warmup.sampleFrames = sampleFrames;
        warmup.captureTimestampUs = 1000LL;
        ASSERT_TRUE(encoder
                        ->encode(warmup,
                                 [&](const core::EncodedAudioPacket& pkt) {
                                     ASSERT_TRUE(decoder
                                                     ->decode(pkt,
                                                              [&](const core::AudioFrameView& dec) {
                                                                  ASSERT_EQ(dec.samples.size(),
                                                                            byteCount);
                                                              })
                                                     .has_value());
                                 })
                        .has_value());

        std::uint64_t mismatches = 0U;
        std::size_t steadyAllocs = 0U;
        {
            test::ScopedAllocationCounter allocCounter;
            for (int iter = 0; iter < 200; ++iter) {
                core::AudioFrameView inView{};
                inView.samples = inBytes;
                inView.format = profile;
                inView.sampleFrames = sampleFrames;
                inView.captureTimestampUs = 10'000LL + static_cast<std::int64_t>(iter) * frameDurUs;

                ASSERT_TRUE(
                    encoder
                        ->encode(inView,
                                 [&](const core::EncodedAudioPacket& pkt) {
                                     // Zero-copy Raw PCM check: payload references input bytes
                                     // directly.
                                     EXPECT_EQ(pkt.payload.data(), inBytes.data());
                                     EXPECT_EQ(pkt.payload.size(), byteCount);
                                     ASSERT_TRUE(
                                         decoder
                                             ->decode(pkt,
                                                      [&](const core::AudioFrameView& dec) {
                                                          if (dec.samples.size() != byteCount ||
                                                              std::memcmp(dec.samples.data(),
                                                                          inBytes.data(),
                                                                          byteCount) != 0) {
                                                              ++mismatches;
                                                          }
                                                          std::memcpy(outBytes.data(),
                                                                      dec.samples.data(),
                                                                      byteCount);
                                                      })
                                             .has_value());
                                 })
                        .has_value());
            }
            steadyAllocs = allocCounter.allocations();
        }

        EXPECT_EQ(steadyAllocs, 0U);
        EXPECT_EQ(mismatches, 0U);
        for (std::size_t i = 0U; i < static_cast<std::size_t>(sampleFrames) * profile.channels;
             ++i) {
            EXPECT_EQ(readInt24Sample(outBytes.data() + i * 3U),
                      readInt24Sample(inBytes.data() + i * 3U));
        }

        decoder->shutdown();
        encoder->shutdown();
    }
}

TEST(AudioCodecEngineTest, SampleConverter_BitExactFloatIntRoundTrip_NoDither_And_NoResample) {
    // 1. Exhaustive Int16 -> Float32 -> Int16 across ALL 65,536 values
    {
        core::AudioProfile p16{};
        p16.codec = core::AudioCodec::RawPcm;
        p16.sampleRateHz = 48000U;
        p16.channels = 1U;
        p16.sampleFormat = core::AudioSampleFormat::Int16;

        core::AudioProfile pFloat = p16;
        pFloat.sampleFormat = core::AudioSampleFormat::Float32;

        std::vector<std::byte> inBuf(65536U * 2U);
        std::vector<std::byte> floatBuf(65536U * 4U);
        std::vector<std::byte> outBuf(65536U * 2U);

        for (std::int32_t v = -32768; v <= 32767; ++v) {
            const auto s16 = static_cast<std::int16_t>(v);
            std::memcpy(inBuf.data() + static_cast<std::size_t>(v + 32768) * 2U, &s16, sizeof(s16));
        }

        core::AudioFrameView vIn{inBuf, p16, 65536U, 0LL};
        {
            test::ScopedAllocationCounter allocs;
            ASSERT_TRUE(media::convertAudioSamples(vIn, pFloat, floatBuf).has_value());
            core::AudioFrameView vMid{floatBuf, pFloat, 65536U, 0LL};
            ASSERT_TRUE(media::convertAudioSamples(vMid, p16, outBuf).has_value());
            EXPECT_EQ(allocs.allocations(), 0U);
        }
        EXPECT_EQ(std::memcmp(inBuf.data(), outBuf.data(), inBuf.size()), 0);
    }

    // 2. Bijective Int24Packed -> Float32 -> Int24Packed across boundary values & dense stride
    // sweep
    {
        core::AudioProfile p24{};
        p24.codec = core::AudioCodec::RawPcm;
        p24.sampleRateHz = 48000U;
        p24.channels = 1U;
        p24.sampleFormat = core::AudioSampleFormat::Int24Packed;

        core::AudioProfile pFloat = p24;
        pFloat.sampleFormat = core::AudioSampleFormat::Float32;

        std::vector<std::int32_t> values{-8388608, -8388607, -8388606, -4194304, -1,     0,
                                         1,        4194304,  8388605,  8388606,  8388607};
        for (std::int32_t v = -8388608; v <= 8388607; v += 257) {
            values.push_back(v);
        }

        std::vector<std::byte> inBuf(values.size() * 3U);
        std::vector<std::byte> floatBuf(values.size() * 4U);
        std::vector<std::byte> outBuf(values.size() * 3U);
        for (std::size_t i = 0U; i < values.size(); ++i) {
            writeInt24Sample(inBuf.data() + i * 3U, values[i]);
        }

        const auto cnt = static_cast<std::uint32_t>(values.size());
        core::AudioFrameView vIn{inBuf, p24, cnt, 0LL};
        ASSERT_TRUE(media::convertAudioSamples(vIn, pFloat, floatBuf).has_value());
        core::AudioFrameView vMid{floatBuf, pFloat, cnt, 0LL};
        ASSERT_TRUE(media::convertAudioSamples(vMid, p24, outBuf).has_value());

        for (std::size_t i = 0U; i < values.size(); ++i) {
            EXPECT_EQ(readInt24Sample(outBuf.data() + i * 3U), values[i]) << "index=" << i;
        }
    }

    // 3. Rejects unintended resampling when sample rates mismatch
    {
        core::AudioProfile srcP{};
        srcP.sampleRateHz = 44100U;
        srcP.channels = 2U;
        srcP.sampleFormat = core::AudioSampleFormat::Float32;

        core::AudioProfile dstP = srcP;
        dstP.sampleRateHz = 48000U;

        std::array<std::byte, 960> src{};
        std::array<std::byte, 960> dst{};
        core::AudioFrameView v{src, srcP, 120U, 0LL};
        const auto res = media::convertAudioSamples(v, dstP, dst);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, core::ErrorCode::InvalidArgument);
    }
}

TEST(AudioCodecEngineTest, Opus_Fullband_256To512kbps_CutsDtx_EnablesFec_And_SubHalfMsLatency) {
    struct Case {
        std::uint32_t bitrateKbps;
        std::uint32_t frameDurationUs;
        core::AudioSampleFormat ioFormat;
    };
    const std::array<Case, 4> cases{{
        {512U, 2500U, core::AudioSampleFormat::Float32},
        {320U, 2500U, core::AudioSampleFormat::Float32},
        {256U, 5000U, core::AudioSampleFormat::Float32},
        {512U, 2500U, core::AudioSampleFormat::Int24Packed},
    }};

    for (const auto& tc : cases) {
        core::AudioProfile profile{};
        profile.codec = core::AudioCodec::Opus;
        profile.sampleRateHz = 48000U;
        profile.channels = 2U;
        profile.sampleFormat = tc.ioFormat;
        profile.frameDurationUs = tc.frameDurationUs;
        profile.bitrateKbps = tc.bitrateKbps;

        auto encoder = media::createAudioEncoder(core::AudioCodec::Opus);
        auto decoder = media::createAudioDecoder(core::AudioCodec::Opus);
        ASSERT_TRUE(encoder && decoder);
        ASSERT_TRUE(encoder->initialize(profile).has_value());
        ASSERT_TRUE(decoder->initialize(profile).has_value());

        const auto encCaps = encoder->capabilities();
        EXPECT_EQ(encCaps.codec, core::AudioCodec::Opus);
        EXPECT_EQ(encCaps.bitrateKbps, tc.bitrateKbps);
        EXPECT_TRUE(encCaps.inBandFecEnabled);
        EXPECT_FALSE(encCaps.dtxEnabled);

        const auto decCaps = decoder->capabilities();
        EXPECT_TRUE(decCaps.supportsInBandFec);
        EXPECT_TRUE(decCaps.supportsPlc);
        EXPECT_EQ(decCaps.outputFormat, tc.ioFormat);

        const std::uint32_t sampleFrames =
            core::audioSamplesPerFrame(profile.sampleRateHz, profile.frameDurationUs);
        const std::size_t frameBytes = media::audioFrameByteSize(profile, sampleFrames);

        constexpr std::uint32_t kWarmupFrames = 20U;
        constexpr std::uint32_t kMeasureFrames = 400U;
        std::vector<std::byte> inputBuf(frameBytes);
        std::vector<float> refSignal;
        std::vector<float> decSignal;
        refSignal.reserve(static_cast<std::size_t>(kMeasureFrames) * sampleFrames * 2U);
        decSignal.reserve(static_cast<std::size_t>(kMeasureFrames) * sampleFrames * 2U);

        double phase = 0.0;
        const double step = 2.0 * 3.141592653589793 * 997.0 / 48000.0;

        auto fillFrame = [&](std::uint32_t idx, bool recordRef) {
            for (std::uint32_t s = 0U; s < sampleFrames; ++s) {
                const float l = static_cast<float>(0.5 * std::sin(phase));
                const float r = static_cast<float>(0.5 * std::cos(phase));
                phase += step;
                if (recordRef) {
                    refSignal.push_back(l);
                    refSignal.push_back(r);
                }
                const std::size_t bps = core::audioBytesPerSample(tc.ioFormat);
                media::writeAudioSampleFromFloat(
                    inputBuf.data() + static_cast<std::size_t>(s) * 2U * bps, tc.ioFormat, l);
                media::writeAudioSampleFromFloat(inputBuf.data() +
                                                     (static_cast<std::size_t>(s) * 2U + 1U) * bps,
                                                 tc.ioFormat, r);
            }
            core::AudioFrameView v{};
            v.samples = inputBuf;
            v.format = profile;
            v.sampleFrames = sampleFrames;
            v.captureTimestampUs = static_cast<std::int64_t>(idx) * tc.frameDurationUs;
            return v;
        };

        for (std::uint32_t i = 0U; i < kWarmupFrames; ++i) {
            const auto inView = fillFrame(i, false);
            ASSERT_TRUE(
                encoder
                    ->encode(inView,
                             [&](const core::EncodedAudioPacket& pkt) {
                                 ASSERT_TRUE(
                                     decoder->decode(pkt, [&](const core::AudioFrameView&) {})
                                         .has_value());
                             })
                    .has_value());
        }

        std::int64_t totalEncNs = 0;
        std::int64_t totalDecNs = 0;
        std::size_t steadyAllocs = 0U;
        std::vector<std::byte> lastPacket;

        {
            test::ScopedAllocationCounter allocCounter;
            for (std::uint32_t i = 0U; i < kMeasureFrames; ++i) {
                const auto inView = fillFrame(kWarmupFrames + i, true);
                const auto t0 = std::chrono::steady_clock::now();
                ASSERT_TRUE(
                    encoder
                        ->encode(
                            inView,
                            [&](const core::EncodedAudioPacket& pkt) {
                                const auto t1 = std::chrono::steady_clock::now();
                                totalEncNs +=
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0)
                                        .count();
                                EXPECT_GT(pkt.payload.size(), 0U);

                                if (i == kMeasureFrames - 1U && lastPacket.empty()) {
                                    // Only after allocation loop finishes we avoid copying into
                                    // vector
                                }

                                const auto d0 = std::chrono::steady_clock::now();
                                ASSERT_TRUE(
                                    decoder
                                        ->decode(
                                            pkt,
                                            [&](const core::AudioFrameView& outView) {
                                                const auto d1 = std::chrono::steady_clock::now();
                                                totalDecNs += std::chrono::duration_cast<
                                                                  std::chrono::nanoseconds>(d1 - d0)
                                                                  .count();
                                                EXPECT_EQ(outView.sampleFrames, sampleFrames);
                                                const std::size_t bps =
                                                    core::audioBytesPerSample(tc.ioFormat);
                                                for (std::uint32_t k = 0U; k < sampleFrames * 2U;
                                                     ++k) {
                                                    decSignal.push_back(media::audioSampleToFloat(
                                                        outView.samples.data() + k * bps,
                                                        tc.ioFormat));
                                                }
                                            })
                                        .has_value());
                            })
                        .has_value());
            }
            steadyAllocs = allocCounter.allocations();
        }

        // Verify concealment (FEC with next packet, and PLC with empty span)
        const auto nextView = fillFrame(kWarmupFrames + kMeasureFrames, false);
        ASSERT_TRUE(encoder
                        ->encode(nextView,
                                 [&](const core::EncodedAudioPacket& pkt) {
                                     lastPacket.assign(pkt.payload.begin(), pkt.payload.end());
                                 })
                        .has_value());
        ASSERT_TRUE(decoder
                        ->decodeConcealment(lastPacket, sampleFrames, 0LL,
                                            [&](const core::AudioFrameView& fecOut) {
                                                EXPECT_EQ(fecOut.sampleFrames, sampleFrames);
                                            })
                        .has_value());
        ASSERT_TRUE(decoder
                        ->decodeConcealment({}, sampleFrames, 0LL,
                                            [&](const core::AudioFrameView& plcOut) {
                                                EXPECT_EQ(plcOut.sampleFrames, sampleFrames);
                                            })
                        .has_value());

        const double avgEncMs =
            static_cast<double>(totalEncNs) / (static_cast<double>(kMeasureFrames) * 1'000'000.0);
        const double avgDecMs =
            static_cast<double>(totalDecNs) / (static_cast<double>(kMeasureFrames) * 1'000'000.0);
        const double avgTotalMs = avgEncMs + avgDecMs;

        // Compute normalized cross-correlation compensating for encoder lookahead alignment
        const std::size_t lookahead =
            static_cast<std::size_t>(encCaps.algorithmicDelaySamples) * 2U;
        double dot = 0.0;
        double normA = 0.0;
        double normB = 0.0;
        if (decSignal.size() > lookahead + 2000U) {
            for (std::size_t i = 2000U; i + lookahead < refSignal.size(); ++i) {
                const double a = refSignal[i];
                const double b = decSignal[i + lookahead];
                dot += a * b;
                normA += a * a;
                normB += b * b;
            }
        }
        const double corr = (normA > 0.0 && normB > 0.0) ? dot / std::sqrt(normA * normB) : 0.0;

        std::cout << "[AUD-002 Opus " << tc.bitrateKbps << "kbps " << (tc.frameDurationUs / 1000.0)
                  << "ms fmt=" << static_cast<int>(tc.ioFormat) << "] avg_enc=" << avgEncMs
                  << "ms avg_dec=" << avgDecMs << "ms total=" << avgTotalMs << "ms corr=" << corr
                  << " steady_allocs=" << steadyAllocs << "\n";

        EXPECT_EQ(steadyAllocs, 0U);
        EXPECT_GT(corr, 0.99);
#if !defined(__SANITIZE_ADDRESS__)
        EXPECT_LT(avgTotalMs, 0.5) << "Opus encode+decode must be < 0.5 ms per audio frame!";
#else
        EXPECT_LT(avgTotalMs, 2.5);
#endif

        decoder->shutdown();
        encoder->shutdown();
    }
}

TEST(AudioCodecEngineTest, HostAndGuestPipeline_OpusAndRawPcm_OverRtpTransport_Reconfigure) {
    constexpr std::uint16_t kTestBeaconPort = 48935U;

    std::array<std::uint8_t, core::DeviceId::kSize> hostRaw{};
    hostRaw.fill(0x51U);
    std::array<std::uint8_t, core::DeviceId::kSize> guestRaw{};
    guestRaw.fill(0x52U);
    const core::DeviceId hostId(hostRaw);
    const core::DeviceId guestId(guestRaw);

    media::DisplayOutputInfo testDisplay{};
    testDisplay.width = 1280U;
    testDisplay.height = 720U;
    testDisplay.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    auto captureRaw = std::make_unique<DeterministicAudioCapture>();
    DeterministicAudioCapture* capturePtr = captureRaw.get();
    auto rendererRaw = std::make_unique<RecordingAudioRenderer>();
    RecordingAudioRenderer* rendererPtr = rendererRaw.get();

    host::HostSession hostSession;
    host::HostSessionConfig hostCfg{};
    hostCfg.hostDeviceId = hostId;
    hostCfg.hostDeviceName = "AUD002-Host";
    hostCfg.bindAddress = "127.0.0.1";
    hostCfg.udpBeaconPort = kTestBeaconPort;
    hostCfg.enablePacketPacing = false;
    hostCfg.enableHeartbeatMonitor = false;
    hostCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;
    hostCfg.qualityPolicy.minimumTier = core::QualityTier::ConstrainedHighFidelity;
    hostCfg.qualityPolicy.preferLosslessAudio = true;

    host::HostSessionDependencies hostDeps{};
    hostDeps.displayOverride = testDisplay;
    hostDeps.encoderCapabilitiesOverride = NoOpVideoEncoder{}.capabilities();
    hostDeps.videoCapture = std::make_unique<NoOpVideoCapture>();
    hostDeps.colorProcessor = std::make_unique<NoOpColorProcessor>();
    hostDeps.videoEncoder = std::make_unique<NoOpVideoEncoder>();
    hostDeps.audioCapture = std::move(captureRaw);
    // Do NOT inject audioEncoder — verify HostSession auto-creates RawPcm then Opus on reconfigure!

    ASSERT_TRUE(hostSession.start(hostCfg, std::move(hostDeps)).has_value());

    guest::GuestSession guestSession;
    guest::GuestSessionConfig guestCfg{};
    guestCfg.guestDeviceId = guestId;
    guestCfg.guestDeviceName = "AUD002-Guest";
    guestCfg.udpBeaconPort = kTestBeaconPort;
    guestCfg.enableHeartbeatMonitor = false;
    guestCfg.qualityPolicy = hostCfg.qualityPolicy;

    guest::GuestSessionDependencies guestDeps{};
    guestDeps.displayOverride = testDisplay;
    guestDeps.decoderCapabilitiesOverride = NoOpVideoDecoder{}.capabilities();
    guestDeps.videoDecoder = std::make_unique<NoOpVideoDecoder>();
    guestDeps.videoRenderer = std::make_unique<NoOpVideoRenderer>();
    guestDeps.audioRenderer = std::move(rendererRaw);
    // Do NOT inject audioDecoder — verify GuestSession auto-creates RawPcm then Opus on
    // reconfigure!

    ASSERT_TRUE(guestSession
                    .connectDirect(guestCfg, "127.0.0.1", hostSession.signalingPort(),
                                   hostSession.tlsFingerprintSha256(), std::move(guestDeps))
                    .has_value());

    // 1. Wait for RawPcm lossless audio frames
    const auto d1 = std::chrono::steady_clock::now() + 2500ms;
    while (std::chrono::steady_clock::now() < d1 &&
           (hostSession.state() != protocol::SessionState::Streaming ||
            guestSession.state() != protocol::SessionState::Streaming ||
            rendererPtr->frameCount() < 8U)) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_EQ(hostSession.state(), protocol::SessionState::Streaming);
    ASSERT_EQ(guestSession.state(), protocol::SessionState::Streaming);
    ASSERT_GE(rendererPtr->frameCount(), 8U);

    auto neg1 = hostSession.negotiatedConfig();
    ASSERT_TRUE(neg1.has_value());
    EXPECT_EQ(neg1->audioProfile.codec, core::AudioCodec::RawPcm);
    EXPECT_EQ(neg1->audioProfile.sampleFormat, core::AudioSampleFormat::Int24Packed);

    const std::vector<std::byte> expectedPcm = capturePtr->expectedPattern();
    const std::vector<std::byte> receivedPcm = rendererPtr->frameAt(rendererPtr->frameCount() - 1U);
    ASSERT_EQ(receivedPcm.size(), expectedPcm.size());
    EXPECT_EQ(std::memcmp(receivedPcm.data(), expectedPcm.data(), expectedPcm.size()), 0);

    // 2. Live reconfigure to ConstrainedHighFidelity -> negotiates Fullband Opus!
    rendererPtr->resetRecorded();
    core::QualityPolicy opusPolicy = hostCfg.qualityPolicy;
    opusPolicy.preferredTier = core::QualityTier::ConstrainedHighFidelity;
    opusPolicy.preferLosslessAudio = false;
    ASSERT_TRUE(hostSession.reconfigure(opusPolicy).has_value());

    const auto d2 = std::chrono::steady_clock::now() + 2500ms;
    while (std::chrono::steady_clock::now() < d2) {
        auto negNow = hostSession.negotiatedConfig();
        if (negNow.has_value() && negNow->audioProfile.codec == core::AudioCodec::Opus &&
            hostSession.state() == protocol::SessionState::Streaming &&
            guestSession.state() == protocol::SessionState::Streaming &&
            rendererPtr->frameCount() >= 8U) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    }

    auto neg2 = hostSession.negotiatedConfig();
    ASSERT_TRUE(neg2.has_value());
    EXPECT_EQ(neg2->audioProfile.codec, core::AudioCodec::Opus);
    EXPECT_GE(neg2->audioProfile.bitrateKbps, 256U);
    EXPECT_LE(neg2->audioProfile.bitrateKbps, 512U);
    ASSERT_GE(rendererPtr->frameCount(), 8U);

    const std::size_t lastIdx = rendererPtr->frameCount() - 1U;
    EXPECT_EQ(rendererPtr->formatAt(lastIdx).sampleRateHz, 48000U);
    EXPECT_EQ(rendererPtr->formatAt(lastIdx).channels, 2U);
    EXPECT_FALSE(rendererPtr->frameAt(lastIdx).empty());

    guestSession.stop();
    hostSession.stop();
}

} // namespace
} // namespace remoteplay::tests
