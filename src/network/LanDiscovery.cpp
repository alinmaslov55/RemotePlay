#include "remoteplay/network/LanDiscovery.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <mutex>
#include <stop_token>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mswsock.h>
// clang-format on
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace remoteplay::network {

namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

void closeNativeSocket(NativeSocket& s) noexcept {
    if (s != INVALID_SOCKET) {
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

class ScopedWinsockInit final {
public:
    ScopedWinsockInit() noexcept {
        WSADATA data{};
        ok_ = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }
    ~ScopedWinsockInit() noexcept {
        if (ok_) {
            WSACleanup();
        }
    }
    [[nodiscard]] bool ok() const noexcept {
        return ok_;
    }

private:
    bool ok_{false};
};
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

void closeNativeSocket(NativeSocket& s) noexcept {
    if (s >= 0) {
        close(s);
        s = -1;
    }
}
#endif

#ifdef _WIN32
[[nodiscard]] bool isLikelyVirtualAdapterName(const wchar_t* wideStr) noexcept {
    if (wideStr == nullptr) {
        return false;
    }
    std::string lower;
    for (const wchar_t* p = wideStr; *p != L'\0'; ++p) {
        const unsigned int ch = static_cast<unsigned int>(*p);
        lower.push_back(ch < 128U ? static_cast<char>(std::tolower(static_cast<unsigned char>(ch)))
                                  : '?');
    }
    static constexpr std::array<std::string_view, 11> kVirtualTokens = {
        "virtualbox", "vmware",    "hyper-v",  "vethernet", "wsl",  "loopback",
        "virtual",    "tailscale", "zerotier", "wireguard", "tap-",
    };
    for (const auto tok : kVirtualTokens) {
        if (lower.find(tok) != std::string::npos) {
            return true;
        }
    }
    return false;
}
#endif

struct LanIpv4Interface {
    std::array<std::uint8_t, 4> addr{};
    int priority{0}; // Higher = preferred physical LAN NIC
};

[[nodiscard]] std::vector<LanIpv4Interface> enumerateActiveLanIpv4Interfaces() {
    std::vector<LanIpv4Interface> result;
#ifdef _WIN32
    ULONG bufLen = 16384U;
    std::vector<std::uint8_t> buffer(bufLen);
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(bufLen);
        rc = GetAdaptersAddresses(AF_INET,
                                  GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST |
                                      GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()),
                                  &bufLen);
    }
    if (rc == NO_ERROR) {
        for (const auto* adapter = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buffer.data());
             adapter != nullptr; adapter = adapter->Next) {
            if (adapter->OperStatus != IfOperStatusUp ||
                adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK || adapter->IfType == IF_TYPE_TUNNEL) {
                continue;
            }
            const bool isVirtual = isLikelyVirtualAdapterName(adapter->Description) ||
                                   isLikelyVirtualAdapterName(adapter->FriendlyName);
            const bool hasGateway = (adapter->FirstGatewayAddress != nullptr);
            const bool isLanMedia = (adapter->IfType == IF_TYPE_ETHERNET_CSMACD ||
                                     adapter->IfType == IF_TYPE_IEEE80211);

            for (const auto* ua = adapter->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (ua->Address.lpSockaddr == nullptr ||
                    ua->Address.lpSockaddr->sa_family != AF_INET) {
                    continue;
                }
                const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
                std::array<std::uint8_t, 4> bytes{};
                std::memcpy(bytes.data(), &sin->sin_addr, 4U);
                if (bytes[0] == 127U || (bytes[0] == 169U && bytes[1] == 254U) ||
                    (bytes[0] == 0U && bytes[1] == 0U && bytes[2] == 0U && bytes[3] == 0U)) {
                    continue;
                }
                int prio = 0;
                if (!isVirtual) {
                    prio += 100;
                }
                if (hasGateway) {
                    prio += 40;
                }
                if (isLanMedia) {
                    prio += 20;
                }
                if (adapter->IfType == IF_TYPE_ETHERNET_CSMACD) {
                    prio += 5; // Prefer wired GbE/2.5GbE over Wi-Fi when both active
                }
                result.push_back(LanIpv4Interface{bytes, prio});
            }
        }
        std::stable_sort(result.begin(), result.end(),
                         [](const LanIpv4Interface& a, const LanIpv4Interface& b) {
                             return a.priority > b.priority;
                         });
        // If any real physical LAN adapter is up (priority >= 100), prune virtual-only
        // adapters (VirtualBox Host-Only, VMware, WSL/Hyper-V vEthernet, VPN tunnels) so
        // beacons never advertise or get overwritten by 192.168.56.1 when Wi-Fi/Ethernet is UP.
        const bool hasPhysicalNic =
            std::any_of(result.begin(), result.end(),
                        [](const LanIpv4Interface& x) { return x.priority >= 100; });
        if (hasPhysicalNic) {
            std::erase_if(result, [](const LanIpv4Interface& x) { return x.priority < 100; });
        }
    }
#endif
    return result;
}

