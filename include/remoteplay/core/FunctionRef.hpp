#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

namespace remoteplay::core {

/// Lightweight, non-owning, zero-allocation callable reference (2 pointers).
/// Intended strictly for synchronous hot-path callbacks (e.g., encode/decode per-frame outputs)
/// where std::function heap allocations or type-erasure overhead must be avoided.
template <typename Signature> class FunctionRef;

template <typename Ret, typename... Args> class FunctionRef<Ret(Args...)> {
public:
    constexpr FunctionRef() noexcept = default;
    constexpr FunctionRef(std::nullptr_t) noexcept {}

    template <typename Callable>
        requires(!std::is_same_v<std::remove_cvref_t<Callable>, FunctionRef> &&
                 std::is_invocable_r_v<Ret, Callable&, Args...>)
    constexpr FunctionRef(Callable&& callable) noexcept
        : obj_(const_cast<void*>(static_cast<const void*>(std::addressof(callable)))),
          fn_([](void* ptr, Args... args) -> Ret {
              using Decayed = std::remove_reference_t<Callable>;
              return std::invoke(*static_cast<Decayed*>(ptr), std::forward<Args>(args)...);
          }) {}

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return fn_ != nullptr;
    }

    Ret operator()(Args... args) const {
        return fn_(obj_, std::forward<Args>(args)...);
    }

private:
    using ErasedFn = Ret (*)(void*, Args...);

    void* obj_{nullptr};
    ErasedFn fn_{nullptr};
};

} // namespace remoteplay::core
