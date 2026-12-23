#include "remoteplay/media/CaptureMetadataUtils.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace remoteplay::media {

namespace {

inline constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

inline void fnvMixByte(std::uint64_t& h, std::uint8_t b) noexcept {
    h ^= static_cast<std::uint64_t>(b);
    h *= kFnvPrime;
}

inline void fnvMixU32(std::uint64_t& h, std::uint32_t v) noexcept {
    fnvMixByte(h, static_cast<std::uint8_t>(v & 0xFFU));
    fnvMixByte(h, static_cast<std::uint8_t>((v >> 8U) & 0xFFU));
    fnvMixByte(h, static_cast<std::uint8_t>((v >> 16U) & 0xFFU));
    fnvMixByte(h, static_cast<std::uint8_t>((v >> 24U) & 0xFFU));
}

[[nodiscard]] inline bool pixelsEqual(const std::byte* a, const std::byte* b) noexcept {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

} // namespace

core::CaptureRect
computeDirtyBoundingBox(std::span<const core::CaptureRect> dirtyRects,
                        std::span<const core::CaptureMoveRect> moveRects) noexcept {
    bool any = false;
    std::int32_t minL = std::numeric_limits<std::int32_t>::max();
    std::int32_t minT = std::numeric_limits<std::int32_t>::max();
    std::int32_t maxR = std::numeric_limits<std::int32_t>::min();
    std::int32_t maxB = std::numeric_limits<std::int32_t>::min();

    auto includeRect = [&](const core::CaptureRect& r) noexcept {
        if (r.empty()) {
            return;
        }
        any = true;
        minL = std::min(minL, r.left);
        minT = std::min(minT, r.top);
        maxR = std::max(maxR, r.right);
        maxB = std::max(maxB, r.bottom);
    };

    for (const auto& r : dirtyRects) {
        includeRect(r);
    }
    for (const auto& m : moveRects) {
        includeRect(m.dst);
    }

    if (!any) {
        return {};
    }
    return core::CaptureRect{minL, minT, maxR, maxB};
}

std::uint64_t computeCursorShapeHash(core::CursorShapeType type, std::uint32_t width,
                                     std::uint32_t height, std::int32_t hotspotX,
                                     std::int32_t hotspotY,
                                     std::span<const std::byte> bgraPixels) noexcept {
    std::uint64_t h = kFnvOffsetBasis;
    fnvMixByte(h, static_cast<std::uint8_t>(type));
    fnvMixU32(h, width);
    fnvMixU32(h, height);
    fnvMixU32(h, static_cast<std::uint32_t>(hotspotX));
    fnvMixU32(h, static_cast<std::uint32_t>(hotspotY));
    for (const std::byte b : bgraPixels) {
        fnvMixByte(h, static_cast<std::uint8_t>(b));
    }
    return (h == 0U) ? 1U : h;
}

bool normalizePointerShapeToBgra(core::CursorShapeType type, std::uint32_t width,
                                 std::uint32_t rawHeight, std::uint32_t pitchBytes,
                                 std::int32_t hotspotX, std::int32_t hotspotY,
                                 std::span<const std::byte> rawPixels,
                                 std::span<std::byte> outBgraBuffer,
                                 core::CursorShapeView& outView) noexcept {
    outView = {};
    if (type == core::CursorShapeType::None || width == 0U || rawHeight == 0U || pitchBytes == 0U) {
        return false;
    }

    std::uint32_t outHeight = rawHeight;
    if (type == core::CursorShapeType::Monochrome) {
        if ((rawHeight % 2U) != 0U || rawHeight < 2U) {
            return false;
        }
        outHeight = rawHeight / 2U;
    }

    if (width > kMaxCursorDimension || outHeight > kMaxCursorDimension) {
        return false;
    }

    const std::size_t outPitch = static_cast<std::size_t>(width) * 4U;
    const std::size_t outTotalBytes = outPitch * static_cast<std::size_t>(outHeight);
    if (outBgraBuffer.size() < outTotalBytes) {
        return false;
    }

    if (type == core::CursorShapeType::Monochrome) {
        const std::size_t minRowBytes = (static_cast<std::size_t>(width) + 7U) / 8U;
        if (pitchBytes < minRowBytes) {
            return false;
        }
        const std::size_t requiredRawBytes =
            static_cast<std::size_t>(pitchBytes) * static_cast<std::size_t>(rawHeight);
        if (rawPixels.size() < requiredRawBytes) {
            return false;
        }

        const std::byte* andBase = rawPixels.data();
        const std::byte* xorBase = rawPixels.data() + static_cast<std::size_t>(pitchBytes) *
                                                          static_cast<std::size_t>(outHeight);

        for (std::uint32_t y = 0U; y < outHeight; ++y) {
            const std::byte* andRow = andBase + static_cast<std::size_t>(y) * pitchBytes;
            const std::byte* xorRow = xorBase + static_cast<std::size_t>(y) * pitchBytes;
            std::byte* dstRow = outBgraBuffer.data() + static_cast<std::size_t>(y) * outPitch;

            for (std::uint32_t x = 0U; x < width; ++x) {
                const std::uint8_t mask = static_cast<std::uint8_t>(0x80U >> (x & 7U));
                const bool andBit = (static_cast<std::uint8_t>(andRow[x >> 3U]) & mask) != 0U;
                const bool xorBit = (static_cast<std::uint8_t>(xorRow[x >> 3U]) & mask) != 0U;

                std::byte* px = dstRow + static_cast<std::size_t>(x) * 4U;
                if (andBit && !xorBit) {
                    // Transparent
                    px[0] = std::byte{0};
                    px[1] = std::byte{0};
                    px[2] = std::byte{0};
                    px[3] = std::byte{0};
                } else if (!andBit && !xorBit) {
                    // Opaque black
                    px[0] = std::byte{0};
                    px[1] = std::byte{0};
                    px[2] = std::byte{0};
                    px[3] = std::byte{0xFF};
                } else {
                    // Opaque white (0,1) or inverted XOR (1,1 — rendered crisp white for
                    // background-independent local cursor overlay)
                    px[0] = std::byte{0xFF};
                    px[1] = std::byte{0xFF};
                    px[2] = std::byte{0xFF};
                    px[3] = std::byte{0xFF};
                }
            }
        }
    } else if (type == core::CursorShapeType::ColorBgra ||
               type == core::CursorShapeType::MaskedColorBgra) {
        if (pitchBytes < outPitch) {
            return false;
        }
        const std::size_t requiredRawBytes =
            static_cast<std::size_t>(pitchBytes) * static_cast<std::size_t>(outHeight);
        if (rawPixels.size() < requiredRawBytes) {
            return false;
        }

        for (std::uint32_t y = 0U; y < outHeight; ++y) {
            const std::byte* srcRow = rawPixels.data() + static_cast<std::size_t>(y) * pitchBytes;
            std::byte* dstRow = outBgraBuffer.data() + static_cast<std::size_t>(y) * outPitch;
            if (type == core::CursorShapeType::ColorBgra) {
                std::memcpy(dstRow, srcRow, outPitch);
            } else {
                for (std::uint32_t x = 0U; x < width; ++x) {
                    const std::byte* sp = srcRow + static_cast<std::size_t>(x) * 4U;
                    std::byte* dp = dstRow + static_cast<std::size_t>(x) * 4U;
                    const std::uint8_t maskAlpha = static_cast<std::uint8_t>(sp[3]);
                    if (maskAlpha == 0U) {
                        // Replace pixel with opaque RGB
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                        dp[3] = std::byte{0xFF};
                    } else {
                        // XOR mask pixel: RGB==0 means transparent no-op; non-zero rendered opaque
                        const bool nonZero = (sp[0] != std::byte{0}) || (sp[1] != std::byte{0}) ||
                                             (sp[2] != std::byte{0});
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                        dp[3] = nonZero ? std::byte{0xFF} : std::byte{0};
                    }
                }
            }
        }
    } else {
        return false;
    }

    const std::span<const std::byte> packed(outBgraBuffer.data(), outTotalBytes);
    outView.width = width;
    outView.height = outHeight;
    outView.pitch = static_cast<std::uint32_t>(outPitch);
    outView.hotspotX = std::clamp<std::int32_t>(hotspotX, 0, static_cast<std::int32_t>(width - 1));
    outView.hotspotY =
        std::clamp<std::int32_t>(hotspotY, 0, static_cast<std::int32_t>(outHeight - 1));
    outView.type = type;
    outView.shapeHash =
        computeCursorShapeHash(type, width, outHeight, outView.hotspotX, outView.hotspotY, packed);
    outView.bgraPixels = packed;
    return true;
}

std::size_t rleEncodeCursorBgra(std::span<const std::byte> bgraPixels,
                                std::span<std::byte> outEncoded) noexcept {
    if (bgraPixels.empty() || (bgraPixels.size() % 4U) != 0U) {
        return 0U;
    }
    const std::size_t pixelCount = bgraPixels.size() / 4U;
    std::size_t inIdx = 0U;
    std::size_t outIdx = 0U;

    while (inIdx < pixelCount) {
        const std::byte* cur = bgraPixels.data() + inIdx * 4U;
        std::size_t runLen = 1U;
        while (inIdx + runLen < pixelCount && runLen < 128U &&
               pixelsEqual(cur, bgraPixels.data() + (inIdx + runLen) * 4U)) {
            ++runLen;
        }

        if (runLen >= 2U) {
            if (outIdx + 5U > outEncoded.size()) {
                return 0U;
            }
            outEncoded[outIdx++] = static_cast<std::byte>(0x80U | (runLen - 1U));
            std::memcpy(outEncoded.data() + outIdx, cur, 4U);
            outIdx += 4U;
            inIdx += runLen;
        } else {
            const std::size_t litStart = inIdx;
            std::size_t litLen = 1U;
            while (litStart + litLen < pixelCount && litLen < 128U) {
                if (litStart + litLen + 1U < pixelCount &&
                    pixelsEqual(bgraPixels.data() + (litStart + litLen) * 4U,
                                bgraPixels.data() + (litStart + litLen + 1U) * 4U)) {
                    break;
                }
                ++litLen;
            }
            const std::size_t literalBytes = litLen * 4U;
            if (outIdx + 1U + literalBytes > outEncoded.size()) {
                return 0U;
            }
            outEncoded[outIdx++] = static_cast<std::byte>(litLen - 1U);
            std::memcpy(outEncoded.data() + outIdx, bgraPixels.data() + litStart * 4U,
                        literalBytes);
            outIdx += literalBytes;
            inIdx += litLen;
        }
    }

    return outIdx;
}

bool rleDecodeCursorBgra(std::span<const std::byte> encoded, std::size_t expectedPixelCount,
                         std::span<std::byte> outBgraPixels) noexcept {
    if (expectedPixelCount == 0U ||
        expectedPixelCount > (kMaxCursorDimension * kMaxCursorDimension)) {
        return false;
    }
    const std::size_t expectedBytes = expectedPixelCount * 4U;
    if (outBgraPixels.size() < expectedBytes) {
        return false;
    }

    std::size_t inIdx = 0U;
    std::size_t outPixel = 0U;
    while (inIdx < encoded.size()) {
        const std::uint8_t ctrl = static_cast<std::uint8_t>(encoded[inIdx++]);
        const std::size_t count = static_cast<std::size_t>(ctrl & 0x7FU) + 1U;
        if (outPixel + count > expectedPixelCount) {
            return false;
        }

        if ((ctrl & 0x80U) != 0U) {
            if (inIdx + 4U > encoded.size()) {
                return false;
            }
            const std::byte* px = encoded.data() + inIdx;
            inIdx += 4U;
            for (std::size_t i = 0U; i < count; ++i) {
                std::memcpy(outBgraPixels.data() + (outPixel + i) * 4U, px, 4U);
            }
        } else {
            const std::size_t literalBytes = count * 4U;
            if (inIdx + literalBytes > encoded.size()) {
                return false;
            }
            std::memcpy(outBgraPixels.data() + outPixel * 4U, encoded.data() + inIdx, literalBytes);
            inIdx += literalBytes;
        }
        outPixel += count;
    }

    return outPixel == expectedPixelCount;
}

} // namespace remoteplay::media
