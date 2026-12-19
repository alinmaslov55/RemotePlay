#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/ui/SystemTray.hpp"
#include "remoteplay/ui/UiStateBridge.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace remoteplay::ui {

struct UnifiedShellOptions {
    std::string windowTitle{"RemotePlay"};
    std::uint32_t initialWidth{1180U};
    std::uint32_t initialHeight{760U};
    bool startHidden{false};     ///< Start hidden in system tray (or headless test mode)
    bool enableSystemTray{true}; ///< Register native OS tray icon (Shell_NotifyIconW on Windows)
    bool enableVsync{true};
};

/// Unified dark-mode-first SDL3 + Direct3D 11 Flip-Model + Dear ImGui desktop shell.
/// Reads state strictly from wait-free UiStateSnapshot and dispatches actions strictly via
/// lock-free UiCommand queue so UI rendering never blocks capture/encode/input threads.
class UnifiedAppShell final {
public:
    using CommandDrainCallback = std::function<void(const UiCommand&)>;

    UnifiedAppShell();
    ~UnifiedAppShell();

    UnifiedAppShell(const UnifiedAppShell&) = delete;
    UnifiedAppShell& operator=(const UnifiedAppShell&) = delete;
    UnifiedAppShell(UnifiedAppShell&&) = delete;
    UnifiedAppShell& operator=(UnifiedAppShell&&) = delete;

    [[nodiscard]] core::Status initialize(const UnifiedShellOptions& options,
                                          std::shared_ptr<UiStateBridge> bridge = nullptr);

    /// Pumps SDL3 + OS tray events, acquires latest wait-free snapshot, invokes `onCommand` for
    /// any queued UI/tray commands, and renders one Direct3D 11 + ImGui frame (skipped with 0%
    /// GPU work while hidden in tray). Returns false when QuitApplication is requested.
    [[nodiscard]] bool stepFrame(const CommandDrainCallback& onCommand = {},
                                 std::uint32_t waitTimeoutMs = 0U);

    /// Runs the main UI loop until QuitApplication is requested.
    void runLoop(const CommandDrainCallback& onCommand = {});

    void showWindow() noexcept;
    void hideToTray() noexcept;
    void setSettingsDrawerOpen(bool open) noexcept;

    void shutdown() noexcept;

    [[nodiscard]] bool isInitialized() const noexcept;
    [[nodiscard]] bool isWindowVisible() const noexcept;
    [[nodiscard]] bool isTrayActive() const noexcept;
    [[nodiscard]] bool isSettingsDrawerOpen() const noexcept;
    [[nodiscard]] double coldStartupMs() const noexcept;
    [[nodiscard]] std::uint64_t renderedFrameCount() const noexcept;
    [[nodiscard]] UiStateBridge& bridge() noexcept;

    /// Returns current process resident working set in bytes (Windows GetProcessMemoryInfo).
    [[nodiscard]] static std::uint64_t currentProcessWorkingSetBytes() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::ui
