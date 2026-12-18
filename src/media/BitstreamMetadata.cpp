#include "remoteplay/media/BitstreamMetadata.hpp"

#include <algorithm>
#include <array>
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

constexpr std::size_t kMaxRbspStackBytes = 2048U;

/// Strips Annex-B emulation-prevention 0x03 bytes from a NAL payload into a fixed stack buffer.
[[nodiscard]] std::size_t extractRbsp(std::span<const std::byte> nalPayload,
                                      std::array<std::uint8_t, kMaxRbspStackBytes>& dst) noexcept {
    std::size_t outLen = 0;
    int zeroCount = 0;
    for (std::size_t i = 0; i < nalPayload.size() && outLen < dst.size(); ++i) {
        const auto b = static_cast<std::uint8_t>(nalPayload[i]);
        if (zeroCount == 2 && b == 0x03U) {
            zeroCount = 0;
            continue;
        }
        dst[outLen++] = b;
        zeroCount = (b == 0x00U) ? (zeroCount + 1) : 0;
    }
    return outLen;
}

class BitReader {
public:
    BitReader(const std::uint8_t* data, std::size_t sizeBytes) noexcept
        : data_(data), totalBits_(sizeBytes * 8U) {}

    [[nodiscard]] bool valid() const noexcept {
        return !overflow_;
    }

    [[nodiscard]] std::uint32_t readBits(std::size_t count) noexcept {
        if (count == 0U) {
            return 0U;
        }
        if (overflow_ || count > 32U || bitPos_ + count > totalBits_) {
            overflow_ = true;
            return 0U;
        }
        std::uint32_t val = 0U;
        for (std::size_t i = 0; i < count; ++i) {
            const std::size_t byteIdx = bitPos_ >> 3U;
            const std::size_t bitInByte = 7U - (bitPos_ & 7U);
            val = (val << 1U) | ((data_[byteIdx] >> bitInByte) & 1U);
            ++bitPos_;
        }
        return val;
    }

    [[nodiscard]] std::uint32_t readBit() noexcept {
        return readBits(1U);
    }

    void skipBits(std::size_t count) noexcept {
        if (overflow_ || bitPos_ + count > totalBits_) {
            overflow_ = true;
            return;
        }
        bitPos_ += count;
    }

    [[nodiscard]] std::uint32_t readUe() noexcept {
        std::size_t leadingZeros = 0U;
        while (!overflow_ && bitPos_ < totalBits_ && readBit() == 0U) {
            ++leadingZeros;
            if (leadingZeros > 31U) {
                overflow_ = true;
                return 0U;
            }
        }
        if (overflow_ || leadingZeros == 0U) {
            return 0U;
        }
        const std::uint32_t suffix = readBits(leadingZeros);
        return ((1U << leadingZeros) - 1U) + suffix;
    }

    [[nodiscard]] std::int32_t readSe() noexcept {
        const std::uint32_t codeNum = readUe();
        if ((codeNum & 1U) != 0U) {
            return static_cast<std::int32_t>((codeNum + 1U) >> 1U);
        }
        return -static_cast<std::int32_t>(codeNum >> 1U);
    }

private:
    const std::uint8_t* data_{nullptr};
    std::size_t totalBits_{0};
    std::size_t bitPos_{0};
    bool overflow_{false};
};

[[nodiscard]] std::uint16_t readBe16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[0]) << 8U) |
                                      static_cast<std::uint16_t>(p[1]));
}

[[nodiscard]] std::uint32_t readBe32(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24U) | (static_cast<std::uint32_t>(p[1]) << 16U) |
           (static_cast<std::uint32_t>(p[2]) << 8U) | static_cast<std::uint32_t>(p[3]);
}

[[nodiscard]] core::ChromaSubsampling chromaFromIdc(std::uint32_t idc) noexcept {
    if (idc == 3U) {
        return core::ChromaSubsampling::Yuv444;
    }
    if (idc == 2U) {
        return core::ChromaSubsampling::Yuv422;
    }
    return core::ChromaSubsampling::Yuv420;
}

