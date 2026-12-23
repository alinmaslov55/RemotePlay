#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/network/NetworkTypes.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingHandshake.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace remoteplay::network {

/// Single-round-trip Offer payload sent from Guest to Host over TLS 1.3 direct LAN signaling.
struct LanSignalingOffer {
    core::DeviceId guestDeviceId{};
    std::string guestDeviceName{};
    std::string pairingToken{};
    std::optional<security::TrustedReconnectProof> reconnectProof{};
    SessionDescription offerSdp{};
    std::vector<IceCandidate> hostCandidates{};
};

/// Single-round-trip Answer payload returned from Host to Guest over TLS 1.3 direct LAN signaling.
struct LanSignalingAnswer {
    bool accepted{false};
    std::string rejectReason{};
    core::DeviceId hostDeviceId{};
    std::string hostDeviceName{};
    SessionDescription answerSdp{};
    std::vector<IceCandidate> hostCandidates{};
};

struct LanSignalingServerConfig {
    core::DeviceId hostDeviceId{};
    std::string hostDeviceName{"RemotePlay-Host"};
    std::string bindAddress{"0.0.0.0"};
    std::uint16_t listenPort{0}; ///< 0 = ephemeral OS-assigned port (advertised via LanDiscovery)
    bool allowLoopback{false};   ///< When false, rejects self-loop (guestDeviceId == hostDeviceId)
    std::optional<std::string> certificatePemFile{};
    std::optional<std::string> keyPemFile{};
    /// Optional in-memory PEM cert & key (preferred over disk files — never written in plaintext).
    std::optional<std::string> certificatePem{};
    std::optional<std::string> privateKeyPem{};
    std::uint32_t handshakeTimeoutMs{2000U};
};

/// Populates `config` with the Host's persistent DPAPI-backed DeviceIdentity strictly in memory.
void applyDeviceIdentity(LanSignalingServerConfig& config,
                         const security::DeviceIdentity& identity);

/// Host-side lightweight OpenSSL TLS 1.3 direct LAN signaling server (zero Internet/server
/// dependency).
class LanDirectSignalingServer final {
public:
    using OfferHandler = std::function<LanSignalingAnswer(const LanSignalingOffer&)>;
    using PairingHandler =
        std::function<security::PairResponseMessage(const security::PairInitMessage&)>;

    LanDirectSignalingServer();
    ~LanDirectSignalingServer();

    LanDirectSignalingServer(const LanDirectSignalingServer&) = delete;
    LanDirectSignalingServer& operator=(const LanDirectSignalingServer&) = delete;
    LanDirectSignalingServer(LanDirectSignalingServer&&) = delete;
    LanDirectSignalingServer& operator=(LanDirectSignalingServer&&) = delete;

    /// Registers an optional authenticated pairing handler for PairInit requests.
    void setPairingHandler(PairingHandler handler);

    [[nodiscard]] core::Status start(const LanSignalingServerConfig& config, OfferHandler handler);
    void stop() noexcept;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] std::uint16_t listeningPort() const noexcept;
    /// Returns the Host's TLS X.509 SHA-256 certificate fingerprint (colon-separated uppercase hex)
    /// for advertisement in mDNS/UDP discovery and Guest TLS pinning.
    [[nodiscard]] std::string tlsFingerprintSha256() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct LanSignalingClientConfig {
    std::string hostAddress{};
    std::uint16_t hostPort{0};
    /// Optional expected Host TLS X.509 SHA-256 fingerprint (fails closed with AuthFailed on
    /// mismatch).
    std::optional<std::string> expectedHostTlsFingerprintSha256{};
    std::uint32_t connectTimeoutMs{1000U};
    std::uint32_t ioTimeoutMs{2000U};
    /// Optional cooperative cancellation flag polled every <= 50 ms during TLS response wait.
    const std::atomic<bool>* cancelFlag{nullptr};
};

/// Guest-side one-shot OpenSSL TLS 1.3 direct LAN signaling client.
class LanDirectSignalingClient final {
public:
    /// Connects via TLS 1.3, verifies optional pinned Host TLS fingerprint, transmits Offer +
    /// local Host ICE candidates, and returns Host's Answer in a single round-trip.
    [[nodiscard]] static core::Result<LanSignalingAnswer>
    exchangeOffer(const LanSignalingClientConfig& config, const LanSignalingOffer& offer);

    /// Connects via TLS 1.3, verifies optional pinned Host TLS fingerprint, and executes a
    /// authenticated pairing exchange (PairInit -> PairResponse) in one round-trip.
    [[nodiscard]] static core::Result<security::PairResponseMessage>
    exchangePairing(const LanSignalingClientConfig& config, const security::PairInitMessage& init);
};

// ---------------------------------------------------------------------------
// ConnectionPolicy::LanDirectOnly Fast-Path Orchestration Helpers (< 300 ms)
// ---------------------------------------------------------------------------

struct GatheredLanDescription {
    SessionDescription description{};
    std::vector<IceCandidate> hostCandidates{};
};

/// Triggers local Offer + host-only ICE gathering on a LanDirectOnly PeerConnection and returns
/// prioritized LAN host candidates without waiting for STUN/TURN timeouts.
[[nodiscard]] core::Result<GatheredLanDescription>
gatherLanDirectOffer(PeerConnection& guestPc, std::uint32_t maxGatherMs = 200U);

/// Applies a remote Offer to a LanDirectOnly Host PeerConnection, gathers prioritized Host ICE
/// candidates, feeds remote host candidates, and returns the Answer description + candidates.
[[nodiscard]] core::Result<GatheredLanDescription>
createLanDirectAnswer(PeerConnection& hostPc, const LanSignalingOffer& offer,
                      std::uint32_t maxGatherMs = 200U);

} // namespace remoteplay::network