[[nodiscard]] std::array<std::uint8_t, 4> detectPrimaryLanIpv4() noexcept {
    const auto ifaces = enumerateActiveLanIpv4Interfaces();
    if (!ifaces.empty()) {
        return ifaces.front().addr;
    }

    std::array<std::uint8_t, 4> result = {127U, 0U, 0U, 1U};
    NativeSocket probe = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (probe == kInvalidSocket) {
        return result;
    }
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(9U);
    inet_pton(AF_INET, "192.0.2.1", &dst.sin_addr); // RFC 5737 test net (no packet sent on UDP)
    if (connect(probe, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in local{};
        socklen_t len = static_cast<socklen_t>(sizeof(local));
        if (getsockname(probe, reinterpret_cast<sockaddr*>(&local), &len) == 0) {
            std::memcpy(result.data(), &local.sin_addr, 4U);
        }
    }
    closeNativeSocket(probe);
    return result;
}

[[nodiscard]] std::string formatIpv4(const in_addr& addr) {
    char buf[INET_ADDRSTRLEN]{};
    if (inet_ntop(AF_INET, &addr, buf, sizeof(buf)) != nullptr) {
        return std::string(buf);
    }
    return {};
}

[[nodiscard]] std::string formatIpv4Bytes(const std::array<std::uint8_t, 4>& bytes) {
    in_addr addr{};
    std::memcpy(&addr, bytes.data(), 4U);
    return formatIpv4(addr);
}

[[nodiscard]] NativeSocket openMulticastUdpSocket(const char* groupIp, std::uint16_t port,
                                                  bool enableLoopback, bool bindToPort) noexcept {
    NativeSocket sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock == kInvalidSocket) {
        return kInvalidSocket;
    }

    const int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));

#ifdef _WIN32
    BOOL connReset = FALSE;
    DWORD bytesRet = 0U;
    WSAIoctl(sock, SIO_UDP_CONNRESET, &connReset, sizeof(connReset), nullptr, 0U, &bytesRet,
             nullptr, nullptr);
#endif

    if (bindToPort) {
        sockaddr_in bindAddr{};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        bindAddr.sin_port = htons(port);
        if (bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0) {
            closeNativeSocket(sock);
            return kInvalidSocket;
        }
    } else {
        sockaddr_in bindAddr{};
        bindAddr.sin_family = AF_INET;
        bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        bindAddr.sin_port = 0U;
        (void)bind(sock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr));
    }

    const unsigned char ttl = 1U;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl),
               sizeof(ttl));

    const unsigned char loop = enableLoopback ? 1U : 0U;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, reinterpret_cast<const char*>(&loop),
               sizeof(loop));

    ip_mreq mreq{};
    if (inet_pton(AF_INET, groupIp, &mreq.imr_multiaddr) == 1) {
        const auto ifaces = enumerateActiveLanIpv4Interfaces();
        for (const auto& iface : ifaces) {
            ip_mreq mreqIface = mreq;
            std::memcpy(&mreqIface.imr_interface, iface.addr.data(), 4U);
            (void)setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                             reinterpret_cast<const char*>(&mreqIface), sizeof(mreqIface));
        }
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        (void)setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq),
                         sizeof(mreq));
        if (enableLoopback) {
            ip_mreq mreqLoop = mreq;
            mreqLoop.imr_interface.s_addr = htonl(INADDR_LOOPBACK);
            (void)setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                             reinterpret_cast<const char*>(&mreqLoop), sizeof(mreqLoop));
        }
    }

    return sock;
}

