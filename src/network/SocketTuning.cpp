#include "remoteplay/network/SocketTuning.hpp"

#include "remoteplay/core/Logging.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <string>

#ifdef _WIN32
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
// clang-format on
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace remoteplay::network {

namespace {

[[nodiscard]] bool isPrivateIpv4Bytes(const std::uint8_t b[4]) noexcept {
    // 10.0.0.0/8 (RFC 1918)
    if (b[0] == 10U) {
        return true;
    }
    // 172.16.0.0/12 (RFC 1918)
    if (b[0] == 172U && (b[1] & 0xF0U) == 16U) {
        return true;
    }
    // 192.168.0.0/16 (RFC 1918)
    if (b[0] == 192U && b[1] == 168U) {
        return true;
    }
    // 127.0.0.0/8 (loopback)
    if (b[0] == 127U) {
        return true;
    }
    // 169.254.0.0/16 (APIPA link-local)
    if (b[0] == 169U && b[1] == 254U) {
        return true;
    }
    return false;
}

[[nodiscard]] bool parseIpv4(std::string_view addr, std::uint8_t out[4]) noexcept {
    if (addr.empty() || addr.size() > 15U) {
        return false;
    }
    char buf[16]{};
    std::memcpy(buf, addr.data(), addr.size());
    in_addr parsed{};
    if (inet_pton(AF_INET, buf, &parsed) != 1) {
        return false;
    }
    std::memcpy(out, &parsed, 4U);
    return true;
}

[[nodiscard]] bool parseIpv6(std::string_view addr, std::uint8_t out[16]) noexcept {
    if (addr.size() >= 2U && addr.front() == '[' && addr.back() == ']') {
        addr = addr.substr(1U, addr.size() - 2U);
    }
    if (const auto zonePos = addr.find('%'); zonePos != std::string_view::npos) {
        addr = addr.substr(0U, zonePos);
    }
    if (addr.empty() || addr.size() >= 64U) {
        return false;
    }
    char buf[64]{};
    std::memcpy(buf, addr.data(), addr.size());
    in6_addr parsed{};
    if (inet_pton(AF_INET6, buf, &parsed) != 1) {
        return false;
    }
    std::memcpy(out, &parsed, 16U);
    return true;
}

[[nodiscard]] int candidateRank(const IceCandidate& c) noexcept {
    switch (c.type) {
    case IceCandidateType::Host:
        if (c.isLanAddress) {
            return (c.family == IpFamily::Ipv4) ? 0 : 1;
        }
        return (c.family == IpFamily::Ipv4) ? 2 : 3;
    case IceCandidateType::PeerReflexive:
        return 4;
    case IceCandidateType::ServerReflexive:
        return 5;
    case IceCandidateType::Relayed:
        return 6;
    case IceCandidateType::Unknown:
        return 7;
    }
    return 7;
}

[[nodiscard]] std::uint32_t negotiateSocketBuffer(
#ifdef _WIN32
    SOCKET sock,
#else
    int sock,
#endif
    int optName, std::uint32_t requestedBytes) noexcept {
    const std::array<std::uint32_t, 5> ladder = {
        requestedBytes,     16U * 1024U * 1024U, 8U * 1024U * 1024U,
        4U * 1024U * 1024U, 1U * 1024U * 1024U,
    };

    for (const std::uint32_t target : ladder) {
        if (target == 0U || target > requestedBytes) {
            continue;
        }
        const int val = static_cast<int>(target);
        if (setsockopt(sock, SOL_SOCKET, optName, reinterpret_cast<const char*>(&val),
                       sizeof(val)) == 0) {
            break;
        }
    }

    int actual = 0;
    socklen_t actualLen = static_cast<socklen_t>(sizeof(actual));
    if (getsockopt(sock, SOL_SOCKET, optName, reinterpret_cast<char*>(&actual), &actualLen) == 0 &&
        actual > 0) {
        return static_cast<std::uint32_t>(actual);
    }
    return 0U;
}

} // namespace

std::string_view peerConnectionStateName(PeerConnectionState state) noexcept {
    switch (state) {
    case PeerConnectionState::New:
        return "New";
    case PeerConnectionState::Connecting:
        return "Connecting";
    case PeerConnectionState::Connected:
        return "Connected";
    case PeerConnectionState::Disconnected:
        return "Disconnected";
    case PeerConnectionState::Failed:
        return "Failed";
    case PeerConnectionState::Closed:
        return "Closed";
    }
    return "Unknown";
}

std::string_view iceConnectionStateName(IceConnectionState state) noexcept {
    switch (state) {
    case IceConnectionState::New:
        return "New";
    case IceConnectionState::Checking:
        return "Checking";
    case IceConnectionState::Connected:
        return "Connected";
    case IceConnectionState::Completed:
        return "Completed";
    case IceConnectionState::Failed:
        return "Failed";
    case IceConnectionState::Disconnected:
        return "Disconnected";
    case IceConnectionState::Closed:
        return "Closed";
    }
    return "Unknown";
}

std::string_view iceCandidateTypeName(IceCandidateType type) noexcept {
    switch (type) {
    case IceCandidateType::Unknown:
        return "unknown";
    case IceCandidateType::Host:
        return "host";
    case IceCandidateType::ServerReflexive:
        return "srflx";
    case IceCandidateType::PeerReflexive:
        return "prflx";
    case IceCandidateType::Relayed:
        return "relay";
    }
    return "unknown";
}

core::Result<SocketTuningResult> applyUdpSocketTuning(std::uintptr_t nativeSocket,
                                                      bool isIpv6Socket,
                                                      const SocketBufferConfig& config) {
#ifdef _WIN32
    const auto sock = static_cast<SOCKET>(nativeSocket);
    if (sock == INVALID_SOCKET) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "applyUdpSocketTuning received INVALID_SOCKET");
    }
