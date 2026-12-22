#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"
#include "remoteplay/session/SessionStub.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

namespace remoteplay::ui {

enum class TrayAction : std::uint8_t {
    ShowOrRestore = 1,
    HideToTray = 2,
    SwitchToHost = 3,
    SwitchToGuest = 4,
    SwitchToIdle = 5,
    EmergencyKillSwitchOrDisconnect = 6,
    ExitApplication = 7,
    TerminateAllSessions = 8,
};

/// Platform-agnostic system tray icon & context menu interface (Shell_NotifyIconW on Windows).
class ISystemTray {
public:
    using ActionCallback = std::function<void(TrayAction)>;

    virtual ~ISystemTray() = default;

    ISystemTray(const ISystemTray&) = delete;
    ISystemTray& operator=(const ISystemTray&) = delete;
    ISystemTray(ISystemTray&&) = delete;
    ISystemTray& operator=(ISystemTray&&) = delete;

    [[nodiscard]] virtual core::Status initialize(ActionCallback onAction,
                                                  std::string_view initialTooltip = {}) = 0;

    virtual void updateStatus(session::AppMode mode, protocol::SessionState sessionState,
                              std::string_view tooltipOverride = {}) noexcept = 0;

    /// Displays an OS-level toast notification if supported (no-op otherwise).
    virtual void showToastNotification(std::string_view /*title*/, std::string_view /*message*/,
                                       bool /*warning*/ = false) noexcept {}

    /// Non-blocking pump processing OS tray messages on the UI thread.
    virtual void pumpEvents() noexcept = 0;

    virtual void shutdown() noexcept = 0;

    [[nodiscard]] virtual bool isActive() const noexcept = 0;

protected:
    ISystemTray() = default;
};

/// Creates the platform-native system tray implementation (Windows Shell_NotifyIconW).
[[nodiscard]] std::unique_ptr<ISystemTray> createPlatformSystemTray();

} // namespace remoteplay::ui
