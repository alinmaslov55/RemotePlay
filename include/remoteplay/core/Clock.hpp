#pragma once

#include <cstdint>
#include <memory>

namespace remoteplay::core {

/// High-resolution monotonic timestamp in microseconds (Windows QPC / POSIX steady_clock).
[[nodiscard]] std::int64_t nowUs() noexcept;

/// High-resolution monotonic timestamp in nanoseconds (Windows QPC / POSIX steady_clock).
[[nodiscard]] std::int64_t nowNs() noexcept;

/// RAII wrapper around Windows CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (with portable fallback)
/// for sub-millisecond packet pacing and frame cadence sleeps.
class HighResTimer {
public:
    HighResTimer() noexcept;
    ~HighResTimer() noexcept;

    HighResTimer(const HighResTimer&) = delete;
    HighResTimer& operator=(const HighResTimer&) = delete;
    HighResTimer(HighResTimer&&) noexcept;
    HighResTimer& operator=(HighResTimer&&) noexcept;

    /// Sleeps for approximately `durationUs` microseconds using the OS high-resolution timer.
    void sleepForUs(std::int64_t durationUs) noexcept;

    [[nodiscard]] bool isHighResolutionSupported() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::core