#else
    const int sock = static_cast<int>(nativeSocket);
    if (sock < 0) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "applyUdpSocketTuning received invalid socket fd");
    }
#endif

    SocketTuningResult result{};

    if (isIpv6Socket && config.enableDualStackIpv6) {
        const int v6Only = 0;
        if (setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6Only),
                       sizeof(v6Only)) == 0) {
            result.dualStackEnabled = true;
        }
    }

    if (config.enableDontFragment) {
#ifdef _WIN32
        const DWORD df = 1U;
        if (!isIpv6Socket) {
            if (setsockopt(sock, IPPROTO_IP, IP_DONTFRAGMENT, reinterpret_cast<const char*>(&df),
                           sizeof(df)) == 0) {
                result.dontFragmentEnabled = true;
            }
        } else {
#ifdef IPV6_DONTFRAG
            if (setsockopt(sock, IPPROTO_IPV6, IPV6_DONTFRAG, reinterpret_cast<const char*>(&df),
                           sizeof(df)) == 0) {
                result.dontFragmentEnabled = true;
            }
#endif
        }
#else
#ifdef IP_PMTUDISC_DO
        const int val = IP_PMTUDISC_DO;
        if (setsockopt(sock, IPPROTO_IP, IP_MTU_DISCOVER, &val, sizeof(val)) == 0) {
            result.dontFragmentEnabled = true;
        }
#endif
#endif
    }

#ifdef _WIN32
    if (config.disableUdpConnReset) {
        BOOL newBehavior = FALSE;
        DWORD bytesReturned = 0;
        if (WSAIoctl(sock, SIO_UDP_CONNRESET, &newBehavior, sizeof(newBehavior), nullptr, 0,
                     &bytesReturned, nullptr, nullptr) == 0) {
            result.connResetDisabled = true;
        }
    }
#endif

    result.actualSendBufferBytes = negotiateSocketBuffer(sock, SO_SNDBUF, config.sendBufferBytes);
    result.actualRecvBufferBytes = negotiateSocketBuffer(sock, SO_RCVBUF, config.recvBufferBytes);

    if (result.actualSendBufferBytes < config.minAcceptableBytes ||
        result.actualRecvBufferBytes < config.minAcceptableBytes) {
        RP_LOG_WARN(
            core::LogCategory::Network,
            "UDP socket buffer below target minimum (actual send={} B, recv={} B, min={} B)",
            result.actualSendBufferBytes, result.actualRecvBufferBytes, config.minAcceptableBytes);
    }

    return result;
}

