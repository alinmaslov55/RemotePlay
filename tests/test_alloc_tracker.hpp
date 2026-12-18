#pragma once

#include <cstddef>

namespace remoteplay::test {

/// RAII thread-local heap allocation counter for verifying zero-allocation hot paths.
/// Automatically becomes a safe no-op under AddressSanitizer to avoid allocator conflicts.
class ScopedAllocationCounter {
public:
    ScopedAllocationCounter() noexcept;
    ~ScopedAllocationCounter() noexcept;

    ScopedAllocationCounter(const ScopedAllocationCounter&) = delete;
    ScopedAllocationCounter& operator=(const ScopedAllocationCounter&) = delete;

    [[nodiscard]] static constexpr bool isTrackingEnabled() noexcept {
#if defined(__SANITIZE_ADDRESS__)
        return false;
#else
        return true;
#endif
    }

    [[nodiscard]] std::size_t allocations() const noexcept;

private:
    bool previousActive_{false};
    std::size_t previousCount_{0};
};

} // namespace remoteplay::test
