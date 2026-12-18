#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstdint>
#include <memory>

namespace remoteplay::network {

/// Differentiated Services Code Point (DSCP) traffic classes preventing Wi-Fi/router bufferbloat.
enum class TrafficClass : std::uint8_t {
    BestEffort = 0U,      ///< CS0 (0x00)
    VideoAf41 = 34U,      ///< AF41 (0x22 -> TOS 0x88) — Real-Time Video Streaming
    AudioEf = 46U,        ///< EF   (0x2E -> TOS 0xB8) — Ultra-Low-Latency Audio
    InputControlEf = 46U, ///< EF   (0x2E -> TOS 0xB8) — Input / Control / Fast NACK
};

/// Returns the 6-bit DSCP value for a given TrafficClass.
[[nodiscard]] constexpr std::uint8_t trafficClassToDscp(TrafficClass tc) noexcept {
    return static_cast<std::uint8_t>(tc);
}

/// Returns the 8-bit IPv4 TOS / IPv6 Traffic Class field (`dscp << 2`, ECN bits 0).
[[nodiscard]] constexpr int trafficClassToIpTos(TrafficClass tc) noexcept {
    return static_cast<int>(static_cast<std::uint8_t>(tc) << 2U);
}

struct QosTaggingResult {
    bool qos2FlowActive{false};
    bool ipTosApplied{false};
    std::uint8_t appliedDscp{0};
};

/// RAII DSCP & Windows QoS2 (`qwave.dll`) tagging controller for UDP sockets.
/// Dynamically loads `qwave.dll` when available and gracefully falls back to `IP_TOS` /
/// `IPV6_TCLASS`.
class SocketQosTagging final {
public:
    SocketQosTagging();
    ~SocketQosTagging();

    SocketQosTagging(const SocketQosTagging&) = delete;
    SocketQosTagging& operator=(const SocketQosTagging&) = delete;
    SocketQosTagging(SocketQosTagging&&) noexcept;
    SocketQosTagging& operator=(SocketQosTagging&&) noexcept;

    /// Applies DSCP / Windows QoS2 tagging for `trafficClass` to `nativeSocket`.
    [[nodiscard]] core::Result<QosTaggingResult>
    applyToSocket(std::uintptr_t nativeSocket, bool isIpv6Socket, TrafficClass trafficClass);

    void release() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::network
