#pragma once

#include "remoteplay/core/Permissions.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

namespace remoteplay::security {

/// Thread-safe, zero-allocation hot-path Host permission gate enforcing bitmask
/// capabilities and emergency kill override on every frame/audio/input event.
class PermissionManager final {
public:
    using ChangeCallback = std::function<void(core::PermissionFlags previous,
                                              core::PermissionFlags current, std::uint32_t epoch)>;

    explicit PermissionManager(
        core::PermissionFlags initialFlags = core::PermissionFlags::coOpGaming()) noexcept
        : mask_(initialFlags.raw()) {}

    /// Wait-free single-instruction permission check safe on capture/encode/input hot paths.
    [[nodiscard]] bool has(core::Permission perm) const noexcept {
        if (emergencyInputKill_.load(std::memory_order_acquire) &&
            (perm == core::Permission::Keyboard || perm == core::Permission::Mouse ||
             perm == core::Permission::Gamepad)) {
            return false;
        }
        const auto bit = static_cast<std::uint32_t>(perm);
        return bit != 0U && (mask_.load(std::memory_order_acquire) & bit) == bit;
    }

    [[nodiscard]] core::PermissionFlags snapshot() const noexcept {
        core::PermissionFlags flags(mask_.load(std::memory_order_acquire));
        if (emergencyInputKill_.load(std::memory_order_acquire)) {
            flags.revokeAllInput();
        }
        return flags;
    }

    [[nodiscard]] core::PermissionFlags configuredFlags() const noexcept {
        return core::PermissionFlags(mask_.load(std::memory_order_acquire));
    }

    [[nodiscard]] std::uint32_t epoch() const noexcept {
        return epoch_.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool isEmergencyInputKilled() const noexcept {
        return emergencyInputKill_.load(std::memory_order_acquire);
    }

    std::uint32_t setPermissions(core::PermissionFlags flags);
    std::uint32_t grant(core::Permission perm);
    std::uint32_t revoke(core::Permission perm);
    std::uint32_t applyPreset(core::PermissionFlags preset);
    std::uint32_t setEmergencyInputKill(bool killed);

    std::uint64_t addChangeListener(ChangeCallback cb);
    void removeChangeListener(std::uint64_t listenerId);

private:
    std::uint32_t updateMaskLocked(std::uint32_t nextMask);

    std::atomic<std::uint32_t> mask_{0U};
    std::atomic<std::uint32_t> epoch_{1U};
    std::atomic<bool> emergencyInputKill_{false};

    mutable std::mutex mutex_{};
    std::uint64_t nextListenerId_{1U};
    std::vector<std::pair<std::uint64_t, ChangeCallback>> listeners_{};
};

} // namespace remoteplay::security
