#pragma once

#include "remoteplay/core/CliOptions.hpp"
#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/SingleInstance.hpp"
#include "remoteplay/guest/GuestEngine.hpp"
#include "remoteplay/host/HostEngine.hpp"
#include "remoteplay/session/SessionStub.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace remoteplay::session {

using HostEngineFactory = std::function<std::unique_ptr<host::IHostEngine>()>;
using GuestEngineFactory = std::function<std::unique_ptr<guest::IGuestEngine>()>;
using ModeChangedCallback = std::function<void(AppMode oldMode, AppMode newMode)>;
using EmergencyKillAlertCallback = host::IHostEngine::EmergencyKillAlertCallback;
using IncomingApprovalCallback = host::IHostEngine::IncomingApprovalCallback;

/// Runtime configuration for constructing ApplicationController.
struct ApplicationRuntimeConfig {
    core::AppConfig appConfig{};
    core::CliOptions cliOptions{};
    core::DeviceId localDeviceId{};
    HostEngineFactory hostFactory{};
    GuestEngineFactory guestFactory{};
};

/// Unified dual-mode application controller coordinating Idle, Host, and Guest lifecycles.
/// Enforces strict resource isolation: Host engine is completely destroyed in Guest/Idle mode,
/// and Guest engine is completely destroyed in Host/Idle mode.
class ApplicationController {
public:
    explicit ApplicationController(ApplicationRuntimeConfig runtimeConfig);
    ~ApplicationController();

    ApplicationController(const ApplicationController&) = delete;
    ApplicationController& operator=(const ApplicationController&) = delete;
    ApplicationController(ApplicationController&&) = delete;
    ApplicationController& operator=(ApplicationController&&) = delete;

    /// Applies initial startup mode based on CLI overrides and AppConfig defaults.
    [[nodiscard]] core::Status applyStartupOptions();

    /// Atomically tears down the current mode engine and starts the target mode engine.
    /// Rolls back cleanly to AppMode::Idle on startup failure.
    [[nodiscard]] core::Status switchMode(AppMode targetMode);

    /// Validates target against self-loop rules, switches to Guest mode if needed, and connects.
    [[nodiscard]] core::Status connectToHost(const guest::ConnectTarget& target);

    /// Validates whether connecting to `target` would form a self-loop on the same machine.
    [[nodiscard]] core::Status validateConnectTarget(const guest::ConnectTarget& target) const;

    /// Handles an activation command forwarded from a secondary process via SingleInstance IPC.
    [[nodiscard]] core::Status handleIpcActivation(const core::IpcActivationCommand& command);

    /// Registers a pairing code advertised by this machine (used for self-loop detection).
    void registerLocalAdvertisedPairingCode(std::string pairingCode);

    void setModeChangedCallback(ModeChangedCallback callback);

    /// Shuts down whichever mode engine is active and returns to AppMode::Idle.
    void shutdown() noexcept;

    [[nodiscard]] AppMode currentMode() const noexcept;
    [[nodiscard]] bool isHostEngineAlive() const noexcept;
    [[nodiscard]] bool isGuestEngineAlive() const noexcept;
    [[nodiscard]] std::size_t activeHostResources() const noexcept;
    [[nodiscard]] std::size_t activeGuestResources() const noexcept;
    [[nodiscard]] bool allowLoopback() const noexcept;
    [[nodiscard]] const core::AppConfig& appConfig() const noexcept;
    void updateAppConfig(core::AppConfig newConfig);
    [[nodiscard]] core::Status setHostOnline(bool online);
    [[nodiscard]] bool isHostOnline() const noexcept;
    void setActiveHostPermissions(core::PermissionFlags flags);
    void setGuestPermissions(const core::DeviceId& guestId, core::PermissionFlags flags);
    void triggerEmergencyInputKill() noexcept;
    void resumeRemoteInput() noexcept;
    void terminateAllSessions() noexcept;
    void disconnectActiveHostGuest(std::string_view reason = "Terminated by Host") noexcept;
    void setAllowUnattendedTrusted(bool allow);
    void updateHostKillSwitchChord(std::string chord);
    void setEmergencyKillAlertCallback(EmergencyKillAlertCallback callback);
    void setIncomingApprovalCallback(IncomingApprovalCallback callback);
    [[nodiscard]] core::Status switchHostCaptureTarget(const host::CaptureTargetSelection& target);
    [[nodiscard]] host::HostRuntimeSnapshot hostRuntimeSnapshot() const;

private:
    [[nodiscard]] core::Status switchModeLocked(AppMode targetMode);
    [[nodiscard]] core::Status startHostEngineLocked();
    [[nodiscard]] core::Status
    validateConnectTargetLocked(const guest::ConnectTarget& target) const;
    void teardownActiveEngineLocked() noexcept;

    mutable std::mutex mutex_{};
    core::AppConfig appConfig_{};
    core::CliOptions cliOptions_{};
    core::DeviceId localDeviceId_{};
    HostEngineFactory hostFactory_{};
    GuestEngineFactory guestFactory_{};
    ModeChangedCallback modeChangedCallback_{};
    EmergencyKillAlertCallback emergencyKillAlertCallback_{};
    IncomingApprovalCallback incomingApprovalCallback_{};

    AppMode currentMode_{AppMode::Idle};
    std::unique_ptr<host::IHostEngine> hostEngine_{};
    std::unique_ptr<guest::IGuestEngine> guestEngine_{};
    std::string localAdvertisedPairingCode_{};
};

} // namespace remoteplay::session
