#pragma once

#include "remoteplay/core/SpscQueue.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace remoteplay::core {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // intentional cache-line alignment padding
#endif

/// Bounded lock-free Multi-Producer Single-Consumer (MPSC) ring buffer (Vyukov algorithm).
/// Zero dynamic heap allocations; safe for concurrent fan-in of control/input commands.
template <typename T, std::size_t Capacity> class MpscQueue {
    static_assert(Capacity >= 2, "MpscQueue Capacity must be at least 2");
    static_assert((Capacity & (Capacity - 1)) == 0, "MpscQueue Capacity must be a power of two");

public:
    static constexpr std::size_t kCapacity = Capacity;
    static constexpr std::size_t kMask = Capacity - 1;

    MpscQueue() noexcept {
        for (std::size_t i = 0; i < Capacity; ++i) {
            slots_[i].sequence.store(i, std::memory_order_relaxed);
        }
    }

    ~MpscQueue() noexcept {
        T dummy;
        while (tryPop(dummy)) {
        }
    }

    MpscQueue(const MpscQueue&) = delete;
    MpscQueue& operator=(const MpscQueue&) = delete;
    MpscQueue(MpscQueue&&) = delete;
    MpscQueue& operator=(MpscQueue&&) = delete;

    /// Thread-safe for multiple concurrent producers.
    template <typename... Args>
    [[nodiscard]] bool
    tryEmplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        Slot* slot = nullptr;
        std::size_t pos = enqueuePos_.load(std::memory_order_relaxed);

        for (;;) {
            slot = &slots_[pos & kMask];
            const std::size_t seq = slot->sequence.load(std::memory_order_acquire);
            const auto diff = static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);

            if (diff == 0) {
                if (enqueuePos_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                    break;
                }
            } else if (diff < 0) {
                return false; // Queue full
            } else {
                pos = enqueuePos_.load(std::memory_order_relaxed);
            }
        }

        std::construct_at(slot->ptr(), std::forward<Args>(args)...);
        slot->sequence.store(pos + 1, std::memory_order_release);
        return true;
    }

    [[nodiscard]] bool tryPush(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
        return tryEmplace(value);
    }

    [[nodiscard]] bool tryPush(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return tryEmplace(std::move(value));
    }

    /// Single-consumer only: pops the next ready element.
    [[nodiscard]] bool tryPop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>) {
        Slot& slot = slots_[dequeuePos_ & kMask];
        const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
        const auto diff =
            static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(dequeuePos_ + 1);

        if (diff != 0) {
            return false; // Empty or producer still constructing element
        }

        out = std::move(*slot.ptr());
        std::destroy_at(slot.ptr());
        const std::size_t nextReleaseSeq = dequeuePos_ + Capacity;
        ++dequeuePos_;
        slot.sequence.store(nextReleaseSeq, std::memory_order_release);
        return true;
    }

    [[nodiscard]] std::optional<T> tryPop() noexcept(std::is_nothrow_move_constructible_v<T>) {
        Slot& slot = slots_[dequeuePos_ & kMask];
        const std::size_t seq = slot.sequence.load(std::memory_order_acquire);
        const auto diff =
            static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(dequeuePos_ + 1);

        if (diff != 0) {
            return std::nullopt;
        }

        std::optional<T> result(std::move(*slot.ptr()));
        std::destroy_at(slot.ptr());
        const std::size_t nextReleaseSeq = dequeuePos_ + Capacity;
        ++dequeuePos_;
        slot.sequence.store(nextReleaseSeq, std::memory_order_release);
        return result;
    }

private:
    struct alignas(kCacheLineSize) Slot {
        std::atomic<std::size_t> sequence{0};
        alignas(T) std::byte storage[sizeof(T)];

        [[nodiscard]] T* ptr() noexcept {
            return std::launder(reinterpret_cast<T*>(storage));
        }
    };

    alignas(kCacheLineSize) std::atomic<std::size_t> enqueuePos_{0};
    alignas(kCacheLineSize) std::size_t dequeuePos_{0};
    alignas(kCacheLineSize) std::array<Slot, Capacity> slots_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace remoteplay::core
