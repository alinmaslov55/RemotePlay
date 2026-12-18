#pragma once

#include "remoteplay/core/SpscQueue.hpp"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <utility>

namespace remoteplay::core {

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // intentional cache-line alignment padding
#endif

class FixedBlockPool;
class SharedPooledBuffer;

/// Move-only RAII handle to a single pre-allocated block from FixedBlockPool.
/// Automatically returns its block to the pool upon destruction with zero heap allocations.
class PooledBuffer {
public:
    PooledBuffer() noexcept = default;
    ~PooledBuffer() noexcept {
        reset();
    }

    PooledBuffer(const PooledBuffer&) = delete;
    PooledBuffer& operator=(const PooledBuffer&) = delete;

    PooledBuffer(PooledBuffer&& other) noexcept
        : pool_(std::exchange(other.pool_, nullptr)),
          blockIndex_(std::exchange(other.blockIndex_, kInvalidIndex)),
          data_(std::exchange(other.data_, nullptr)), capacity_(std::exchange(other.capacity_, 0)),
          size_(std::exchange(other.size_, 0)) {}

    PooledBuffer& operator=(PooledBuffer&& other) noexcept {
        if (this != &other) {
            reset();
            pool_ = std::exchange(other.pool_, nullptr);
            blockIndex_ = std::exchange(other.blockIndex_, kInvalidIndex);
            data_ = std::exchange(other.data_, nullptr);
            capacity_ = std::exchange(other.capacity_, 0);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return pool_ != nullptr && data_ != nullptr;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return valid();
    }

    [[nodiscard]] std::byte* data() noexcept {
        return data_;
    }

    [[nodiscard]] const std::byte* data() const noexcept {
        return data_;
    }

    [[nodiscard]] std::size_t capacity() const noexcept {
        return capacity_;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    void setSize(std::size_t newSize) noexcept {
        assert(newSize <= capacity_);
        size_ = newSize <= capacity_ ? newSize : capacity_;
    }

    [[nodiscard]] std::span<std::byte> writableSpan() noexcept {
        return {data_, capacity_};
    }

    [[nodiscard]] std::span<const std::byte> view() const noexcept {
        return {data_, size_};
    }

    /// Promotes this unique buffer into a zero-copy reference-counted SharedPooledBuffer
    /// (used for multi-guest single-encode fan-out without copying encoded bitstreams).
    [[nodiscard]] SharedPooledBuffer intoShared() noexcept;

    void reset() noexcept;

private:
    friend class FixedBlockPool;
    static constexpr std::uint32_t kInvalidIndex = 0xFFFFFFFFU;

    PooledBuffer(FixedBlockPool* pool, std::uint32_t blockIndex, std::byte* data,
                 std::size_t capacity) noexcept
        : pool_(pool), blockIndex_(blockIndex), data_(data), capacity_(capacity), size_(0) {}

    FixedBlockPool* pool_{nullptr};
    std::uint32_t blockIndex_{kInvalidIndex};
    std::byte* data_{nullptr};
    std::size_t capacity_{0};
    std::size_t size_{0};
};

/// Intrusively reference-counted, zero-copy view over a FixedBlockPool block.
/// Copying increments an atomic counter in the block header; final destruction returns the block.
class SharedPooledBuffer {
public:
    SharedPooledBuffer() noexcept = default;
    ~SharedPooledBuffer() noexcept {
        reset();
    }

    SharedPooledBuffer(const SharedPooledBuffer& other) noexcept;
    SharedPooledBuffer& operator=(const SharedPooledBuffer& other) noexcept;

    SharedPooledBuffer(SharedPooledBuffer&& other) noexcept
        : pool_(std::exchange(other.pool_, nullptr)),
          blockIndex_(std::exchange(other.blockIndex_, kInvalidIndex)),
          data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

    SharedPooledBuffer& operator=(SharedPooledBuffer&& other) noexcept {
        if (this != &other) {
            reset();
            pool_ = std::exchange(other.pool_, nullptr);
            blockIndex_ = std::exchange(other.blockIndex_, kInvalidIndex);
            data_ = std::exchange(other.data_, nullptr);
            size_ = std::exchange(other.size_, 0);
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept {
        return pool_ != nullptr && data_ != nullptr;
    }

    [[nodiscard]] std::span<const std::byte> view() const noexcept {
        return {data_, size_};
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] std::uint32_t useCount() const noexcept;

    void reset() noexcept;

private:
    friend class PooledBuffer;
    static constexpr std::uint32_t kInvalidIndex = 0xFFFFFFFFU;

    SharedPooledBuffer(FixedBlockPool* pool, std::uint32_t blockIndex, const std::byte* data,
                       std::size_t size) noexcept
        : pool_(pool), blockIndex_(blockIndex), data_(data), size_(size) {}

    FixedBlockPool* pool_{nullptr};
    std::uint32_t blockIndex_{kInvalidIndex};
    const std::byte* data_{nullptr};
    std::size_t size_{0};
};

/// Pre-allocated fixed-block slab memory pool with an ABA-free 64-bit tagged lock-free free-list.
/// Guarantees zero dynamic heap allocations during steady-state acquire/release across threads.
class FixedBlockPool {
public:
    FixedBlockPool(std::size_t blockSizeBytes, std::uint32_t blockCount)
        : blockSize_(blockSizeBytes > 0 ? blockSizeBytes : 64U), blockCount_(blockCount),
          alignedStride_(alignUp(sizeof(BlockHeader) + blockSize_, kCacheLineSize)) {
        if (blockCount_ == 0U) {
            return;
        }

        const std::size_t totalBytes = static_cast<std::size_t>(blockCount_) * alignedStride_;
        arena_ =
            static_cast<std::byte*>(::operator new(totalBytes, std::align_val_t{kCacheLineSize}));

        for (std::uint32_t i = 0; i < blockCount_; ++i) {
            auto* hdr = headerAt(i);
            std::construct_at(hdr);
            hdr->nextIndex = (i + 1U < blockCount_) ? (i + 1U) : kEndOfList;
            hdr->refCount.store(0U, std::memory_order_relaxed);
        }

        freeHead_.store(packTaggedHead(0U, 0U), std::memory_order_release);
        availableCount_.store(blockCount_, std::memory_order_release);
    }

    ~FixedBlockPool() noexcept {
        if (arena_ != nullptr) {
            for (std::uint32_t i = 0; i < blockCount_; ++i) {
                std::destroy_at(headerAt(i));
            }
            ::operator delete(arena_, std::align_val_t{kCacheLineSize});
            arena_ = nullptr;
        }
    }

    FixedBlockPool(const FixedBlockPool&) = delete;
    FixedBlockPool& operator=(const FixedBlockPool&) = delete;
    FixedBlockPool(FixedBlockPool&&) = delete;
    FixedBlockPool& operator=(FixedBlockPool&&) = delete;

    /// Lock-free O(1) block acquisition. Returns an empty PooledBuffer when exhausted.
    [[nodiscard]] PooledBuffer acquire() noexcept {
        std::uint64_t head = freeHead_.load(std::memory_order_acquire);
        for (;;) {
            const std::uint32_t idx = unpackIndex(head);
            if (idx == kEndOfList) {
                return {};
            }

            const std::uint32_t tag = unpackTag(head);
            const std::uint32_t nextIdx = headerAt(idx)->nextIndex;
            const std::uint64_t nextHead = packTaggedHead(nextIdx, tag + 1U);

            if (freeHead_.compare_exchange_weak(head, nextHead, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
                headerAt(idx)->refCount.store(1U, std::memory_order_relaxed);
                availableCount_.fetch_sub(1U, std::memory_order_relaxed);
                return PooledBuffer(this, idx, payloadAt(idx), blockSize_);
            }
        }
    }

    [[nodiscard]] std::size_t blockSize() const noexcept {
        return blockSize_;
    }

    [[nodiscard]] std::uint32_t capacityBlocks() const noexcept {
        return blockCount_;
    }

    [[nodiscard]] std::uint32_t availableBlocks() const noexcept {
        return availableCount_.load(std::memory_order_acquire);
    }

private:
    friend class PooledBuffer;
    friend class SharedPooledBuffer;

    static constexpr std::uint32_t kEndOfList = 0xFFFFFFFFU;

    struct alignas(kCacheLineSize) BlockHeader {
        std::uint32_t nextIndex{kEndOfList};
        std::atomic<std::uint32_t> refCount{0};
    };

    [[nodiscard]] static constexpr std::size_t alignUp(std::size_t value,
                                                       std::size_t alignment) noexcept {
        return (value + alignment - 1U) & ~(alignment - 1U);
    }

    [[nodiscard]] static constexpr std::uint64_t packTaggedHead(std::uint32_t index,
                                                                std::uint32_t tag) noexcept {
        return (static_cast<std::uint64_t>(tag) << 32U) | static_cast<std::uint64_t>(index);
    }

    [[nodiscard]] static constexpr std::uint32_t unpackIndex(std::uint64_t tagged) noexcept {
        return static_cast<std::uint32_t>(tagged & 0xFFFFFFFFULL);
    }

    [[nodiscard]] static constexpr std::uint32_t unpackTag(std::uint64_t tagged) noexcept {
        return static_cast<std::uint32_t>(tagged >> 32U);
    }

    [[nodiscard]] BlockHeader* headerAt(std::uint32_t idx) noexcept {
        return std::launder(reinterpret_cast<BlockHeader*>(arena_ + static_cast<std::size_t>(idx) *
                                                                        alignedStride_));
    }

    [[nodiscard]] const BlockHeader* headerAt(std::uint32_t idx) const noexcept {
        return std::launder(reinterpret_cast<const BlockHeader*>(
            arena_ + static_cast<std::size_t>(idx) * alignedStride_));
    }

    [[nodiscard]] std::byte* payloadAt(std::uint32_t idx) noexcept {
        return arena_ + static_cast<std::size_t>(idx) * alignedStride_ + sizeof(BlockHeader);
    }

    void addRef(std::uint32_t idx) noexcept {
        headerAt(idx)->refCount.fetch_add(1U, std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint32_t refCount(std::uint32_t idx) const noexcept {
        return headerAt(idx)->refCount.load(std::memory_order_acquire);
    }

    void releaseRef(std::uint32_t idx) noexcept {
        if (headerAt(idx)->refCount.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            returnBlockToFreeList(idx);
        }
    }

    void returnBlockToFreeList(std::uint32_t idx) noexcept {
        std::uint64_t head = freeHead_.load(std::memory_order_acquire);
        for (;;) {
            const std::uint32_t currentIdx = unpackIndex(head);
            const std::uint32_t tag = unpackTag(head);
            headerAt(idx)->nextIndex = currentIdx;
            const std::uint64_t nextHead = packTaggedHead(idx, tag + 1U);

            if (freeHead_.compare_exchange_weak(head, nextHead, std::memory_order_acq_rel,
                                                std::memory_order_acquire)) {
                availableCount_.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
        }
    }

    std::size_t blockSize_{0};
    std::uint32_t blockCount_{0};
    std::size_t alignedStride_{0};
    std::byte* arena_{nullptr};

    alignas(kCacheLineSize) std::atomic<std::uint64_t> freeHead_{packTaggedHead(kEndOfList, 0U)};
    alignas(kCacheLineSize) std::atomic<std::uint32_t> availableCount_{0U};
};

inline void PooledBuffer::reset() noexcept {
    if (pool_ != nullptr && blockIndex_ != kInvalidIndex) {
        pool_->releaseRef(blockIndex_);
    }
    pool_ = nullptr;
    blockIndex_ = kInvalidIndex;
    data_ = nullptr;
    capacity_ = 0;
    size_ = 0;
}

inline SharedPooledBuffer PooledBuffer::intoShared() noexcept {
    if (!valid()) {
        return {};
    }
    SharedPooledBuffer shared(pool_, blockIndex_, data_, size_);
    // Ownership of the initial refcount transfers directly to SharedPooledBuffer.
    pool_ = nullptr;
    blockIndex_ = kInvalidIndex;
    data_ = nullptr;
    capacity_ = 0;
    size_ = 0;
    return shared;
}

inline SharedPooledBuffer::SharedPooledBuffer(const SharedPooledBuffer& other) noexcept
    : pool_(other.pool_), blockIndex_(other.blockIndex_), data_(other.data_), size_(other.size_) {
    if (pool_ != nullptr && blockIndex_ != kInvalidIndex) {
        pool_->addRef(blockIndex_);
    }
}

inline SharedPooledBuffer& SharedPooledBuffer::operator=(const SharedPooledBuffer& other) noexcept {
    if (this != &other) {
        reset();
        pool_ = other.pool_;
        blockIndex_ = other.blockIndex_;
        data_ = other.data_;
        size_ = other.size_;
        if (pool_ != nullptr && blockIndex_ != kInvalidIndex) {
            pool_->addRef(blockIndex_);
        }
    }
    return *this;
}

inline std::uint32_t SharedPooledBuffer::useCount() const noexcept {
    if (pool_ == nullptr || blockIndex_ == kInvalidIndex) {
        return 0U;
    }
    return pool_->refCount(blockIndex_);
}

inline void SharedPooledBuffer::reset() noexcept {
    if (pool_ != nullptr && blockIndex_ != kInvalidIndex) {
        pool_->releaseRef(blockIndex_);
    }
    pool_ = nullptr;
    blockIndex_ = kInvalidIndex;
    data_ = nullptr;
    size_ = 0;
}

#if defined(_MSC_VER)
#pragma warning(pop)
#endif

} // namespace remoteplay::core
