#pragma once

#include "remoteplay/core/Error.hpp"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::core {

/// Fixed-size 32-byte cryptographic device identifier (Ed25519 public key / SHA-256 fingerprint).
class DeviceId {
public:
    static constexpr std::size_t kSize = 32;

    constexpr DeviceId() noexcept = default;
    constexpr explicit DeviceId(std::array<std::uint8_t, kSize> bytes) noexcept : bytes_(bytes) {}

    [[nodiscard]] constexpr std::span<const std::uint8_t, kSize> bytes() const noexcept {
        return bytes_;
    }

    [[nodiscard]] constexpr bool isZero() const noexcept {
        return std::ranges::all_of(bytes_, [](std::uint8_t b) { return b == 0; });
    }

    [[nodiscard]] std::string toHex() const;
    [[nodiscard]] static Result<DeviceId> fromHex(std::string_view hex);

    [[nodiscard]] constexpr auto operator<=>(const DeviceId&) const noexcept = default;

private:
    std::array<std::uint8_t, kSize> bytes_{};
};

/// Fixed-size 16-byte unique session identifier (128-bit UUID/token).
class SessionId {
public:
    static constexpr std::size_t kSize = 16;

    constexpr SessionId() noexcept = default;
    constexpr explicit SessionId(std::array<std::uint8_t, kSize> bytes) noexcept : bytes_(bytes) {}

    [[nodiscard]] constexpr std::span<const std::uint8_t, kSize> bytes() const noexcept {
        return bytes_;
    }

    [[nodiscard]] constexpr bool isZero() const noexcept {
        return std::ranges::all_of(bytes_, [](std::uint8_t b) { return b == 0; });
    }

    [[nodiscard]] std::string toHex() const;
    [[nodiscard]] static Result<SessionId> fromHex(std::string_view hex);

    [[nodiscard]] constexpr auto operator<=>(const SessionId&) const noexcept = default;

private:
    std::array<std::uint8_t, kSize> bytes_{};
};

} // namespace remoteplay::core

namespace std {

template <> struct hash<remoteplay::core::DeviceId> {
    [[nodiscard]] std::size_t operator()(const remoteplay::core::DeviceId& id) const noexcept {
        std::size_t h = 14695981039346656037ULL;
        for (const auto b : id.bytes()) {
            h ^= static_cast<std::size_t>(b);
            h *= 1099511628211ULL;
        }
        return h;
    }
};

template <> struct hash<remoteplay::core::SessionId> {
    [[nodiscard]] std::size_t operator()(const remoteplay::core::SessionId& id) const noexcept {
        std::size_t h = 14695981039346656037ULL;
        for (const auto b : id.bytes()) {
            h ^= static_cast<std::size_t>(b);
            h *= 1099511628211ULL;
        }
        return h;
    }
};

} // namespace std
