#include "remoteplay/media/BitstreamMetadata.hpp"

#include <algorithm>
#include <cmath>

namespace remoteplay::media {

namespace {

void appendBe16(std::vector<std::uint8_t>& out, std::uint16_t val) {
    out.push_back(static_cast<std::uint8_t>((val >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(val & 0xFFU));
}

void appendBe32(std::vector<std::uint8_t>& out, std::uint32_t val) {
    out.push_back(static_cast<std::uint8_t>((val >> 24U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((val >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((val >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(val & 0xFFU));
}

/// Appends RBSP payload bytes into an Annex-B NAL unit inserting emulation-prevention byte 0x03
/// after any 0x00 0x00 followed by 0x00, 0x01, 0x02, or 0x03.
void appendRbspWithEmulationPrevention(std::vector<std::byte>& dst,
                                       std::span<const std::uint8_t> rbsp) {
    int zeroCount = 0;
    for (const std::uint8_t b : rbsp) {
        if (zeroCount == 2 && b <= 0x03U) {
            dst.push_back(std::byte{0x03});
            zeroCount = 0;
        }
        dst.push_back(static_cast<std::byte>(b));
        zeroCount = (b == 0x00U) ? (zeroCount + 1) : 0;
    }
}

void appendHevcPrefixSeiNal(std::vector<std::byte>& out, std::uint8_t payloadType,
                            std::span<const std::uint8_t> payloadBytes) {
    // 4-byte Annex-B start code
    out.push_back(std::byte{0x00});
    out.push_back(std::byte{0x00});
    out.push_back(std::byte{0x00});
    out.push_back(std::byte{0x01});

    // HEVC NAL header: forbidden_zero_bit(0) | nal_unit_type(39 = PREFIX_SEI_NUT) | layer_id(0) |
    // temporal_id_plus1(1) => (39 << 1) = 0x4E, 0x01
    out.push_back(std::byte{0x4E});
    out.push_back(std::byte{0x01});

    std::vector<std::uint8_t> rbsp;
    rbsp.reserve(payloadBytes.size() + 4U);
    rbsp.push_back(payloadType);
    rbsp.push_back(static_cast<std::uint8_t>(payloadBytes.size()));
    rbsp.insert(rbsp.end(), payloadBytes.begin(), payloadBytes.end());
    rbsp.push_back(0x80U); // rbsp_trailing_bits

    appendRbspWithEmulationPrevention(out, rbsp);
}

[[nodiscard]] std::size_t findStartCode(std::span<const std::byte> data, std::size_t from,
                                        std::size_t& outHeaderStart) noexcept {
    for (std::size_t i = from; i + 3U <= data.size(); ++i) {
        if (data[i] == std::byte{0x00} && data[i + 1] == std::byte{0x00}) {
            if (data[i + 2] == std::byte{0x01}) {
                outHeaderStart = i + 3U;
                return i;
            }
            if (i + 4U <= data.size() && data[i + 2] == std::byte{0x00} &&
                data[i + 3] == std::byte{0x01}) {
                outHeaderStart = i + 4U;
                return i;
            }
        }
    }
    return data.size();
}

} // namespace

H273ColorInfo toH273ColorInfo(const core::ColorSpaceInfo& colorSpace) noexcept {
    H273ColorInfo info{};
    info.fullRange = (colorSpace.range == core::ColorRange::Full);

    switch (colorSpace.primaries) {
    case core::ColorPrimaries::Bt2020:
        info.colourPrimaries = 9U;
        info.matrixCoefficients = 9U;
        break;
    case core::ColorPrimaries::DisplayP3:
        info.colourPrimaries = 12U;
        info.matrixCoefficients = 1U;
        break;
    case core::ColorPrimaries::Bt709:
    default:
        info.colourPrimaries = 1U;
        info.matrixCoefficients = 1U;
        break;
    }

    switch (colorSpace.transfer) {
    case core::TransferFunction::PqSt2084:
        info.transferCharacteristics = 16U;
        break;
    case core::TransferFunction::Hlg:
        info.transferCharacteristics = 18U;
        break;
    case core::TransferFunction::Srgb:
        info.transferCharacteristics = 13U;
        break;
    case core::TransferFunction::Linear:
        info.transferCharacteristics = 8U;
        break;
    case core::TransferFunction::Bt709:
    default:
        info.transferCharacteristics = 1U;
        break;
    }

    return info;
}

std::vector<std::byte> buildHevcHdr10SeiNalUnits(const core::HdrMetadata& hdr) {
    if (!hdr.enabled) {
        return {};
    }

    std::vector<std::byte> out;
    out.reserve(64);

    // 1. SEI Payload Type 137: mastering_display_colour_volume (24 bytes, G-B-R order per CTA-861)
    // BT.2020 primaries scaled by 50000:
    //   Green (0.170, 0.797) = (8500, 39850)
    //   Blue  (0.131, 0.046) = (6550, 2300)
    //   Red   (0.708, 0.292) = (35400, 14600)
    //   D65 White (0.3127, 0.3290) = (15635, 16450)
    std::vector<std::uint8_t> mdcv;
    mdcv.reserve(24);
    appendBe16(mdcv, 8500U);
    appendBe16(mdcv, 39850U);
    appendBe16(mdcv, 6550U);
    appendBe16(mdcv, 2300U);
    appendBe16(mdcv, 35400U);
    appendBe16(mdcv, 14600U);
    appendBe16(mdcv, 15635U);
    appendBe16(mdcv, 16450U);

    // Luminance in 0.0001 cd/m^2 units
    const float maxNits = std::clamp(hdr.maxLuminanceNits, 1.0F, 10000.0F);
    const float minNits = std::clamp(hdr.minLuminanceNits, 0.0001F, maxNits);
    appendBe32(mdcv, static_cast<std::uint32_t>(std::lround(maxNits * 10000.0F)));
    appendBe32(mdcv, static_cast<std::uint32_t>(std::lround(minNits * 10000.0F)));
    appendHevcPrefixSeiNal(out, 137U, mdcv);

    // 2. SEI Payload Type 144: content_light_level_info (4 bytes: MaxCLL, MaxFALL)
    std::vector<std::uint8_t> clli;
    clli.reserve(4);
    appendBe16(clli, hdr.maxContentLightLevel);
    appendBe16(clli, hdr.maxFrameAverageLightLevel);
    appendHevcPrefixSeiNal(out, 144U, clli);

    return out;
}

AnnexBNalSummary inspectAnnexBNals(core::VideoCodec codec,
                                   std::span<const std::byte> bitstream) noexcept {
    AnnexBNalSummary summary{};
    summary.firstVclOffset = bitstream.size();

    if (codec == core::VideoCodec::Av1 || bitstream.size() < 4U) {
        return summary;
    }

    std::size_t pos = 0;
    while (pos < bitstream.size()) {
        std::size_t nalHeaderPos = 0;
        const std::size_t startCodePos = findStartCode(bitstream, pos, nalHeaderPos);
        if (startCodePos >= bitstream.size() || nalHeaderPos >= bitstream.size()) {
            break;
        }

        ++summary.nalCount;
        const auto hdrByte = static_cast<std::uint8_t>(bitstream[nalHeaderPos]);

        if (codec == core::VideoCodec::H264) {
            const std::uint8_t nalType = hdrByte & 0x1FU;
            if (nalType == 7U) {
                summary.hasSps = true;
            } else if (nalType == 8U) {
                summary.hasPps = true;
            } else if (nalType == 6U) {
                summary.hasSei = true;
            } else if (nalType == 5U) {
                summary.hasIdr = true;
                if (summary.firstVclOffset == bitstream.size()) {
                    summary.firstVclOffset = startCodePos;
                }
            } else if (nalType >= 1U && nalType <= 4U) {
                if (summary.firstVclOffset == bitstream.size()) {
                    summary.firstVclOffset = startCodePos;
                }
            }
        } else if (codec == core::VideoCodec::Hevc) {
            const std::uint8_t nalType = (hdrByte >> 1U) & 0x3FU;
            if (nalType == 32U) {
                summary.hasVps = true;
            } else if (nalType == 33U) {
                summary.hasSps = true;
            } else if (nalType == 34U) {
                summary.hasPps = true;
            } else if (nalType == 39U || nalType == 40U) {
                summary.hasSei = true;
            } else if (nalType == 19U || nalType == 20U || nalType == 21U) {
                // IDR_W_RADL (19), IDR_N_LP (20), CRA_NUT (21)
                summary.hasIdr = true;
                if (summary.firstVclOffset == bitstream.size()) {
                    summary.firstVclOffset = startCodePos;
                }
            } else if (nalType < 32U) {
                if (summary.firstVclOffset == bitstream.size()) {
                    summary.firstVclOffset = startCodePos;
                }
            }
        }

        pos = nalHeaderPos + 1U;
    }

    return summary;
}

core::Status injectMetadataBeforeIdrSlice(core::VideoCodec codec,
                                          std::span<const std::byte> idrPacket,
                                          std::span<const std::byte> seiNalUnits,
                                          std::vector<std::byte>& outBuffer) {
    if (idrPacket.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument, "IDR packet is empty");
    }

    outBuffer.clear();
    if (seiNalUnits.empty() || codec == core::VideoCodec::Av1) {
        outBuffer.assign(idrPacket.begin(), idrPacket.end());
        return {};
    }

    const auto summary = inspectAnnexBNals(codec, idrPacket);
    const std::size_t insertPos =
        (summary.firstVclOffset <= idrPacket.size()) ? summary.firstVclOffset : 0U;

    outBuffer.reserve(idrPacket.size() + seiNalUnits.size());
    outBuffer.insert(outBuffer.end(), idrPacket.begin(),
                     idrPacket.begin() + static_cast<std::ptrdiff_t>(insertPos));
    outBuffer.insert(outBuffer.end(), seiNalUnits.begin(), seiNalUnits.end());
    outBuffer.insert(outBuffer.end(), idrPacket.begin() + static_cast<std::ptrdiff_t>(insertPos),
                     idrPacket.end());
    return {};
}

} // namespace remoteplay::media
