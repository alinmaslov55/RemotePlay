#pragma once

#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace remoteplay::host {

struct HostStartOptions {
    core::AppConfig config{};
    core::DeviceId localDeviceId{};
    bool headless{false};
    bool allowLoopback{false};
};

/// Lightweight live snapshot of Host engine runtime status for UI & telemetry display.
struct HostRuntimeSnapshot {
    bool running{false};
    protocol::SessionState sessionState{protocol::SessionState::Idle};
    std::uint16_t signalingPort{0U};
    std::string activePairingCode{};
    std::string activeGuestName{};
    std::string activeGuestVisualFingerprint{};
    std::optional<core::DeviceId> activeGuestDeviceId{};
    std::uint32_t activePermissionsMask{0U};
    bool emergencyInputKilled{false};
    std::int64_t sessionStartedAtUs{0};
    TransportRouteKind transportRoute{TransportRouteKind::Unknown};
    std::uint32_t rttMs{0U};
    std::uint8_t activeGuestSlot{1U};
    bool activeGuestTrusted{false};
    std::string activeCodecSummary{};
    std::string lastExplanation{};
    std::uint64_t framesCaptured{0U};
    std::uint64_t framesEncoded{0U};
    std::uint64_t encodedBytesTotal{0U};
    std::uint64_t audioFramesSent{0U};
    std::uint64_t inputPacketsDroppedByPermission{0U};
    std::uint64_t droppedFrames{0U};
    media::VideoCaptureBackend activeCaptureBackend{
        media::VideoCaptureBackend::DxgiDesktopDuplication};
    std::uint32_t activeMonitorIndex{0U};
    double lastCaptureSwitchMs{0.0};
};

/// Isolated Host engine interface owning screen/audio capture, hardware encoding,
/// input injection, virtual gamepads, and listening network sockets.
class IHostEngine {
public:
    virtual ~IHostEngine() = default;

    IHostEngine(const IHostEngine&) = delete;
    IHostEngine& operator=(const IHostEngine&) = delete;
    IHostEngine(IHostEngine&&) = delete;
    IHostEngine& operator=(IHostEngine&&) = delete;

    [[nodiscard]] virtual core::Status start(const HostStartOptions& options) = 0;
    virtual void stop() noexcept = 0;

    [[nodiscard]] virtual bool isRunning() const noexcept = 0;
    [[nodiscard]] virtual std::size_t activeResourceCount() const noexcept = 0;
    [[nodiscard]] virtual std::string_view activePairingCode() const noexcept = 0;
    [[nodiscard]] virtual std::uint16_t listeningPort() const noexcept = 0;
    [[nodiscard]] virtual protocol::SessionState sessionState() const noexcept {
        return isRunning() ? protocol::SessionState::DiscoveringOrSignaling
                           : protocol::SessionState::Idle;
    }
    [[nodiscard]] virtual HostRuntimeSnapshot runtimeSnapshot() const {
        HostRuntimeSnapshot snap{};
        snap.running = isRunning();
        snap.sessionState = sessionState();
        snap.signalingPort = listeningPort();
        snap.activePairingCode = std::string(activePairingCode());
        return snap;
    }

    using EmergencyKillAlertCallback = std::function<void(std::string_view chordUsed, bool killed)>;
    using IncomingApprovalCallback = IncomingApprovalHandler;

    virtual void setActivePermissions(core::PermissionFlags /*flags*/) {}
    virtual void setGuestPermissions(const core::DeviceId& /*guestId*/,
                                     core::PermissionFlags /*flags*/) {}
    virtual void triggerEmergencyInputKill() noexcept {}
    virtual void resumeRemoteInput() noexcept {}
    virtual void terminateAllSessions() noexcept {
        stop();
    }
    virtual void
    disconnectActiveGuest(std::string_view /*reason*/ = "Terminated by Host") noexcept {}
    virtual void setAllowUnattendedTrusted(bool /*allow*/) noexcept {}
    virtual void updateKillSwitchChord(std::string /*chord*/) {}
    virtual void setEmergencyKillAlertCallback(EmergencyKillAlertCallback /*cb*/) {}
    virtual void setIncomingApprovalCallback(IncomingApprovalCallback /*cb*/) {}
    [[nodiscard]] virtual core::Status
    switchCaptureTarget(const CaptureTargetSelection& /*target*/) {
        return {};
    }

protected:
    IHostEngine() = default;
};

/// Default Host engine implementation managing deterministic reverse-order teardown
/// of all Host-only resources (sockets -> gamepads -> injector -> audio -> encoder -> capture).
class DefaultHostEngine final : public IHostEngine {
public:
    DefaultHostEngine() = default;
    ~DefaultHostEngine() override;

    void attachVideoCapture(std::unique_ptr<media::IVideoCapture> capture);
    void attachVideoEncoder(std::unique_ptr<media::IVideoEncoder> encoder);
    void attachAudioCapture(std::unique_ptr<media::IAudioCapture> audioCapture);
    void attachInputInjector(std::unique_ptr<input::IInputInjector> injector);
    void attachVirtualGamepad(std::unique_ptr<input::IVirtualGamepad> gamepad);

    [[nodiscard]] core::Status start(const HostStartOptions& options) override;
    void stop() noexcept override;

    [[nodiscard]] bool isRunning() const noexcept override;
    [[nodiscard]] std::size_t activeResourceCount() const noexcept override;
    [[nodiscard]] std::string_view activePairingCode() const noexcept override;
    [[nodiscard]] std::uint16_t listeningPort() const noexcept override;
    [[nodiscard]] protocol::SessionState sessionState() const noexcept override;

private:
    bool running_{false};
    std::uint16_t listeningPort_{0};
    std::string activePairingCode_{};
    std::size_t activeSocketCount_{0};

    std::unique_ptr<media::IVideoCapture> videoCapture_{};
    std::unique_ptr<media::IVideoEncoder> videoEncoder_{};
    std::unique_ptr<media::IAudioCapture> audioCapture_{};
    std::unique_ptr<input::IInputInjector> inputInjector_{};
    std::vector<std::unique_ptr<input::IVirtualGamepad>> virtualGamepads_{};
};

} // namespace remoteplay::host
