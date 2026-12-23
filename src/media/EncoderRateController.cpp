#include "remoteplay/media/EncoderRateController.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace remoteplay::media {

namespace {

[[nodiscard]] std::uint32_t clampU32(double v, std::uint32_t lo, std::uint32_t hi) noexcept {
    if (v <= static_cast<double>(lo)) {
        return lo;
    }
    if (v >= static_cast<double>(hi)) {
        return hi;
    }
    return static_cast<std::uint32_t>(std::lround(v));
}

[[nodiscard]] bool isTierAllowedByFloor(core::QualityTier candidate,
                                        core::QualityTier minimumFloor) noexcept {
    // Enum ordering: BitExactLossless (0) < VisuallyLossless (1) < ConstrainedHighFidelity (2)
    return static_cast<std::uint8_t>(candidate) <= static_cast<std::uint8_t>(minimumFloor);
}

} // namespace

void EncoderRateController::configure(const core::VideoProfile& baselineProfile,
                                      core::QualityTier baselineTier,
                                      const EncoderCapabilities& encoderCaps,
                                      const core::QualityPolicy& policy,
                                      const EncoderRateControllerConfig& cfg) noexcept {
    config_ = cfg;
    baselineProfile_ = baselineProfile;
    activeProfile_ = baselineProfile;
    baselineTier_ = baselineTier;
    activeTier_ = baselineTier;
    encoderCaps_ = encoderCaps;
    policy_ = policy;

    const double hz = baselineProfile.refreshRateHz();
    baselineFps_ = clampU32(hz > 0.0 ? hz : 60.0, 30U, 360U);
    activeTargetFps_ = baselineFps_;
    latestEncodedFrameIndex_ = 0U;

    lastEvalUs_ = 0;
    congestionAccumUs_ = 0;
    cleanAccumUs_ = 0;
    lastReconfigureUs_ = 0;
    lastIdrUs_ = 0;
    lastIntraRefreshUs_ = 0;
    lastAlertUs_ = 0;
    lastAlertCode_ = protocol::QualityAlertCode::None;

    rpiRecoveries_ = 0U;
    intraRefreshRecoveries_ = 0U;
    idrRecoveries_ = 0U;
    configured_ = true;
}

void EncoderRateController::updatePolicy(const core::QualityPolicy& policy) noexcept {
    policy_ = policy;
}

void EncoderRateController::noteEncodedFrame(std::uint64_t frameIndex) noexcept {
    latestEncodedFrameIndex_ = frameIndex;
}

