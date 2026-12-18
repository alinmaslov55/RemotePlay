#pragma once

#include "remoteplay/core/SpscQueue.hpp"

#include <atomic>
#include <cstdint>
#include <stop_token>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>
#endif

namespace remoteplay::core {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // intentional cache-line alignment padding
#endif

/// Hybrid spin-then-park wakeup primitive backed by C++20 std::atomic::wait (Windows
/// WaitOnAddress). Provides sub-microsecond wakeup during active frame bursts while dropping to 0%
/// CPU when idle.
class WaitableSignal {
public:
    static constexpr std::uint32_t kDefaultSpinIterations = 64;

    WaitableSignal() noexcept = default;

    WaitableSignal(const WaitableSignal&) = delete;
    WaitableSignal& operator=(const WaitableSignal&) = delete;

    /// Producer-side: publishes a wakeup epoch and wakes one parked consumer (if any).
    void notifyOne() noexcept {
        epoch_.fetch_add(1U, std::memory_order_release);
        if (waitingCount_.load(std::memory_order_acquire) > 0U) {
            epoch_.notify_one();
        }
    }

    /// Wakes all parked consumers (e.g., on pipeline shutdown).
    void notifyAll() noexcept {
        epoch_.fetch_add(1U, std::memory_order_release);
        if (waitingCount_.load(std::memory_order_acquire) > 0U) {
            epoch_.notify_all();
        }
    }

    /// Captures the current epoch before checking a lock-free queue/mailbox to prevent lost
    /// wakeups.
    [[nodiscard]] std::uint32_t currentEpoch() const noexcept {
        return epoch_.load(std::memory_order_acquire);
    }

    /// Consumer-side: spins briefly for ultra-low latency, then parks with 0% CPU until
    /// `epoch_` advances past `observedEpoch` or `stopToken` is triggered.
    void waitAfter(std::uint32_t observedEpoch, std::stop_token stopToken = {},
                   std::uint32_t spinIterations = kDefaultSpinIterations) noexcept {
        // 1. Short user-space spin to catch back-to-back frame/packet bursts without kernel switch
        for (std::uint32_t i = 0; i < spinIterations; ++i) {
            if (stopToken.stop_requested() ||
                epoch_.load(std::memory_order_acquire) != observedEpoch) {
                return;
            }
            cpuRelax();
        }

        if (stopToken.stop_requested() || epoch_.load(std::memory_order_acquire) != observedEpoch) {
            return;
        }

        // 2. Cooperative cancellation hook: wake immediately if stop is requested while parked
        std::stop_callback onStop(stopToken, [this]() noexcept { notifyAll(); });

        waitingCount_.fetch_add(1U, std::memory_order_acq_rel);
        while (!stopToken.stop_requested() &&
               epoch_.load(std::memory_order_acquire) == observedEpoch) {
            epoch_.wait(observedEpoch, std::memory_order_acquire);
        }
        waitingCount_.fetch_sub(1U, std::memory_order_release);
    }

private:
    static void cpuRelax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#endif
    }

    alignas(kCacheLineSize) std::atomic<std::uint32_t> epoch_{0U};
    alignas(kCacheLineSize) std::atomic<std::uint32_t> waitingCount_{0U};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace remoteplay::core
