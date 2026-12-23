#pragma once

#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace remoteplay::media {

/// Transport congestion state fed from DelayGradientBwe.
enum class RateCongestionState : std::uint8_t {
    Underusing = 0,
    Normal = 1,
    Overusing = 2,
};

/// Instantaneous snapshot of transport feedback + Host encode telemetry.
struct TransportFeedbackSnapshot {
    std::int64_t nowUs{0};
    std::uint64_t estimatedBandwidthBps{1'000'000'000ULL}; ///< From DelayGradientBwe
    std::uint64_t actualEncodedBps{0ULL};                  ///< Rolling Host emitted bitrate
    double smoothedLossRate{0.0};                          ///< [0.0, 1.0]
    double rttMs{0.0};
    RateCongestionState congestion{RateCongestionState::Normal};
    std::uint64_t nackRetransmitsTotal{0U};
    std::uint64_t rpiRequestsTotal{0U};
    std::uint64_t pliRequestsTotal{0U};
};

/// Tuning bounds & hysteresis parameters for the Zero-Degradation Quality Guard.
struct EncoderRateControllerConfig {
    std::int64_t congestionHysteresisUs{500'000LL}; ///< 500 ms sustained deficit before action
    std::int64_t recoveryHysteresisUs{
        4'000'000LL}; ///< 4.0 s clean headroom before stepping back up
    std::int64_t minReconfigureIntervalUs{250'000LL}; ///< Anti-thrash min gap between reconfigures
    std::int64_t alertCooldownUs{2'000'000LL};        ///< Rate-limit identical warning alerts
    std::int64_t idrCooldownUs{150'000LL};            ///< Prevent IDR keyframe storms
    std::uint32_t minTargetFps{30U};                  ///< Hard FPS floor for ReduceFpsBeforeQuality
    std::uint32_t intraRefreshWaveFrames{5U};         ///< 83 ms @ 60 FPS (< 100 ms target)
    std::uint32_t maxDpbRpiHorizonFrames{7U};         ///< NVENC maxNumRefFrames=8 horizon
    std::uint8_t visuallyLosslessStepDownQp{14U};     ///< High-fidelity CQP for Tier 1 -> Tier 2
};

/// Output of `EncoderRateController::evaluate(...)` consumed by HostSession::encodeLoop.
struct RateControlDecision {
    bool reconfigureEncoder{false};
    core::VideoProfile updatedProfile{};
    bool targetFpsChanged{false};
    std::uint32_t targetFps{60U};
    std::optional<double> recommendedLossRateOverride{};
    std::optional<protocol::QualityAlertMessage> alert{};
};

/// Immediate per-frame recovery action returned by `onRpiFeedback` / `onPliFeedback`.
struct RecoveryAction {
    bool forceIdr{false};
    bool startIntraRefresh{false};
    std::uint32_t intraRefreshFrames{0U};
    std::optional<std::uint64_t> invalidateFrameIndex{};
    std::optional<protocol::QualityAlertMessage> alert{};
};

/// Closed-loop Host encoder rate controller & Zero-Degradation Quality Guard.
///
/// Guarantees:
/// - NEVER silently drops resolution (width/height), 4:4:4 chroma subsampling, 10-bit/HDR10, or
///   below `QualityPolicy::minimumTier`.
/// - Enforces strict per-tier minimum bitrate floors so streams never collapse into macroblocking.
/// - Emits structured `QualityAlertMessage` events for both Host and Guest UIs whenever throughput
///   falls below lossless requirements or an explicit user-selected `DegradationAction` engages.
/// - Coordinates RPI -> Intra-Refresh -> guarded IDR recovery so 2% packet loss heals in < 100 ms
///   with zero multi-second smear artifacts and zero periodic IDR bitrate spikes.
class EncoderRateController final {
public:
    EncoderRateController() = default;

    /// Resets and binds the controller to a newly negotiated session profile.
    void configure(const core::VideoProfile& baselineProfile, core::QualityTier baselineTier,
                   const EncoderCapabilities& encoderCaps, const core::QualityPolicy& policy,
                   const EncoderRateControllerConfig& cfg = {}) noexcept;

    /// Updates user `QualityPolicy` live during an active session (e.g., from Settings Drawer).
    void updatePolicy(const core::QualityPolicy& policy) noexcept;

    /// Records an emitted frame index so RPI DPB horizon checks stay accurate.
    void noteEncodedFrame(std::uint64_t frameIndex) noexcept;

    /// Evaluates NET-002 transport feedback and enforces the Zero-Degradation Quality Guard.
    [[nodiscard]] RateControlDecision evaluate(const TransportFeedbackSnapshot& feedback);

    /// Coordinates zero-IDR-spike Reference Picture Invalidation (or fast Intra-Refresh fallback)
    /// when NET-002 signals an unrecoverable frame via RPI.
    [[nodiscard]] RecoveryAction onRpiFeedback(std::uint64_t corruptedFrameId,
                                               std::uint64_t lastGoodFrameId, std::int64_t nowUs);

    /// Coordinates fast Intra-Refresh (when supported) or cooldown-guarded IDR on PLI.
    [[nodiscard]] RecoveryAction onPliFeedback(std::uint64_t corruptedFrameId, std::int64_t nowUs);

    /// Computes the required throughput (kbps) to sustain `profile` at `tier` cleanly.
    [[nodiscard]] static std::uint32_t
    estimateRequiredBitrateKbps(const core::VideoProfile& profile, core::QualityTier tier) noexcept;

    /// Computes the strict minimum bitrate floor (kbps) below which quality must never degrade.
    [[nodiscard]] static std::uint32_t minimumFloorBitrateKbps(const core::VideoProfile& profile,
                                                               core::QualityTier tier) noexcept;

    [[nodiscard]] const core::VideoProfile& activeProfile() const noexcept {
        return activeProfile_;
    }
    [[nodiscard]] core::QualityTier activeTier() const noexcept {
        return activeTier_;
    }
    [[nodiscard]] std::uint32_t activeTargetFps() const noexcept {
        return activeTargetFps_;
    }
    [[nodiscard]] std::uint64_t rpiRecoveriesCount() const noexcept {
        return rpiRecoveries_;
    }
    [[nodiscard]] std::uint64_t intraRefreshRecoveriesCount() const noexcept {
        return intraRefreshRecoveries_;
    }
    [[nodiscard]] std::uint64_t idrRecoveriesCount() const noexcept {
        return idrRecoveries_;
    }

private:
    [[nodiscard]] protocol::QualityAlertMessage makeAlert(protocol::QualityAlertCode code,
                                                          protocol::QualityAlertSeverity severity,
                                                          const TransportFeedbackSnapshot& fb,
                                                          std::uint32_t requiredKbps,
                                                          std::string text) const;

    [[nodiscard]] bool canEmitAlert(protocol::QualityAlertCode code, std::int64_t nowUs) noexcept;
    [[nodiscard]] std::uint32_t nextLowerFpsStep(std::uint32_t currentFps) const noexcept;
    [[nodiscard]] std::uint32_t nextHigherFpsStep(std::uint32_t currentFps) const noexcept;

    EncoderRateControllerConfig config_{};
    core::VideoProfile baselineProfile_{};
    core::VideoProfile activeProfile_{};
    core::QualityTier baselineTier_{core::QualityTier::BitExactLossless};
    core::QualityTier activeTier_{core::QualityTier::BitExactLossless};
    EncoderCapabilities encoderCaps_{};
    core::QualityPolicy policy_{};

    std::uint32_t baselineFps_{60U};
    std::uint32_t activeTargetFps_{60U};
    std::uint64_t latestEncodedFrameIndex_{0U};

    std::int64_t lastEvalUs_{0};
    std::int64_t congestionAccumUs_{0};
    std::int64_t cleanAccumUs_{0};
    std::int64_t lastReconfigureUs_{0};
    std::int64_t lastIdrUs_{0};
    std::int64_t lastIntraRefreshUs_{0};
    std::int64_t lastAlertUs_{0};
    protocol::QualityAlertCode lastAlertCode_{protocol::QualityAlertCode::None};

    std::uint64_t rpiRecoveries_{0U};
    std::uint64_t intraRefreshRecoveries_{0U};
    std::uint64_t idrRecoveries_{0U};
    bool configured_{false};
};

} // namespace remoteplay::media
