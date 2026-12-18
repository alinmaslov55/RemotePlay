#include "test_alloc_tracker.hpp"

#include <cstdlib>
#include <new>

namespace {

thread_local bool g_trackHeapAllocations = false;
thread_local std::size_t g_heapAllocationCount = 0;

} // namespace

#if !defined(__SANITIZE_ADDRESS__)

void* operator new(std::size_t size) {
    if (g_trackHeapAllocations) {
        ++g_heapAllocationCount;
    }
    if (size == 0) {
        size = 1;
    }
    void* ptr = std::malloc(size);
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

#ifdef _WIN32
void* operator new(std::size_t size, std::align_val_t alignment) {
    if (g_trackHeapAllocations) {
        ++g_heapAllocationCount;
    }
    const auto align = static_cast<std::size_t>(alignment);
    const std::size_t allocSize = size == 0 ? align : size;
    void* ptr = _aligned_malloc(allocSize, align);
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    return ptr;
}

void operator delete(void* ptr, std::align_val_t) noexcept {
    _aligned_free(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept {
    _aligned_free(ptr);
}
#endif

#endif // !defined(__SANITIZE_ADDRESS__)

namespace remoteplay::test {

ScopedAllocationCounter::ScopedAllocationCounter() noexcept
    : previousActive_(g_trackHeapAllocations), previousCount_(g_heapAllocationCount) {
    g_heapAllocationCount = 0;
    g_trackHeapAllocations = true;
}

ScopedAllocationCounter::~ScopedAllocationCounter() noexcept {
    g_trackHeapAllocations = previousActive_;
    g_heapAllocationCount = previousCount_;
}

std::size_t ScopedAllocationCounter::allocations() const noexcept {
    return g_heapAllocationCount;
}

} // namespace remoteplay::test