std::uint32_t EncoderRateController::estimateRequiredBitrateKbps(const core::VideoProfile& profile,
                                                                 core::QualityTier tier) noexcept {
    const double pixels = static_cast<double>(std::max(1U, profile.width)) *
                          static_cast<double>(std::max(1U, profile.height));
    const double scale1080p = pixels / (1920.0 * 1080.0);
    const double fpsScale = std::max(0.5, profile.refreshRateHz() / 60.0);
    const double chromaMult =
        (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444) ? 1.50 : 1.0;
    const double depthMult = (profile.colorSpace.bitDepth >= 10U) ? 1.15 : 1.0;

    if (tier == core::QualityTier::BitExactLossless) {
        // Uncompressed-class QP=0 4:4:4 typically needs ~180 Mbps at 1080p60, scaling with px*fps
        return clampU32(180'000.0 * scale1080p * fpsScale * depthMult, 80'000U, 2'000'000U);
    }
    if (tier == core::QualityTier::VisuallyLossless) {
        // Visually lossless 10-bit 4:4:4 low-QP CQP: ~45 Mbps at 1080p60
        return clampU32(45'000.0 * scale1080p * fpsScale * chromaMult * depthMult, 20'000U,
                        400'000U);
    }
    // ConstrainedHighFidelity (WAN): target profile bitrate if configured, else 25 Mbps @ 1080p60
    if (profile.bitrateKbps > 0U) {
        return profile.bitrateKbps;
    }
    return clampU32(25'000.0 * scale1080p * fpsScale * chromaMult * depthMult, 12'000U, 200'000U);
}

std::uint32_t EncoderRateController::minimumFloorBitrateKbps(const core::VideoProfile& profile,
                                                             core::QualityTier tier) noexcept {
    const double pixels = static_cast<double>(std::max(1U, profile.width)) *
                          static_cast<double>(std::max(1U, profile.height));
    const double scale1080p = pixels / (1920.0 * 1080.0);
    const double fpsScale = std::max(0.5, profile.refreshRateHz() / 60.0);
    const double chromaMult =
        (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444) ? 1.40 : 1.0;

    if (tier == core::QualityTier::BitExactLossless) {
        return estimateRequiredBitrateKbps(profile, tier);
    }
    if (tier == core::QualityTier::VisuallyLossless) {
        // High-fidelity floor: >= 22 Mbps at 1080p60 4:4:4 (~60+ Mbps at 4K60 4:4:4)
        return clampU32(16'000.0 * scale1080p * fpsScale * chromaMult, 12'000U, 250'000U);
    }
    // ConstrainedHighFidelity floor: >= 10 Mbps at 1080p60 4:2:0 (~35 Mbps at 4K60)
    return clampU32(10'000.0 * scale1080p * fpsScale * chromaMult, 8'000U, 150'000U);
}

protocol::QualityAlertMessage EncoderRateController::makeAlert(
    protocol::QualityAlertCode code, protocol::QualityAlertSeverity severity,
    const TransportFeedbackSnapshot& fb, std::uint32_t requiredKbps, std::string text) const {
    protocol::QualityAlertMessage msg{};
    msg.code = code;
    msg.severity = severity;
    msg.activeTier = activeTier_;
    msg.preferredTier = baselineTier_;
    msg.appliedAction = policy_.degradationAction;
    msg.estimatedBandwidthKbps = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(fb.estimatedBandwidthBps / 1000ULL, 0xFFFFFFFFULL));
    msg.requiredBandwidthKbps = requiredKbps;
    msg.targetBitrateKbps = activeProfile_.bitrateKbps;
    msg.targetFps = static_cast<std::uint16_t>(std::min<std::uint32_t>(activeTargetFps_, 1000U));
    msg.lossPermille = static_cast<std::uint16_t>(
        std::clamp(std::lround(fb.smoothedLossRate * 1000.0), 0L, 1000L));
    msg.rttMs = static_cast<std::uint16_t>(std::clamp(std::lround(fb.rttMs), 0L, 65535L));
    msg.timestampUs = fb.nowUs;
    msg.message = std::move(text);
    return msg;
}

bool EncoderRateController::canEmitAlert(protocol::QualityAlertCode code,
                                         std::int64_t nowUs) noexcept {
    if (code != lastAlertCode_ || (nowUs - lastAlertUs_) >= config_.alertCooldownUs) {
        lastAlertCode_ = code;
        lastAlertUs_ = nowUs;
        return true;
    }
    return false;
}

std::uint32_t EncoderRateController::nextLowerFpsStep(std::uint32_t currentFps) const noexcept {
    const std::uint32_t floorFps = std::min(baselineFps_, std::max(15U, config_.minTargetFps));
    if (currentFps <= floorFps) {
        return floorFps;
    }
    if (currentFps > 120U) {
        return std::max(floorFps, 120U);
    }
    if (currentFps > 90U) {
        return std::max(floorFps, 90U);
    }
    if (currentFps > 60U) {
        return std::max(floorFps, 60U);
    }
    if (currentFps > 45U) {
        return std::max(floorFps, 45U);
    }
    return floorFps;
}

std::uint32_t EncoderRateController::nextHigherFpsStep(std::uint32_t currentFps) const noexcept {
    if (currentFps >= baselineFps_) {
        return baselineFps_;
    }
    if (currentFps < 45U) {
        return std::min(baselineFps_, 45U);
    }
    if (currentFps < 60U) {
        return std::min(baselineFps_, 60U);
    }
    if (currentFps < 90U) {
        return std::min(baselineFps_, 90U);
    }
    if (currentFps < 120U) {
        return std::min(baselineFps_, 120U);
    }
    return baselineFps_;
}

RateControlDecision EncoderRateController::evaluate(const TransportFeedbackSnapshot& fb) {
    RateControlDecision decision{};
    decision.updatedProfile = activeProfile_;
    decision.targetFps = activeTargetFps_;
    if (!configured_) {
        return decision;
    }

    const std::int64_t dtUs =
        (lastEvalUs_ > 0 && fb.nowUs > lastEvalUs_) ? (fb.nowUs - lastEvalUs_) : 50'000LL;
    lastEvalUs_ = fb.nowUs;

    const std::uint32_t estKbps = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(fb.estimatedBandwidthBps / 1000ULL, 0xFFFFFFFFULL));
    const std::uint32_t requiredKbps = estimateRequiredBitrateKbps(activeProfile_, activeTier_);
    const std::uint32_t floorKbps = minimumFloorBitrateKbps(activeProfile_, activeTier_);

    const bool bwBelowRequired = (estKbps > 0U && estKbps < requiredKbps);
    const bool highLoss = (fb.smoothedLossRate >= 0.015);
    const bool overusing = (fb.congestion == RateCongestionState::Overusing);
    const bool congested = bwBelowRequired || highLoss || overusing;

    if (congested) {
        congestionAccumUs_ += dtUs;
        cleanAccumUs_ = 0;
    } else {
        cleanAccumUs_ += dtUs;
        congestionAccumUs_ = std::max<std::int64_t>(0, congestionAccumUs_ - dtUs);
    }

    // Recommend adaptive FEC lift during elevated loss while keeping zero quality drop
    if (fb.smoothedLossRate >= 0.005) {
        decision.recommendedLossRateOverride = std::min(0.25, fb.smoothedLossRate * 1.5);
    }

    // -----------------------------------------------------------------------
    // 1. Sustained Congestion / Loss Handling (Respecting Zero-Degradation Guard)
    // -----------------------------------------------------------------------
    if (congested && congestionAccumUs_ >= config_.congestionHysteresisUs) {
        const bool canReconf = (lastReconfigureUs_ == 0 || (fb.nowUs - lastReconfigureUs_) >=
                                                               config_.minReconfigureIntervalUs);

        // Policy A: Step Down to Visually Lossless (Tier 1 -> Tier 2 ONLY, preserving 4:4:4,
        // 10-bit/HDR10, and native 1:1 resolution)
        if (policy_.degradationAction == core::DegradationAction::StepDownToVisuallyLossless &&
            activeTier_ == core::QualityTier::BitExactLossless &&
            isTierAllowedByFloor(core::QualityTier::VisuallyLossless, policy_.minimumTier) &&
            canReconf) {
            core::VideoProfile next = activeProfile_;
            next.bitrateKbps = 0U; // Low-QP CQP preserves visually lossless fidelity
            next.constQp = config_.visuallyLosslessStepDownQp;
            next.intraRefreshEnabled = encoderCaps_.forCodec(next.codec).supportsIntraRefresh;
            // Hard Zero-Degradation invariants: preserve exact resolution, chroma, bit-depth, HDR
            next.width = baselineProfile_.width;
            next.height = baselineProfile_.height;
            next.colorSpace = baselineProfile_.colorSpace;

            activeProfile_ = next;
            activeTier_ = core::QualityTier::VisuallyLossless;
            lastReconfigureUs_ = fb.nowUs;
            congestionAccumUs_ = 0;

            decision.reconfigureEncoder = true;
            decision.updatedProfile = activeProfile_;
            if (canEmitAlert(protocol::QualityAlertCode::SteppedDownToVisuallyLossless, fb.nowUs)) {
                char buf[220];
                std::snprintf(buf, sizeof(buf),
                              "Link throughput (%u Mbps) below lossless demand (%u Mbps) — stepped "
                              "down to Visually Lossless (QP=%u, preserving native %ux%u %s).",
                              estKbps / 1000U, requiredKbps / 1000U,
                              static_cast<unsigned>(activeProfile_.constQp), activeProfile_.width,
                              activeProfile_.height,
                              activeProfile_.colorSpace.chroma == core::ChromaSubsampling::Yuv444
                                  ? "4:4:4"
                                  : "4:2:0");
                decision.alert =
                    makeAlert(protocol::QualityAlertCode::SteppedDownToVisuallyLossless,
                              protocol::QualityAlertSeverity::Warning, fb, requiredKbps, buf);
            }
            return decision;
        }

        // Policy B: Reduce FPS Before Quality (preserves exact tier, 4:4:4, QP, and native res)
        if (policy_.degradationAction == core::DegradationAction::ReduceFpsBeforeQuality &&
            canReconf) {
            const std::uint32_t loweredFps = nextLowerFpsStep(activeTargetFps_);
            if (loweredFps < activeTargetFps_) {
                activeTargetFps_ = loweredFps;
                activeProfile_.refreshRateNumerator = loweredFps;
                activeProfile_.refreshRateDenominator = 1U;
                lastReconfigureUs_ = fb.nowUs;
                congestionAccumUs_ = 0;

                decision.targetFpsChanged = true;
                decision.targetFps = activeTargetFps_;
                decision.updatedProfile = activeProfile_;
                if (canEmitAlert(protocol::QualityAlertCode::FpsReducedToPreserveQuality,
                                 fb.nowUs)) {
                    char buf[220];
                    std::snprintf(buf, sizeof(buf),
                                  "Congestion detected (%u Mbps avail) — reduced FPS to %u Hz to "
                                  "preserve exact %ux%u pixel fidelity.",
                                  estKbps / 1000U, activeTargetFps_, activeProfile_.width,
                                  activeProfile_.height);
                    decision.alert =
                        makeAlert(protocol::QualityAlertCode::FpsReducedToPreserveQuality,
                                  protocol::QualityAlertSeverity::Warning, fb, requiredKbps, buf);
                }
                return decision;
            }
        }

        // Dynamic VBR/CBR Bitrate Scaling (ONLY when bitrate-controlled AND strictly >= floorKbps;
        // NEVER modifies resolution, chroma, bit depth, or minimumTier)
        if (activeProfile_.bitrateKbps > 0U && canReconf) {
            const std::uint32_t targetBpsKbps =
                clampU32(static_cast<double>(estKbps) * 0.85, floorKbps,
                         std::max(floorKbps, baselineProfile_.bitrateKbps));
            const std::uint32_t currentKbps = activeProfile_.bitrateKbps;
            const std::uint32_t diff = (currentKbps > targetBpsKbps)
                                           ? (currentKbps - targetBpsKbps)
                                           : (targetBpsKbps - currentKbps);
            if (targetBpsKbps < currentKbps &&
                static_cast<double>(diff) >= static_cast<double>(currentKbps) * 0.08) {
                activeProfile_.bitrateKbps = targetBpsKbps;
                // Hard Zero-Degradation invariants
                activeProfile_.width = baselineProfile_.width;
                activeProfile_.height = baselineProfile_.height;
                activeProfile_.colorSpace = baselineProfile_.colorSpace;
                lastReconfigureUs_ = fb.nowUs;
                congestionAccumUs_ = 0;

                decision.reconfigureEncoder = true;
                decision.updatedProfile = activeProfile_;
                if (canEmitAlert(protocol::QualityAlertCode::CongestionSustained, fb.nowUs)) {
                    char buf[220];
                    std::snprintf(buf, sizeof(buf),
                                  "Adjusted target bitrate to %u Mbps (floor=%u Mbps); native "
                                  "%ux%u and chroma preserved.",
                                  activeProfile_.bitrateKbps / 1000U, floorKbps / 1000U,
                                  activeProfile_.width, activeProfile_.height);
                    decision.alert =
                        makeAlert(protocol::QualityAlertCode::CongestionSustained,
                                  protocol::QualityAlertSeverity::Warning, fb, requiredKbps, buf);
                }
                return decision;
            }
        }

        // Policy C (Default): Hold Quality & Warn (or already at quality floor / min FPS)
        const auto alertCode = (activeTier_ == core::QualityTier::BitExactLossless)
                                   ? protocol::QualityAlertCode::BandwidthBelowLossless
                                   : (highLoss ? protocol::QualityAlertCode::PacketLossElevated
                                               : protocol::QualityAlertCode::QualityFloorHolding);
        if (canEmitAlert(alertCode, fb.nowUs)) {
            char buf[240];
            std::snprintf(buf, sizeof(buf),
                          "Network throughput (%u Mbps, loss=%.1f%%) below %s demand (%u Mbps) — "
                          "holding exact %ux%u quality floor per policy.",
                          estKbps / 1000U, fb.smoothedLossRate * 100.0,
                          (activeTier_ == core::QualityTier::BitExactLossless)
                              ? "Bit-Exact Lossless"
                              : "configured quality",
                          requiredKbps / 1000U, activeProfile_.width, activeProfile_.height);
            decision.alert = makeAlert(alertCode,
                                       highLoss ? protocol::QualityAlertSeverity::Critical
                                                : protocol::QualityAlertSeverity::Warning,
                                       fb, requiredKbps, buf);
        }
        return decision;
    }

    // -----------------------------------------------------------------------
    // 2. Clean Link Recovery (Step Back Up Toward Preferred Tier / FPS / Bitrate)
    // -----------------------------------------------------------------------
    if (!congested && cleanAccumUs_ >= config_.recoveryHysteresisUs &&
        fb.smoothedLossRate < 0.003) {
        const bool canReconf = (lastReconfigureUs_ == 0 || (fb.nowUs - lastReconfigureUs_) >=
                                                               config_.minReconfigureIntervalUs);

        // Recover FPS first if ReduceFpsBeforeQuality had stepped it down
        if (activeTargetFps_ < baselineFps_ && canReconf) {
            activeTargetFps_ = nextHigherFpsStep(activeTargetFps_);
            activeProfile_.refreshRateNumerator = activeTargetFps_;
            activeProfile_.refreshRateDenominator = 1U;
            lastReconfigureUs_ = fb.nowUs;
            cleanAccumUs_ = 0;

            decision.targetFpsChanged = true;
            decision.targetFps = activeTargetFps_;
            decision.updatedProfile = activeProfile_;
            if (activeTargetFps_ == baselineFps_ &&
                canEmitAlert(protocol::QualityAlertCode::RecoveredToPreferred, fb.nowUs)) {
                decision.alert = makeAlert(protocol::QualityAlertCode::RecoveredToPreferred,
                                           protocol::QualityAlertSeverity::Info, fb, requiredKbps,
                                           "Link stabilized — restored full native refresh rate.");
            }
            return decision;
        }

        // Recover BitExactLossless if we stepped down to VisuallyLossless
        const std::uint32_t baselineReqKbps =
            estimateRequiredBitrateKbps(baselineProfile_, baselineTier_);
        if (activeTier_ != baselineTier_ &&
            estKbps >= static_cast<std::uint32_t>(static_cast<double>(baselineReqKbps) * 1.20) &&
            canReconf) {
            activeProfile_ = baselineProfile_;
            activeProfile_.refreshRateNumerator = activeTargetFps_;
            activeProfile_.refreshRateDenominator = 1U;
            activeTier_ = baselineTier_;
            lastReconfigureUs_ = fb.nowUs;
            cleanAccumUs_ = 0;

            decision.reconfigureEncoder = true;
            decision.updatedProfile = activeProfile_;
            if (canEmitAlert(protocol::QualityAlertCode::RecoveredToPreferred, fb.nowUs)) {
                decision.alert =
                    makeAlert(protocol::QualityAlertCode::RecoveredToPreferred,
                              protocol::QualityAlertSeverity::Info, fb, baselineReqKbps,
                              "Link headroom restored — promoted back to preferred fidelity tier.");
            }
            return decision;
        }

        // Recover VBR/CBR bitrate smoothly back toward baseline ceiling
        if (activeProfile_.bitrateKbps > 0U &&
            activeProfile_.bitrateKbps < baselineProfile_.bitrateKbps && canReconf) {
            const std::uint32_t boosted = std::min(
                baselineProfile_.bitrateKbps,
                clampU32(static_cast<double>(activeProfile_.bitrateKbps) * 1.15,
                         activeProfile_.bitrateKbps + 1000U, baselineProfile_.bitrateKbps));
            if (boosted <= static_cast<std::uint32_t>(static_cast<double>(estKbps) * 0.90)) {
                activeProfile_.bitrateKbps = boosted;
                lastReconfigureUs_ = fb.nowUs;
                cleanAccumUs_ = 0;
                decision.reconfigureEncoder = true;
                decision.updatedProfile = activeProfile_;
            }
        }
    }

    return decision;
}

RecoveryAction EncoderRateController::onRpiFeedback(std::uint64_t corruptedFrameId,
                                                    std::uint64_t /*lastGoodFrameId*/,
                                                    std::int64_t nowUs) {
    RecoveryAction action{};
    if (!configured_) {
        return action;
    }

    const auto& codecCaps = encoderCaps_.forCodec(activeProfile_.codec);
    const bool withinDpbHorizon =
        (latestEncodedFrameIndex_ == 0U) ||
        (corruptedFrameId <= latestEncodedFrameIndex_ &&
         (latestEncodedFrameIndex_ - corruptedFrameId) <= config_.maxDpbRpiHorizonFrames);

    // 1. Prefer Reference Picture Invalidation (zero IDR bitrate spike, 1-frame recovery)
    if (codecCaps.supportsReferenceInvalidation && withinDpbHorizon) {
        action.invalidateFrameIndex = corruptedFrameId;
        ++rpiRecoveries_;
        return action;
    }

    // 2. Fallback to short Intra-Refresh wave (< 100 ms sweep, zero IDR bitrate spike)
    const bool isLossless = (activeTier_ == core::QualityTier::BitExactLossless);
    if (!isLossless && activeProfile_.intraRefreshEnabled && codecCaps.supportsIntraRefresh) {
        const std::int64_t waveCooldownUs = static_cast<std::int64_t>(
            (1'000'000ULL * config_.intraRefreshWaveFrames) / std::max(1U, activeTargetFps_));
        if (lastIntraRefreshUs_ == 0 || (nowUs - lastIntraRefreshUs_) >= waveCooldownUs) {
            action.startIntraRefresh = true;
            action.intraRefreshFrames = config_.intraRefreshWaveFrames;
            lastIntraRefreshUs_ = nowUs;
            ++intraRefreshRecoveries_;
            return action;
        }
    }

    // 3. Final fallback: cooldown-guarded IDR
    if (lastIdrUs_ == 0 || (nowUs - lastIdrUs_) >= config_.idrCooldownUs) {
        action.forceIdr = true;
        lastIdrUs_ = nowUs;
        ++idrRecoveries_;
    }
    return action;
}

RecoveryAction EncoderRateController::onPliFeedback(std::uint64_t corruptedFrameId,
                                                    std::int64_t nowUs) {
    RecoveryAction action{};
    if (!configured_) {
        return action;
    }

    const auto& codecCaps = encoderCaps_.forCodec(activeProfile_.codec);
    const bool isLossless = (activeTier_ == core::QualityTier::BitExactLossless);

    // 1. If a specific corrupted frame is known and still inside the DPB RPI horizon, invalidate
    //    it cleanly with zero IDR bitrate spike.
    if (corruptedFrameId > 1U && codecCaps.supportsReferenceInvalidation &&
        latestEncodedFrameIndex_ >= corruptedFrameId &&
        (latestEncodedFrameIndex_ - corruptedFrameId) <= config_.maxDpbRpiHorizonFrames) {
        action.invalidateFrameIndex = corruptedFrameId;
        ++rpiRecoveries_;
        return action;
    }

    // 2. For non-lossless streams supporting intra-refresh, prefer a fast (< 100 ms) intra-refresh
    //    wave over a full IDR spike when no wave is currently in flight.
    if (!isLossless && activeProfile_.intraRefreshEnabled && codecCaps.supportsIntraRefresh) {
        const std::int64_t waveCooldownUs = static_cast<std::int64_t>(
            (1'000'000ULL * config_.intraRefreshWaveFrames) / std::max(1U, activeTargetFps_));
        if (lastIntraRefreshUs_ == 0 || (nowUs - lastIntraRefreshUs_) >= waveCooldownUs) {
            action.startIntraRefresh = true;
            action.intraRefreshFrames = config_.intraRefreshWaveFrames;
            lastIntraRefreshUs_ = nowUs;
            ++intraRefreshRecoveries_;
            return action;
        }
    }

    // 3. Cooldown-guarded IDR fallback for lossless mode or overlapping unrecoverable loss bursts.
    if (lastIdrUs_ == 0 || (nowUs - lastIdrUs_) >= config_.idrCooldownUs) {
        action.forceIdr = true;
        lastIdrUs_ = nowUs;
        ++idrRecoveries_;
    }
    return action;
}

} // namespace remoteplay::media
