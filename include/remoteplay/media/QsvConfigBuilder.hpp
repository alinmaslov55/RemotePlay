#pragma once

#if defined(_WIN32)

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <vpl/mfx.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::media {

/// Pure, self-contained bundle of Intel oneVPL 2.x encode parameters and extension buffers
/// configured for strict zero-copy D3D11 low-delay streaming (AsyncDepth=1, GopRefDist=1).
struct QsvEncodeParamBundle {
    mfxVideoParam params{};
    mfxExtCodingOption co1{};
    mfxExtCodingOption2 co2{};
    mfxExtCodingOption3 co3{};
    mfxExtVideoSignalInfo vsi{};
    mfxExtMasteringDisplayColourVolume mdcv{};
    mfxExtContentLightLevelInfo clli{};
    mfxExtAV1BitstreamParam av1Bs{};
    std::array<mfxExtBuffer*, 8> extPointers{};
    mfxU16 extCount{0};

    /// Rebuilds `extPointers` against `this` and binds `params.ExtParam`, safe after copies/moves.
    void rebindExtPointers() noexcept {
        extCount = 0U;
        auto attachIfActive = [&](mfxExtBuffer& hdr) noexcept {
            if (hdr.BufferId != 0U && extCount < extPointers.size()) {
                extPointers[extCount++] = &hdr;
            }
        };
        attachIfActive(co1.Header);
        attachIfActive(co2.Header);
        attachIfActive(co3.Header);
        attachIfActive(av1Bs.Header);
        attachIfActive(vsi.Header);
        attachIfActive(mdcv.Header);
        attachIfActive(clli.Header);

        params.ExtParam = (extCount > 0U) ? extPointers.data() : nullptr;
        params.NumExtParam = extCount;
    }
};

/// Rounds up `v` to the next 16-pixel macroblock/CTU boundary required by oneVPL surfaces.
[[nodiscard]] constexpr mfxU16 qsvAlign16(std::uint32_t v) noexcept {
    return static_cast<mfxU16>((v + 15U) & ~15U);
}

/// Maps a RemotePlay PixelFormat to its exact Intel oneVPL FourCC, ChromaFormat, bit depth, and
/// MSB-shift flag. Returns 0 if the PixelFormat is not directly consumable by oneVPL D3D11.
struct QsvSurfaceFormatInfo {
    mfxU32 fourcc{0};
    mfxU16 chromaFormat{MFX_CHROMAFORMAT_YUV420};
    mfxU16 bitDepth{8};
    mfxU16 shift{0};
};

[[nodiscard]] constexpr QsvSurfaceFormatInfo mapPixelFormatToQsv(core::PixelFormat fmt) noexcept {
    switch (fmt) {
    case core::PixelFormat::Nv12:
        return {MFX_FOURCC_NV12, MFX_CHROMAFORMAT_YUV420, 8U, 0U};
    case core::PixelFormat::P010:
        return {MFX_FOURCC_P010, MFX_CHROMAFORMAT_YUV420, 10U, 1U};
    case core::PixelFormat::Ayuv:
        return {MFX_FOURCC_AYUV, MFX_CHROMAFORMAT_YUV444, 8U, 0U};
    case core::PixelFormat::Y410:
        return {MFX_FOURCC_Y410, MFX_CHROMAFORMAT_YUV444, 10U, 0U};
    case core::PixelFormat::Bgra8:
        return {MFX_FOURCC_RGB4, MFX_CHROMAFORMAT_YUV444, 8U, 0U};
    case core::PixelFormat::Rgb10A2:
        return {MFX_FOURCC_A2RGB10, MFX_CHROMAFORMAT_YUV444, 10U, 0U};
    default:
        return {};
    }
}

/// Returns the default oneVPL surface PixelFormat matching a VideoProfile when no explicit
/// surface override has been received yet.
[[nodiscard]] constexpr core::PixelFormat
defaultQsvPixelFormatForProfile(const core::VideoProfile& profile) noexcept {
    const bool is444 = (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444);
    const bool is10Bit = (profile.colorSpace.bitDepth >= 10U);
    if (is444) {
        return is10Bit ? core::PixelFormat::Y410 : core::PixelFormat::Ayuv;
    }
    return is10Bit ? core::PixelFormat::P010 : core::PixelFormat::Nv12;
}

/// Maps a RemotePlay VideoCodec to the corresponding Intel oneVPL CodecId FourCC.
[[nodiscard]] constexpr mfxU32 mapCodecToQsvId(core::VideoCodec codec) noexcept {
    switch (codec) {
    case core::VideoCodec::H264:
        return MFX_CODEC_AVC;
    case core::VideoCodec::Hevc:
        return MFX_CODEC_HEVC;
    case core::VideoCodec::Av1:
        return MFX_CODEC_AV1;
    }
    return MFX_CODEC_HEVC;
}

/// Validates a VideoProfile against probed Intel QuickSync / oneVPL adapter capabilities.
[[nodiscard]] inline core::Status validateQsvProfile(const core::VideoProfile& profile,
                                                     const EncoderCapabilities& caps) {
    if (profile.width == 0U || profile.height == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "QSV encode dimensions must be non-zero");
    }
    if (profile.bitrateKbps == 0U && profile.constQp == 0U) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "Intel QuickSync / oneVPL does not support QP=0 bit-exact lossless");
    }
    const auto& cc = caps.forCodec(profile.codec);
    if (!cc.supported) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "Requested codec is not supported by this Intel QSV hardware");
    }
    if (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444 && !cc.supports444) {
        return core::makeError(
            core::ErrorCode::Unsupported,
            "YUV 4:4:4 encode is not supported for this codec on this Intel GPU");
    }
    if (profile.colorSpace.bitDepth >= 10U && !cc.supports10Bit) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "10-bit encode is not supported for this codec on this Intel GPU");
    }
    if (profile.width > cc.maxWidth || profile.height > cc.maxHeight) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "Requested resolution exceeds Intel QSV hardware max dimensions");
    }
    return {};
}

