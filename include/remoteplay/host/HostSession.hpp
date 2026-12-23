#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioEncoder.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/SessionFidelityNegotiator.hpp"
#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/PermissionManager.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace remoteplay::host {

enum class TransportRouteKind : std::uint8_t {
    Unknown = 0,
    DirectLanP2P = 1,
    DirectWanP2P = 2,
    TurnRelay = 3,
};

[[nodiscard]] constexpr std::string_view transportRouteKindName(TransportRouteKind kind) noexcept {
    switch (kind) {
    case TransportRouteKind::DirectLanP2P:
        return "P2P LAN";
    case TransportRouteKind::DirectWanP2P:
        return "P2P WAN";
    case TransportRouteKind::TurnRelay:
        return "TURN Relay";
    case TransportRouteKind::Unknown:
        break;
    }
    return "Connecting";
}

struct IncomingConnectionRequest {
    std::uint64_t requestId{0U};
    core::DeviceId guestDeviceId{};
    std::string guestName{};
    std::string visualFingerprint{};
    bool isTrustedDevice{false};
    std::int64_t requestedAtUs{0};
    std::int64_t expiresAtUs{0};
    /// Optional non-owning HostSession stop flag; turns true if HostSession::stop() is called
    /// while an interactive incomingApprovalHandler is awaiting user input.
    const std::atomic<bool>* stopFlag{nullptr};
};

struct IncomingApprovalDecision {
    bool approved{false};
    bool allowUnattendedFuture{false};
    std::optional<core::PermissionFlags> initialPermissions{};
    std::string rejectReason{"Connection declined by Host"};
};

using IncomingApprovalHandler =
    std::function<IncomingApprovalDecision(const IncomingConnectionRequest&)>;

/// Injectable media & input components for HostSession.
/// Any omitted component defaults to the platform-native Phase 1 Windows implementation.
struct HostSessionDependencies {
    std::unique_ptr<media::IGpuContext> gpuContext{};
    std::unique_ptr<media::IVideoCapture> videoCapture{};
    std::unique_ptr<media::IGpuColorProcessor> colorProcessor{};
    std::unique_ptr<media::IVideoEncoder> videoEncoder{};
    std::unique_ptr<media::IAudioCapture> audioCapture{};
    std::unique_ptr<media::IAudioEncoder> audioEncoder{};
    std::unique_ptr<input::IInputInjector> inputInjector{};
    std::vector<std::unique_ptr<input::IVirtualGamepad>> virtualGamepads{};
    std::optional<media::DisplayOutputInfo> displayOverride{};
    std::optional<media::EncoderCapabilities> encoderCapabilitiesOverride{};
    protocol::AudioCapabilityWire audioCapabilities{};
    /// Optional persistent identity, pairing manager, permission gate, and trusted device store.
    std::shared_ptr<security::DeviceIdentity> hostIdentity{};
    std::shared_ptr<security::PairingCodeManager> pairingCodeManager{};
    std::shared_ptr<security::TrustedDeviceStore> trustedDeviceStore{};
    std::shared_ptr<security::PermissionManager> permissionManager{};
    IncomingApprovalHandler incomingApprovalHandler{};
};

/// Configuration for a single Host streaming session lifecycle.
struct HostSessionConfig {
    core::DeviceId hostDeviceId{};
    std::string hostDeviceName{"RemotePlay-Host"};
    core::SessionId sessionId{};
    core::QualityPolicy qualityPolicy{};
    std::uint32_t monitorIndex{0U};
    std::uint32_t maxBandwidthKbps{0U}; ///< 0 = unconstrained LAN
    std::string bindAddress{"0.0.0.0"};
    std::uint16_t signalingListenPort{0U}; ///< 0 = ephemeral port
    bool enableLanDiscovery{true};
    bool enableMdns{true};
    bool enableUdpBeacon{true};
    std::uint16_t udpBeaconPort{protocol::kDefaultLanBeaconPort};
    bool allowLoopback{false};
    bool requireTrustedOrPairing{false}; ///< When true, rejects untrusted/revoked Guests
    bool enablePacketPacing{true};
    bool enableHeartbeatMonitor{true};
    std::uint32_t heartbeatDeadTimeoutMs{1500U};
    bool enableAudioCapture{true};
    std::uint32_t audioTargetProcessId{0U};
    bool enableInputInjection{true};
    core::PermissionFlags initialPermissions{core::PermissionFlags::coOpGaming()};
    bool allowUnattendedTrusted{false};
    std::uint32_t incomingApprovalTimeoutMs{30000U};
    bool gameFocusGuard{false};
    std::uint32_t targetGameProcessId{0U};
    media::VideoCaptureBackend captureBackend{media::VideoCaptureBackend::Auto};
    core::NativeWindowHandle targetWindow{};
    bool disableCaptureBorder{true};
    bool excludeSelfWindows{true};
    bool skipStaticFrames{true};
    std::uint32_t vfrHeartbeatIntervalUs{0U};
    std::uint32_t captureRecoveryTimeoutMs{180U};
};

/// Dynamic mid-session capture target selection (monitor index or single application window).
struct CaptureTargetSelection {
    media::VideoCaptureBackend backend{media::VideoCaptureBackend::Auto};
    std::uint32_t monitorIndex{0U};
    core::NativeWindowHandle targetWindow{};
    std::optional<media::DisplayOutputInfo> displayOverride{};
};

