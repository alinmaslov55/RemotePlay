#pragma once

#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace remoteplay::core {

/// Zero-copy GPU-resident video frame descriptor passed between pipeline stages.
struct GpuVideoFrame {
    NativeGpuTextureHandle surface{};
    ColorSpaceInfo colorSpace{};
    NativeFenceHandle completionFence{};
    std::uint64_t frameIndex{0};
    std::int64_t captureTimestampUs{0};
    std::uint32_t dirtyRectCount{0};
};

/// Non-owning view over an encoded video bitstream unit (pooled buffer, zero allocation).
struct EncodedVideoPacket {
    std::span<const std::byte> payload{};
    VideoCodec codec{VideoCodec::Hevc};
    ColorSpaceInfo colorSpace{};
    std::uint64_t frameIndex{0};
    std::int64_t captureTimestampUs{0};
    std::int64_t encodeCompleteTimestampUs{0};
    bool isIdr{false};
};

/// Non-owning view over captured or decoded audio samples.
struct AudioFrameView {
    std::span<const std::byte> samples{};
    AudioProfile format{};
    std::uint32_t sampleFrames{0};
    std::int64_t captureTimestampUs{0};
};

/// Non-owning view over an encoded audio frame (RawPcm bytes or Opus packet, zero allocation).
struct EncodedAudioPacket {
    std::span<const std::byte> payload{};
    AudioProfile format{};
    std::uint32_t sampleFrames{0};
    std::uint64_t frameIndex{0};
    std::int64_t captureTimestampUs{0};
    std::int64_t encodeCompleteTimestampUs{0};
    bool hasFecData{false};
};

/// Hardware cursor state separated from desktop video for zero-latency Guest cursor rendering
/// and automatic relative/absolute mouse mode switching.
struct CursorMetadata {
    bool visible{true};
    std::int32_t x{0};
    std::int32_t y{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::int32_t hotspotX{0};
    std::int32_t hotspotY{0};
    std::uint64_t shapeHash{0};
};

} // namespace remoteplay::core
