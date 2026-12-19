#pragma once

#include "remoteplay/core/SpscQueue.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <type_traits>
#include <utility>

namespace remoteplay::core {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // intentional cache-line alignment padding
#endif

/// Wait-free 1-Slot Overwriting Mailbox (Latest-Frame-Wins triple-buffer).
/// Designed for Capture -> Encode and Decode -> Render video handoffs so brief stalls
/// immediately drop stale frames rather than accumulating multi-frame FIFO lag.
template <typename T> class TripleBufferMailbox {
    static_assert(std::is_default_constructible_v<T>,
                  "TripleBufferMailbox requires default-constructible T");

public:
    TripleBufferMailbox() noexcept = default;

    TripleBufferMailbox(const TripleBufferMailbox&) = delete;
    TripleBufferMailbox& operator=(const TripleBufferMailbox&) = delete;
    TripleBufferMailbox(TripleBufferMailbox&&) = delete;
    TripleBufferMailbox& operator=(TripleBufferMailbox&&) = delete;

    /// Producer-only: returns mutable reference to the private write slot.
    [[nodiscard]] T& writeSlot() noexcept {
        return slots_[producerIdx_];
    }

    /// Producer-only: atomically publishes the write slot as the newest frame.
    /// Returns true if an unconsumed older frame was overwritten (dropped).
    bool commitPublish() noexcept {
        const std::uint8_t nextShared = static_cast<std::uint8_t>(producerIdx_ | kNewFrameBit);
        const std::uint8_t prevShared =
            sharedState_.exchange(nextShared, std::memory_order_acq_rel);
        producerIdx_ = static_cast<std::uint8_t>(prevShared & kIndexMask);

        const bool droppedOld = (prevShared & kNewFrameBit) != 0U;
        if (droppedOld) {
            droppedCount_.fetch_add(1U, std::memory_order_relaxed);
        }
        return droppedOld;
    }

    /// Producer-only convenience helper: writes value into writeSlot() and publishes it.
    bool publish(T value) noexcept(std::is_nothrow_move_assignable_v<T>) {
        slots_[producerIdx_] = std::move(value);
        return commitPublish();
    }

    /// Consumer-only: if a newer frame has been published, swaps it into readSlot() and
    /// returns true. Zero atomic RMW operations when no new frame is ready.
    [[nodiscard]] bool tryAcquireLatest() noexcept {
        if ((sharedState_.load(std::memory_order_relaxed) & kNewFrameBit) == 0U) {
            return false;
        }
        const std::uint8_t prevShared =
            sharedState_.exchange(consumerIdx_, std::memory_order_acq_rel);
        consumerIdx_ = static_cast<std::uint8_t>(prevShared & kIndexMask);
        return true;
    }

    /// Consumer-only: returns the most recently acquired frame.
    [[nodiscard]] const T& readSlot() const noexcept {
        return slots_[consumerIdx_];
    }

    [[nodiscard]] T& readSlot() noexcept {
        return slots_[consumerIdx_];
    }

    /// Consumer-only: returns true if an unconsumed newer frame is waiting.
    [[nodiscard]] bool hasUnreadFrame() const noexcept {
        return (sharedState_.load(std::memory_order_acquire) & kNewFrameBit) != 0U;
    }

    /// Total number of unconsumed frames overwritten by newer frames (for telemetry).
    [[nodiscard]] std::uint64_t droppedFrameCount() const noexcept {
        return droppedCount_.load(std::memory_order_relaxed);
    }

private:
    static constexpr std::uint8_t kIndexMask = 0x03U;
    static constexpr std::uint8_t kNewFrameBit = 0x04U;

    // Shared atomic state: low 2 bits = shared slot index (0..2), bit 2 = new frame available
    alignas(kCacheLineSize) std::atomic<std::uint8_t> sharedState_{1U};
    alignas(kCacheLineSize) std::atomic<std::uint64_t> droppedCount_{0U};

    // Producer-owned index (starts at slot 0)
    alignas(kCacheLineSize) std::uint8_t producerIdx_{0U};

    // Consumer-owned index (starts at slot 2)
    alignas(kCacheLineSize) std::uint8_t consumerIdx_{2U};

    // Three isolated slots
    alignas(kCacheLineSize) std::array<T, 3> slots_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace remoteplay::core
