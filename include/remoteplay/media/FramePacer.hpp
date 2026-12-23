#pragma once

#include <array>
#include <cstdint>

namespace remoteplay::media {

/// High-resolution Guest frame pacer (Windows `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` +
/// sub-millisecond spin finish) with zero heap allocations and rolling MAD frame-time jitter
/// measurement for sustained 120-240 FPS streaming (< 0.5 ms jitter target).
class FramePacer final {
public:
    FramePacer() noexcept;
    ~FramePacer() noexcept;

    FramePacer(const FramePacer&) = delete;
    FramePacer& operator=(const FramePacer&) = delete;
    FramePacer(FramePacer&&) = delete;
    FramePacer& operator=(FramePacer&&) = delete;

    /// Sets the target display / stream refresh cadence in Hz (clamped [24.0, 480.0]).
    void setTargetRefreshHz(double hz) noexcept;

    /// Resets pacing phase and jitter statistics (call on resize, mode switch, or reconnect).
    void reset() noexcept;

    /// Blocks cleanly until the next phase-locked presentation slot when smooth fixed-refresh
    /// pacing is active. Returns the actual wake timestamp in microseconds.
    std::int64_t waitForNextSlot() noexcept;

    /// Records an actual presentation completion timestamp (`nowUs`) to update rolling frame
    /// interval and MAD jitter statistics (works in both ImmediateVrr and SmoothFixedRefresh).
    void recordPresentTimestamp(std::int64_t nowUs) noexcept;

    [[nodiscard]] double targetRefreshHz() const noexcept {
        return targetHz_;
    }
    [[nodiscard]] double lastFrameIntervalMs() const noexcept {
        return lastIntervalMs_;
    }
    [[nodiscard]] double frameTimeJitterMs() const noexcept {
        return jitterMadMs_;
    }
    [[nodiscard]] std::uint64_t pacedSamples() const noexcept {
        return sampleCount_;
    }

private:
    void sleepUntilUs(std::int64_t deadlineUs) noexcept;

    static constexpr std::size_t kWindowSize = 64U;

    void* highResTimer_{nullptr};
    double targetHz_{120.0};
    std::int64_t targetIntervalUs_{8333LL};
    std::int64_t nextSlotUs_{0};
    std::int64_t lastPresentUs_{0};

    std::array<double, kWindowSize> intervalWindowMs_{};
    std::size_t windowWriteIdx_{0U};
    std::size_t windowCount_{0U};
    double lastIntervalMs_{0.0};
    double jitterMadMs_{0.0};
    std::uint64_t sampleCount_{0U};
};

} // namespace remoteplay::media