void sendMulticastAndOptionalLoopback(NativeSocket sock, std::span<const std::byte> data,
                                      const char* groupIp, std::uint16_t port,
                                      bool enableLoopback) noexcept {
    if (sock == kInvalidSocket || data.empty()) {
        return;
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    inet_pton(AF_INET, groupIp, &dst.sin_addr);

    bool anySent = false;
    const auto ifaces = enumerateActiveLanIpv4Interfaces();
    for (const auto& iface : ifaces) {
        in_addr ifAddr{};
        std::memcpy(&ifAddr, iface.addr.data(), 4U);
        if (setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&ifAddr),
                       sizeof(ifAddr)) == 0) {
            const int sent = sendto(sock, reinterpret_cast<const char*>(data.data()),
                                    static_cast<int>(data.size()), 0,
                                    reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            if (sent > 0) {
                anySent = true;
            }
        }
    }

    if (!anySent) {
        in_addr anyAddr{};
        anyAddr.s_addr = htonl(INADDR_ANY);
        (void)setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&anyAddr),
                         sizeof(anyAddr));
        const int sent =
            sendto(sock, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()),
                   0, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        if (sent > 0) {
            anySent = true;
        }
    }

    if (!anySent && enableLoopback) {
        // Offline fallback when no active NIC has a multicast route: send directly to loopback.
        dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        (void)sendto(sock, reinterpret_cast<const char*>(data.data()),
                     static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr*>(&dst),
                     sizeof(dst));
    }
}

bool waitReadable(NativeSocket s0, NativeSocket s1, int timeoutMs, bool& s0Ready,
                  bool& s1Ready) noexcept {
    s0Ready = false;
    s1Ready = false;
    fd_set readSet;
    FD_ZERO(&readSet);
    int maxFd = -1;
    if (s0 != kInvalidSocket) {
        FD_SET(s0, &readSet);
#ifndef _WIN32
        maxFd = std::max(maxFd, s0);
#endif
    }
    if (s1 != kInvalidSocket) {
        FD_SET(s1, &readSet);
#ifndef _WIN32
        maxFd = std::max(maxFd, s1);
#endif
    }
    if (s0 == kInvalidSocket && s1 == kInvalidSocket) {
        std::this_thread::sleep_for(std::chrono::milliseconds(timeoutMs));
        return false;
    }
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    const int rc = select(maxFd + 1, &readSet, nullptr, nullptr, &tv);
    if (rc <= 0) {
        return false;
    }
    if (s0 != kInvalidSocket && FD_ISSET(s0, &readSet)) {
        s0Ready = true;
    }
    if (s1 != kInvalidSocket && FD_ISSET(s1, &readSet)) {
        s1Ready = true;
    }
    return s0Ready || s1Ready;
}

} // namespace

// ---------------------------------------------------------------------------
// LanHostAdvertiser
// ---------------------------------------------------------------------------
struct LanHostAdvertiser::Impl {
#ifdef _WIN32
    ScopedWinsockInit wsa{};
#endif
    LanAdvertiserConfig config{};
    protocol::LanHostAnnouncement announceInfo{};
    NativeSocket mdnsSock{kInvalidSocket};
    NativeSocket beaconSock{kInvalidSocket};
    std::atomic<bool> running{false};
    std::atomic<std::uint64_t> announcementsSent{0};
    std::jthread worker{};

