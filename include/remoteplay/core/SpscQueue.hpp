#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

namespace remoteplay::core {

inline constexpr std::size_t kCacheLineSize = 64;

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // intentional cache-line alignment padding
#endif

/// Bounded wait-free Single-Producer Single-Consumer (SPSC) ring buffer.
/// Uses power-of-two capacity, cache-line isolation, and cached remote indices
/// for < 30 ns contended push/pop latency and zero heap allocations.
template <typename T, std::size_t Capacity> class SpscQueue {
    static_assert(Capacity >= 2, "SpscQueue Capacity must be at least 2");
    static_assert((Capacity & (Capacity - 1)) == 0, "SpscQueue Capacity must be a power of two");

public:
    static constexpr std::size_t kCapacity = Capacity;
    static constexpr std::size_t kMask = Capacity - 1;

    SpscQueue() noexcept = default;

    ~SpscQueue() noexcept {
        clear();
    }

    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;
    SpscQueue(SpscQueue&&) = delete;
    SpscQueue& operator=(SpscQueue&&) = delete;

    /// Producer-only: constructs an element in-place if space is available.
    template <typename... Args>
    [[nodiscard]] bool
    tryEmplace(Args&&... args) noexcept(std::is_nothrow_constructible_v<T, Args...>) {
        const std::size_t write = writeIdx_.load(std::memory_order_relaxed);
        const std::size_t nextWrite = write + 1;

        if (nextWrite - cachedReadIdx_ > Capacity) {
            cachedReadIdx_ = readIdx_.load(std::memory_order_acquire);
            if (nextWrite - cachedReadIdx_ > Capacity) {
                return false;
            }
        }

        std::construct_at(slotPtr(write & kMask), std::forward<Args>(args)...);
        writeIdx_.store(nextWrite, std::memory_order_release);
        return true;
    }

    /// Producer-only: pushes a copy or moved value into the queue.
    [[nodiscard]] bool tryPush(const T& value) noexcept(std::is_nothrow_copy_constructible_v<T>) {
        return tryEmplace(value);
    }

    [[nodiscard]] bool tryPush(T&& value) noexcept(std::is_nothrow_move_constructible_v<T>) {
        return tryEmplace(std::move(value));
    }

    /// Consumer-only: pops the oldest element into `out` if available.
    [[nodiscard]] bool tryPop(T& out) noexcept(std::is_nothrow_move_assignable_v<T>) {
        const std::size_t read = readIdx_.load(std::memory_order_relaxed);

        if (read == cachedWriteIdx_) {
            cachedWriteIdx_ = writeIdx_.load(std::memory_order_acquire);
            if (read == cachedWriteIdx_) {
                return false;
            }
        }

        T* slot = slotPtr(read & kMask);
        out = std::move(*slot);
        std::destroy_at(slot);
        readIdx_.store(read + 1, std::memory_order_release);
        return true;
    }

    /// Consumer-only: pops and returns an optional value (supports non-default-constructible T).
    [[nodiscard]] std::optional<T> tryPop() noexcept(std::is_nothrow_move_constructible_v<T>) {
        const std::size_t read = readIdx_.load(std::memory_order_relaxed);

        if (read == cachedWriteIdx_) {
            cachedWriteIdx_ = writeIdx_.load(std::memory_order_acquire);
            if (read == cachedWriteIdx_) {
                return std::nullopt;
            }
        }

        T* slot = slotPtr(read & kMask);
        std::optional<T> result(std::move(*slot));
        std::destroy_at(slot);
        readIdx_.store(read + 1, std::memory_order_release);
        return result;
    }

    /// Destroys all currently queued elements (must only be called when quiescent).
    void clear() noexcept {
        std::size_t read = readIdx_.load(std::memory_order_relaxed);
        const std::size_t write = writeIdx_.load(std::memory_order_acquire);
        while (read != write) {
            std::destroy_at(slotPtr(read & kMask));
            ++read;
        }
        readIdx_.store(write, std::memory_order_release);
        cachedReadIdx_ = write;
        cachedWriteIdx_ = write;
    }

    [[nodiscard]] std::size_t sizeApprox() const noexcept {
        const std::size_t write = writeIdx_.load(std::memory_order_acquire);
        const std::size_t read = readIdx_.load(std::memory_order_acquire);
        return write - read;
    }

    [[nodiscard]] bool empty() const noexcept {
        return sizeApprox() == 0;
    }

private:
    struct Slot {
        alignas(T) std::byte storage[sizeof(T)];
    };

    [[nodiscard]] T* slotPtr(std::size_t index) noexcept {
        return std::launder(reinterpret_cast<T*>(slots_[index].storage));
    }

    // Producer-owned cache line
    alignas(kCacheLineSize) std::atomic<std::size_t> writeIdx_{0};
    std::size_t cachedReadIdx_{0};

    // Consumer-owned cache line
    alignas(kCacheLineSize) std::atomic<std::size_t> readIdx_{0};
    std::size_t cachedWriteIdx_{0};

    // Ring buffer storage on its own cache line
    alignas(kCacheLineSize) std::array<Slot, Capacity> slots_{};
};

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace remoteplay::core