struct HostSessionStats {
    protocol::SessionState state{protocol::SessionState::Idle};
    std::uint32_t reconfigureEpoch{0U};
    std::uint64_t framesCaptured{0U};
    std::uint64_t framesEncoded{0U};
    std::uint64_t staticFramesSkipped{0U};
    std::uint64_t captureRecoveries{0U};
    double lastCaptureRecoveryMs{0.0};
    std::uint64_t captureTargetSwitchCount{0U};
    double lastCaptureSwitchMs{0.0};
    media::VideoCaptureBackend activeCaptureBackend{
        media::VideoCaptureBackend::DxgiDesktopDuplication};
    std::uint32_t activeMonitorIndex{0U};
    std::uint64_t encodedBytesTotal{0U};
    std::uint64_t audioFramesSent{0U};
    std::uint64_t videoFramesSuppressedByPermission{0U};
    std::uint64_t audioFramesMutedByPermission{0U};
    std::uint64_t inputPacketsDroppedByPermission{0U};
    std::uint32_t activePermissionsMask{0U};
    bool emergencyInputKilled{false};
    std::optional<core::DeviceId> activeGuestDeviceId{};
    std::uint64_t mailboxDroppedFrames{0U};
    std::uint64_t pliCount{0U};
    std::uint64_t rpiCount{0U};
    std::uint64_t intraRefreshRecoveries{0U};
    std::uint32_t activeTargetFps{60U};
    std::optional<protocol::QualityAlertMessage> lastQualityAlert{};
    std::size_t activeThreads{0U};
    std::size_t activeResources{0U};
    std::int64_t sessionStartedAtUs{0};
    TransportRouteKind transportRoute{TransportRouteKind::Unknown};
    std::uint32_t rttMs{0U};
    std::uint8_t activeGuestSlot{1U};
    bool activeGuestTrusted{false};
    std::string activeGuestVisualFingerprint{};
    std::string activeGuestName{};
    std::string activeCodecSummary{};
    std::string lastExplanation{};
};

/// Full Host-side dual-mode session orchestrator managing the 7-state machine,
/// LAN discovery/TLS 1.3 handshake, control-channel capability negotiation,
/// zero-copy Capture -> GPU CSC -> Encode -> SRTP/FEC streaming, mid-session reconfigure,
/// dead-peer input failsafe, and deterministic reverse-order teardown.
class HostSession final {
public:
    using StateChangedCallback = protocol::SessionStateMachine::StateChangedCallback;
    using NegotiatedCallback = std::function<void(const media::NegotiatedPipelineConfig&)>;
    using NegotiationRejectedCallback = std::function<void(std::string_view explanation)>;
    using QualityAlertCallback = std::function<void(const protocol::QualityAlertMessage&)>;

    HostSession();
    ~HostSession();

    HostSession(const HostSession&) = delete;
    HostSession& operator=(const HostSession&) = delete;
    HostSession(HostSession&&) = delete;
    HostSession& operator=(HostSession&&) = delete;

    void setStateChangedCallback(StateChangedCallback callback);
    void setNegotiatedCallback(NegotiatedCallback callback);
    void setNegotiationRejectedCallback(NegotiationRejectedCallback callback);
    void setQualityAlertCallback(QualityAlertCallback callback);
    void updateQualityPolicy(const core::QualityPolicy& policy) noexcept;

    /// Starts Host LAN signaling & discovery (Idle -> DiscoveringOrSignaling).
    [[nodiscard]] core::Status start(const HostSessionConfig& config,
                                     HostSessionDependencies deps = {});

    /// Dynamically re-negotiates and reconfigures active CSC/Encoder mid-session
    /// (Streaming -> Negotiating -> Streaming) without dropping the PeerConnection.
    [[nodiscard]] core::Status reconfigure(const core::QualityPolicy& newPolicy,
                                           std::optional<media::DisplayOutputInfo> newDisplay = {});

    /// Dynamically switches active capture monitor or single application window mid-session
    /// (< 250 ms target) without dropping the active PeerConnection.
    [[nodiscard]] core::Status switchCaptureTarget(const CaptureTargetSelection& target);

    /// Triggers an immediate IDR keyframe on the active video encoder.
    void requestKeyframe() noexcept;

    /// Live-updates permissions for the active Guest (or specified GuestId) with < 10 ms
    /// enforcement.
    void setActiveGuestPermissions(core::PermissionFlags flags);
    void applyPermissionPreset(security::PermissionPreset preset);
    void setGuestPermissions(const core::DeviceId& guestId, core::PermissionFlags flags);

    /// Atomically engages/clears the SEC-005 emergency input kill switch, halting remote input
    /// in < 5 ms, releasing all held keys/buttons, resetting/disconnecting virtual gamepads,
    /// and notifying the Guest of revoked input permissions.
    void triggerEmergencyInputKillSwitch() noexcept;
    void clearEmergencyInputKillSwitch() noexcept;

    /// Disconnects only the currently active Guest immediately (< 10 ms enforcement), releasing
    /// held inputs cleanly while keeping the Host signaling/advertising online.
    void disconnectActiveGuest(std::string_view reason = "Terminated by Host") noexcept;

    /// Updates unattended trusted Guest auto-approval policy dynamically at runtime.
    void setAllowUnattendedTrusted(bool allow) noexcept;

    /// Gracefully notifies peer (if connected), stops all worker threads, releases GPU/network
    /// resources in strict reverse dependency order, and transitions to Terminated.
    void stop() noexcept;

    [[nodiscard]] protocol::SessionState state() const noexcept;
    [[nodiscard]] std::uint16_t signalingPort() const noexcept;
    [[nodiscard]] std::string tlsFingerprintSha256() const;
    [[nodiscard]] std::optional<media::NegotiatedPipelineConfig> negotiatedConfig() const;
    [[nodiscard]] HostSessionStats stats() const;
    [[nodiscard]] std::shared_ptr<security::PermissionManager> permissionManager() const noexcept;
    [[nodiscard]] std::size_t activeThreadCount() const noexcept;
    [[nodiscard]] std::size_t activeResourceCount() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::host
