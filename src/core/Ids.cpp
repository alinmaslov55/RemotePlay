#include "remoteplay/core/Ids.hpp"

#include <cctype>
#include <optional>

namespace remoteplay::core {

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

[[nodiscard]] std::optional<std::uint8_t> decodeHexNibble(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return static_cast<std::uint8_t>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<std::uint8_t>(10 + (c - 'a'));
    }
    if (c >= 'A' && c <= 'F') {
        return static_cast<std::uint8_t>(10 + (c - 'A'));
    }
    return std::nullopt;
}

template <std::size_t N>
[[nodiscard]] std::string encodeHex(std::span<const std::uint8_t, N> bytes) {
    std::string out;
    out.resize(N * 2);
    for (std::size_t i = 0; i < N; ++i) {
        const auto b = bytes[i];
        out[i * 2] = kHexDigits[(b >> 4U) & 0x0FU];
        out[(i * 2) + 1] = kHexDigits[b & 0x0FU];
    }
    return out;
}

template <std::size_t N>
[[nodiscard]] Result<std::array<std::uint8_t, N>> decodeHex(std::string_view hex,
                                                            std::string_view typeName) {
    if (hex.size() != N * 2) {
        return makeError(ErrorCode::InvalidArgument, std::string(typeName) +
                                                         " hex string must have exact length " +
                                                         std::to_string(N * 2));
    }

    std::array<std::uint8_t, N> out{};
    for (std::size_t i = 0; i < N; ++i) {
        const auto hi = decodeHexNibble(hex[i * 2]);
        const auto lo = decodeHexNibble(hex[(i * 2) + 1]);
        if (!hi.has_value() || !lo.has_value()) {
            return makeError(ErrorCode::InvalidArgument,
                             std::string(typeName) + " contains invalid hex character");
        }
        out[i] = static_cast<std::uint8_t>((*hi << 4U) | *lo);
    }
    return out;
}

} // namespace

std::string DeviceId::toHex() const {
    return encodeHex<kSize>(bytes_);
}

Result<DeviceId> DeviceId::fromHex(std::string_view hex) {
    auto parsed = decodeHex<kSize>(hex, "DeviceId");
    if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
    }
    return DeviceId(*parsed);
}

std::string SessionId::toHex() const {
    return encodeHex<kSize>(bytes_);
}

Result<SessionId> SessionId::fromHex(std::string_view hex) {
    auto parsed = decodeHex<kSize>(hex, "SessionId");
    if (!parsed.has_value()) {
        return std::unexpected(std::move(parsed.error()));
    }
    return SessionId(*parsed);
}

} // namespace remoteplay::core
