#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/network/NetworkTypes.hpp"
#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace remoteplay::network {

/// Live LAN Host discovered automatically via mDNS (_remoteplay._udp.local) or UDP multicast
/// beacon.
struct DiscoveredLanHost {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::string address{};
    IpFamily family{IpFamily::Ipv4};
    std::uint16_t signalingPort{0};
    std::uint32_t capabilityFlags{0};
    std::string tlsFingerprintSha256{};
    std::int64_t lastSeenUs{0};
    bool viaMdns{false};
    bool isSelf{false};
};

struct LanAdvertiserConfig {
    core::DeviceId deviceId{};
    std::string deviceName{"RemotePlay-Host"};
    std::uint16_t signalingPort{0};
    std::uint32_t capabilityFlags{0};
    std::string tlsFingerprintSha256{};
    std::array<std::uint8_t, 4> advertisedIpv4{}; ///< 0.0.0.0 = auto-detect local LAN IPv4
    bool enableMdns{true};
    bool enableUdpBeacon{true};
    std::uint16_t udpBeaconPort{protocol::kDefaultLanBeaconPort};
    std::uint32_t announceIntervalMs{1000U};
    bool enableMulticastLoopback{true};
};

/// Host-mode LAN advertiser broadcasting `_remoteplay._udp.local` (mDNS) and UDP multicast beacons.
/// Active strictly in Host Mode; emits Goodbye packets and releases all sockets on stop().
class LanHostAdvertiser final {
public:
    LanHostAdvertiser();
    ~LanHostAdvertiser();

    LanHostAdvertiser(const LanHostAdvertiser&) = delete;
    LanHostAdvertiser& operator=(const LanHostAdvertiser&) = delete;
    LanHostAdvertiser(LanHostAdvertiser&&) = delete;
    LanHostAdvertiser& operator=(LanHostAdvertiser&&) = delete;

    [[nodiscard]] core::Status start(const LanAdvertiserConfig& config);
    void stop() noexcept;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] std::uint64_t announcementsSent() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct LanBrowserConfig {
    core::DeviceId localDeviceId{};
    bool enableMdns{true};
    bool enableUdpBeacon{true};
    std::uint16_t udpBeaconPort{protocol::kDefaultLanBeaconPort};
    std::uint32_t probeIntervalMs{400U};
    std::uint32_t hostTtlMs{5000U};
    bool includeSelf{false};
};

/// Guest-mode LAN Host browser actively probing mDNS (`_remoteplay._udp.local`) and UDP multicast
/// beacons, deduplicating online Hosts by DeviceId, and expiring stale/goodbye Hosts automatically.
class LanHostBrowser final {
public:
    using HostCallback = std::function<void(const DiscoveredLanHost&)>;
    using HostLostCallback = std::function<void(const core::DeviceId&)>;

    LanHostBrowser();
    ~LanHostBrowser();

    LanHostBrowser(const LanHostBrowser&) = delete;
    LanHostBrowser& operator=(const LanHostBrowser&) = delete;
    LanHostBrowser(LanHostBrowser&&) = delete;
    LanHostBrowser& operator=(LanHostBrowser&&) = delete;

    [[nodiscard]] core::Status start(const LanBrowserConfig& config);
    void stop() noexcept;

    void onHostDiscovered(HostCallback callback);
    void onHostUpdated(HostCallback callback);
    void onHostLost(HostLostCallback callback);

    /// Triggers an immediate probe burst (e.g. Guest UI "Refresh LAN Hosts" button).
    void sendImmediateProbe() noexcept;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] std::vector<DiscoveredLanHost> discoveredHosts() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::network
