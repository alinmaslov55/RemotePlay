#include "remoteplay/media/FramePacer.hpp"

#include "remoteplay/core/Clock.hpp"

#include <algorithm>
#include <cmath>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace remoteplay::media {

FramePacer::FramePacer() noexcept {
#ifdef _WIN32
    highResTimer_ = ::CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (highResTimer_ == nullptr) {
        highResTimer_ = ::CreateWaitableTimerW(nullptr, TRUE, nullptr);
    }
#endif
    setTargetRefreshHz(120.0);
}

FramePacer::~FramePacer() noexcept {
#ifdef _WIN32
    if (highResTimer_ != nullptr) {
        ::CloseHandle(static_cast<HANDLE>(highResTimer_));
        highResTimer_ = nullptr;
    }
#endif
}

void FramePacer::setTargetRefreshHz(double hz) noexcept {
    if (hz < 24.0 || hz > 480.0 || !std::isfinite(hz)) {
        hz = 120.0;
    }
    targetHz_ = hz;
    targetIntervalUs_ = std::max<std::int64_t>(
        2000LL, static_cast<std::int64_t>(std::llround(1'000'000.0 / targetHz_)));
}

void FramePacer::reset() noexcept {
    nextSlotUs_ = 0;
    lastPresentUs_ = 0;
    windowWriteIdx_ = 0U;
    windowCount_ = 0U;
    lastIntervalMs_ = 0.0;
    jitterMadMs_ = 0.0;
    sampleCount_ = 0U;
}

void FramePacer::sleepUntilUs(std::int64_t deadlineUs) noexcept {
    const std::int64_t now = core::nowUs();
    const std::int64_t remainingUs = deadlineUs - now;
    if (remainingUs <= 0) {
        return;
    }

    // Sleep via high-res kernel timer up to 350 us before the deadline, then finish with a
    // precision yield spin so release jitter stays well below 0.1 ms at 120-240 FPS.
    constexpr std::int64_t kSpinMarginUs = 350LL;
    if (remainingUs > kSpinMarginUs) {
        const std::int64_t sleepUs = remainingUs - kSpinMarginUs;
#ifdef _WIN32
        if (highResTimer_ != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -(sleepUs * 10LL); // Relative 100 ns intervals
            if (::SetWaitableTimer(static_cast<HANDLE>(highResTimer_), &due, 0, nullptr, nullptr,
                                   FALSE) != 0) {
                (void)::WaitForSingleObject(static_cast<HANDLE>(highResTimer_), 25U);
            }
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(sleepUs));
        }
#else
        std::this_thread::sleep_for(std::chrono::microseconds(sleepUs));
#endif
    }

    while (core::nowUs() < deadlineUs) {
#ifdef _WIN32
        ::YieldProcessor();
#else
        std::this_thread::yield();
#endif
    }
}

std::int64_t FramePacer::waitForNextSlot() noexcept {
    const std::int64_t now = core::nowUs();
    if (nextSlotUs_ == 0 || (now - nextSlotUs_) > (targetIntervalUs_ * 3LL)) {
        // First frame or resumed after idle pause: present immediately and establish phase.
        nextSlotUs_ = now + targetIntervalUs_;
        return now;
    }

    if (now < nextSlotUs_) {
        sleepUntilUs(nextSlotUs_);
    }

    const std::int64_t actualWake = core::nowUs();
    // Advance phase deterministically without drift accumulation
    nextSlotUs_ += targetIntervalUs_;
    if (actualWake > nextSlotUs_ + targetIntervalUs_) {
        nextSlotUs_ = actualWake + targetIntervalUs_;
    }
    return actualWake;
}

void FramePacer::recordPresentTimestamp(std::int64_t nowUs) noexcept {
    if (lastPresentUs_ > 0 && nowUs > lastPresentUs_) {
        const double dtMs = static_cast<double>(nowUs - lastPresentUs_) / 1000.0;
        lastIntervalMs_ = dtMs;

        // Ignore huge idle pauses (> 100 ms) from rolling active-stream jitter metric
        if (dtMs < 100.0) {
            intervalWindowMs_[windowWriteIdx_] = dtMs;
            windowWriteIdx_ = (windowWriteIdx_ + 1U) % kWindowSize;
            if (windowCount_ < kWindowSize) {
                ++windowCount_;
            }
            ++sampleCount_;

            if (windowCount_ >= 4U) {
                std::array<double, kWindowSize> sorted{};
                for (std::size_t i = 0U; i < windowCount_; ++i) {
                    sorted[i] = intervalWindowMs_[i];
                }
                const auto mid = sorted.begin() + static_cast<std::ptrdiff_t>(windowCount_ / 2U);
                std::nth_element(sorted.begin(), mid,
                                 sorted.begin() + static_cast<std::ptrdiff_t>(windowCount_));
                const double medianMs = *mid;

                double absDevSum = 0.0;
                for (std::size_t i = 0U; i < windowCount_; ++i) {
                    absDevSum += std::fabs(intervalWindowMs_[i] - medianMs);
                }
                jitterMadMs_ = absDevSum / static_cast<double>(windowCount_);
            }
        }
    }
    lastPresentUs_ = nowUs;
}

} // namespace remoteplay::media
