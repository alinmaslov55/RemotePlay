#pragma once

#include "remoteplay/core/Ids.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::protocol {

inline constexpr std::string_view kMdnsServiceType = "_remoteplay._udp.local";
inline constexpr std::string_view kMdnsMulticastIpv4 = "224.0.0.251";
inline constexpr std::uint16_t kMdnsPort = 5353U;

inline constexpr std::string_view kLanBeaconMulticastIpv4 = "239.255.77.82";
inline constexpr std::uint16_t kDefaultLanBeaconPort = 48910U;
inline constexpr std::uint32_t kLanBeaconMagic = 0x444C5052U; // "RPLD"
inline constexpr std::uint8_t kLanBeaconVersion = 1U;

/// Capability flags advertised by LAN Hosts in mDNS TXT & UDP discovery beacons.
inline constexpr std::uint32_t kLanCapYuv444 = 1U << 0U;
inline constexpr std::uint32_t kLanCap10Bit = 1U << 1U;
inline constexpr std::uint32_t kLanCapHdr10 = 1U << 2U;
inline constexpr std::uint32_t kLanCapLossless = 1U << 3U;
inline constexpr std::uint32_t kLanCapBusy = 1U << 4U;

enum class LanBeaconType : std::uint8_t {
    Probe = 1,
    Announce = 2,
    Goodbye = 3,
};

struct LanHostAnnouncement {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::uint16_t signalingPort{0};
    std::uint32_t capabilityFlags{0};
    std::string tlsFingerprintSha256{};
    std::array<std::uint8_t, 4> advertisedIpv4{};
    bool goodbye{false};
};

// ---------------------------------------------------------------------------
// RFC 6762 / 6763 mDNS (_remoteplay._udp.local) Packet Builders & Parsers
// ---------------------------------------------------------------------------

/// Builds an mDNS PTR query asking for `_remoteplay._udp.local` services.
/// Returns written byte count (0 on insufficient output buffer).
[[nodiscard]] std::size_t buildMdnsPtrQuery(std::span<std::byte> out) noexcept;

/// Returns true if `packet` is a valid mDNS query requesting `_remoteplay._udp.local`.
[[nodiscard]] bool isMdnsQueryForRemotePlay(std::span<const std::byte> packet) noexcept;

/// Builds an authoritative mDNS response (PTR + SRV + TXT + optional A record).
/// Pass `ttlSeconds = 0` to emit an RFC 6762 Goodbye announcement.
[[nodiscard]] std::size_t buildMdnsServiceAnnouncement(std::span<std::byte> out,
                                                       const LanHostAnnouncement& info,
                                                       std::uint32_t ttlSeconds = 120U) noexcept;

/// Parses an mDNS response containing `_remoteplay._udp.local` SRV/TXT/A records.
/// Strictly bounds-checked and immune to DNS pointer-compression loops.
[[nodiscard]] bool parseMdnsServiceAnnouncement(std::span<const std::byte> packet,
                                                LanHostAnnouncement& out);

// ---------------------------------------------------------------------------
// Compact Binary RemotePlay UDP Multicast Probe / Announcement / Goodbye
// ---------------------------------------------------------------------------

[[nodiscard]] std::size_t serializeLanProbe(std::span<std::byte> out,
                                            const core::DeviceId& requesterId) noexcept;

[[nodiscard]] std::size_t serializeLanAnnouncement(std::span<std::byte> out,
                                                   const LanHostAnnouncement& info) noexcept;

[[nodiscard]] bool parseLanBeacon(std::span<const std::byte> packet, LanBeaconType& outType,
                                  LanHostAnnouncement& outInfo);

} // namespace remoteplay::protocol
