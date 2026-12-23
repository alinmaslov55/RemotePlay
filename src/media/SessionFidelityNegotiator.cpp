#include "remoteplay/media/SessionFidelityNegotiator.hpp"

#include <algorithm>
#include <optional>
#include <sstream>

namespace remoteplay::media {

namespace {

[[nodiscard]] protocol::CodecCapabilityWire toWire(const CodecCapabilities& c) noexcept {
    return protocol::CodecCapabilityWire{
        .supported = c.supported,
        .supports444 = c.supports444,
        .supports10Bit = c.supports10Bit,
        .supportsBitExactLossless = c.supportsBitExactLossless,
        .supportsDirectBgraInput = c.supportsDirectBgraInput,
        .supportsReferenceInvalidation = c.supportsReferenceInvalidation,
        .supportsIntraRefresh = c.supportsIntraRefresh,
        .maxWidth = c.maxWidth,
        .maxHeight = c.maxHeight,
        .maxFps = c.maxFps,
    };
}

[[nodiscard]] std::string_view codecName(core::VideoCodec c) noexcept {
    switch (c) {
    case core::VideoCodec::H264:
        return "H.264";
    case core::VideoCodec::Hevc:
        return "HEVC";
    case core::VideoCodec::Av1:
        return "AV1";
    }
    return "Unknown";
}

struct IntersectedCodec {
    bool supported{false};
    bool hw444{false};
    bool sw444Allowed{false};
    bool supports10Bit{false};
    bool hwLossless{false};
    bool swLosslessAllowed{false};
    bool directBgraInput{false};
    bool intraRefresh{false};
    bool rpi{false};
    std::uint32_t maxWidth{0U};
    std::uint32_t maxHeight{0U};
    std::uint32_t maxFps{60U};
};

[[nodiscard]] IntersectedCodec intersectCodec(const protocol::CodecCapabilityWire& enc,
                                              bool decSupported, bool decHw444, bool dec10Bit,
                                              bool decHwLossless, std::uint32_t decMaxW,
                                              std::uint32_t decMaxH,
                                              bool allowSwFallback) noexcept {
    IntersectedCodec out{};
    if (!enc.supported) {
        return out;
    }

    const bool canDecode = decSupported || allowSwFallback;
    if (!canDecode) {
        return out;
    }

    out.supported = true;
    out.hw444 = enc.supports444 && decHw444;
    out.sw444Allowed = enc.supports444 && !decHw444 && allowSwFallback;
    out.supports10Bit = enc.supports10Bit && (dec10Bit || allowSwFallback);
    out.hwLossless = enc.supportsBitExactLossless && decHwLossless && out.hw444;
    out.swLosslessAllowed =
        enc.supportsBitExactLossless && !out.hwLossless && allowSwFallback && enc.supports444;
    out.directBgraInput = enc.supportsDirectBgraInput;
    out.intraRefresh = enc.supportsIntraRefresh;
    out.rpi = enc.supportsReferenceInvalidation;

    const std::uint32_t ew = enc.maxWidth > 0U ? enc.maxWidth : 3840U;
    const std::uint32_t eh = enc.maxHeight > 0U ? enc.maxHeight : 2160U;
    const std::uint32_t dw = decMaxW > 0U ? decMaxW : 3840U;
    const std::uint32_t dh = decMaxH > 0U ? decMaxH : 2160U;
    out.maxWidth = std::min(ew, dw);
    out.maxHeight = std::min(eh, dh);
    out.maxFps = enc.maxFps > 0U ? enc.maxFps : 60U;
    return out;
}

struct CandidateSelection {
    FidelityPreset preset{FidelityPreset::BitExactLossless};
    core::VideoCodec codec{core::VideoCodec::Hevc};
    bool is444{true};
    bool is10Bit{false};
    bool isLossless{false};
    bool usesSoftwareDecode{false};
    bool directBgraInput{false};
    bool intraRefresh{false};
    std::uint32_t maxWidth{3840U};
    std::uint32_t maxHeight{2160U};
    std::uint32_t maxFps{60U};
};

[[nodiscard]] std::optional<CandidateSelection>
tryPickBitExactLossless(const IntersectedCodec& h264, const IntersectedCodec& hevc,
                        bool hostWantsHdr10) noexcept {
    // 1. Hardware-accelerated lossless (HEVC RExt 4:4:4 QP=0 -> H.264 Hi444PP QP=0)
    if (hevc.hwLossless) {
        return CandidateSelection{
            .preset = FidelityPreset::BitExactLossless,
            .codec = core::VideoCodec::Hevc,
            .is444 = true,
            .is10Bit = hostWantsHdr10 && hevc.supports10Bit,
            .isLossless = true,
            .usesSoftwareDecode = false,
            .directBgraInput = hevc.directBgraInput,
            .intraRefresh = false,
            .maxWidth = hevc.maxWidth,
            .maxHeight = hevc.maxHeight,
            .maxFps = hevc.maxFps,
        };
    }
    if (h264.hwLossless) {
        return CandidateSelection{
            .preset = FidelityPreset::BitExactLossless,
            .codec = core::VideoCodec::H264,
            .is444 = true,
            .is10Bit = false,
            .isLossless = true,
            .usesSoftwareDecode = false,
            .directBgraInput = h264.directBgraInput,
            .intraRefresh = false,
            .maxWidth = h264.maxWidth,
            .maxHeight = h264.maxHeight,
            .maxFps = h264.maxFps,
        };
    }

    // 2. Explicit opt-in software SIMD lossless decode (never chosen unless user opted in)
    if (hevc.swLosslessAllowed) {
        return CandidateSelection{
            .preset = FidelityPreset::BitExactLossless,
            .codec = core::VideoCodec::Hevc,
            .is444 = true,
            .is10Bit = hostWantsHdr10 && hevc.supports10Bit,
            .isLossless = true,
            .usesSoftwareDecode = true,
            .directBgraInput = hevc.directBgraInput,
            .intraRefresh = false,
            .maxWidth = hevc.maxWidth,
            .maxHeight = hevc.maxHeight,
            .maxFps = hevc.maxFps,
        };
    }
    if (h264.swLosslessAllowed) {
        return CandidateSelection{
            .preset = FidelityPreset::BitExactLossless,
            .codec = core::VideoCodec::H264,
            .is444 = true,
            .is10Bit = false,
            .isLossless = true,
            .usesSoftwareDecode = true,
            .directBgraInput = h264.directBgraInput,
            .intraRefresh = false,
            .maxWidth = h264.maxWidth,
            .maxHeight = h264.maxHeight,
            .maxFps = h264.maxFps,
        };
    }

    return std::nullopt;
}

[[nodiscard]] std::optional<CandidateSelection>
tryPickVisuallyLossless444(const IntersectedCodec& h264, const IntersectedCodec& hevc,
                           const IntersectedCodec& av1) noexcept {
    // Hardware 4:4:4 order: AV1 10-bit 4:4:4 -> HEVC 10-bit 4:4:4 -> HEVC 8-bit 4:4:4 -> H.264
    // 4:4:4
    if (av1.hw444 && av1.supports10Bit) {
        return CandidateSelection{
            .preset = FidelityPreset::VisuallyLossless_444_10bit,
            .codec = core::VideoCodec::Av1,
            .is444 = true,
            .is10Bit = true,
            .isLossless = false,
            .usesSoftwareDecode = false,
            .directBgraInput = av1.directBgraInput,
            .intraRefresh = av1.intraRefresh,
            .maxWidth = av1.maxWidth,
            .maxHeight = av1.maxHeight,
            .maxFps = av1.maxFps,
        };
    }
    if (hevc.hw444 && hevc.supports10Bit) {
        return CandidateSelection{
            .preset = FidelityPreset::VisuallyLossless_444_10bit,
            .codec = core::VideoCodec::Hevc,
            .is444 = true,
            .is10Bit = true,
            .isLossless = false,
            .usesSoftwareDecode = false,
            .directBgraInput = hevc.directBgraInput,
            .intraRefresh = hevc.intraRefresh,
            .maxWidth = hevc.maxWidth,
            .maxHeight = hevc.maxHeight,
            .maxFps = hevc.maxFps,
        };
    }
    if (hevc.hw444) {
        return CandidateSelection{
            .preset = FidelityPreset::VisuallyLossless_444_10bit,
            .codec = core::VideoCodec::Hevc,
            .is444 = true,
            .is10Bit = false,
            .isLossless = false,
            .usesSoftwareDecode = false,
            .directBgraInput = hevc.directBgraInput,
            .intraRefresh = hevc.intraRefresh,
            .maxWidth = hevc.maxWidth,
            .maxHeight = hevc.maxHeight,
            .maxFps = hevc.maxFps,
        };
    }
    if (h264.hw444) {
        return CandidateSelection{
            .preset = FidelityPreset::VisuallyLossless_444_10bit,
            .codec = core::VideoCodec::H264,
            .is444 = true,
            .is10Bit = false,
            .isLossless = false,
            .usesSoftwareDecode = false,
            .directBgraInput = h264.directBgraInput,
            .intraRefresh = h264.intraRefresh,
            .maxWidth = h264.maxWidth,
            .maxHeight = h264.maxHeight,
            .maxFps = h264.maxFps,
        };
    }

    // Explicit opt-in software 4:4:4 fallback
    if (hevc.sw444Allowed) {
        return CandidateSelection{
            .preset = FidelityPreset::VisuallyLossless_444_10bit,
            .codec = core::VideoCodec::Hevc,
            .is444 = true,
            .is10Bit = hevc.supports10Bit,
            .isLossless = false,
            .usesSoftwareDecode = true,
            .directBgraInput = hevc.directBgraInput,
            .intraRefresh = hevc.intraRefresh,
            .maxWidth = hevc.maxWidth,
            .maxHeight = hevc.maxHeight,
            .maxFps = hevc.maxFps,
        };
    }
    if (h264.sw444Allowed) {
        return CandidateSelection{
            .preset = FidelityPreset::VisuallyLossless_444_10bit,
            .codec = core::VideoCodec::H264,
            .is444 = true,
            .is10Bit = false,
            .isLossless = false,
            .usesSoftwareDecode = true,
            .directBgraInput = h264.directBgraInput,
            .intraRefresh = h264.intraRefresh,
            .maxWidth = h264.maxWidth,
            .maxHeight = h264.maxHeight,
            .maxFps = h264.maxFps,
        };
    }

    return std::nullopt;
}

[[nodiscard]] std::optional<CandidateSelection>
tryPickConstrainedHighFidelity(const IntersectedCodec& h264, const IntersectedCodec& hevc,
                               const IntersectedCodec& av1) noexcept {
    // Prefer AV1 10-bit -> HEVC 10-bit -> AV1 8-bit -> HEVC 8-bit -> H.264 8-bit
    // Retaining 4:4:4 automatically whenever hardware supports it on both peers.
    const auto makeSel = [](core::VideoCodec codec, const IntersectedCodec& c,
                            bool use10Bit) noexcept {
        return CandidateSelection{
            .preset = FidelityPreset::ConstrainedHighFidelity,
            .codec = codec,
            .is444 = c.hw444,
            .is10Bit = use10Bit,
            .isLossless = false,
            .usesSoftwareDecode = false,
            .directBgraInput = c.directBgraInput,
            .intraRefresh = c.intraRefresh,
            .maxWidth = c.maxWidth,
            .maxHeight = c.maxHeight,
            .maxFps = c.maxFps,
        };
    };

    if (av1.supported && av1.supports10Bit) {
        return makeSel(core::VideoCodec::Av1, av1, true);
    }
    if (hevc.supported && hevc.supports10Bit) {
        return makeSel(core::VideoCodec::Hevc, hevc, true);
    }
    if (av1.supported) {
        return makeSel(core::VideoCodec::Av1, av1, false);
    }
    if (hevc.supported) {
        return makeSel(core::VideoCodec::Hevc, hevc, false);
    }
    if (h264.supported) {
        return makeSel(core::VideoCodec::H264, h264, false);
    }
    return std::nullopt;
}

[[nodiscard]] std::string
diagnoseMissingCapability(const protocol::HostCapabilitiesOffer& host,
                          const protocol::GuestCapabilitiesResponse& guest,
                          FidelityPreset missedTier) {
    const bool hostHasLossless =
        (host.hevc.supported && host.hevc.supportsBitExactLossless && host.hevc.supports444) ||
        (host.h264.supported && host.h264.supportsBitExactLossless && host.h264.supports444);
    const bool hostHas444 = (host.av1.supported && host.av1.supports444) ||
                            (host.hevc.supported && host.hevc.supports444) ||
                            (host.h264.supported && host.h264.supports444);
    const bool guestHasHw444 =
        guest.supportsAv1_444 || guest.supportsHevc_444 || guest.supportsH264_444;

    if (missedTier == FidelityPreset::BitExactLossless) {
        if (!hostHasLossless) {
            return "Host GPU encoder lacks hardware 4:4:4 Bit-Exact Lossless (QP=0)";
        }
        if (!guest.supportsBitExactLossless || !guestHasHw444) {
            return "Guest GPU decoder lacks hardware 4:4:4 Bit-Exact Lossless decode";
        }
        return "Host and Guest do not share a common hardware 4:4:4 Lossless codec";
    }
    if (missedTier == FidelityPreset::VisuallyLossless_444_10bit) {
        if (!hostHas444) {
            return "Host GPU encoder lacks hardware YUV 4:4:4 support";
        }
        if (!guestHasHw444) {
            return "Guest GPU decoder lacks hardware YUV 4:4:4 decode";
        }
        return "Host and Guest do not share a common hardware YUV 4:4:4 codec";
    }
    return "Host and Guest share no common hardware video codec (H.264/HEVC/AV1)";
}

[[nodiscard]] core::AudioProfile negotiateAudio(const protocol::AudioCapabilityWire& hostAudio,
                                                const protocol::AudioCapabilityWire& guestAudio,
                                                bool preferLosslessAudio,
                                                FidelityPreset activePreset,
                                                std::uint32_t maxBandwidthKbps) noexcept {
    core::AudioProfile out{};
    const std::uint8_t channels =
        std::max<std::uint8_t>(1U, std::min(hostAudio.maxChannels, guestAudio.maxChannels));
    const std::uint32_t sampleRate =
        std::min(hostAudio.maxSampleRateHz > 0U ? hostAudio.maxSampleRateHz : 48000U,
                 guestAudio.maxSampleRateHz > 0U ? guestAudio.maxSampleRateHz : 48000U);

    out.channels = channels;
    out.sampleRateHz = sampleRate >= 48000U ? 48000U : sampleRate;
    out.frameDurationUs = 2500U;

    const bool canRawPcm = hostAudio.supportsRawPcm && guestAudio.supportsRawPcm;
    const bool canOpus = hostAudio.supportsOpus && guestAudio.supportsOpus;
    const bool wanConstrained = (maxBandwidthKbps > 0U && maxBandwidthKbps < 10000U) ||
                                (activePreset == FidelityPreset::ConstrainedHighFidelity);

    if (preferLosslessAudio && canRawPcm && !wanConstrained) {
        out.codec = core::AudioCodec::RawPcm;
        out.sampleFormat = (hostAudio.supports24Bit && guestAudio.supports24Bit)
                               ? core::AudioSampleFormat::Int24Packed
                               : core::AudioSampleFormat::Int16;
        out.bitrateKbps = 0U;
        return out;
    }

    if (canOpus) {
        out.codec = core::AudioCodec::Opus;
        out.sampleFormat = core::AudioSampleFormat::Float32;
        if (maxBandwidthKbps > 0U && maxBandwidthKbps <= 3000U) {
            out.bitrateKbps = 256U;
        } else if (wanConstrained) {
            out.bitrateKbps = 320U;
        } else {
            out.bitrateKbps = 512U;
        }
        return out;
    }

    // Fallback to RawPcm if Opus is unavailable on either side
    out.codec = core::AudioCodec::RawPcm;
    out.sampleFormat = core::AudioSampleFormat::Int16;
    out.bitrateKbps = 0U;
    return out;
}

} // namespace

protocol::HostCapabilitiesOffer
buildHostCapabilitiesOffer(const core::SessionId& sessionId, const core::DeviceId& hostDeviceId,
                           const DisplayOutputInfo& display, const EncoderCapabilities& encoderCaps,
                           const protocol::AudioCapabilityWire& audioCaps,
                           const core::QualityPolicy& policy, std::uint32_t maxBandwidthKbps) {
    protocol::HostCapabilitiesOffer offer{};
    offer.sessionId = sessionId;
    offer.hostDeviceId = hostDeviceId;
    offer.displayWidth = display.width > 0U ? display.width : 1920U;
    offer.displayHeight = display.height > 0U ? display.height : 1080U;
    offer.refreshRateNumerator = std::min(encoderCaps.maxFps > 0U ? encoderCaps.maxFps : 60U, 240U);
    offer.refreshRateDenominator = 1U;
    offer.displayColorSpace = display.colorSpace;
    offer.h264 = toWire(encoderCaps.h264);
    offer.hevc = toWire(encoderCaps.hevc);
    offer.av1 = toWire(encoderCaps.av1);
    offer.audio = audioCaps;
    offer.policy = policy;
    offer.maxBandwidthKbps = maxBandwidthKbps;
    return offer;
}

protocol::GuestCapabilitiesResponse buildGuestCapabilitiesResponse(
    const core::SessionId& sessionId, const core::DeviceId& guestDeviceId,
    const DisplayOutputInfo& guestDisplay, const DecoderCapabilities& decoderCaps,
    const protocol::AudioCapabilityWire& audioCaps, const core::QualityPolicy& policy) {
    protocol::GuestCapabilitiesResponse resp{};
    resp.sessionId = sessionId;
    resp.guestDeviceId = guestDeviceId;
    resp.displayWidth = guestDisplay.width > 0U ? guestDisplay.width : 1920U;
    resp.displayHeight = guestDisplay.height > 0U ? guestDisplay.height : 1080U;
    resp.refreshRateNumerator = 60U;
    resp.refreshRateDenominator = 1U;
    resp.displaySupportsHdr10 = guestDisplay.colorSpace.hdr.enabled;
    resp.displaySupports10Bit =
        guestDisplay.colorSpace.bitDepth >= 10U || resp.displaySupportsHdr10;
    resp.displaySupportsVrrTearing = policy.allowTearingVrr;
    resp.supportsH264 = decoderCaps.supportsH264;
    resp.supportsHevc = decoderCaps.supportsHevc;
    resp.supportsAv1 = decoderCaps.supportsAv1;
    resp.supportsH264_444 = decoderCaps.supportsH264_444;
    resp.supportsHevc_444 = decoderCaps.supportsHevc_444;
    resp.supportsAv1_444 = decoderCaps.supportsAv1_444;
    resp.supports10Bit = decoderCaps.supports10Bit;
    resp.supportsBitExactLossless = decoderCaps.supportsBitExactLossless;
    resp.allowSoftwareFallback = policy.allowSoftwareFallback;
    resp.maxDecodeWidth = decoderCaps.maxWidth;
    resp.maxDecodeHeight = decoderCaps.maxHeight;
    resp.audio = audioCaps;
    resp.policy = policy;
    return resp;
}

core::Result<NegotiatedPipelineConfig>
negotiateSessionFidelity(const protocol::HostCapabilitiesOffer& host,
                         const protocol::GuestCapabilitiesResponse& guest) {
    // 1. Combine Host and Guest QualityPolicy conservatively without silent floor violations:
    //    - Effective preferred tier respects whichever peer caps quality lower (larger enum value),
    //      so either Host or Guest can intentionally step down to VisuallyLossless / Constrained
    //      (e.g. mid-session reconfigure or bandwidth budgeting).
    //    - Effective minimumTier enforces the stricter quality floor (smaller enum value) between
    //      both peers so neither side is silently degraded below its configured floor.
    const auto hostPref = fidelityPresetFromQualityTier(host.policy.preferredTier);
    const auto guestPref = fidelityPresetFromQualityTier(guest.policy.preferredTier);
    const auto hostMin = fidelityPresetFromQualityTier(host.policy.minimumTier);
    const auto guestMin = fidelityPresetFromQualityTier(guest.policy.minimumTier);

    const std::uint8_t floorTier =
        std::min(static_cast<std::uint8_t>(hostMin), static_cast<std::uint8_t>(guestMin));
    const std::uint8_t requestedPreferred =
        std::max(static_cast<std::uint8_t>(hostPref), static_cast<std::uint8_t>(guestPref));
    const std::uint8_t startTier = std::min(requestedPreferred, floorTier);
    const auto effectivePreferred = static_cast<FidelityPreset>(startTier);

    const bool allowSw = host.policy.allowSoftwareFallback && guest.policy.allowSoftwareFallback &&
                         guest.allowSoftwareFallback;

    const IntersectedCodec h264 =
        intersectCodec(host.h264, guest.supportsH264, guest.supportsH264_444, guest.supports10Bit,
                       guest.supportsBitExactLossless && guest.supportsH264_444,
                       guest.maxDecodeWidth, guest.maxDecodeHeight, allowSw);
    const IntersectedCodec hevc =
        intersectCodec(host.hevc, guest.supportsHevc, guest.supportsHevc_444, guest.supports10Bit,
                       guest.supportsBitExactLossless && guest.supportsHevc_444,
                       guest.maxDecodeWidth, guest.maxDecodeHeight, allowSw);
    const IntersectedCodec av1 =
        intersectCodec(host.av1, guest.supportsAv1, guest.supportsAv1_444, guest.supports10Bit,
                       false, guest.maxDecodeWidth, guest.maxDecodeHeight, allowSw);

    const bool hostHdr = host.displayColorSpace.hdr.enabled;

    std::optional<CandidateSelection> chosen;
    std::string mismatchNotes;

    for (std::uint8_t t = startTier; t <= floorTier; ++t) {
        const auto candidateTier = static_cast<FidelityPreset>(t);
        switch (candidateTier) {
        case FidelityPreset::BitExactLossless:
            chosen = tryPickBitExactLossless(h264, hevc, hostHdr);
            break;
        case FidelityPreset::VisuallyLossless_444_10bit:
            chosen = tryPickVisuallyLossless444(h264, hevc, av1);
            break;
        case FidelityPreset::ConstrainedHighFidelity:
            chosen = tryPickConstrainedHighFidelity(h264, hevc, av1);
            break;
        }
        if (chosen.has_value()) {
            break;
        }
        if (!mismatchNotes.empty()) {
            mismatchNotes += "; ";
        }
        mismatchNotes += diagnoseMissingCapability(host, guest, candidateTier);
    }

    if (!chosen.has_value()) {
        std::ostringstream oss;
        oss << "Hardware mismatch prevented negotiation within QualityPolicy floor ("
            << fidelityPresetName(static_cast<FidelityPreset>(floorTier)) << "): " << mismatchNotes
            << ". Refusing silent quality degradation.";
        return core::makeError(core::ErrorCode::Unsupported, oss.str());
    }

    NegotiatedPipelineConfig out{};
    out.activePreset = chosen->preset;
    out.softwareDecodeActive = chosen->usesSoftwareDecode;
    out.degradedFromPreferred = (chosen->preset != effectivePreferred);
    out.hardwareMismatchDetected =
        out.degradedFromPreferred || !chosen->is444 || chosen->usesSoftwareDecode;

    // Resolution & Refresh Rate (Native 1:1 unless exceeding hardware codec dimensions)
    const std::uint32_t srcW = host.displayWidth > 0U ? host.displayWidth : 1920U;
    const std::uint32_t srcH = host.displayHeight > 0U ? host.displayHeight : 1080U;
    const std::uint32_t outW = std::min(srcW, chosen->maxWidth);
    const std::uint32_t outH = std::min(srcH, chosen->maxHeight);
    const bool scaledDueToCodecLimit = (outW != srcW || outH != srcH);

    out.videoProfile.width = outW;
    out.videoProfile.height = outH;
    out.videoProfile.refreshRateNumerator =
        std::min(host.refreshRateNumerator > 0U ? host.refreshRateNumerator : 60U, chosen->maxFps);
    out.videoProfile.refreshRateDenominator =
        host.refreshRateDenominator > 0U ? host.refreshRateDenominator : 1U;
    out.videoProfile.codec = chosen->codec;

    // Color Space & HDR10 Passthrough
    const bool enableHdr10 = hostHdr && guest.displaySupportsHdr10 && chosen->is10Bit;
    out.hdr10PassthroughActive = enableHdr10;

    if (enableHdr10) {
        out.videoProfile.colorSpace = host.displayColorSpace;
        out.videoProfile.colorSpace.primaries = core::ColorPrimaries::Bt2020;
        out.videoProfile.colorSpace.transfer = core::TransferFunction::PqSt2084;
        out.videoProfile.colorSpace.bitDepth = 10U;
        out.videoProfile.colorSpace.hdr.enabled = true;
    } else {
        out.videoProfile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        out.videoProfile.colorSpace.bitDepth = chosen->is10Bit ? 10U : 8U;
        out.videoProfile.colorSpace.hdr.enabled = false;
    }
    out.videoProfile.colorSpace.range = core::ColorRange::Full;
    out.videoProfile.colorSpace.chroma =
        chosen->is444 ? core::ChromaSubsampling::Yuv444 : core::ChromaSubsampling::Yuv420;

    // Rate Control & FEC
    if (chosen->preset == FidelityPreset::BitExactLossless) {
        out.videoProfile.bitrateKbps = 0U;
        out.videoProfile.constQp = 0U;
        out.videoProfile.intraRefreshEnabled = false;
        out.videoProfile.fecPercent = 10U;
    } else if (chosen->preset == FidelityPreset::VisuallyLossless_444_10bit) {
        out.videoProfile.bitrateKbps = 0U;
        out.videoProfile.constQp = 14U;
        out.videoProfile.intraRefreshEnabled = chosen->intraRefresh;
        out.videoProfile.fecPercent = 10U;
    } else {
        out.videoProfile.bitrateKbps =
            (host.maxBandwidthKbps > 0U) ? host.maxBandwidthKbps : 50000U;
        out.videoProfile.constQp = 0U;
        out.videoProfile.intraRefreshEnabled = chosen->intraRefresh;
        out.videoProfile.fecPercent = 15U;
    }

    // Host GPU Pre-Processing Config (Direct NVENC BGRA8/RGB10A2 bypass at native 1:1 4:4:4)
    out.hostColorProcessConfig.outputWidth = scaledDueToCodecLimit ? outW : 0U;
    out.hostColorProcessConfig.outputHeight = scaledDueToCodecLimit ? outH : 0U;
    out.hostColorProcessConfig.outputColorSpace = out.videoProfile.colorSpace;
    out.hostColorProcessConfig.scalingFilter =
        scaledDueToCodecLimit ? ScalingFilter::Lanczos3 : ScalingFilter::None;

    if (chosen->is444 && chosen->directBgraInput && !scaledDueToCodecLimit) {
        out.hostColorProcessConfig.allowDirectNvencBypass = true;
        out.hostColorProcessConfig.outputFormat =
            chosen->is10Bit ? core::PixelFormat::Rgb10A2 : core::PixelFormat::Bgra8;
    } else if (chosen->is444) {
        out.hostColorProcessConfig.allowDirectNvencBypass = false;
        out.hostColorProcessConfig.outputFormat =
            chosen->is10Bit ? core::PixelFormat::Y410 : core::PixelFormat::Ayuv;
    } else {
        out.hostColorProcessConfig.allowDirectNvencBypass = false;
        out.hostColorProcessConfig.outputFormat =
            chosen->is10Bit ? core::PixelFormat::P010 : core::PixelFormat::Nv12;
    }

    // Guest Renderer Config
    out.guestRendererConfig.viewportWidth = outW;
    out.guestRendererConfig.viewportHeight = outH;
    out.guestRendererConfig.allowTearingVrr =
        guest.displaySupportsVrrTearing && guest.policy.allowTearingVrr;
    out.guestRendererConfig.requireNative1to1 =
        host.policy.requireNative1to1 && guest.policy.requireNative1to1;
    out.guestRendererConfig.enableHdr10 = enableHdr10;
    out.guestRendererConfig.prefer10BitOutput =
        enableHdr10 || (chosen->is10Bit && guest.displaySupports10Bit);
    out.guestRendererConfig.useFloat16Backbuffer = false;

    // Audio Negotiation
    const bool wantLosslessAudio =
        host.policy.preferLosslessAudio && guest.policy.preferLosslessAudio;
    out.audioProfile = negotiateAudio(host.audio, guest.audio, wantLosslessAudio, out.activePreset,
                                      host.maxBandwidthKbps);

    // Explicit human-readable explanation
    std::ostringstream exp;
    exp << "Selected " << fidelityPresetName(out.activePreset) << " (" << codecName(chosen->codec)
        << " " << (chosen->is10Bit ? "10-bit" : "8-bit") << " "
        << (chosen->is444 ? "4:4:4" : "4:2:0") << ", " << outW << "x" << outH << "@"
        << out.videoProfile.refreshRateNumerator << "Hz"
        << (enableHdr10 ? ", HDR10 PQ BT.2020" : ", SDR BT.709 Full-Range") << ", Audio="
        << (out.audioProfile.codec == core::AudioCodec::RawPcm ? "Lossless Raw PCM" : "Opus")
        << ")";
    if (out.degradedFromPreferred && !mismatchNotes.empty()) {
        exp << ". Hardware mismatch: " << mismatchNotes;
    } else if (!chosen->is444) {
        exp << ". Hardware mismatch: Guest GPU lacks hardware 4:4:4 decode for "
            << codecName(chosen->codec) << "; using 4:2:0 fallback";
    }
    if (chosen->usesSoftwareDecode) {
        exp << ". Warning: opt-in SIMD software decode active on Guest";
    }
    if (hostHdr && !enableHdr10) {
        exp << ". HDR10 disabled because "
            << (!guest.displaySupportsHdr10 ? "Guest display lacks HDR10 support"
                                            : "selected codec lacks 10-bit support");
    }
    if (scaledDueToCodecLimit) {
        exp << ". Scaled from " << srcW << "x" << srcH << " to " << outW << "x" << outH
            << " due to hardware codec dimension limit";
    }
    out.explanation = exp.str();

    return out;
}

protocol::NegotiatedConfigCommit toNegotiatedConfigCommit(const core::SessionId& sessionId,
                                                          std::uint32_t reconfigureEpoch,
                                                          const NegotiatedPipelineConfig& config) {
    return protocol::NegotiatedConfigCommit{
        .sessionId = sessionId,
        .reconfigureEpoch = reconfigureEpoch,
        .accepted = true,
        .activeTier = qualityTierFromFidelityPreset(config.activePreset),
        .videoProfile = config.videoProfile,
        .audioProfile = config.audioProfile,
        .hdr10PassthroughActive = config.hdr10PassthroughActive,
        .softwareDecodeActive = config.softwareDecodeActive,
        .degradedFromPreferred = config.degradedFromPreferred,
        .hardwareMismatchDetected = config.hardwareMismatchDetected,
        .explanation = config.explanation,
    };
}

VideoRendererConfig buildGuestRendererConfig(const protocol::NegotiatedConfigCommit& commit,
                                             const DisplayOutputInfo& guestDisplay,
                                             const core::QualityPolicy& guestPolicy) {
    VideoRendererConfig cfg{};
    cfg.viewportWidth =
        commit.videoProfile.width > 0U ? commit.videoProfile.width : guestDisplay.width;
    cfg.viewportHeight =
        commit.videoProfile.height > 0U ? commit.videoProfile.height : guestDisplay.height;
    cfg.allowTearingVrr = guestPolicy.allowTearingVrr;
    cfg.requireNative1to1 = guestPolicy.requireNative1to1;
    cfg.scalingMode =
        guestPolicy.requireNative1to1 ? VideoScalingMode::Native1to1 : VideoScalingMode::Lanczos;
    cfg.framePacingMode = guestPolicy.allowTearingVrr ? FramePacingMode::ImmediateVrr
                                                      : FramePacingMode::SmoothFixedRefresh;
    cfg.targetRefreshHz = commit.videoProfile.refreshRateHz();
    cfg.enableHdr10 = commit.hdr10PassthroughActive && guestDisplay.colorSpace.hdr.enabled;
    cfg.prefer10BitOutput = cfg.enableHdr10 || (commit.videoProfile.colorSpace.bitDepth >= 10U);
    cfg.useFloat16Backbuffer = false;
    return cfg;
}

} // namespace remoteplay::media
