#pragma once

#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace remoteplay::core {

/// Platform-neutral desktop rectangle in physical monitor pixels (left/top inclusive,
/// right/bottom exclusive — matches Win32 RECT / DXGI dirty rect conventions).
struct CaptureRect {
    std::int32_t left{0};
    std::int32_t top{0};
    std::int32_t right{0};
    std::int32_t bottom{0};

    [[nodiscard]] constexpr std::int32_t width() const noexcept {
        return (right > left) ? (right - left) : 0;
    }

    [[nodiscard]] constexpr std::int32_t height() const noexcept {
        return (bottom > top) ? (bottom - top) : 0;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return right <= left || bottom <= top;
    }

    [[nodiscard]] constexpr bool operator==(const CaptureRect&) const noexcept = default;
};

/// Platform-neutral desktop move rectangle (scroll / window drag delta from DXGI move rects).
struct CaptureMoveRect {
    std::int32_t srcX{0};
    std::int32_t srcY{0};
    CaptureRect dst{};

    [[nodiscard]] constexpr bool operator==(const CaptureMoveRect&) const noexcept = default;
};

/// Zero-copy GPU-resident video frame descriptor passed between pipeline stages.
/// Kept trivially copyable so TripleBufferMailbox handoff is lock-free with zero pointer aliasing.
struct GpuVideoFrame {
    NativeGpuTextureHandle surface{};
    ColorSpaceInfo colorSpace{};
    NativeFenceHandle completionFence{};
    std::uint64_t frameIndex{0};
    std::int64_t captureTimestampUs{0};
    std::uint32_t dirtyRectCount{0};
    std::uint32_t moveRectCount{0};
    CaptureRect dirtyBoundingBox{};
    bool isHeartbeatFrame{false};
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

/// Source hardware pointer shape classification captured from the OS compositor.
enum class CursorShapeType : std::uint8_t {
    None = 0,
    Monochrome = 1,
    ColorBgra = 2,
    MaskedColorBgra = 3,
};

/// Hardware cursor state separated from desktop video for zero-latency Guest cursor rendering
/// and automatic relative/absolute mouse mode switching.
struct CursorMetadata {
    bool visible{true};
    bool positionUpdated{false};
    std::int32_t x{0};
    std::int32_t y{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::int32_t hotspotX{0};
    std::int32_t hotspotY{0};
    CursorShapeType shapeType{CursorShapeType::None};
    std::uint64_t shapeHash{0};
    std::int64_t lastUpdateTimestampUs{0};
};

/// Non-owning view over a normalized BGRA32 hardware cursor bitmap (zero-allocation capture path).
struct CursorShapeView {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t pitch{0};
    std::int32_t hotspotX{0};
    std::int32_t hotspotY{0};
    CursorShapeType type{CursorShapeType::None};
    std::uint64_t shapeHash{0};
    std::span<const std::byte> bgraPixels{};
};

/// Owning normalized BGRA32 hardware cursor bitmap for cross-thread / Guest delivery.
struct CursorShapeData {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::int32_t hotspotX{0};
    std::int32_t hotspotY{0};
    CursorShapeType type{CursorShapeType::None};
    std::uint64_t shapeHash{0};
    std::vector<std::byte> bgraPixels{};
};

} // namespace remoteplay::core
