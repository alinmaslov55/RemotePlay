#include "remoteplay/core/Clock.hpp"

#include <chrono>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#endif

namespace remoteplay::core {

namespace {

#ifdef _WIN32
[[nodiscard]] std::int64_t qpcFrequency() noexcept {
    static const std::int64_t freq = []() noexcept {
        LARGE_INTEGER li{};
        ::QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? static_cast<std::int64_t>(li.QuadPart) : 10000000LL;
    }();
    return freq;
}

[[nodiscard]] std::int64_t qpcCounter() noexcept {
    LARGE_INTEGER li{};
    ::QueryPerformanceCounter(&li);
    return static_cast<std::int64_t>(li.QuadPart);
}
#endif

} // namespace

std::int64_t nowUs() noexcept {
#ifdef _WIN32
    const std::int64_t ticks = qpcCounter();
    const std::int64_t freq = qpcFrequency();
    // Overflow-safe split: whole seconds + fractional microseconds
    const std::int64_t wholeSec = ticks / freq;
    const std::int64_t remTicks = ticks % freq;
    return wholeSec * 1000000LL + (remTicks * 1000000LL) / freq;
#else
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
#endif
}

std::int64_t nowNs() noexcept {
#ifdef _WIN32
    const std::int64_t ticks = qpcCounter();
    const std::int64_t freq = qpcFrequency();
    const std::int64_t wholeSec = ticks / freq;
    const std::int64_t remTicks = ticks % freq;
    return wholeSec * 1000000000LL + (remTicks * 1000000000LL) / freq;
#else
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
#endif
}

struct HighResTimer::Impl {
#ifdef _WIN32
    HANDLE timerHandle{nullptr};
    bool highRes{false};

    Impl() noexcept {
        timerHandle = ::CreateWaitableTimerExW(
            nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timerHandle != nullptr) {
            highRes = true;
        } else {
            timerHandle = ::CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }
    }

    ~Impl() noexcept {
        if (timerHandle != nullptr) {
            ::CloseHandle(timerHandle);
            timerHandle = nullptr;
        }
    }
#else
    bool highRes{true};
#endif
};

HighResTimer::HighResTimer() noexcept : impl_(std::make_unique<Impl>()) {}

HighResTimer::~HighResTimer() noexcept = default;

HighResTimer::HighResTimer(HighResTimer&&) noexcept = default;
HighResTimer& HighResTimer::operator=(HighResTimer&&) noexcept = default;

void HighResTimer::sleepForUs(std::int64_t durationUs) noexcept {
    if (durationUs <= 0) {
        return;
    }

#ifdef _WIN32
    if (impl_ && impl_->timerHandle != nullptr) {
        LARGE_INTEGER dueTime{};
        // Negative value specifies relative time in 100-nanosecond intervals
        dueTime.QuadPart = -durationUs * 10LL;
        if (::SetWaitableTimer(impl_->timerHandle, &dueTime, 0, nullptr, nullptr, FALSE) != FALSE) {
            ::WaitForSingleObject(impl_->timerHandle, INFINITE);
            return;
        }
    }
#endif
    std::this_thread::sleep_for(std::chrono::microseconds(durationUs));
}

bool HighResTimer::isHighResolutionSupported() const noexcept {
    return impl_ && impl_->highRes;
}

} // namespace remoteplay::core
