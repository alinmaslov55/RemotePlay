#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace remoteplay::network {

enum class PeerConnectionState : std::uint8_t {
    New = 0,
    Connecting,
    Connected,
    Disconnected,
    Failed,
    Closed,
};

enum class IceConnectionState : std::uint8_t {
    New = 0,
    Checking,
    Connected,
    Completed,
    Failed,
    Disconnected,
    Closed,
};

enum class IceGatheringState : std::uint8_t {
    New = 0,
    InProgress,
    Complete,
};

/// Controls ICE candidate selection & server usage for LAN vs WAN topologies.
enum class ConnectionPolicy : std::uint8_t {
    LanDirectOnly = 0, ///< Host candidates only (zero STUN/TURN, instant <300 ms LAN connect)
    LanPreferred,      ///< Dual-stack LAN host prioritized first, STUN/TURN fallback enabled
    RelayOnly,         ///< Force TURN relay transport only
};

enum class IpFamily : std::uint8_t {
    Unresolved = 0,
    Ipv4,
    Ipv6,
};

enum class IceCandidateType : std::uint8_t {
    Unknown = 0,
    Host,
    ServerReflexive,
    PeerReflexive,
    Relayed,
};

enum class SdpType : std::uint8_t {
    Offer = 0,
    Answer,
    Pranswer,
    Rollback,
};

enum class MediaTrackDirection : std::uint8_t {
    SendOnly = 0,
    RecvOnly,
    SendRecv,
    Inactive,
};

struct IceServerConfig {
    std::string url{};
    std::string username{};
    std::string password{};
};

/// DTLS certificate fingerprint (SHA-256) used for mutual peer identity verification.
struct CertificateFingerprint {
    std::string algorithm{"sha-256"};
    std::string value{};

    [[nodiscard]] bool valid() const noexcept {
        return !algorithm.empty() && !value.empty();
    }

    [[nodiscard]] bool equalsIgnoreCase(const CertificateFingerprint& other) const noexcept {
        if (algorithm.size() != other.algorithm.size() || value.size() != other.value.size()) {
            return false;
        }
        for (std::size_t i = 0; i < algorithm.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(algorithm[i])) !=
                std::tolower(static_cast<unsigned char>(other.algorithm[i]))) {
                return false;
            }
        }
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (std::tolower(static_cast<unsigned char>(value[i])) !=
                std::tolower(static_cast<unsigned char>(other.value[i]))) {
                return false;
            }
        }
        return valid();
    }
};

struct SessionDescription {
    SdpType type{SdpType::Offer};
    std::string sdp{};
    std::optional<CertificateFingerprint> fingerprint{};
};

struct IceCandidate {
    std::string candidate{};
    std::string mid{};
    IceCandidateType type{IceCandidateType::Unknown};
    IpFamily family{IpFamily::Unresolved};
    std::string address{};
    std::uint16_t port{0};
    std::uint32_t priority{0};
    bool isLanAddress{false};
};

struct SelectedCandidatePair {
    IceCandidate local{};
    IceCandidate remote{};
    bool isDirectLan{false};
    bool isRelayed{false};
};

struct PeerConnectionStats {
    std::uint64_t bytesSent{0};
    std::uint64_t bytesReceived{0};
    std::optional<std::uint32_t> rttMs{};
    bool dtlsEncrypted{false};
    bool srtpActive{false};
    bool fingerprintVerified{false};
};

/// Socket buffer & dual-stack UDP tuning parameters preventing kernel drops on 500+ Mbps bursts.
struct SocketBufferConfig {
    std::uint32_t sendBufferBytes{16U * 1024U * 1024U};
    std::uint32_t recvBufferBytes{16U * 1024U * 1024U};
    std::uint32_t minAcceptableBytes{8U * 1024U * 1024U};
    bool enableDualStackIpv6{true};
    bool enableDontFragment{true};
    bool disableUdpConnReset{true};
};

/// Configuration for a PeerConnection instance.
/// NOTE: DTLS certificate fingerprint verification is unconditionally enabled and cannot be turned
/// off.
struct PeerConnectionConfig {
    ConnectionPolicy connectionPolicy{ConnectionPolicy::LanPreferred};
    std::vector<IceServerConfig> iceServers{};
    std::optional<std::string> bindAddress{};
    std::uint16_t portRangeBegin{1024};
    std::uint16_t portRangeEnd{65535};
    std::size_t mtu{1200};
    std::size_t maxDataChannelMessageSize{262144};
    bool enableIceUdpMux{false};
    bool enableIceTcp{false};
    std::optional<std::string> certificatePemFile{};
    std::optional<std::string> keyPemFile{};
    std::optional<std::string> keyPemPass{};
    /// Optional pinned remote SHA-256 DTLS fingerprint for trusted/paired peers (fails closed on
    /// mismatch).
    std::optional<CertificateFingerprint> expectedRemoteFingerprint{};
    SocketBufferConfig socketBuffers{};
};

/// Configuration for an SCTP DataChannel multiplexed over the DTLS session.
struct DataChannelConfig {
    std::string label{};
    bool ordered{true};
    std::optional<std::uint32_t> maxRetransmits{};
    std::optional<std::uint32_t> maxPacketLifeTimeMs{};
    std::string protocol{};
    bool negotiated{false};
    std::optional<std::uint16_t> streamId{};
};

/// Configuration for an encrypted DTLS-SRTP media track carrying RTP/RTCP packets.
struct MediaTrackConfig {
    std::string mid{"video"};
    bool isVideo{true};
    MediaTrackDirection direction{MediaTrackDirection::SendRecv};
    std::uint8_t payloadType{96};
    std::uint32_t ssrc{1};
    std::string codecName{"H265"};
    std::uint32_t clockRateHz{90000};
    std::string cname{"remoteplay"};
};

[[nodiscard]] std::string_view peerConnectionStateName(PeerConnectionState state) noexcept;
[[nodiscard]] std::string_view iceConnectionStateName(IceConnectionState state) noexcept;
[[nodiscard]] std::string_view iceCandidateTypeName(IceCandidateType type) noexcept;

} // namespace remoteplay::network
