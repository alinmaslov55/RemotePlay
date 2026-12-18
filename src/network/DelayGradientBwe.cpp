#include "remoteplay/network/DelayGradientBwe.hpp"

#include <algorithm>
#include <cmath>

namespace remoteplay::network {

DelayGradientBwe::DelayGradientBwe(const DelayGradientBweConfig& config) noexcept
    : config_(config), gammaMs_(config.overuseThresholdMs) {
    reset();
}

void DelayGradientBwe::reset() noexcept {
    current_ = BandwidthEstimate{};
    current_.estimatedBitrateBps =
        std::clamp(config_.initialBitrateBps, config_.minBitrateBps, config_.maxBitrateBps);
    hasPrevSample_ = false;
    prevSendTimeUs_ = 0;
    prevArrivalTimeUs_ = 0;
    trendMs_ = 0.0;
    gammaMs_ = config_.overuseThresholdMs;
    overuseStreak_ = 0U;
}

void DelayGradientBwe::onArrivalSample(std::int64_t senderSendTimeUs,
                                       std::int64_t receiverArrivalTimeUs,
                                       std::uint32_t receivedBytesInWindow,
                                       std::uint32_t windowDurationUs, double observedLossRate,
                                       std::int64_t nowUs) noexcept {
    // Smooth observed packet loss
    const double clampedLoss = std::clamp(observedLossRate, 0.0, 1.0);
    current_.smoothedLossRate = current_.smoothedLossRate * 0.75 + clampedLoss * 0.25;

    // Update RTT estimate when nowUs >= senderSendTimeUs
    if (nowUs > senderSendTimeUs && senderSendTimeUs > 0) {
        const double sampleRttMs = static_cast<double>(nowUs - senderSendTimeUs) / 1000.0;
        current_.rttMs =
            (current_.rttMs <= 0.0) ? sampleRttMs : (current_.rttMs * 0.8 + sampleRttMs * 0.2);
    }

    // Compute observed goodput from receiver byte window (unbounded up to 10 Gbps!)
    double observedGoodputBps = static_cast<double>(current_.estimatedBitrateBps);
    if (windowDurationUs > 0U && receivedBytesInWindow > 0U) {
        observedGoodputBps = (static_cast<double>(receivedBytesInWindow) * 8.0 * 1e6) /
                             static_cast<double>(windowDurationUs);
    }

    if (!hasPrevSample_) {
        hasPrevSample_ = true;
        prevSendTimeUs_ = senderSendTimeUs;
        prevArrivalTimeUs_ = receiverArrivalTimeUs;
        if (observedGoodputBps > static_cast<double>(current_.estimatedBitrateBps)) {
            current_.estimatedBitrateBps =
                std::clamp(static_cast<std::uint64_t>(observedGoodputBps), config_.minBitrateBps,
                           config_.maxBitrateBps);
        }
        return;
    }

    const double sendDeltaMs = static_cast<double>(senderSendTimeUs - prevSendTimeUs_) / 1000.0;
    const double recvDeltaMs =
        static_cast<double>(receiverArrivalTimeUs - prevArrivalTimeUs_) / 1000.0;
    prevSendTimeUs_ = senderSendTimeUs;
    prevArrivalTimeUs_ = receiverArrivalTimeUs;

    if (sendDeltaMs <= 0.0) {
        return;
    }

    // One-way delay gradient d(t) = (t_recv[i] - t_recv[i-1]) - (t_send[i] - t_send[i-1])
    const double delayDeltaMs = recvDeltaMs - sendDeltaMs;
    trendMs_ = trendMs_ * 0.7 + delayDeltaMs * 0.3;
    current_.smoothedDelayGradientMs = trendMs_;

    // Adaptive GCC-style threshold update (k_up = 0.0087, k_down = 0.039)
    const double absTrend = std::abs(trendMs_);
    const double kCoeff = (absTrend < gammaMs_) ? 0.0087 : 0.039;
    gammaMs_ = std::clamp(gammaMs_ + kCoeff * (absTrend - gammaMs_), 4.0, 25.0);

    if (trendMs_ > gammaMs_) {
        ++overuseStreak_;
        if (overuseStreak_ >= 2U) {
            current_.signal = CongestionSignal::Overusing;
            const double reduced =
                std::min(static_cast<double>(current_.estimatedBitrateBps), observedGoodputBps) *
                config_.multiplicativeBackoff;
            current_.estimatedBitrateBps = std::clamp(static_cast<std::uint64_t>(reduced),
                                                      config_.minBitrateBps, config_.maxBitrateBps);
        }
    } else if (trendMs_ < -gammaMs_ * 0.5) {
        overuseStreak_ = 0U;
        current_.signal = CongestionSignal::Underusing;
        // Hold steady while queue drains
    } else {
        overuseStreak_ = 0U;
        current_.signal = CongestionSignal::Normal;

        // Clean link: ramp estimate toward observed goodput (or probe upward with zero browser
        // cap!)
        const double targetBps = std::max(static_cast<double>(current_.estimatedBitrateBps) *
                                              config_.additiveIncreaseRatio,
                                          observedGoodputBps * 1.15);
        current_.estimatedBitrateBps = std::clamp(static_cast<std::uint64_t>(targetBps),
                                                  config_.minBitrateBps, config_.maxBitrateBps);
    }
}

} // namespace remoteplay::network
