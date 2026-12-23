#pragma once

#include "remoteplay/host/HostEngine.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/GlobalHotkeyMonitor.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"

#include <memory>
#include <mutex>
#include <string>

namespace remoteplay::host {

struct LiveHostEngineConfig {
    std::shared_ptr<security::DeviceIdentity> hostIdentity{};
    std::shared_ptr<security::PairingCodeManager> pairingCodeManager{};
    std::shared_ptr<security::TrustedDeviceStore> trustedDeviceStore{};
    bool requireTrustedOrPairing{true};
    bool autoGeneratePairingCodeOnStart{true};
    std::uint16_t signalingListenPort{0U}; ///< 0 = OS ephemeral TCP port
    bool enableLanDiscovery{true};
    std::uint16_t udpBeaconPortOverride{0U}; ///< 0 = use AppConfig::host::lanDiscoveryPort
    bool enableGlobalHotkeyMonitor{true};
};

/// Production Host engine wrapping host::HostSession:
/// - Real DXGI Desktop Duplication -> GPU CSC -> Hardware Encoder -> SRTP/FEC pipeline
/// - Offline LAN mDNS + UDP multicast advertising & TLS 1.3 signaling server
/// - DPAPI persistent DeviceIdentity + SEC-002 pairing codes & trusted revocation
class LiveHostEngine final : public IHostEngine {
public:
    explicit LiveHostEngine(LiveHostEngineConfig config = {});
    ~LiveHostEngine() override;

    [[nodiscard]] core::Status start(const HostStartOptions& options) override;
    void stop() noexcept override;

    [[nodiscard]] bool isRunning() const noexcept override;
    [[nodiscard]] std::size_t activeResourceCount() const noexcept override;
    [[nodiscard]] std::string_view activePairingCode() const noexcept override;
    [[nodiscard]] std::uint16_t listeningPort() const noexcept override;
    [[nodiscard]] protocol::SessionState sessionState() const noexcept override;
    [[nodiscard]] HostRuntimeSnapshot runtimeSnapshot() const override;

    void setActivePermissions(core::PermissionFlags flags) override;
    void setGuestPermissions(const core::DeviceId& guestId, core::PermissionFlags flags) override;
    void triggerEmergencyInputKill() noexcept override;
    void resumeRemoteInput() noexcept override;
    void terminateAllSessions() noexcept override;
    void disconnectActiveGuest(std::string_view reason = "Terminated by Host") noexcept override;
    void setAllowUnattendedTrusted(bool allow) noexcept override;
    void updateKillSwitchChord(std::string chord) override;
    void setEmergencyKillAlertCallback(EmergencyKillAlertCallback cb) override;
    void setIncomingApprovalCallback(IncomingApprovalCallback cb) override;
    [[nodiscard]] core::Status switchCaptureTarget(const CaptureTargetSelection& target) override;
    [[nodiscard]] std::shared_ptr<security::PermissionManager> permissionManager() const noexcept;

    [[nodiscard]] std::string tlsFingerprintSha256() const;

private:
    void startHotkeyMonitorIfEnabled(std::string chord);
    void notifyEmergencyKillAlert(std::string_view chordUsed, bool killed) const;

    LiveHostEngineConfig config_{};
    mutable std::mutex mutex_{};
    std::unique_ptr<HostSession> session_{};
    std::string cachedPairingCode_{};
    std::string activeKillChord_{"Ctrl+Alt+Shift+Pause"};
    bool running_{false};

    mutable std::mutex hotkeyMutex_{};
    input::GlobalHotkeyMonitor hotkeyMonitor_{};
    mutable std::mutex alertMutex_{};
    EmergencyKillAlertCallback alertCallback_{};
    mutable std::mutex approvalMutex_{};
    IncomingApprovalCallback incomingApprovalCallback_{};
};

} // namespace remoteplay::host