    void broadcastAnnouncement(bool goodbye, const sockaddr_in* unicastReply = nullptr) noexcept {
        protocol::LanHostAnnouncement msg = announceInfo;
        msg.goodbye = goodbye;

        if (beaconSock != kInvalidSocket) {
            std::array<std::byte, 512> buf{};
            const std::size_t n = protocol::serializeLanAnnouncement(buf, msg);
            if (n > 0U) {
                if (unicastReply != nullptr) {
                    (void)sendto(
                        beaconSock, reinterpret_cast<const char*>(buf.data()), static_cast<int>(n),
                        0, reinterpret_cast<const sockaddr*>(unicastReply), sizeof(*unicastReply));
                }
                sendMulticastAndOptionalLoopback(
                    beaconSock, std::span<const std::byte>(buf.data(), n),
                    protocol::kLanBeaconMulticastIpv4.data(), config.udpBeaconPort,
                    config.enableMulticastLoopback);
                announcementsSent.fetch_add(1U, std::memory_order_relaxed);
            }
        }

        if (mdnsSock != kInvalidSocket) {
            std::array<std::byte, 1024> mdnsBuf{};
            const std::size_t n =
                protocol::buildMdnsServiceAnnouncement(mdnsBuf, msg, goodbye ? 0U : 120U);
            if (n > 0U) {
                sendMulticastAndOptionalLoopback(
                    mdnsSock, std::span<const std::byte>(mdnsBuf.data(), n),
                    protocol::kMdnsMulticastIpv4.data(), protocol::kMdnsPort,
                    config.enableMulticastLoopback);
                announcementsSent.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    void workerLoop(std::stop_token st) {
        std::array<std::byte, 1500> rxBuf{};
        broadcastAnnouncement(false);
        std::int64_t lastAnnounceUs = core::nowUs();
        const std::int64_t intervalUs =
            static_cast<std::int64_t>(std::max(100U, config.announceIntervalMs)) * 1000LL;

        while (!st.stop_requested()) {
            bool beaconReady = false;
            bool mdnsReady = false;
            if (waitReadable(beaconSock, mdnsSock, 40, beaconReady, mdnsReady)) {
                if (beaconReady) {
                    sockaddr_in from{};
                    socklen_t fromLen = static_cast<socklen_t>(sizeof(from));
                    const int n = recvfrom(beaconSock, reinterpret_cast<char*>(rxBuf.data()),
                                           static_cast<int>(rxBuf.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fromLen);
                    if (n > 0) {
                        protocol::LanBeaconType type{};
                        protocol::LanHostAnnouncement parsed{};
                        if (protocol::parseLanBeacon(std::span<const std::byte>(
                                                         rxBuf.data(), static_cast<std::size_t>(n)),
                                                     type, parsed) &&
                            type == protocol::LanBeaconType::Probe) {
                            broadcastAnnouncement(false, &from);
                        }
                    }
                }
                if (mdnsReady) {
                    sockaddr_in from{};
                    socklen_t fromLen = static_cast<socklen_t>(sizeof(from));
                    const int n = recvfrom(mdnsSock, reinterpret_cast<char*>(rxBuf.data()),
                                           static_cast<int>(rxBuf.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fromLen);
                    if (n > 0 && protocol::isMdnsQueryForRemotePlay(std::span<const std::byte>(
                                     rxBuf.data(), static_cast<std::size_t>(n)))) {
                        broadcastAnnouncement(false);
                    }
                }
            }

            const std::int64_t now = core::nowUs();
            if ((now - lastAnnounceUs) >= intervalUs) {
                broadcastAnnouncement(false);
                lastAnnounceUs = now;
            }
        }

        // Clean RFC 6762 TTL=0 + UDP Goodbye so Guests remove this Host immediately!
        broadcastAnnouncement(true);
    }
};

LanHostAdvertiser::LanHostAdvertiser() : impl_(std::make_unique<Impl>()) {}

LanHostAdvertiser::~LanHostAdvertiser() {
    stop();
}

core::Status LanHostAdvertiser::start(const LanAdvertiserConfig& config) {
    stop();

#ifdef _WIN32
    if (!impl_->wsa.ok()) {
        return core::makeError(core::ErrorCode::NetworkError, "WSAStartup failed");
    }
#endif
    if (config.deviceId.isZero()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "LanHostAdvertiser requires a non-zero DeviceId");
    }
    if (config.signalingPort == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "LanHostAdvertiser requires a non-zero signalingPort");
    }

    impl_->config = config;
    impl_->announceInfo = {};
    impl_->announceInfo.deviceId = config.deviceId;
    impl_->announceInfo.deviceName = config.deviceName;
    impl_->announceInfo.signalingPort = config.signalingPort;
    impl_->announceInfo.capabilityFlags = config.capabilityFlags;
    impl_->announceInfo.tlsFingerprintSha256 = config.tlsFingerprintSha256;

    const bool hasCustomIp = (config.advertisedIpv4[0] | config.advertisedIpv4[1] |
                              config.advertisedIpv4[2] | config.advertisedIpv4[3]) != 0U;
    impl_->announceInfo.advertisedIpv4 =
        hasCustomIp ? config.advertisedIpv4 : detectPrimaryLanIpv4();

    if (config.enableUdpBeacon) {
        impl_->beaconSock =
            openMulticastUdpSocket(protocol::kLanBeaconMulticastIpv4.data(), config.udpBeaconPort,
                                   config.enableMulticastLoopback, true);
    }
    if (config.enableMdns) {
        impl_->mdnsSock =
            openMulticastUdpSocket(protocol::kMdnsMulticastIpv4.data(), protocol::kMdnsPort,
                                   config.enableMulticastLoopback, true);
    }

    if (impl_->beaconSock == kInvalidSocket && impl_->mdnsSock == kInvalidSocket) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to open any LAN discovery socket (mDNS or UDP beacon)");
    }

    impl_->announcementsSent.store(0U, std::memory_order_relaxed);
    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::jthread([this](std::stop_token st) { impl_->workerLoop(std::move(st)); });

    RP_LOG_INFO(core::LogCategory::Network,
                "LanHostAdvertiser started (name='{}', signalingPort={}, mdns={}, udpBeacon={})",
                config.deviceName, config.signalingPort, impl_->mdnsSock != kInvalidSocket,
                impl_->beaconSock != kInvalidSocket);
    return {};
}

void LanHostAdvertiser::stop() noexcept {
    if (!impl_) {
        return;
    }
    if (impl_->worker.joinable()) {
        impl_->worker.request_stop();
        impl_->worker.join();
    }
    closeNativeSocket(impl_->beaconSock);
    closeNativeSocket(impl_->mdnsSock);
    impl_->running.store(false, std::memory_order_release);
}

bool LanHostAdvertiser::isRunning() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

std::uint64_t LanHostAdvertiser::announcementsSent() const noexcept {
    return impl_ ? impl_->announcementsSent.load(std::memory_order_relaxed) : 0U;
}

// ---------------------------------------------------------------------------
// LanHostBrowser
// ---------------------------------------------------------------------------
struct LanHostBrowser::Impl {
#ifdef _WIN32
    ScopedWinsockInit wsa{};
#endif
    LanBrowserConfig config{};
    NativeSocket mdnsSock{kInvalidSocket};
    NativeSocket beaconSock{kInvalidSocket};

    mutable std::mutex mutex{};
    std::unordered_map<core::DeviceId, DiscoveredLanHost> hosts{};
    HostCallback onDiscoveredCb{};
    HostCallback onUpdatedCb{};
    HostLostCallback onLostCb{};

    std::atomic<bool> running{false};
    std::jthread worker{};

    void sendProbes() noexcept {
        if (beaconSock != kInvalidSocket) {
            std::array<std::byte, 64> probeBuf{};
            const std::size_t n = protocol::serializeLanProbe(probeBuf, config.localDeviceId);
            if (n > 0U) {
                sendMulticastAndOptionalLoopback(
                    beaconSock, std::span<const std::byte>(probeBuf.data(), n),
                    protocol::kLanBeaconMulticastIpv4.data(), config.udpBeaconPort, true);
            }
        }
        if (mdnsSock != kInvalidSocket) {
            std::array<std::byte, 128> queryBuf{};
            const std::size_t n = protocol::buildMdnsPtrQuery(queryBuf);
            if (n > 0U) {
                sendMulticastAndOptionalLoopback(
                    mdnsSock, std::span<const std::byte>(queryBuf.data(), n),
                    protocol::kMdnsMulticastIpv4.data(), protocol::kMdnsPort, true);
            }
        }
    }

    void processAnnouncement(const protocol::LanHostAnnouncement& ann, const std::string& senderIp,
                             bool viaMdns) {
        if (ann.deviceId.isZero()) {
            return;
        }
        const bool isSelf =
            !config.localDeviceId.isZero() && (ann.deviceId == config.localDeviceId);
        if (isSelf && !config.includeSelf) {
            return;
        }

        if (ann.goodbye) {
            HostLostCallback lostCb;
            bool existed = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                existed = (hosts.erase(ann.deviceId) > 0U);
                lostCb = onLostCb;
            }
            if (existed && lostCb) {
                lostCb(ann.deviceId);
            }
            return;
        }

        DiscoveredLanHost entry{};
        entry.deviceId = ann.deviceId;
        entry.deviceName = ann.deviceName;
        const bool hasAdvIp = (ann.advertisedIpv4[0] | ann.advertisedIpv4[1] |
                               ann.advertisedIpv4[2] | ann.advertisedIpv4[3]) != 0U;
        entry.address = hasAdvIp ? formatIpv4Bytes(ann.advertisedIpv4)
                                 : (!senderIp.empty() ? senderIp : "127.0.0.1");
        entry.family = IpFamily::Ipv4;
        entry.signalingPort = ann.signalingPort;
        entry.capabilityFlags = ann.capabilityFlags;
        entry.tlsFingerprintSha256 = ann.tlsFingerprintSha256;
        entry.lastSeenUs = core::nowUs();
        entry.viaMdns = viaMdns;
        entry.isSelf = isSelf;

        HostCallback cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto it = hosts.find(entry.deviceId);
            if (it == hosts.end()) {
                hosts.emplace(entry.deviceId, entry);
                cb = onDiscoveredCb;
            } else {
                it->second = entry;
                cb = onUpdatedCb;
            }
        }
        if (cb) {
            cb(entry);
        }
    }

