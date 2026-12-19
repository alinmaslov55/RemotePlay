#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/network/NetworkTypes.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::network {

/// Encrypted SCTP DataChannel multiplexed over the PeerConnection DTLS session.
class DataChannel final {
public:
    using VoidCallback = std::function<void()>;
    using ErrorCallback = std::function<void(std::string_view)>;
    using BinaryMessageCallback = std::function<void(std::span<const std::byte>)>;
    using TextMessageCallback = std::function<void(std::string_view)>;

    struct Impl;
    explicit DataChannel(std::shared_ptr<Impl> impl);
    ~DataChannel();

    DataChannel(const DataChannel&) = delete;
    DataChannel& operator=(const DataChannel&) = delete;
    DataChannel(DataChannel&&) = delete;
    DataChannel& operator=(DataChannel&&) = delete;

    [[nodiscard]] core::Status sendBinary(std::span<const std::byte> payload);
    [[nodiscard]] core::Status sendText(std::string_view text);

    void onOpen(VoidCallback callback);
    void onClosed(VoidCallback callback);
    void onError(ErrorCallback callback);
    void onBinaryMessage(BinaryMessageCallback callback);
    void onTextMessage(TextMessageCallback callback);
    void onBufferedAmountLow(VoidCallback callback);
    void setBufferedAmountLowThreshold(std::size_t bytes);

    [[nodiscard]] bool isOpen() const noexcept;
    [[nodiscard]] bool isClosed() const noexcept;
    [[nodiscard]] std::size_t bufferedAmount() const noexcept;
    [[nodiscard]] std::size_t maxMessageSize() const noexcept;
    [[nodiscard]] std::string label() const;
    [[nodiscard]] std::optional<std::uint16_t> id() const noexcept;
    [[nodiscard]] bool isOrdered() const noexcept;
    [[nodiscard]] std::optional<std::uint32_t> maxRetransmits() const noexcept;

    void close() noexcept;

private:
    std::shared_ptr<Impl> impl_;
};

/// Encrypted DTLS-SRTP media track carrying raw RFC 3550 RTP/RTCP datagrams.
/// Designed for NET-002 custom zero-copy packetizers, microsecond pacers, and FlexFEC.
class MediaTrack final {
public:
    using VoidCallback = std::function<void()>;
    using ErrorCallback = std::function<void(std::string_view)>;
    using RtpPacketCallback = std::function<void(std::span<const std::byte>)>;

    struct Impl;
    explicit MediaTrack(std::shared_ptr<Impl> impl);
    ~MediaTrack();

    MediaTrack(const MediaTrack&) = delete;
    MediaTrack& operator=(const MediaTrack&) = delete;
    MediaTrack(MediaTrack&&) = delete;
    MediaTrack& operator=(MediaTrack&&) = delete;

    /// Encrypts via DTLS-SRTP (libsrtp AES-GCM/AES-CM) and transmits an RTP/RTCP packet.
    [[nodiscard]] core::Status sendRtpPacket(std::span<const std::byte> rtpPacket);

    void onOpen(VoidCallback callback);
    void onClosed(VoidCallback callback);
    void onError(ErrorCallback callback);
    void onRtpPacket(RtpPacketCallback callback);

    [[nodiscard]] bool isOpen() const noexcept;
    [[nodiscard]] bool isClosed() const noexcept;
    [[nodiscard]] std::size_t maxMessageSize() const noexcept;
    [[nodiscard]] std::string mid() const;
    [[nodiscard]] MediaTrackDirection direction() const noexcept;

    void close() noexcept;

private:
    std::shared_ptr<Impl> impl_;
};

/// C++20 encrypted peer-to-peer connection engine wrapping libdatachannel (ICE/DTLS/SRTP/SCTP).
class PeerConnection final {
public:
    using LocalDescriptionCallback = std::function<void(const SessionDescription&)>;
    using LocalCandidateCallback = std::function<void(const IceCandidate&)>;
    using StateChangeCallback = std::function<void(PeerConnectionState)>;
    using IceStateChangeCallback = std::function<void(IceConnectionState)>;
    using GatheringStateChangeCallback = std::function<void(IceGatheringState)>;
    using DataChannelCallback = std::function<void(std::shared_ptr<DataChannel>)>;
    using MediaTrackCallback = std::function<void(std::shared_ptr<MediaTrack>)>;

    struct Impl;

    [[nodiscard]] static core::Result<std::unique_ptr<PeerConnection>>
    create(const PeerConnectionConfig& config);

    ~PeerConnection();

    PeerConnection(const PeerConnection&) = delete;
    PeerConnection& operator=(const PeerConnection&) = delete;
    PeerConnection(PeerConnection&&) = delete;
    PeerConnection& operator=(PeerConnection&&) = delete;

    /// Triggers local SDP offer creation and ICE candidate gathering.
    [[nodiscard]] core::Status startLocalOffer();

    /// Applies remote SDP offer/answer after verifying mandatory DTLS fingerprint & pin policy.
    [[nodiscard]] core::Status setRemoteDescription(const SessionDescription& description);

    /// Adds a trickled remote ICE candidate (filtered by ConnectionPolicy when LanDirectOnly).
    [[nodiscard]] core::Status addRemoteCandidate(const IceCandidate& candidate);

    /// Explicitly triggers additional ICE gathering when disableAutoGathering is desired.
    [[nodiscard]] core::Status gatherLocalCandidates();

    [[nodiscard]] core::Result<std::shared_ptr<DataChannel>>
    createDataChannel(const DataChannelConfig& config);

    [[nodiscard]] core::Result<std::shared_ptr<MediaTrack>>
    addMediaTrack(const MediaTrackConfig& config);

    void onLocalDescription(LocalDescriptionCallback callback);
    void onLocalCandidate(LocalCandidateCallback callback);
    void onStateChange(StateChangeCallback callback);
    void onIceStateChange(IceStateChangeCallback callback);
    void onGatheringStateChange(GatheringStateChangeCallback callback);
    void onDataChannel(DataChannelCallback callback);
    void onMediaTrack(MediaTrackCallback callback);

    [[nodiscard]] PeerConnectionState state() const noexcept;
    [[nodiscard]] IceConnectionState iceState() const noexcept;
    [[nodiscard]] IceGatheringState gatheringState() const noexcept;

    [[nodiscard]] std::optional<SessionDescription> localDescription() const;
    [[nodiscard]] std::optional<SessionDescription> remoteDescription() const;
    [[nodiscard]] std::optional<CertificateFingerprint> localFingerprint() const;
    [[nodiscard]] std::optional<CertificateFingerprint> remoteFingerprint() const;
    [[nodiscard]] std::optional<SelectedCandidatePair> selectedCandidatePair() const;
    [[nodiscard]] PeerConnectionStats stats() const noexcept;

    void close() noexcept;

private:
    explicit PeerConnection(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};

/// Populates `config` with the device's persistent DPAPI-backed X.509 DTLS certificate & private
/// key strictly in memory (libdatachannel parses inline PEM without touching disk).
void applyDeviceIdentity(PeerConnectionConfig& config, const security::DeviceIdentity& identity);

/// Pins `config.expectedRemoteFingerprint` to `expectedSha256` (normalized uppercase SHA-256).
/// Returns false if `expectedSha256` is malformed.
[[nodiscard]] bool pinRemoteDtlsFingerprint(PeerConnectionConfig& config,
                                            std::string_view expectedSha256);

} // namespace remoteplay::network
