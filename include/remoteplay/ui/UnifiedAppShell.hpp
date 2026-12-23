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
    using ExternalEventCallback = std::function<void(const void* sdlEvent)>;
    using LoopTickCallback = std::function<void()>;

    UnifiedAppShell();
    ~UnifiedAppShell();

    UnifiedAppShell(const UnifiedAppShell&) = delete;
    UnifiedAppShell& operator=(const UnifiedAppShell&) = delete;
    UnifiedAppShell(UnifiedAppShell&&) = delete;
    UnifiedAppShell& operator=(UnifiedAppShell&&) = delete;

    [[nodiscard]] core::Status initialize(const UnifiedShellOptions& options,
                                          std::shared_ptr<UiStateBridge> bridge = nullptr);

    /// Registers a secondary SDL3 event sink (e.g. GuestStreamViewport::handleSdlEvent) so a
    /// single main-thread SDL_PollEvent pump cleanly dispatches events to both windows by
    /// windowID without dropping or cross-firing window close/resize/hotkey events.
    void setExternalEventCallback(ExternalEventCallback callback);

    /// When true, skips idle SDL_WaitEventTimeout sleep and relaxes launcher UI repaints to ~30 Hz
    /// so an active GuestStreamViewport presents decoded video frames at full monitor refresh rate.
    void setActiveStreamingMode(bool active) noexcept;

    /// Pumps SDL3 + OS tray events, acquires latest wait-free snapshot, invokes `onCommand` for
    /// any queued UI/tray commands, and renders one Direct3D 11 + ImGui frame (skipped with 0%
    /// GPU work while hidden in tray). Returns false when QuitApplication is requested.
    [[nodiscard]] bool stepFrame(const CommandDrainCallback& onCommand = {},
                                 std::uint32_t waitTimeoutMs = 0U);

    /// Runs the main UI loop until QuitApplication is requested.
    void runLoop(const CommandDrainCallback& onCommand = {});

    /// Runs the main UI loop with an additional per-iteration coordinator tick callback.
    void runLoop(const CommandDrainCallback& onCommand, const LoopTickCallback& onTick);

    void showWindow() noexcept;
    void hideToTray() noexcept;
    void setSettingsDrawerOpen(bool open) noexcept;
    /// Excludes or re-includes RemotePlay's own shell window from Host screen capture using
    /// Windows `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)`.
    void setExcludeFromCapture(bool exclude) noexcept;
    void showTrayNotification(std::string_view title, std::string_view message,
                              bool warning = false) noexcept;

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
