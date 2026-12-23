#pragma once

#include "remoteplay/core/FrameTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace remoteplay::media {

inline constexpr std::uint32_t kMaxCursorDimension = 256U;

/// Computes the union bounding rectangle covering all dirty rects and move-rect destinations.
/// Returns an empty CaptureRect if both spans are empty or contain only empty rects.
[[nodiscard]] core::CaptureRect
computeDirtyBoundingBox(std::span<const core::CaptureRect> dirtyRects,
                        std::span<const core::CaptureMoveRect> moveRects) noexcept;

/// Computes a deterministic 64-bit FNV-1a hash over cursor shape attributes and normalized BGRA32
/// pixels (guaranteed non-zero for valid cursors).
[[nodiscard]] std::uint64_t computeCursorShapeHash(core::CursorShapeType type, std::uint32_t width,
                                                   std::uint32_t height, std::int32_t hotspotX,
                                                   std::int32_t hotspotY,
                                                   std::span<const std::byte> bgraPixels) noexcept;

/// Normalizes raw DXGI cursor bitmap data (`Monochrome` 1-bpp AND+XOR, `ColorBgra` 32-bpp, or
/// `MaskedColorBgra` 32-bpp) into tightly packed BGRA32 inside `outBgraBuffer` with zero heap
/// allocations.
/// For `Monochrome`, `rawHeight` is `2 * actualHeight` (AND mask in top half, XOR mask in bottom).
/// Returns true on success and fills `outView` pointing into `outBgraBuffer`.
[[nodiscard]] bool normalizePointerShapeToBgra(core::CursorShapeType type, std::uint32_t width,
                                               std::uint32_t rawHeight, std::uint32_t pitchBytes,
                                               std::int32_t hotspotX, std::int32_t hotspotY,
                                               std::span<const std::byte> rawPixels,
                                               std::span<std::byte> outBgraBuffer,
                                               core::CursorShapeView& outView) noexcept;

/// Compresses tightly packed BGRA32 pixels (4 bytes/pixel) with deterministic pixel-level RLE into
/// `outEncoded` (zero heap allocations). Returns encoded byte count, or 0 if input is invalid or
/// output buffer is insufficient.
[[nodiscard]] std::size_t rleEncodeCursorBgra(std::span<const std::byte> bgraPixels,
                                              std::span<std::byte> outEncoded) noexcept;

/// Decodes BGRA32 RLE stream produced by `rleEncodeCursorBgra` into `outBgraPixels`.
/// Strictly validates `expectedPixelCount` and every run length; returns true iff the decoded
/// stream matches `expectedPixelCount * 4` bytes exactly with zero trailing corruption.
[[nodiscard]] bool rleDecodeCursorBgra(std::span<const std::byte> encoded,
                                       std::size_t expectedPixelCount,
                                       std::span<std::byte> outBgraPixels) noexcept;

} // namespace remoteplay::media
