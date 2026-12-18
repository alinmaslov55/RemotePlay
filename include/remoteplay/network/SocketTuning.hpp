#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/network/NetworkTypes.hpp"

#include <cstdint>
#include <string_view>
#include <vector>

namespace remoteplay::network {

struct SocketTuningResult {
    std::uint32_t actualSendBufferBytes{0};
    std::uint32_t actualRecvBufferBytes{0};
    bool dualStackEnabled{false};
    bool dontFragmentEnabled{false};
    bool connResetDisabled{false};
};

/// Applies dual-stack IPv4/IPv6, Don't-Fragment, Windows SIO_UDP_CONNRESET disable,
/// and 8-16 MiB SO_SNDBUF / SO_RCVBUF kernel buffer tuning to an OS UDP socket descriptor.
[[nodiscard]] core::Result<SocketTuningResult>
applyUdpSocketTuning(std::uintptr_t nativeSocket, bool isIpv6Socket,
                     const SocketBufferConfig& config = {});

/// Returns true if `address` is a private LAN, link-local, or loopback IPv4/IPv6 address.
[[nodiscard]] bool isPrivateLanIpAddress(std::string_view address) noexcept;

/// Parses and classifies an RFC 8445 ICE candidate SDP attribute string (type, IP family, LAN
/// flag).
[[nodiscard]] IceCandidate classifyIceCandidate(std::string_view candidateSdp,
                                                std::string_view mid = {});

/// Sorts ICE candidates placing LAN host candidates first (IPv4/IPv6), followed by other host,
/// peer-reflexive, server-reflexive, and finally relayed candidates.
void prioritizeLanHostCandidates(std::vector<IceCandidate>& candidates) noexcept;

} // namespace remoteplay::network
