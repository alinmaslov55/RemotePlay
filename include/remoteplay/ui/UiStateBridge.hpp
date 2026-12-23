#pragma once

#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MpscQueue.hpp"
#include "remoteplay/core/TripleBufferMailbox.hpp"
#include "remoteplay/host/HostEngine.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"
#include "remoteplay/session/SessionStub.hpp"
#include "remoteplay/ui/GuestStreamViewport.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace remoteplay::ui {

/// Pending incoming Guest connection request awaiting Host approval modal.
struct UiPendingApprovalEntry {
    std::uint64_t requestId{0U};
    core::DeviceId guestDeviceId{};
    std::string guestName{};
    std::string visualFingerprint{};
    bool isTrustedDevice{false};
    std::int64_t requestedAtUs{0};
    std::int64_t expiresAtUs{0};
};

/// Immutable UI projection of a paired & trusted Guest device shown in Host Mode.
struct UiTrustedDeviceEntry {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::string visualFingerprint{};
    std::int64_t pairedAtUnixSec{0};
    std::int64_t lastConnectedUnixSec{0};
};

/// Immutable UI projection of a discovered LAN Host shown in Guest Mode.
struct UiDiscoveredHostEntry {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::string address{};
    std::uint16_t signalingPort{0U};
    std::uint32_t capabilityFlags{0U};
    std::string tlsFingerprintSha256{};
    bool viaMdns{false};
};

/// Immutable UI projection of a saved/trusted remote Host shown in Guest Mode.
struct UiSavedHostEntry {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::string lastAddress{};
    std::uint16_t lastPort{0U};
    std::string visualFingerprint{};
    std::string tlsFingerprintSha256{};
};

/// Immutable UI projection of an attached physical monitor selectable for Host capture.
struct UiMonitorEntry {
    std::uint32_t monitorIndex{0U};
    std::string monitorName{};
    std::string adapterName{};
    std::uint32_t width{0U};
    std::uint32_t height{0U};
    std::uint32_t refreshRateHz{60U};
    bool hdrEnabled{false};
    bool isPrimary{false};
};

/// Immutable UI projection of an application window selectable for WGC single-window capture.
struct UiWindowEntry {
    core::NativeWindowHandle handle{};
    std::uint32_t processId{0U};
    std::string title{};
    std::string processName{};
    std::uint32_t width{0U};
    std::uint32_t height{0U};
};

/// Plain-data snapshot published wait-free from session/controller threads into the UI thread.
/// UI rendering reads strictly from this snapshot and never blocks capture/encode/input threads.
struct UiStateSnapshot {
    std::uint64_t sequence{0U};
    session::AppMode mode{session::AppMode::Idle};
    protocol::SessionState sessionState{protocol::SessionState::Idle};

    // Device cryptographic identity header (SEC-001)
    std::string deviceName{"RemotePlay-PC"};
    std::string visualFingerprint{"---- ---- ---- ----"};
    std::string dtlsFingerprintSha256{};
    std::string profileName{"default"};

    // Host Mode fields
    bool hostOnline{false};
    bool hostAllowUnattendedTrusted{false};
    std::string activePairingCode{};
    std::int64_t pairingCreatedAtUs{0};
    std::int64_t pairingExpiresAtUs{0};
    std::uint32_t pairingRemainingAttempts{0U};
    std::uint16_t hostSignalingPort{0U};
    bool killSwitchArmed{false};
    bool emergencyInputKilled{false};
    std::string activeGuestName{};
    std::string hostActiveGuestVisualFingerprint{};
    core::DeviceId activeGuestDeviceId{};
    bool hostActiveGuestTrusted{false};
    std::uint8_t hostActiveGuestSlot{1U};
    std::int64_t hostSessionStartedAtUs{0};
    host::TransportRouteKind hostTransportRoute{host::TransportRouteKind::Unknown};
    std::uint32_t hostRttMs{0U};
    std::uint64_t hostFramesEncoded{0U};
    std::uint64_t hostAudioFramesSent{0U};
    std::uint64_t hostInputPacketsDropped{0U};
    std::uint32_t hostActivePermissionsMask{0U};
    std::optional<UiPendingApprovalEntry> pendingApproval{};
    std::vector<UiTrustedDeviceEntry> trustedDevices{};
    std::vector<UiMonitorEntry> hostMonitors{};
    std::vector<UiWindowEntry> hostWindows{};
    std::uint32_t hostActiveMonitorIndex{0U};
    core::NativeWindowHandle hostActiveWindowHandle{};
    media::VideoCaptureBackend hostActiveCaptureBackend{
        media::VideoCaptureBackend::DxgiDesktopDuplication};
    double hostLastCaptureSwitchMs{0.0};

