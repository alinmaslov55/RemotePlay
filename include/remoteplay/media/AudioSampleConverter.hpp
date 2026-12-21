#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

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

} // namespace remoteplay::media
