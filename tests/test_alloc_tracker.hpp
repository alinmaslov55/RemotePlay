#pragma once

#include <cstddef>

namespace remoteplay::test {

/// RAII thread-local heap allocation counter for verifying zero-allocation hot paths.
class ScopedAllocationCounter {
public:
    ScopedAllocationCounter() noexcept;
    ~ScopedAllocationCounter() noexcept;

    ScopedAllocationCounter(const ScopedAllocationCounter&) = delete;
    ScopedAllocationCounter& operator=(const ScopedAllocationCounter&) = delete;

    [[nodiscard]] std::size_t allocations() const noexcept;

private:
    bool previousActive_{false};
    std::size_t previousCount_{0};
};

} // namespace remoteplay::test