    // Guest Mode fields
    std::vector<UiDiscoveredHostEntry> discoveredHosts{};
    std::vector<UiSavedHostEntry> savedHosts{};
    std::string connectedHostName{};
    std::uint32_t guestGrantedPermissionsMask{0U};
    ViewportDisplayMode preferredViewportMode{ViewportDisplayMode::BorderlessFullscreen};
    ViewportHotkeyConfig viewportHotkeys{};

    // Negotiated fidelity & live telemetry summary
    std::string activeCodecSummary{};
    std::string fidelityExplanation{};
    double fps{0.0};
    double rttMs{0.0};
    std::uint32_t bitrateKbps{0U};
    std::uint64_t droppedFrames{0U};

    // Transient notification banner
    std::string statusBanner{};
    bool statusBannerIsError{false};

    // Settings mirror
    core::AppConfig config{};
    bool minimizeToTrayOnClose{true};
};

enum class UiCommandKind : std::uint8_t {
    None = 0,
    SwitchToIdle,
    SwitchToHost,
    SwitchToGuest,
    SetHostOnline,
    SetAllowUnattendedTrusted,
    RegeneratePairingCode,
    InvalidatePairingCode,
    RevokeTrustedDevice,
    SetGuestPermissions,
    DisconnectActiveGuest,
    ResolveConnectionApproval,
    RefreshLanHosts,
    ForgetSavedHost,
    SetViewportDisplayMode,
    ConnectToHost,
    PairWithHost,
    DisconnectSession,
    TriggerEmergencyKillSwitch,
    ResumeRemoteInput,
    TerminateAllSessions,
    SaveSettings,
    SelectCaptureTarget,
    RefreshCaptureTargets,
    ShowMainWindow,
    HideToTray,
    QuitApplication,
};

/// Non-blocking command pushed from ImGui widgets, Windows System Tray, or IPC into the
/// application coordinator.
struct UiCommand {
    UiCommandKind kind{UiCommandKind::None};
    core::DeviceId targetDeviceId{};
    std::string hostAddress{};
    std::uint16_t hostPort{0U};
    std::string pairingCode{};
    std::string expectedTlsFingerprint{};
    core::AppConfig updatedConfig{};
    std::uint32_t permissionMask{0U};
    std::uint64_t requestId{0U};
    std::uint32_t monitorIndex{0U};
    core::NativeWindowHandle targetWindow{};
    media::VideoCaptureBackend captureBackend{media::VideoCaptureBackend::Auto};
    ViewportDisplayMode viewportMode{ViewportDisplayMode::Windowed};
    bool minimizeToTrayOnClose{true};
    bool flag{false};
    bool secondaryFlag{false};
};

/// Lock-free bidirectional bridge decoupling real-time engine threads from the SDL3/ImGui UI:
/// - Engine -> UI: wait-free TripleBufferMailbox (Latest-Frame-Wins snapshots, zero stalls)
/// - UI/Tray -> Controller: lock-free MPSC ring buffer (multi-producer safe, zero mutexes)
class UiStateBridge final {
public:
    static constexpr std::size_t kCommandQueueCapacity = 64U;

    UiStateBridge() = default;
    ~UiStateBridge() = default;

    UiStateBridge(const UiStateBridge&) = delete;
    UiStateBridge& operator=(const UiStateBridge&) = delete;

    /// Wait-free snapshot publish (single producer: controller/state publisher).
    /// Returns true if an unread previous snapshot was overwritten.
    bool publishSnapshot(UiStateSnapshot snapshot) noexcept;

    /// Wait-free latest snapshot acquire (single consumer: UI thread).
    /// Returns true if a newer snapshot was acquired into `out`.
    [[nodiscard]] bool acquireLatestSnapshot(UiStateSnapshot& out) noexcept;

    /// Lock-free multi-producer command enqueue (UI widgets, System Tray, IPC).
    [[nodiscard]] bool pushCommand(UiCommand command) noexcept;

    /// Lock-free single-consumer command dequeue (application coordinator).
    [[nodiscard]] bool popCommand(UiCommand& out) noexcept;

    [[nodiscard]] std::uint64_t droppedSnapshots() const noexcept {
        return mailbox_.droppedFrameCount();
    }

private:
    core::TripleBufferMailbox<UiStateSnapshot> mailbox_{};
    core::MpscQueue<UiCommand, kCommandQueueCapacity> commands_{};
};

} // namespace remoteplay::ui
