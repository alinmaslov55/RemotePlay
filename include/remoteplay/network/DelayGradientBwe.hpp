#pragma once

#include <cstdint>

namespace remoteplay::network {

enum class CongestionSignal : std::uint8_t {
    Underusing = 0,
    Normal,
    Overusing,
};

struct DelayGradientBweConfig {
    std::uint64_t initialBitrateBps{100'000'000ULL}; ///< 100 Mbps initial LAN/WAN estimate
    std::uint64_t minBitrateBps{5'000'000ULL};       ///< 5 Mbps absolute floor
    std::uint64_t maxBitrateBps{10'000'000'000ULL};  ///< 10 Gbps ceiling (no browser cap!)
    double overuseThresholdMs{8.0};                  ///< Adaptive GCC-style threshold gamma
    double multiplicativeBackoff{0.85};              ///< AIMD backoff on sustained overuse
    double additiveIncreaseRatio{1.08};              ///< Multiplicative ramp-up when clean
};

struct BandwidthEstimate {
    std::uint64_t estimatedBitrateBps{100'000'000ULL};
    double smoothedDelayGradientMs{0.0};
    double smoothedLossRate{0.0};
    double rttMs{0.0};
    CongestionSignal signal{CongestionSignal::Normal};
};

/// Lightweight GCC-inspired delay-gradient bandwidth estimator with zero artificial browser caps.
/// Drives real-time telemetry (TEL-002) and optional Host WAN quality policies (ENC-005).
class DelayGradientBwe final {
public:
    explicit DelayGradientBwe(const DelayGradientBweConfig& config = {}) noexcept;

    void reset() noexcept;

    /// Feeds a packet-group arrival feedback observation from the Guest receiver.
    void onArrivalSample(std::int64_t senderSendTimeUs, std::int64_t receiverArrivalTimeUs,
                         std::uint32_t receivedBytesInWindow, std::uint32_t windowDurationUs,
                         double observedLossRate, std::int64_t nowUs) noexcept;

    [[nodiscard]] BandwidthEstimate estimate() const noexcept {
        return current_;
    }

private:
    DelayGradientBweConfig config_{};
    BandwidthEstimate current_{};

    bool hasPrevSample_{false};
    std::int64_t prevSendTimeUs_{0};
    std::int64_t prevArrivalTimeUs_{0};
    double trendMs_{0.0};
    double gammaMs_{8.0};
    std::uint32_t overuseStreak_{0};
};

} // namespace remoteplay::network