bool isPrivateLanIpAddress(std::string_view address) noexcept {
    std::uint8_t v4[4]{};
    if (parseIpv4(address, v4)) {
        return isPrivateIpv4Bytes(v4);
    }

    std::uint8_t v6[16]{};
    if (parseIpv6(address, v6)) {
        // Loopback ::1
        bool isLoopback = (v6[15] == 1U);
        for (std::size_t i = 0; i < 15U && isLoopback; ++i) {
            if (v6[i] != 0U) {
                isLoopback = false;
            }
        }
        if (isLoopback) {
            return true;
        }
        // ULA fc00::/7
        if ((v6[0] & 0xFEU) == 0xFCU) {
            return true;
        }
        // Link-local fe80::/10
        if (v6[0] == 0xFEU && (v6[1] & 0xC0U) == 0x80U) {
            return true;
        }
        // IPv4-mapped ::ffff:a.b.c.d
        bool isV4Mapped = (v6[10] == 0xFFU && v6[11] == 0xFFU);
        for (std::size_t i = 0; i < 10U && isV4Mapped; ++i) {
            if (v6[i] != 0U) {
                isV4Mapped = false;
            }
        }
        if (isV4Mapped) {
            return isPrivateIpv4Bytes(&v6[12]);
        }
    }
    return false;
}

IceCandidate classifyIceCandidate(std::string_view candidateSdp, std::string_view mid) {
    IceCandidate out{};
    out.candidate = std::string(candidateSdp);
    out.mid = std::string(mid);

    // Tokenize RFC 8445 candidate attribute:
    // [a=]candidate:<foundation> <component> <transport> <priority> <address> <port> typ <type> ...
    std::vector<std::string_view> tokens;
    tokens.reserve(12U);
    std::size_t pos = 0U;
    while (pos < candidateSdp.size()) {
        while (pos < candidateSdp.size() &&
               (candidateSdp[pos] == ' ' || candidateSdp[pos] == '\t' ||
                candidateSdp[pos] == '\r' || candidateSdp[pos] == '\n')) {
            ++pos;
        }
        if (pos >= candidateSdp.size()) {
            break;
        }
        std::size_t end = pos;
        while (end < candidateSdp.size() && candidateSdp[end] != ' ' && candidateSdp[end] != '\t' &&
               candidateSdp[end] != '\r' && candidateSdp[end] != '\n') {
            ++end;
        }
        tokens.push_back(candidateSdp.substr(pos, end - pos));
        pos = end;
    }

    if (tokens.size() >= 6U) {
        std::uint32_t prio = 0U;
        const auto [pPtr, pEc] =
            std::from_chars(tokens[3].data(), tokens[3].data() + tokens[3].size(), prio);
        if (pEc == std::errc{}) {
            out.priority = prio;
        }

        out.address = std::string(tokens[4]);

        std::uint16_t port = 0U;
        const auto [portPtr, portEc] =
            std::from_chars(tokens[5].data(), tokens[5].data() + tokens[5].size(), port);
        if (portEc == std::errc{}) {
            out.port = port;
        }

        std::uint8_t v4[4]{};
        std::uint8_t v6[16]{};
        if (parseIpv4(out.address, v4)) {
            out.family = IpFamily::Ipv4;
            out.isLanAddress = isPrivateIpv4Bytes(v4);
        } else if (parseIpv6(out.address, v6)) {
            out.family = IpFamily::Ipv6;
            out.isLanAddress = isPrivateLanIpAddress(out.address);
        }
    }

    for (std::size_t i = 6U; i + 1U < tokens.size(); ++i) {
        if (tokens[i] == "typ") {
            const std::string_view t = tokens[i + 1U];
            if (t == "host") {
                out.type = IceCandidateType::Host;
            } else if (t == "srflx") {
                out.type = IceCandidateType::ServerReflexive;
            } else if (t == "prflx") {
                out.type = IceCandidateType::PeerReflexive;
            } else if (t == "relay") {
                out.type = IceCandidateType::Relayed;
            }
            break;
        }
    }

    return out;
}

void prioritizeLanHostCandidates(std::vector<IceCandidate>& candidates) noexcept {
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const IceCandidate& a, const IceCandidate& b) noexcept {
                         const int rankA = candidateRank(a);
                         const int rankB = candidateRank(b);
                         if (rankA != rankB) {
                             return rankA < rankB;
                         }
                         return a.priority > b.priority;
                     });
}

} // namespace remoteplay::network
