#pragma once

#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/Permissions.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace remoteplay::security {

/// Process-wide wait-free emergency input kill flag checked on every input hot path (< 5 ms
/// cutoff).
inline std::atomic<bool> g_remoteInputKilled{false};

enum class PermissionPreset : std::uint8_t {
    CoOpGaming = 0,       ///< ViewScreen + Audio + Gamepad
    FullRemoteGaming = 1, ///< ViewScreen + Audio + Keyboard + Mouse + Gamepad
    SpectatorOnly = 2,    ///< ViewScreen + Audio
    RemoteAdmin = 3,      ///< ViewScreen + Audio + Keyboard + Mouse
};

[[nodiscard]] constexpr core::PermissionFlags flagsForPreset(PermissionPreset preset) noexcept {
    switch (preset) {
    case PermissionPreset::CoOpGaming:
        return core::PermissionFlags::coOpGaming();
    case PermissionPreset::FullRemoteGaming:
        return core::PermissionFlags::fullRemoteGaming();
    case PermissionPreset::SpectatorOnly:
        return core::PermissionFlags::spectatorOnly();
    case PermissionPreset::RemoteAdmin:
        return core::PermissionFlags::remoteAdmin();
    }
    return core::PermissionFlags::coOpGaming();
}

[[nodiscard]] constexpr std::string_view permissionPresetName(PermissionPreset preset) noexcept {
    switch (preset) {
    case PermissionPreset::CoOpGaming:
        return "Co-Op Gaming";
    case PermissionPreset::FullRemoteGaming:
        return "Full Remote Gaming";
    case PermissionPreset::SpectatorOnly:
        return "Spectator Only";
    case PermissionPreset::RemoteAdmin:
        return "Remote Admin";
    }
    return "Co-Op Gaming";
}

/// Thread-safe, zero-allocation hot-path Host permission gate enforcing SEC-004 per-Guest
/// bitmask capabilities and SEC-005 emergency kill override on every video/audio/input event.
class PermissionManager final {
public:
    using ChangeCallback = std::function<void(core::PermissionFlags previous,
                                              core::PermissionFlags current, std::uint32_t epoch)>;

    explicit PermissionManager(
        core::PermissionFlags initialFlags = core::PermissionFlags::coOpGaming()) noexcept
        : mask_(initialFlags.raw()) {}

    /// Wait-free single-instruction permission check safe on capture/encode/audio/input hot paths.
    [[nodiscard]] bool has(core::Permission perm) const noexcept {
        if ((g_remoteInputKilled.load(std::memory_order_acquire) ||
             emergencyInputKill_.load(std::memory_order_acquire)) &&
            (perm == core::Permission::Keyboard || perm == core::Permission::Mouse ||
             perm == core::Permission::Gamepad)) {
            return false;
        }
        const auto bit = static_cast<std::uint32_t>(perm);
        return bit != 0U && (mask_.load(std::memory_order_acquire) & bit) == bit;
    }

    [[nodiscard]] core::PermissionFlags snapshot() const noexcept {
        core::PermissionFlags flags(mask_.load(std::memory_order_acquire));
        if (g_remoteInputKilled.load(std::memory_order_acquire) ||
            emergencyInputKill_.load(std::memory_order_acquire)) {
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
        return g_remoteInputKilled.load(std::memory_order_acquire) ||
               emergencyInputKill_.load(std::memory_order_acquire);
    }

    // Active / session-wide permission mutators (also updates bound active Guest if any)
    std::uint32_t setPermissions(core::PermissionFlags flags);
    std::uint32_t grant(core::Permission perm);
    std::uint32_t revoke(core::Permission perm);
    std::uint32_t applyPreset(core::PermissionFlags preset);
    std::uint32_t applyPreset(PermissionPreset preset);
    std::uint32_t setEmergencyInputKill(bool killed);

    // Per-Guest permission policy registry
    core::PermissionFlags bindActiveGuest(const core::DeviceId& guestId,
                                          core::PermissionFlags fallbackFlags);
    void unbindActiveGuest();
    std::uint32_t setGuestPermissions(const core::DeviceId& guestId, core::PermissionFlags flags);
    std::uint32_t grantForGuest(const core::DeviceId& guestId, core::Permission perm);
    std::uint32_t revokeForGuest(const core::DeviceId& guestId, core::Permission perm);
    std::uint32_t applyPresetForGuest(const core::DeviceId& guestId, PermissionPreset preset);
    [[nodiscard]] std::optional<core::PermissionFlags>
    guestPermissions(const core::DeviceId& guestId) const;
    [[nodiscard]] std::optional<core::DeviceId> activeGuestId() const;

    std::uint64_t addChangeListener(ChangeCallback cb);
    void removeChangeListener(std::uint64_t listenerId);

private:
    core::PermissionFlags* findGuestPolicyLocked(const core::DeviceId& guestId) noexcept;
    const core::PermissionFlags*
    findGuestPolicyLocked(const core::DeviceId& guestId) const noexcept;
    std::uint32_t updateMaskLocked(std::uint32_t nextMask);

    std::atomic<std::uint32_t> mask_{0U};
    std::atomic<std::uint32_t> epoch_{1U};
    std::atomic<bool> emergencyInputKill_{false};

    mutable std::mutex mutex_{};
    std::optional<core::DeviceId> activeGuestId_{};
    std::vector<std::pair<core::DeviceId, core::PermissionFlags>> perGuestPolicies_{};
    std::uint64_t nextListenerId_{1U};
    std::vector<std::pair<std::uint64_t, ChangeCallback>> listeners_{};
};

} // namespace remoteplay::security