    void expireStaleHosts(std::int64_t nowUs) {
        const std::int64_t ttlUs = static_cast<std::int64_t>(config.hostTtlMs) * 1000LL;
        std::vector<core::DeviceId> expired;
        HostLostCallback lostCb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            lostCb = onLostCb;
            for (auto it = hosts.begin(); it != hosts.end();) {
                if ((nowUs - it->second.lastSeenUs) >= ttlUs) {
                    expired.push_back(it->first);
                    it = hosts.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (lostCb) {
            for (const auto& id : expired) {
                lostCb(id);
            }
        }
    }

    void workerLoop(std::stop_token st) {
        std::array<std::byte, 1500> rxBuf{};
        sendProbes();
        std::int64_t lastProbeUs = core::nowUs();
        const std::int64_t probeIntervalUs =
            static_cast<std::int64_t>(std::max(100U, config.probeIntervalMs)) * 1000LL;

        while (!st.stop_requested()) {
            bool beaconReady = false;
            bool mdnsReady = false;
            if (waitReadable(beaconSock, mdnsSock, 35, beaconReady, mdnsReady)) {
                if (beaconReady) {
                    sockaddr_in from{};
                    socklen_t fromLen = static_cast<socklen_t>(sizeof(from));
                    const int n = recvfrom(beaconSock, reinterpret_cast<char*>(rxBuf.data()),
                                           static_cast<int>(rxBuf.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fromLen);
                    if (n > 0) {
                        protocol::LanBeaconType type{};
                        protocol::LanHostAnnouncement ann{};
                        if (protocol::parseLanBeacon(std::span<const std::byte>(
                                                         rxBuf.data(), static_cast<std::size_t>(n)),
                                                     type, ann) &&
                            (type == protocol::LanBeaconType::Announce ||
                             type == protocol::LanBeaconType::Goodbye)) {
                            processAnnouncement(ann, formatIpv4(from.sin_addr), false);
                        }
                    }
                }
                if (mdnsReady) {
                    sockaddr_in from{};
                    socklen_t fromLen = static_cast<socklen_t>(sizeof(from));
                    const int n = recvfrom(mdnsSock, reinterpret_cast<char*>(rxBuf.data()),
                                           static_cast<int>(rxBuf.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fromLen);
                    if (n > 0) {
                        protocol::LanHostAnnouncement ann{};
                        if (protocol::parseMdnsServiceAnnouncement(
                                std::span<const std::byte>(rxBuf.data(),
                                                           static_cast<std::size_t>(n)),
                                ann)) {
                            processAnnouncement(ann, formatIpv4(from.sin_addr), true);
                        }
                    }
                }
            }

            const std::int64_t now = core::nowUs();
            if ((now - lastProbeUs) >= probeIntervalUs) {
                sendProbes();
                expireStaleHosts(now);
                lastProbeUs = now;
            }
        }
    }
};

LanHostBrowser::LanHostBrowser() : impl_(std::make_unique<Impl>()) {}

LanHostBrowser::~LanHostBrowser() {
    stop();
}

core::Status LanHostBrowser::start(const LanBrowserConfig& config) {
    stop();

#ifdef _WIN32
    if (!impl_->wsa.ok()) {
        return core::makeError(core::ErrorCode::NetworkError, "WSAStartup failed");
    }
#endif

    impl_->config = config;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->hosts.clear();
    }

    if (config.enableUdpBeacon) {
        // Bind to udpBeaconPort (with SO_REUSEADDR) so we receive BOTH multicast beacons and
        // direct unicast probe replies cleanly!
        impl_->beaconSock = openMulticastUdpSocket(protocol::kLanBeaconMulticastIpv4.data(),
                                                   config.udpBeaconPort, true, true);
        if (impl_->beaconSock == kInvalidSocket) {
            // Fallback to ephemeral port if another process exclusively holds udpBeaconPort
            impl_->beaconSock = openMulticastUdpSocket(protocol::kLanBeaconMulticastIpv4.data(),
                                                       config.udpBeaconPort, true, false);
        }
    }
    if (config.enableMdns) {
        impl_->mdnsSock = openMulticastUdpSocket(protocol::kMdnsMulticastIpv4.data(),
                                                 protocol::kMdnsPort, true, true);
        if (impl_->mdnsSock == kInvalidSocket) {
            impl_->mdnsSock = openMulticastUdpSocket(protocol::kMdnsMulticastIpv4.data(),
                                                     protocol::kMdnsPort, true, false);
        }
    }

    if (impl_->beaconSock == kInvalidSocket && impl_->mdnsSock == kInvalidSocket) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to open any LAN browser discovery socket");
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::jthread([this](std::stop_token st) { impl_->workerLoop(std::move(st)); });
    return {};
}

void LanHostBrowser::stop() noexcept {
    if (!impl_) {
        return;
    }
    if (impl_->worker.joinable()) {
        impl_->worker.request_stop();
        impl_->worker.join();
    }
    closeNativeSocket(impl_->beaconSock);
    closeNativeSocket(impl_->mdnsSock);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->hosts.clear();
    }
    impl_->running.store(false, std::memory_order_release);
}

void LanHostBrowser::onHostDiscovered(HostCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onDiscoveredCb = std::move(callback);
}

void LanHostBrowser::onHostUpdated(HostCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onUpdatedCb = std::move(callback);
}

void LanHostBrowser::onHostLost(HostLostCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onLostCb = std::move(callback);
}

void LanHostBrowser::sendImmediateProbe() noexcept {
    if (impl_ && impl_->running.load(std::memory_order_acquire)) {
        impl_->sendProbes();
    }
}

bool LanHostBrowser::isRunning() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

std::vector<DiscoveredLanHost> LanHostBrowser::discoveredHosts() const {
    std::vector<DiscoveredLanHost> out;
    if (!impl_) {
        return out;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    out.reserve(impl_->hosts.size());
    for (const auto& [id, host] : impl_->hosts) {
        out.push_back(host);
    }
    return out;
}

} // namespace remoteplay::network