void parseSeiRbsp(const std::uint8_t* rbsp, std::size_t rbspLen,
                  ParsedBitstreamColorMetadata& out) noexcept {
    std::size_t pos = 0U;
    while (pos < rbspLen) {
        // Check for rbsp_trailing_bits (0x80 at end of SEI NAL)
        if (rbsp[pos] == 0x80U && pos + 1U == rbspLen) {
            break;
        }

        std::uint32_t payloadType = 0U;
        while (pos < rbspLen && rbsp[pos] == 0xFFU) {
            payloadType += 255U;
            ++pos;
        }
        if (pos >= rbspLen) {
            break;
        }
        payloadType += rbsp[pos++];

        std::uint32_t payloadSize = 0U;
        while (pos < rbspLen && rbsp[pos] == 0xFFU) {
            payloadSize += 255U;
            ++pos;
        }
        if (pos >= rbspLen) {
            break;
        }
        payloadSize += rbsp[pos++];

        if (pos + payloadSize > rbspLen) {
            break;
        }

        if (payloadType == 137U && payloadSize >= 24U) {
            // mastering_display_colour_volume (bytes 16..23: max_luma, min_luma in 0.0001 cd/m^2)
            const std::uint32_t maxLumaRaw = readBe32(rbsp + pos + 16U);
            const std::uint32_t minLumaRaw = readBe32(rbsp + pos + 20U);
            out.hasMasteringDisplay = true;
            out.hdr.enabled = true;
            if (maxLumaRaw > 0U) {
                out.hdr.maxLuminanceNits = static_cast<float>(maxLumaRaw) / 10000.0F;
            }
            if (minLumaRaw > 0U) {
                out.hdr.minLuminanceNits = static_cast<float>(minLumaRaw) / 10000.0F;
            }
        } else if (payloadType == 144U && payloadSize >= 4U) {
            // content_light_level_info (MaxCLL, MaxFALL in cd/m^2)
            out.hasContentLightLevel = true;
            out.hdr.enabled = true;
            out.hdr.maxContentLightLevel = readBe16(rbsp + pos);
            out.hdr.maxFrameAverageLightLevel = readBe16(rbsp + pos + 2U);
        }

        pos += payloadSize;
    }
}

void parseH264SpsRbsp(const std::uint8_t* rbsp, std::size_t rbspLen,
                      ParsedBitstreamColorMetadata& out) noexcept {
    BitReader br(rbsp, rbspLen);
    const std::uint32_t profileIdc = br.readBits(8U);
    br.skipBits(16U);  // constraint flags + reserved + level_idc
    (void)br.readUe(); // seq_parameter_set_id

    std::uint32_t chromaFormatIdc = 1U;
    std::uint32_t bitDepthLuma = 8U;

    const bool isHighProfile =
        (profileIdc == 100U || profileIdc == 110U || profileIdc == 122U || profileIdc == 244U ||
         profileIdc == 44U || profileIdc == 83U || profileIdc == 86U || profileIdc == 118U ||
         profileIdc == 128U || profileIdc == 138U || profileIdc == 139U || profileIdc == 134U ||
         profileIdc == 135U);
    if (isHighProfile) {
        chromaFormatIdc = br.readUe();
        if (chromaFormatIdc == 3U) {
            br.skipBits(1U); // separate_colour_plane_flag
        }
        bitDepthLuma = 8U + br.readUe();
        (void)br.readUe(); // bit_depth_chroma_minus8
        br.skipBits(1U);   // qpprime_y_zero_transform_bypass_flag
        if (br.readBit() != 0U) {
            const std::uint32_t listCount = (chromaFormatIdc != 3U) ? 8U : 12U;
            for (std::uint32_t i = 0; i < listCount && br.valid(); ++i) {
                if (br.readBit() != 0U) {
                    const std::uint32_t listSize = (i < 6U) ? 16U : 64U;
                    std::int32_t lastScale = 8;
                    std::int32_t nextScale = 8;
                    for (std::uint32_t j = 0; j < listSize && br.valid(); ++j) {
                        if (nextScale != 0) {
                            const std::int32_t delta = br.readSe();
                            nextScale = (lastScale + delta + 256) % 256;
                        }
                        lastScale = (nextScale == 0) ? lastScale : nextScale;
                    }
                }
            }
        }
    }

    if (!br.valid()) {
        return;
    }

    out.chroma = chromaFromIdc(chromaFormatIdc);
    out.bitDepth = static_cast<std::uint8_t>(std::clamp(bitDepthLuma, 8U, 12U));

    (void)br.readUe(); // log2_max_frame_num_minus4
    const std::uint32_t pocType = br.readUe();
    if (pocType == 0U) {
        (void)br.readUe();
    } else if (pocType == 1U) {
        br.skipBits(1U);
        (void)br.readSe();
        (void)br.readSe();
        const std::uint32_t cycleLen = br.readUe();
        for (std::uint32_t i = 0; i < cycleLen && br.valid(); ++i) {
            (void)br.readSe();
        }
    }

    (void)br.readUe(); // max_num_ref_frames
    br.skipBits(1U);   // gaps_in_frame_num_value_allowed_flag
    (void)br.readUe(); // pic_width_in_mbs_minus1
    (void)br.readUe(); // pic_height_in_map_units_minus1
    if (br.readBit() == 0U) {
        br.skipBits(1U); // mb_adaptive_frame_field_flag
    }
    br.skipBits(1U); // direct_8x8_inference_flag
    if (br.readBit() != 0U) {
        for (int i = 0; i < 4; ++i) {
            (void)br.readUe();
        }
    }

    if (br.readBit() == 0U || !br.valid()) {
        return; // vui_parameters_present_flag == 0
    }

    if (br.readBit() != 0U) { // aspect_ratio_info_present_flag
        if (br.readBits(8U) == 255U) {
            br.skipBits(32U);
        }
    }
    if (br.readBit() != 0U) { // overscan_info_present_flag
        br.skipBits(1U);
    }
    if (br.readBit() != 0U && br.valid()) { // video_signal_type_present_flag
        br.skipBits(3U);                    // video_format
        const std::uint32_t fullRange = br.readBit();
        if (br.valid()) {
            out.hasFullRangeFlag = true;
            out.vui.fullRange = (fullRange != 0U);
        }
        if (br.readBit() != 0U) { // colour_description_present_flag
            const std::uint32_t primaries = br.readBits(8U);
            const std::uint32_t transfer = br.readBits(8U);
            const std::uint32_t matrix = br.readBits(8U);
            if (br.valid()) {
                out.hasVuiColor = true;
                out.vui.colourPrimaries = static_cast<std::uint8_t>(primaries);
                out.vui.transferCharacteristics = static_cast<std::uint8_t>(transfer);
                out.vui.matrixCoefficients = static_cast<std::uint8_t>(matrix);
            }
        }
    }
}

