#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IAudioDecoder.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace remoteplay::guest {

/// Injectable media & display components for GuestSession.
/// Any omitted component defaults to the platform-native Phase 1 Windows implementation.
struct GuestSessionDependencies {
    std::unique_ptr<media::IGpuContext> gpuContext{};
    std::unique_ptr<media::IVideoDecoder> videoDecoder{};
    std::unique_ptr<media::IVideoRenderer> videoRenderer{};
    std::unique_ptr<media::IAudioDecoder> audioDecoder{};
    std::unique_ptr<media::IAudioRenderer> audioRenderer{};
    core::NativeWindowHandle windowHandle{};
    std::optional<media::DisplayOutputInfo> displayOverride{};
    std::optional<media::DecoderCapabilities> decoderCapabilitiesOverride{};
    protocol::AudioCapabilityWire audioCapabilities{};
    /// Optional persistent Guest DeviceIdentity (enables pinned DTLS & trusted reconnect).
    std::shared_ptr<security::DeviceIdentity> guestIdentity{};
    /// Optional non-owning shared GPU device (e.g. GuestStreamViewport::nativeGpuDevice())
    /// for zero-copy decode -> external render on the same ID3D11Device.
    core::NativeGpuDeviceHandle externalGpuDevice{};
    /// When true, GuestSession publishes decoded frames into its TripleBufferMailbox without
    /// spawning an internal render thread; the UI thread pulls via tryAcquireLatestDecodedFrame().
    bool externalRenderPull{false};
};

/// Configuration for a single Guest streaming session lifecycle.
struct GuestSessionConfig {
    core::DeviceId guestDeviceId{};
    std::string guestDeviceName{"RemotePlay-Guest"};
    core::QualityPolicy qualityPolicy{};
    bool enableMdns{true};
    bool enableUdpBeacon{true};
    std::uint16_t udpBeaconPort{protocol::kDefaultLanBeaconPort};
    std::uint32_t discoveryTimeoutMs{1500U};
    std::uint32_t handshakeTimeoutMs{2000U};
    bool enableHeartbeatMonitor{true};
    std::uint32_t heartbeatDeadTimeoutMs{1500U};
    bool enableAudioPlayback{true};
    bool audioExclusiveMode{false};
    std::size_t maxEncodedFrameBytes{16U * 1024U * 1024U}; ///< Supports multi-MiB 4K lossless IDRs
    const std::atomic<bool>* cancelConnectFlag{nullptr};
};

struct GuestSessionStats {
    protocol::SessionState state{protocol::SessionState::Idle};
    std::uint32_t reconfigureEpoch{0U};
    std::uint64_t videoPacketsReceived{0U};
    std::uint64_t bytesReceivedTotal{0U};
    std::uint32_t rttMs{0U};
    std::uint64_t framesDecoded{0U};
    std::uint64_t framesPresented{0U};
    std::uint64_t audioFramesRendered{0U};
    std::uint64_t renderMailboxDrops{0U};
    std::size_t activeThreads{0U};
    std::size_t activeResources{0U};
    std::optional<media::AudioRendererStats> audioRendererStats{};
    std::optional<protocol::QualityAlertMessage> lastQualityAlert{};
    std::string lastExplanation{};
};

/// Full Guest-side dual-mode session orchestrator managing the 7-state machine,
/// offline LAN discovery / direct TLS 1.3 handshake, control-channel capability exchange,
/// SRTP/FEC -> Hardware Decode -> Flip-Model Render (+ optional Audio) pipeline,
/// live reconfigure, and deterministic reverse-order teardown.
class GuestSession final {
public:
    using StateChangedCallback = protocol::SessionStateMachine::StateChangedCallback;
    using ConfigCommittedCallback = std::function<void(const protocol::NegotiatedConfigCommit&)>;
    using NegotiationRejectedCallback = std::function<void(std::string_view explanation)>;
    using CursorVisibilityCallback = std::function<void(bool visible)>;
    using CursorShapeCallback = std::function<void(const core::CursorShapeData& shape)>;
    using PermissionUpdatedCallback = std::function<void(core::PermissionFlags flags)>;
    using QualityAlertCallback = std::function<void(const protocol::QualityAlertMessage& alert)>;

