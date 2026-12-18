#include "remoteplay/media/FidelityProfiles.hpp"

#include <algorithm>
#include <optional>

namespace remoteplay::media {

namespace {

[[nodiscard]] std::optional<ResolvedEncoderProfile>
tryBuildBitExactLossless(const DisplayOutputInfo& display, const EncoderCapabilities& caps) {
    // Prefer HEVC 4:4:4 lossless, then H.264 Hi444PP lossless
    std::optional<core::VideoCodec> chosenCodec;
    if (caps.hevc.supported && caps.hevc.supportsBitExactLossless && caps.hevc.supports444) {
        chosenCodec = core::VideoCodec::Hevc;
    } else if (caps.h264.supported && caps.h264.supportsBitExactLossless && caps.h264.supports444) {
        chosenCodec = core::VideoCodec::H264;
    }

    if (!chosenCodec.has_value()) {
        return std::nullopt;
    }

    const auto& codecCaps = caps.forCodec(*chosenCodec);
    ResolvedEncoderProfile out{};
    out.activePreset = FidelityPreset::BitExactLossless;

    out.videoProfile.width = display.width > 0U ? display.width : 1920U;
    out.videoProfile.height = display.height > 0U ? display.height : 1080U;
    out.videoProfile.refreshRateNumerator = std::min(caps.maxFps > 0U ? caps.maxFps : 60U, 240U);
    out.videoProfile.refreshRateDenominator = 1U;
    out.videoProfile.codec = *chosenCodec;
    out.videoProfile.colorSpace = display.colorSpace;
    out.videoProfile.colorSpace.chroma = core::ChromaSubsampling::Yuv444;
    out.videoProfile.colorSpace.range = core::ColorRange::Full;
    out.videoProfile.colorSpace.bitDepth =
        (display.colorSpace.hdr.enabled && codecCaps.supports10Bit) ? 10U : 8U;
    out.videoProfile.bitrateKbps = 0U; // CQP lossless
    out.videoProfile.constQp = 0U;     // Bit-exact QP=0
    out.videoProfile.intraRefreshEnabled = false;
    out.videoProfile.fecPercent = 10U;

    out.colorProcessConfig.outputWidth = 0U; // Native 1:1
    out.colorProcessConfig.outputHeight = 0U;
    out.colorProcessConfig.outputColorSpace = out.videoProfile.colorSpace;
    out.colorProcessConfig.scalingFilter = ScalingFilter::None;

    if (codecCaps.supportsDirectBgraInput) {
        out.colorProcessConfig.allowDirectNvencBypass = true;
        out.colorProcessConfig.outputFormat = (out.videoProfile.colorSpace.bitDepth >= 10U)
                                                  ? core::PixelFormat::Rgb10A2
                                                  : core::PixelFormat::Bgra8;
    } else {
        out.colorProcessConfig.allowDirectNvencBypass = false;
        out.colorProcessConfig.outputFormat = (out.videoProfile.colorSpace.bitDepth >= 10U)
                                                  ? core::PixelFormat::Yuv444P10
                                                  : core::PixelFormat::Yuv444P8;
    }

    return out;
}

[[nodiscard]] std::optional<ResolvedEncoderProfile>
tryBuildVisuallyLossless444(const DisplayOutputInfo& display, const EncoderCapabilities& caps) {
    // Prefer 10-bit 4:4:4 AV1 -> 10-bit 4:4:4 HEVC -> 8-bit 4:4:4 HEVC -> 8-bit 4:4:4 H.264
    std::optional<core::VideoCodec> chosenCodec;
    std::uint8_t bitDepth = 8U;

    if (caps.av1.supported && caps.av1.supports444 && caps.av1.supports10Bit) {
        chosenCodec = core::VideoCodec::Av1;
        bitDepth = 10U;
    } else if (caps.hevc.supported && caps.hevc.supports444 && caps.hevc.supports10Bit) {
        chosenCodec = core::VideoCodec::Hevc;
        bitDepth = 10U;
    } else if (caps.hevc.supported && caps.hevc.supports444) {
        chosenCodec = core::VideoCodec::Hevc;
        bitDepth = 8U;
    } else if (caps.h264.supported && caps.h264.supports444) {
        chosenCodec = core::VideoCodec::H264;
        bitDepth = 8U;
    }

    if (!chosenCodec.has_value()) {
        return std::nullopt;
    }

    const auto& codecCaps = caps.forCodec(*chosenCodec);
    ResolvedEncoderProfile out{};
    out.activePreset = FidelityPreset::VisuallyLossless_444_10bit;

    out.videoProfile.width = display.width > 0U ? display.width : 1920U;
    out.videoProfile.height = display.height > 0U ? display.height : 1080U;
    out.videoProfile.refreshRateNumerator = std::min(caps.maxFps > 0U ? caps.maxFps : 60U, 240U);
    out.videoProfile.refreshRateDenominator = 1U;
    out.videoProfile.codec = *chosenCodec;
    out.videoProfile.colorSpace = display.colorSpace;
    out.videoProfile.colorSpace.chroma = core::ChromaSubsampling::Yuv444;
    out.videoProfile.colorSpace.range = core::ColorRange::Full;
    out.videoProfile.colorSpace.bitDepth = bitDepth;
    out.videoProfile.bitrateKbps = 0U; // Low-QP CQP visually lossless
    out.videoProfile.constQp = 14U;
    out.videoProfile.intraRefreshEnabled = codecCaps.supportsIntraRefresh;
    out.videoProfile.fecPercent = 10U;

    out.colorProcessConfig.outputWidth = 0U;
    out.colorProcessConfig.outputHeight = 0U;
    out.colorProcessConfig.outputColorSpace = out.videoProfile.colorSpace;
    out.colorProcessConfig.scalingFilter = ScalingFilter::None;

    if (codecCaps.supportsDirectBgraInput) {
        out.colorProcessConfig.allowDirectNvencBypass = true;
        out.colorProcessConfig.outputFormat =
            (bitDepth >= 10U) ? core::PixelFormat::Rgb10A2 : core::PixelFormat::Bgra8;
    } else {
        out.colorProcessConfig.allowDirectNvencBypass = false;
        out.colorProcessConfig.outputFormat =
            (bitDepth >= 10U) ? core::PixelFormat::Y410 : core::PixelFormat::Ayuv;
    }

    return out;
}

[[nodiscard]] std::optional<ResolvedEncoderProfile>
tryBuildConstrainedHighFidelity(const DisplayOutputInfo& display, const EncoderCapabilities& caps,
                                std::uint32_t maxBandwidthKbps) {
    std::optional<core::VideoCodec> chosenCodec;
    if (caps.av1.supported) {
        chosenCodec = core::VideoCodec::Av1;
    } else if (caps.hevc.supported) {
        chosenCodec = core::VideoCodec::Hevc;
    } else if (caps.h264.supported) {
        chosenCodec = core::VideoCodec::H264;
    }

    if (!chosenCodec.has_value()) {
        return std::nullopt;
    }

    const auto& codecCaps = caps.forCodec(*chosenCodec);
    const bool use10Bit = codecCaps.supports10Bit;
    const bool use444 = codecCaps.supports444;

    ResolvedEncoderProfile out{};
    out.activePreset = FidelityPreset::ConstrainedHighFidelity;

    out.videoProfile.width = display.width > 0U ? display.width : 1920U;
    out.videoProfile.height = display.height > 0U ? display.height : 1080U;
    out.videoProfile.refreshRateNumerator = std::min(caps.maxFps > 0U ? caps.maxFps : 60U, 120U);
    out.videoProfile.refreshRateDenominator = 1U;
    out.videoProfile.codec = *chosenCodec;
    out.videoProfile.colorSpace = display.colorSpace;
    out.videoProfile.colorSpace.chroma =
        use444 ? core::ChromaSubsampling::Yuv444 : core::ChromaSubsampling::Yuv420;
    out.videoProfile.colorSpace.range = core::ColorRange::Full;
    out.videoProfile.colorSpace.bitDepth = use10Bit ? 10U : 8U;
    out.videoProfile.bitrateKbps = (maxBandwidthKbps > 0U) ? maxBandwidthKbps : 35000U;
    out.videoProfile.constQp = 0U; // VBR-HQ bounded by bitrateKbps
    out.videoProfile.intraRefreshEnabled = codecCaps.supportsIntraRefresh;
    out.videoProfile.fecPercent = 15U;

    out.colorProcessConfig.outputWidth = 0U;
    out.colorProcessConfig.outputHeight = 0U;
    out.colorProcessConfig.outputColorSpace = out.videoProfile.colorSpace;
    out.colorProcessConfig.scalingFilter = ScalingFilter::None;

    if (use444 && codecCaps.supportsDirectBgraInput) {
        out.colorProcessConfig.allowDirectNvencBypass = true;
        out.colorProcessConfig.outputFormat =
            use10Bit ? core::PixelFormat::Rgb10A2 : core::PixelFormat::Bgra8;
    } else if (use444) {
        out.colorProcessConfig.allowDirectNvencBypass = false;
        out.colorProcessConfig.outputFormat =
            use10Bit ? core::PixelFormat::Yuv444P10 : core::PixelFormat::Yuv444P8;
    } else {
        out.colorProcessConfig.allowDirectNvencBypass = false;
        out.colorProcessConfig.outputFormat =
            use10Bit ? core::PixelFormat::P010 : core::PixelFormat::Nv12;
    }

    return out;
}

} // namespace

std::string_view fidelityPresetName(FidelityPreset preset) noexcept {
    switch (preset) {
    case FidelityPreset::BitExactLossless:
        return "BitExactLossless";
    case FidelityPreset::VisuallyLossless_444_10bit:
        return "VisuallyLossless_444_10bit";
    case FidelityPreset::ConstrainedHighFidelity:
        return "ConstrainedHighFidelity";
    }
    return "Unknown";
}

FidelityPreset fidelityPresetFromQualityTier(core::QualityTier tier) noexcept {
    switch (tier) {
    case core::QualityTier::BitExactLossless:
        return FidelityPreset::BitExactLossless;
    case core::QualityTier::VisuallyLossless:
        return FidelityPreset::VisuallyLossless_444_10bit;
    case core::QualityTier::ConstrainedHighFidelity:
        return FidelityPreset::ConstrainedHighFidelity;
    }
    return FidelityPreset::BitExactLossless;
}

core::QualityTier qualityTierFromFidelityPreset(FidelityPreset preset) noexcept {
    switch (preset) {
    case FidelityPreset::BitExactLossless:
        return core::QualityTier::BitExactLossless;
    case FidelityPreset::VisuallyLossless_444_10bit:
        return core::QualityTier::VisuallyLossless;
    case FidelityPreset::ConstrainedHighFidelity:
        return core::QualityTier::ConstrainedHighFidelity;
    }
    return core::QualityTier::BitExactLossless;
}

core::Result<ResolvedEncoderProfile> resolveVideoProfile(FidelityPreset preferred,
                                                         const DisplayOutputInfo& display,
                                                         const EncoderCapabilities& caps,
                                                         const core::QualityPolicy& policy,
                                                         std::uint32_t maxBandwidthKbps) {
    const auto minPreset = fidelityPresetFromQualityTier(policy.minimumTier);
    const auto minTierOrder = static_cast<std::uint8_t>(minPreset);
    const auto startTierOrder = static_cast<std::uint8_t>(preferred);

    // Try preferred tier first, stepping down ONLY within [preferred .. policy.minimumTier].
    for (std::uint8_t tier = startTierOrder; tier <= minTierOrder; ++tier) {
        const auto candidate = static_cast<FidelityPreset>(tier);
        std::optional<ResolvedEncoderProfile> resolved;

        switch (candidate) {
        case FidelityPreset::BitExactLossless:
            resolved = tryBuildBitExactLossless(display, caps);
            break;
        case FidelityPreset::VisuallyLossless_444_10bit:
            resolved = tryBuildVisuallyLossless444(display, caps);
            break;
        case FidelityPreset::ConstrainedHighFidelity:
            resolved = tryBuildConstrainedHighFidelity(display, caps, maxBandwidthKbps);
            break;
        }

        if (resolved.has_value()) {
            if (candidate != preferred) {
                resolved->degradedFromPreferred = true;
                resolved->degradationReason =
                    "Hardware encoder lacks requirements for " +
                    std::string(fidelityPresetName(preferred)) + "; selected " +
                    std::string(fidelityPresetName(candidate)) + " within minimumTier policy";
            }
            return *resolved;
        }
    }

    return core::makeError(core::ErrorCode::Unsupported,
                           "No hardware encoder profile satisfies minimum QualityPolicy tier (" +
                               std::string(fidelityPresetName(minPreset)) +
                               "); refusing silent quality degradation");
}

} // namespace remoteplay::media