/// Builds a complete low-delay oneVPL encode parameter bundle (`AsyncDepth=1`, `GopRefDist=1`,
/// `MFX_IOPATTERN_IN_VIDEO_MEMORY`, VDENC LowPower, H.273 VUI, and HDR10 MDCV/CLLI).
[[nodiscard]] inline core::Result<QsvEncodeParamBundle>
buildQsvEncodeParams(const core::VideoProfile& profile, core::PixelFormat inputFormat,
                     bool useLowPowerVdenc = true) {
    const QsvSurfaceFormatInfo fmt = mapPixelFormatToQsv(inputFormat);
    if (fmt.fourcc == 0U) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "Unsupported PixelFormat for Intel oneVPL D3D11 zero-copy input");
    }

    QsvEncodeParamBundle b{};
    auto& p = b.params;
    auto& mfx = p.mfx;

    p.AsyncDepth = 1U;
    p.IOPattern = MFX_IOPATTERN_IN_VIDEO_MEMORY;

    mfx.CodecId = mapCodecToQsvId(profile.codec);
    mfx.TargetUsage = MFX_TARGETUSAGE_BEST_SPEED;
    mfx.GopPicSize = 0U; // Infinite GOP; on-demand IDR via mfxEncodeCtrl
    mfx.GopRefDist = 1U; // Strict IPP, zero B-frames, zero display reordering
    mfx.NumRefFrame = 1U;
    mfx.IdrInterval = 0U;
    mfx.LowPower =
        static_cast<mfxU16>(useLowPowerVdenc ? MFX_CODINGOPTION_ON : MFX_CODINGOPTION_OFF);

    const bool is444 = (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444);
    const bool is10Bit = (profile.colorSpace.bitDepth >= 10U);

    if (profile.codec == core::VideoCodec::H264) {
        mfx.CodecProfile = MFX_PROFILE_AVC_HIGH;
    } else if (profile.codec == core::VideoCodec::Hevc) {
        if (is444) {
            mfx.CodecProfile = MFX_PROFILE_HEVC_REXT;
        } else if (is10Bit) {
            mfx.CodecProfile = MFX_PROFILE_HEVC_MAIN10;
        } else {
            mfx.CodecProfile = MFX_PROFILE_HEVC_MAIN;
        }
    } else {
        mfx.CodecProfile = MFX_PROFILE_AV1_MAIN;
    }

    const mfxU32 fpsNum = std::max<mfxU32>(1U, profile.refreshRateNumerator);
    const mfxU32 fpsDen = std::max<mfxU32>(1U, profile.refreshRateDenominator);
    const double fps = std::max(1.0, static_cast<double>(fpsNum) / static_cast<double>(fpsDen));

    mfx.FrameInfo.FourCC = fmt.fourcc;
    mfx.FrameInfo.ChromaFormat = is444 ? MFX_CHROMAFORMAT_YUV444 : fmt.chromaFormat;
    mfx.FrameInfo.BitDepthLuma = fmt.bitDepth;
    mfx.FrameInfo.BitDepthChroma = fmt.bitDepth;
    mfx.FrameInfo.Shift = fmt.shift;
    mfx.FrameInfo.PicStruct = MFX_PICSTRUCT_PROGRESSIVE;
    mfx.FrameInfo.CropX = 0U;
    mfx.FrameInfo.CropY = 0U;
    mfx.FrameInfo.CropW = static_cast<mfxU16>(profile.width);
    mfx.FrameInfo.CropH = static_cast<mfxU16>(profile.height);
    mfx.FrameInfo.Width = qsvAlign16(profile.width);
    mfx.FrameInfo.Height = qsvAlign16(profile.height);
    mfx.FrameInfo.FrameRateExtN = fpsNum;
    mfx.FrameInfo.FrameRateExtD = fpsDen;

    if (profile.bitrateKbps == 0U) {
        const mfxU16 qp = static_cast<mfxU16>(std::clamp<std::uint32_t>(profile.constQp, 12U, 32U));
        mfx.RateControlMethod = MFX_RATECONTROL_CQP;
        mfx.QPI = qp;
        mfx.QPP = qp;
        mfx.QPB = qp;
    } else {
        const mfxU32 targetKbps = std::max<mfxU32>(1000U, profile.bitrateKbps);
        const mfxU32 maxKbps = static_cast<mfxU32>(static_cast<double>(targetKbps) * 1.25);
        // Handle bitrates above 65 Mbps cleanly using BRCParamMultiplier.
        mfxU16 multiplier = 1U;
        if (maxKbps > 65000U) {
            multiplier = static_cast<mfxU16>((maxKbps + 64999U) / 65000U);
        }
        mfx.RateControlMethod = MFX_RATECONTROL_VBR;
        mfx.BRCParamMultiplier = multiplier;
        mfx.TargetKbps = static_cast<mfxU16>(targetKbps / multiplier);
        mfx.MaxKbps = static_cast<mfxU16>(maxKbps / multiplier);
        const double vbvKB = std::max(64.0, (static_cast<double>(targetKbps) / (8.0 * fps)) * 2.0);
        mfx.BufferSizeInKB =
            static_cast<mfxU16>(std::min<double>(65000.0, vbvKB / static_cast<double>(multiplier)));
        mfx.InitialDelayInKB = static_cast<mfxU16>(mfx.BufferSizeInKB / 2U);
    }

    auto attachExt = [&](mfxExtBuffer* hdr) noexcept {
        if (b.extCount < b.extPointers.size()) {
            b.extPointers[b.extCount++] = hdr;
        }
    };

    // H.264 / HEVC low-delay coding options
    if (profile.codec == core::VideoCodec::H264 || profile.codec == core::VideoCodec::Hevc) {
        b.co1.Header.BufferId = MFX_EXTBUFF_CODING_OPTION;
        b.co1.Header.BufferSz = sizeof(b.co1);
        b.co1.MaxDecFrameBuffering = 1U;
        b.co1.NalHrdConformance = MFX_CODINGOPTION_OFF;
        b.co1.VuiNalHrdParameters = MFX_CODINGOPTION_OFF;
        attachExt(&b.co1.Header);

        b.co2.Header.BufferId = MFX_EXTBUFF_CODING_OPTION2;
        b.co2.Header.BufferSz = sizeof(b.co2);
        b.co2.LookAheadDepth = 0U;
        b.co2.BRefType = MFX_B_REF_OFF;
        b.co2.RepeatPPS = MFX_CODINGOPTION_ON;
        if (profile.intraRefreshEnabled) {
            b.co2.IntRefType = MFX_REFRESH_HORIZONTAL;
            b.co2.IntRefCycleSize = 6U;
        }
        attachExt(&b.co2.Header);

        b.co3.Header.BufferId = MFX_EXTBUFF_CODING_OPTION3;
        b.co3.Header.BufferSz = sizeof(b.co3);
        b.co3.GPB = MFX_CODINGOPTION_OFF;
        b.co3.ScenarioInfo = MFX_SCENARIO_GAME_STREAMING;
        if (profile.codec == core::VideoCodec::Hevc && is444) {
            b.co3.TargetChromaFormatPlus1 = MFX_CHROMAFORMAT_YUV444 + 1U;
            b.co3.TargetBitDepthLuma = is10Bit ? 10U : 8U;
            b.co3.TargetBitDepthChroma = is10Bit ? 10U : 8U;
        }
        attachExt(&b.co3.Header);
    } else {
        // AV1 raw OBU output (disable IVF container wrapper for RTP packetization)
        b.av1Bs.Header.BufferId = MFX_EXTBUFF_AV1_BITSTREAM_PARAM;
        b.av1Bs.Header.BufferSz = sizeof(b.av1Bs);
        b.av1Bs.WriteIVFHeaders = MFX_CODINGOPTION_OFF;
        attachExt(&b.av1Bs.Header);
    }

    // H.273 VUI color metadata
    const H273ColorInfo h273 = toH273ColorInfo(profile.colorSpace);
    b.vsi.Header.BufferId = MFX_EXTBUFF_VIDEO_SIGNAL_INFO;
    b.vsi.Header.BufferSz = sizeof(b.vsi);
    b.vsi.VideoFormat = 5U; // Unspecified
    b.vsi.VideoFullRange = h273.fullRange ? 1U : 0U;
    b.vsi.ColourDescriptionPresent = 1U;
    b.vsi.ColourPrimaries = h273.colourPrimaries;
    b.vsi.TransferCharacteristics = h273.transferCharacteristics;
    b.vsi.MatrixCoefficients = h273.matrixCoefficients;
    attachExt(&b.vsi.Header);

    // HDR10 static mastering display & content light level metadata (HEVC & AV1)
    if (profile.colorSpace.hdr.enabled &&
        (profile.codec == core::VideoCodec::Hevc || profile.codec == core::VideoCodec::Av1)) {
        b.mdcv.Header.BufferId = MFX_EXTBUFF_MASTERING_DISPLAY_COLOUR_VOLUME;
        b.mdcv.Header.BufferSz = sizeof(b.mdcv);
        b.mdcv.InsertPayloadToggle = MFX_PAYLOAD_IDR;
        // BT.2020 D65 primaries in 0.00002 units (G, B, R order per H.265 / oneVPL spec)
        b.mdcv.DisplayPrimariesX[0] = 8500U;
        b.mdcv.DisplayPrimariesY[0] = 39850U;
        b.mdcv.DisplayPrimariesX[1] = 6550U;
        b.mdcv.DisplayPrimariesY[1] = 2300U;
        b.mdcv.DisplayPrimariesX[2] = 35400U;
        b.mdcv.DisplayPrimariesY[2] = 14600U;
        b.mdcv.WhitePointX = 15635U;
        b.mdcv.WhitePointY = 16450U;
        // oneVPL MDCV: Max in 0.0001 cd/m^2 units (10000x) per ITU-T H.265 Annex D.3.28 / MFX
        // Wait: per mfxstructures.h line 3272:
        // "MaxDisplayMasteringLuminance is in units of 1 candela per square meter.
        //  MinDisplayMasteringLuminance is in units of 0.0001 candela per square meter."
        b.mdcv.MaxDisplayMasteringLuminance = static_cast<mfxU32>(
            std::lround(std::clamp(profile.colorSpace.hdr.maxLuminanceNits, 1.0F, 10000.0F)));
        b.mdcv.MinDisplayMasteringLuminance = static_cast<mfxU32>(std::lround(
            std::clamp(profile.colorSpace.hdr.minLuminanceNits, 0.0001F, 10.0F) * 10000.0F));
        attachExt(&b.mdcv.Header);

        b.clli.Header.BufferId = MFX_EXTBUFF_CONTENT_LIGHT_LEVEL_INFO;
        b.clli.Header.BufferSz = sizeof(b.clli);
        b.clli.InsertPayloadToggle = MFX_PAYLOAD_IDR;
        b.clli.MaxContentLightLevel = profile.colorSpace.hdr.maxContentLightLevel;
        b.clli.MaxPicAverageLightLevel = profile.colorSpace.hdr.maxFrameAverageLightLevel;
        attachExt(&b.clli.Header);
    }

    b.rebindExtPointers();
    return b;
}

} // namespace remoteplay::media

#endif // defined(_WIN32)