    GuestSession();
    ~GuestSession();

    GuestSession(const GuestSession&) = delete;
    GuestSession& operator=(const GuestSession&) = delete;
    GuestSession(GuestSession&&) = delete;
    GuestSession& operator=(GuestSession&&) = delete;

    void setStateChangedCallback(StateChangedCallback callback);
    void setConfigCommittedCallback(ConfigCommittedCallback callback);
    void setNegotiationRejectedCallback(NegotiationRejectedCallback callback);
    void setCursorVisibilityCallback(CursorVisibilityCallback callback);
    void setCursorShapeCallback(CursorShapeCallback callback);
    void setPermissionUpdatedCallback(PermissionUpdatedCallback callback);
    void setQualityAlertCallback(QualityAlertCallback callback);

    /// Discovers a LAN Host automatically via mDNS / UDP multicast (optionally filtering by
    /// `expectedHostDeviceId`), then executes pinned TLS 1.3 + LanDirectOnly handshake and
    /// enters control-channel negotiation.
    [[nodiscard]] core::Status
    connectViaLanDiscovery(const GuestSessionConfig& config, GuestSessionDependencies deps = {},
                           std::optional<core::DeviceId> expectedHostDeviceId = {});

    /// Executes a SEC-002 authenticated pairing exchange with a LAN Host using an expiring
    /// single-use pairing code and returns the cryptographically verified Host public identity.
    [[nodiscard]] static core::Result<security::DevicePublicIdentity>
    pairDirect(std::string_view hostAddress, std::uint16_t hostPort,
               std::optional<std::string> expectedHostTlsFingerprint, std::string_view pairingCode,
               const security::DeviceIdentity& guestIdentity, std::string_view guestDeviceName);

    /// Connects directly to a known LAN Host address/port with optional SHA-256 TLS pinning
    /// and optional Host DeviceId for one-click trusted reconnect proof signing.
    [[nodiscard]] core::Status
    connectDirect(const GuestSessionConfig& config, std::string_view hostAddress,
                  std::uint16_t hostPort, std::optional<std::string> expectedTlsFingerprint = {},
                  GuestSessionDependencies deps = {},
                  std::optional<core::DeviceId> expectedHostDeviceId = {});

    /// Requests a live mid-session quality policy change from the Host over `control`.
    [[nodiscard]] core::Status requestReconfigure(const core::QualityPolicy& newPolicy);

    /// Requests an immediate IDR keyframe from the Host over `control`.
    [[nodiscard]] core::Status requestKeyframe();

    /// Serializes and dispatches an input wire packet over the matching input channel.
    [[nodiscard]] core::Status sendInputPacket(const protocol::InputWirePacket& packet);

    /// Sends pre-serialized wire bytes over `input-realtime` or `input-reliable`.
    [[nodiscard]] core::Status sendRawInputBytes(protocol::DataChannelKind channel,
                                                 std::span<const std::byte> bytes);

    /// Wait-free Latest-Frame-Wins pull of the newest decoded GPU frame (for externalRenderPull
    /// mode when GuestStreamViewport owns DXGI Flip-Model presentation on the main UI thread).
    [[nodiscard]] bool tryAcquireLatestDecodedFrame(core::GpuVideoFrame& out) noexcept;

    /// Waits up to `timeoutMs` for a new decoded GPU frame to arrive in the render mailbox.
    [[nodiscard]] bool waitForDecodedFrame(std::uint32_t timeoutMs) noexcept;

    /// Gracefully notifies Host, stops all worker threads, releases GPU & network resources
    /// in strict reverse order, and transitions to Terminated.
    void stop() noexcept;

    [[nodiscard]] protocol::SessionState state() const noexcept;
    [[nodiscard]] std::optional<protocol::NegotiatedConfigCommit> activeCommit() const;
    [[nodiscard]] core::PermissionFlags grantedPermissions() const noexcept;
    [[nodiscard]] GuestSessionStats stats() const;
    [[nodiscard]] std::size_t activeThreadCount() const noexcept;
    [[nodiscard]] std::size_t activeResourceCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::guest
