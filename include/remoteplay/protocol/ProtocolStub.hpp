#pragma once

#include <cstdint>

namespace remoteplay::protocol {

/// Current wire protocol major version shared between Host, Guest, and Signaling Server.
inline constexpr std::uint16_t kWireProtocolVersion = 1;

/// Returns the wire protocol version compiled into rp_protocol.
[[nodiscard]] std::uint16_t wireProtocolVersion() noexcept;

} // namespace remoteplay::protocol
