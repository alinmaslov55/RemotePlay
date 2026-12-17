#pragma once

#include <cstdint>

namespace remoteplay::core {

/// Individual capabilities that the Host can grant or revoke live per Guest.
enum class Permission : std::uint32_t {
    None = 0U,
    ViewScreen = 1U << 0U,
    Audio = 1U << 1U,
    Keyboard = 1U << 2U,
    Mouse = 1U << 3U,
    Gamepad = 1U << 4U,
    Clipboard = 1U << 5U,
    Voice = 1U << 6U,
};

/// Type-safe bitmask wrapper over Permission flags.
class PermissionFlags {
public:
    constexpr PermissionFlags() noexcept = default;
    constexpr explicit PermissionFlags(std::uint32_t mask) noexcept : mask_(mask) {}
    constexpr PermissionFlags(Permission p) noexcept : mask_(static_cast<std::uint32_t>(p)) {}

    [[nodiscard]] constexpr std::uint32_t raw() const noexcept {
        return mask_;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return mask_ == 0U;
    }

    [[nodiscard]] constexpr bool has(Permission p) const noexcept {
        const auto bit = static_cast<std::uint32_t>(p);
        return bit != 0U && (mask_ & bit) == bit;
    }

    constexpr void grant(Permission p) noexcept {
        mask_ |= static_cast<std::uint32_t>(p);
    }

    constexpr void revoke(Permission p) noexcept {
        mask_ &= ~static_cast<std::uint32_t>(p);
    }

    constexpr void revokeAllInput() noexcept {
        revoke(Permission::Keyboard);
        revoke(Permission::Mouse);
        revoke(Permission::Gamepad);
    }

    [[nodiscard]] constexpr PermissionFlags operator|(PermissionFlags other) const noexcept {
        return PermissionFlags(mask_ | other.mask_);
    }

    [[nodiscard]] constexpr PermissionFlags operator&(PermissionFlags other) const noexcept {
        return PermissionFlags(mask_ & other.mask_);
    }

    constexpr PermissionFlags& operator|=(PermissionFlags other) noexcept {
        mask_ |= other.mask_;
        return *this;
    }

    constexpr PermissionFlags& operator&=(PermissionFlags other) noexcept {
        mask_ &= other.mask_;
        return *this;
    }

    [[nodiscard]] constexpr bool operator==(const PermissionFlags&) const noexcept = default;

    // Canonical session presets
    [[nodiscard]] static constexpr PermissionFlags none() noexcept {
        return PermissionFlags(0U);
    }

    [[nodiscard]] static constexpr PermissionFlags spectatorOnly() noexcept {
        return PermissionFlags(Permission::ViewScreen) | PermissionFlags(Permission::Audio);
    }

    [[nodiscard]] static constexpr PermissionFlags coOpGaming() noexcept {
        return spectatorOnly() | PermissionFlags(Permission::Gamepad);
    }

    [[nodiscard]] static constexpr PermissionFlags remoteAdmin() noexcept {
        return spectatorOnly() | PermissionFlags(Permission::Keyboard) |
               PermissionFlags(Permission::Mouse);
    }

    [[nodiscard]] static constexpr PermissionFlags fullRemoteGaming() noexcept {
        return remoteAdmin() | PermissionFlags(Permission::Gamepad);
    }

private:
    std::uint32_t mask_{0U};
};

[[nodiscard]] constexpr PermissionFlags operator|(Permission lhs, Permission rhs) noexcept {
    return PermissionFlags(lhs) | PermissionFlags(rhs);
}

} // namespace remoteplay::core