void parseHevcSpsRbsp(const std::uint8_t* rbsp, std::size_t rbspLen,
                      ParsedBitstreamColorMetadata& out) noexcept {
    BitReader br(rbsp, rbspLen);
    br.skipBits(4U); // sps_video_parameter_set_id
    const std::uint32_t maxSubLayersMinus1 = br.readBits(3U);
    br.skipBits(1U); // sps_temporal_id_nesting_flag

    // profile_tier_level(1, maxSubLayersMinus1)
    br.skipBits(96U); // general profile/flags/level (12 bytes)
    std::array<bool, 8> subProfilePresent{};
    std::array<bool, 8> subLevelPresent{};
    for (std::uint32_t i = 0; i < maxSubLayersMinus1 && i < 8U; ++i) {
        subProfilePresent[i] = (br.readBit() != 0U);
        subLevelPresent[i] = (br.readBit() != 0U);
    }
    if (maxSubLayersMinus1 > 0U) {
        for (std::uint32_t i = maxSubLayersMinus1; i < 8U; ++i) {
            br.skipBits(2U);
        }
    }
    for (std::uint32_t i = 0; i < maxSubLayersMinus1 && i < 8U; ++i) {
        if (subProfilePresent[i]) {
            br.skipBits(88U);
        }
        if (subLevelPresent[i]) {
            br.skipBits(8U);
        }
    }

    (void)br.readUe(); // sps_seq_parameter_set_id
    const std::uint32_t chromaFormatIdc = br.readUe();
    if (chromaFormatIdc == 3U) {
        br.skipBits(1U); // separate_colour_plane_flag
    }
    (void)br.readUe(); // pic_width_in_luma_samples
    (void)br.readUe(); // pic_height_in_luma_samples
    if (br.readBit() != 0U) {
        for (int i = 0; i < 4; ++i) {
            (void)br.readUe(); // conformance_window
        }
    }

    const std::uint32_t bitDepthLuma = 8U + br.readUe();
    (void)br.readUe(); // bit_depth_chroma_minus8
    const std::uint32_t log2MaxPicOrderCntLsbMinus4 = br.readUe();

    if (!br.valid()) {
        return;
    }

    out.chroma = chromaFromIdc(chromaFormatIdc);
    out.bitDepth = static_cast<std::uint8_t>(std::clamp(bitDepthLuma, 8U, 12U));

    const bool subLayerOrderingPresent = (br.readBit() != 0U);
    for (std::uint32_t i = subLayerOrderingPresent ? 0U : maxSubLayersMinus1;
         i <= maxSubLayersMinus1 && br.valid(); ++i) {
        (void)br.readUe();
        (void)br.readUe();
        (void)br.readUe();
    }

    for (int i = 0; i < 6; ++i) {
        (void)br.readUe();
    }

    if (br.readBit() != 0U) {     // scaling_list_enabled_flag
        if (br.readBit() != 0U) { // sps_scaling_list_data_present_flag
            for (int sizeId = 0; sizeId < 4 && br.valid(); ++sizeId) {
                const int matrixStep = (sizeId == 3) ? 3 : 1;
                for (int matrixId = 0; matrixId < 6 && br.valid(); matrixId += matrixStep) {
                    if (br.readBit() == 0U) {
                        (void)br.readUe(); // scaling_list_pred_matrix_id_delta
                    } else {
                        const int coefNum = std::min(64, 1 << (4 + (sizeId << 1)));
                        if (sizeId > 1) {
                            (void)br.readSe(); // scaling_list_dc_coef_minus8
                        }
                        for (int k = 0; k < coefNum && br.valid(); ++k) {
                            (void)br.readSe();
                        }
                    }
                }
            }
        }
    }

    br.skipBits(2U);          // amp_enabled_flag + sample_adaptive_offset_enabled_flag
    if (br.readBit() != 0U) { // pcm_enabled_flag
        br.skipBits(8U);
        (void)br.readUe();
        (void)br.readUe();
        br.skipBits(1U);
    }

    // Parse short-term reference picture sets (H.265 §7.3.7)
    const std::uint32_t numStRps = br.readUe();
    if (numStRps > 64U || !br.valid()) {
        return;
    }
    std::array<std::uint32_t, 65> numDeltaPocs{};
    for (std::uint32_t stIdx = 0; stIdx < numStRps && br.valid(); ++stIdx) {
        const bool interPred = (stIdx != 0U) && (br.readBit() != 0U);
        if (interPred) {
            br.skipBits(1U);   // delta_rps_sign
            (void)br.readUe(); // abs_delta_rps_minus1
            const std::uint32_t refCount = numDeltaPocs[stIdx - 1U];
            std::uint32_t count = 0U;
            for (std::uint32_t j = 0; j <= refCount && br.valid(); ++j) {
                const bool used = (br.readBit() != 0U);
                bool useDelta = true;
                if (!used) {
                    useDelta = (br.readBit() != 0U);
                }
                if (used || useDelta) {
                    ++count;
                }
            }
            numDeltaPocs[stIdx] = count;
        } else {
            const std::uint32_t numNeg = br.readUe();
            const std::uint32_t numPos = br.readUe();
            numDeltaPocs[stIdx] = numNeg + numPos;
            for (std::uint32_t j = 0; j < numNeg && br.valid(); ++j) {
                (void)br.readUe();
                br.skipBits(1U);
            }
            for (std::uint32_t j = 0; j < numPos && br.valid(); ++j) {
                (void)br.readUe();
                br.skipBits(1U);
            }
        }
    }

    if (br.readBit() != 0U) { // long_term_ref_pics_present_flag
        const std::uint32_t numLt = br.readUe();
        const std::size_t pocBits = static_cast<std::size_t>(log2MaxPicOrderCntLsbMinus4 + 4U);
        for (std::uint32_t i = 0; i < numLt && br.valid(); ++i) {
            br.skipBits(pocBits + 1U);
        }
    }

    br.skipBits(2U); // sps_temporal_mvp_enabled_flag + strong_intra_smoothing_enabled_flag
    if (br.readBit() == 0U || !br.valid()) {
        return; // vui_parameters_present_flag == 0
    }

    if (br.readBit() != 0U) { // aspect_ratio_info_present_flag
        if (br.readBits(8U) == 255U) {
            br.skipBits(32U);
        }
    }
    if (br.readBit() != 0U) { // overscan_info_present_flag
        br.skipBits(1U);
    }
    if (br.readBit() != 0U && br.valid()) { // video_signal_type_present_flag
        br.skipBits(3U);                    // video_format
        const std::uint32_t fullRange = br.readBit();
        if (br.valid()) {
            out.hasFullRangeFlag = true;
            out.vui.fullRange = (fullRange != 0U);
        }
        if (br.readBit() != 0U) { // colour_description_present_flag
            const std::uint32_t primaries = br.readBits(8U);
            const std::uint32_t transfer = br.readBits(8U);
            const std::uint32_t matrix = br.readBits(8U);
            if (br.valid()) {
                out.hasVuiColor = true;
                out.vui.colourPrimaries = static_cast<std::uint8_t>(primaries);
                out.vui.transferCharacteristics = static_cast<std::uint8_t>(transfer);
                out.vui.matrixCoefficients = static_cast<std::uint8_t>(matrix);
            }
        }
    }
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

ParsedBitstreamColorMetadata
parseBitstreamColorMetadata(core::VideoCodec codec, std::span<const std::byte> bitstream) noexcept {
    ParsedBitstreamColorMetadata result{};
    if (codec == core::VideoCodec::Av1 || bitstream.size() < 4U) {
        return result;
    }

    std::array<std::uint8_t, kMaxRbspStackBytes> rbsp{};
    std::size_t pos = 0U;
    while (pos < bitstream.size()) {
        std::size_t nalHeaderPos = 0U;
        const std::size_t startCodePos = findStartCode(bitstream, pos, nalHeaderPos);
        if (startCodePos >= bitstream.size() || nalHeaderPos >= bitstream.size()) {
            break;
        }

        std::size_t nextHeaderPos = 0U;
        const std::size_t nalEnd = findStartCode(bitstream, nalHeaderPos + 1U, nextHeaderPos);

        const auto hdrByte = static_cast<std::uint8_t>(bitstream[nalHeaderPos]);
        if (codec == core::VideoCodec::H264) {
            const std::uint8_t nalType = hdrByte & 0x1FU;
            const std::size_t payloadStart = nalHeaderPos + 1U;
            if ((nalType == 7U || nalType == 6U) && payloadStart < nalEnd) {
                const std::size_t rbspLen =
                    extractRbsp(bitstream.subspan(payloadStart, nalEnd - payloadStart), rbsp);
                if (nalType == 7U) {
                    parseH264SpsRbsp(rbsp.data(), rbspLen, result);
                } else {
                    parseSeiRbsp(rbsp.data(), rbspLen, result);
                }
            }
        } else if (codec == core::VideoCodec::Hevc) {
            const std::uint8_t nalType = (hdrByte >> 1U) & 0x3FU;
            const std::size_t payloadStart = nalHeaderPos + 2U;
            if ((nalType == 33U || nalType == 39U || nalType == 40U) && payloadStart < nalEnd) {
                const std::size_t rbspLen =
                    extractRbsp(bitstream.subspan(payloadStart, nalEnd - payloadStart), rbsp);
                if (nalType == 33U) {
                    parseHevcSpsRbsp(rbsp.data(), rbspLen, result);
                } else {
                    parseSeiRbsp(rbsp.data(), rbspLen, result);
                }
            }
        }

        pos = nalEnd;
    }

    return result;
}

core::ColorSpaceInfo applyParsedBitstreamColorMetadata(const ParsedBitstreamColorMetadata& parsed,
                                                       const core::ColorSpaceInfo& base) noexcept {
    core::ColorSpaceInfo merged = base;
    if (parsed.chroma.has_value()) {
        merged.chroma = *parsed.chroma;
    }
    if (parsed.bitDepth.has_value()) {
        merged.bitDepth = *parsed.bitDepth;
    }
    if (parsed.hasFullRangeFlag) {
        merged.range = parsed.vui.fullRange ? core::ColorRange::Full : core::ColorRange::Limited;
    }
    if (parsed.hasVuiColor) {
        switch (parsed.vui.colourPrimaries) {
        case 1U:
            merged.primaries = core::ColorPrimaries::Bt709;
            break;
        case 9U:
            merged.primaries = core::ColorPrimaries::Bt2020;
            break;
        case 12U:
            merged.primaries = core::ColorPrimaries::DisplayP3;
            break;
        default:
            break;
        }
        switch (parsed.vui.transferCharacteristics) {
        case 1U:
            merged.transfer = core::TransferFunction::Bt709;
            break;
        case 8U:
            merged.transfer = core::TransferFunction::Linear;
            break;
        case 13U:
            merged.transfer = core::TransferFunction::Srgb;
            break;
        case 16U:
            merged.transfer = core::TransferFunction::PqSt2084;
            merged.hdr.enabled = true;
            break;
        case 18U:
            merged.transfer = core::TransferFunction::Hlg;
            merged.hdr.enabled = true;
            break;
        default:
            break;
        }
    }
    if (parsed.hasMasteringDisplay) {
        merged.hdr.enabled = true;
        merged.hdr.minLuminanceNits = parsed.hdr.minLuminanceNits;
        merged.hdr.maxLuminanceNits = parsed.hdr.maxLuminanceNits;
    }
    if (parsed.hasContentLightLevel) {
        merged.hdr.enabled = true;
        merged.hdr.maxContentLightLevel = parsed.hdr.maxContentLightLevel;
        merged.hdr.maxFrameAverageLightLevel = parsed.hdr.maxFrameAverageLightLevel;
    }
    return merged;
}

} // namespace remoteplay::media
