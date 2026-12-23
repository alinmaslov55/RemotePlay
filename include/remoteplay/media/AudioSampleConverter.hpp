#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace remoteplay::media {

/// Decodes a single little-endian sample (`Int16`, `Int24Packed`, or `Float32`) into [-1.0, 1.0].
/// Uses exact power-of-two denominators (2^15 and 2^23) so all integer codes remain exact in
/// IEEE-754 float32.
[[nodiscard]] float audioSampleToFloat(const std::byte* src, core::AudioSampleFormat fmt) noexcept;

/// Encodes a float sample in [-1.0, 1.0] into `Int16`, `Int24Packed`, or `Float32` without dither.
/// Uses exact power-of-two multipliers (2^15 and 2^23) for bijective integer <-> float round-trips.
void writeAudioSampleFromFloat(std::byte* dst, core::AudioSampleFormat fmt, float sample) noexcept;

/// Computes exact byte size required for `sampleFrames` interleaved frames of `profile`.
[[nodiscard]] constexpr std::size_t audioFrameByteSize(const core::AudioProfile& profile,
                                                       std::uint32_t sampleFrames) noexcept {
    return static_cast<std::size_t>(sampleFrames) * static_cast<std::size_t>(profile.channels) *
           core::audioBytesPerSample(profile.sampleFormat);
}

/// Zero-allocation, dither-free audio sample converter between `Int16`, `Int24Packed`, and
/// `Float32`. Enforces matching sample rates (never performs unintended resampling at 48 kHz) and
/// preserves bit-exact equality on matched integer or integer <-> float conversions.
[[nodiscard]] core::Result<std::size_t>
convertAudioSamples(const core::AudioFrameView& src, const core::AudioProfile& dstProfile,
                    std::span<std::byte> dstBuffer) noexcept;

/// Zero-allocation, cross-packet-exact streaming linear audio resampler.
/// Uses 1-sample lookback (`pos_` initialized to `1.0`) so interpolating `(idx - 1, idx)` produces
/// identical output regardless of how the input stream is split across variable-size packets,
/// eliminating 1-sample boundary clamping artifacts.
class StreamingLinearResampler final {
public:
    static constexpr std::size_t kMaxChannels = 8U;

    void reset() noexcept {
        pos_ = 1.0;
        prevSample_.fill(0.0F);
    }

    template <typename ReadSampleFn, typename EmitFrameFn>
    void process(std::size_t srcFrameCount, std::uint32_t srcRateHz, std::uint32_t dstRateHz,
                 std::uint8_t dstChannels, bool silent, ReadSampleFn&& readSrcSample,
                 EmitFrameFn&& emitDstFrame) noexcept {
        if (srcFrameCount == 0U || srcRateHz == 0U || dstRateHz == 0U || dstChannels == 0U) {
            return;
        }
        const auto chCount =
            static_cast<std::uint8_t>(std::min<std::size_t>(dstChannels, kMaxChannels));
        const double step = static_cast<double>(srcRateHz) / static_cast<double>(dstRateHz);
        const double limit = static_cast<double>(srcFrameCount);
        std::array<float, kMaxChannels> outFrame{};

        while (pos_ < limit) {
            const auto idx = static_cast<std::size_t>(std::floor(pos_));
            const auto frac = static_cast<float>(pos_ - static_cast<double>(idx));
            for (std::uint8_t ch = 0U; ch < chCount; ++ch) {
                const float s0 =
                    (idx == 0U) ? prevSample_[ch] : (silent ? 0.0F : readSrcSample(idx - 1U, ch));
                const float s1 = silent ? 0.0F : readSrcSample(idx, ch);
                outFrame[ch] = s0 + (s1 - s0) * frac;
            }
            emitDstFrame(std::span<const float>(outFrame.data(), chCount));
            pos_ += step;
        }

        pos_ -= limit;
        for (std::uint8_t ch = 0U; ch < chCount; ++ch) {
            prevSample_[ch] = silent ? 0.0F : readSrcSample(srcFrameCount - 1U, ch);
        }
    }

private:
    double pos_{1.0};
    std::array<float, kMaxChannels> prevSample_{};
};

} // namespace remoteplay::media
