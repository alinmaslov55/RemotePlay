#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace remoteplay::media {

/// ITU-T H.273 / ISO/IEC 23091-4 VUI color signaling codepoints embedded in SPS/VUI headers.
struct H273ColorInfo {
    std::uint8_t colourPrimaries{1};         ///< 1=BT.709, 9=BT.2020, 12=Display-P3
    std::uint8_t transferCharacteristics{1}; ///< 1=BT.709, 13=sRGB, 16=PQ ST.2084, 18=HLG, 8=Linear
    std::uint8_t matrixCoefficients{1};      ///< 1=BT.709, 9=BT.2020-NCL
    bool fullRange{true};                    ///< video_full_range_flag (1=Full 0..255/1023)

    [[nodiscard]] constexpr bool operator==(const H273ColorInfo&) const noexcept = default;
};

/// Summary produced by zero-allocation Annex-B NAL unit scanning.
struct AnnexBNalSummary {
    bool hasVps{false};
    bool hasSps{false};
    bool hasPps{false};
    bool hasSei{false};
    bool hasIdr{false};
    std::size_t nalCount{0};
    std::size_t firstVclOffset{
        0}; ///< Byte offset of first VCL slice start code (for SEI injection)
};

/// Maps RemotePlay ColorSpaceInfo to exact H.273 VUI signaling values.
[[nodiscard]] H273ColorInfo toH273ColorInfo(const core::ColorSpaceInfo& colorSpace) noexcept;

/// Generates Annex-B HEVC PREFIX_SEI_NUT NAL units carrying HDR10 static metadata:
///   - Payload Type 137: mastering_display_colour_volume (BT.2020 D65 + min/max luminance)
///   - Payload Type 144: content_light_level_info (MaxCLL + MaxFALL)
/// Returns an empty vector if hdr.enabled is false.
[[nodiscard]] std::vector<std::byte> buildHevcHdr10SeiNalUnits(const core::HdrMetadata& hdr);

/// Scans an Annex-B H.264 or HEVC bitstream with zero heap allocations.
[[nodiscard]] AnnexBNalSummary inspectAnnexBNals(core::VideoCodec codec,
                                                 std::span<const std::byte> bitstream) noexcept;

/// Injects SEI NAL unit bytes immediately before the first VCL slice of an IDR keyframe so
/// Guests joining mid-stream or recovering from packet loss always receive exact HDR10 metadata.
[[nodiscard]] core::Status injectMetadataBeforeIdrSlice(core::VideoCodec codec,
                                                        std::span<const std::byte> idrPacket,
                                                        std::span<const std::byte> seiNalUnits,
                                                        std::vector<std::byte>& outBuffer);

/// Color, chroma, bit-depth, and HDR10 static metadata parsed directly from incoming Annex-B
/// SPS/VUI and SEI (Payload Types 137 & 144) NAL units with zero heap allocations.
struct ParsedBitstreamColorMetadata {
    bool hasVuiColor{false};
    bool hasFullRangeFlag{false};
    bool hasMasteringDisplay{false};
    bool hasContentLightLevel{false};
    H273ColorInfo vui{};
    std::optional<core::ChromaSubsampling> chroma{};
    std::optional<std::uint8_t> bitDepth{};
    core::HdrMetadata hdr{};
};

/// Parses SPS VUI color signaling and HDR10 SEI messages (Mastering Display 137 / MaxCLL 144)
/// directly from an Annex-B H.264 or HEVC bitstream with zero heap allocations.
[[nodiscard]] ParsedBitstreamColorMetadata
parseBitstreamColorMetadata(core::VideoCodec codec, std::span<const std::byte> bitstream) noexcept;

/// Merges parsed bitstream color/HDR10 metadata onto `base`, returning an updated ColorSpaceInfo.
[[nodiscard]] core::ColorSpaceInfo
applyParsedBitstreamColorMetadata(const ParsedBitstreamColorMetadata& parsed,
                                  const core::ColorSpaceInfo& base) noexcept;

} // namespace remoteplay::media
