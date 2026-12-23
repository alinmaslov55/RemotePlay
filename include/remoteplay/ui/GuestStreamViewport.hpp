#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/input/GuestInputPipeline.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::ui {

/// Presentation mode of the native embedded DXGI Flip-Model Guest stream viewport.
enum class ViewportDisplayMode : std::uint8_t {
    Windowed = 0,
    BorderlessFullscreen = 1, ///< DirectFlip / Independent Flip — 0 extra compositor copies
    ExclusiveFullscreen = 2,  ///< DXGI SetFullscreenState(TRUE) — bypasses DWM completely
};

[[nodiscard]] std::string_view viewportDisplayModeName(ViewportDisplayMode mode) noexcept;

/// Modifier bitmask for configurable viewport hotkey chords.
enum class KeyModifier : std::uint8_t {
    None = 0U,
    Ctrl = 1U << 0U,
    Alt = 1U << 1U,
    Shift = 1U << 2U,
    Super = 1U << 3U,
};

[[nodiscard]] constexpr std::uint8_t operator|(KeyModifier a, KeyModifier b) noexcept {
    return static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b);
}

struct HotkeyChord {
    std::uint8_t modifiers{0U};
    std::string keyName{}; ///< Normalized uppercase key name (e.g. "G", "H", "F", "Q", "ENTER")

    [[nodiscard]] bool valid() const noexcept {
        return !keyName.empty();
    }

    [[nodiscard]] bool matches(std::uint8_t activeModifiers,
                               std::string_view pressedKeyName) const noexcept;
};

/// Parses a human-readable chord string such as "Ctrl+Alt+Shift+G" or "Alt+Enter".
[[nodiscard]] std::optional<HotkeyChord> parseHotkeyChord(std::string_view text);

/// Configurable Guest viewport hotkey bindings & HUD hints.
struct ViewportHotkeyConfig {
    std::string releaseMouseChord{"Ctrl+Alt+Shift+G"};
    std::string toggleHudChord{"Ctrl+Alt+Shift+H"};
    std::string cycleFullscreenChord{"Ctrl+Alt+Shift+F"};
    std::string disconnectChord{"Ctrl+Alt+Shift+Q"};
};

struct GuestViewportConfig {
    std::string windowTitle{"RemotePlay - Guest Stream"};
    std::uint32_t width{1280U};
    std::uint32_t height{720U};
    ViewportDisplayMode displayMode{ViewportDisplayMode::Windowed};
    bool autoLockCursorOnFocus{true};
    bool autoMouseModeSwitch{true};
    bool grabSystemShortcuts{true};
    input::MouseTrackingMode mouseMode{input::MouseTrackingMode::Auto};
    bool showHudInitially{true};
    bool allowTearingVrr{true};
    bool requireNative1to1{true};
    media::VideoScalingMode scalingMode{media::VideoScalingMode::Native1to1};
    media::FramePacingMode framePacingMode{media::FramePacingMode::ImmediateVrr};
    bool enableGpuCursorOverlay{true};
    bool enableHdr10{false};
    bool prefer10BitOutput{true};
    bool startHidden{false};
    ViewportHotkeyConfig hotkeys{};
};

/// Read-only HUD metadata rendered in the same D3D11 backbuffer pass as the video stream.
struct GuestViewportHudInfo {
    std::string hostName{};
    std::string codecSummary{};
    std::string permissionsSummary{};
    double fps{0.0};
    double rttMs{0.0};
    std::uint32_t bitrateKbps{0U};
    bool connected{true};
    bool viewScreenGranted{true};
    std::string blankReason{};
};

enum class ViewportAction : std::uint8_t {
    CursorLocked = 1,
    CursorReleased = 2,
    DisplayModeChanged = 3,
    HudToggled = 4,
    DisconnectRequested = 5,
    WindowClosed = 6,
};

/// Native embedded Direct3D 11 Flip-Model Guest stream viewport hosted directly inside an SDL3
/// window with zero extra compositor copies, same-pass Dear ImGui HUD & hotkey hints, smooth
/// resize, Windowed/Borderless/Exclusive Fullscreen switching, focus-aware cursor grab, and
/// instant black-screen clearing on disconnect or ViewScreen revocation.
class GuestStreamViewport final {
public:
    using ActionCallback = std::function<void(ViewportAction)>;
    using InputSendCallback = input::GuestInputPipeline::SendCallback;

    GuestStreamViewport();
    ~GuestStreamViewport();

    GuestStreamViewport(const GuestStreamViewport&) = delete;
    GuestStreamViewport& operator=(const GuestStreamViewport&) = delete;
    GuestStreamViewport(GuestStreamViewport&&) = delete;
    GuestStreamViewport& operator=(GuestStreamViewport&&) = delete;

    void setActionCallback(ActionCallback callback);
    void setInputSink(InputSendCallback callback);

    /// Updates automatic Relative/Absolute capture mode driven by Host cursor visibility.
    void setHostCursorVisible(bool visible) noexcept;

    /// Applies a Host-captured normalized BGRA32 hardware cursor shape locally via SDL3
    /// (zero-latency native OS cursor rendering in Absolute mode; deduplicated by shapeHash).
    void setRemoteCursorShape(const core::CursorShapeData& shape) noexcept;

    /// Synchronizes Guest-side input capture & cursor grab with Host KBM grants.
    void setInputPermissions(bool keyboardAllowed, bool mouseAllowed) noexcept;

    /// Flushes coalesced 1 ms relative mouse motion and periodic InputStateSync packets.
    void tickInputCapture() noexcept;

    [[nodiscard]] core::Status
    initialize(const GuestViewportConfig& config,
               std::unique_ptr<media::IGpuContext> gpuContext = nullptr,
               std::unique_ptr<media::IVideoRenderer> renderer = nullptr);

    /// Updates live HUD telemetry/status strings displayed inside the same-pass ImGui overlay.
    void setHudInfo(const GuestViewportHudInfo& info);

    /// Reveals and focuses a viewport initialized with `startHidden = true` once streaming is live.
    void show() noexcept;

    /// Switches seamlessly between Windowed, Borderless Fullscreen (zero-copy DirectFlip), and
    /// Exclusive Fullscreen (DXGI SetFullscreenState).
    [[nodiscard]] core::Status setDisplayMode(ViewportDisplayMode mode);

    /// Dynamically updates swapchain dimensions smoothly without dropping the active session.
    [[nodiscard]] core::Status resize(std::uint32_t width, std::uint32_t height);

    void setScalingMode(media::VideoScalingMode mode) noexcept;
    void setFramePacingMode(media::FramePacingMode mode, double targetRefreshHz = 0.0) noexcept;

    /// Locks or unlocks SDL3 relative mouse + mouse/keyboard grab.
    void setCursorLocked(bool locked) noexcept;

    /// Handles window focus gain/loss (automatically unlocks cursor grab on focus loss).
    void handleFocusChanged(bool focused) noexcept;

    /// Processes a normalized key-down chord (invoked by SDL3 pumpEvents() and unit tests).
    /// Returns true if a configured hotkey chord matched and fired.
    bool processKeyChord(std::uint8_t activeModifiers, std::string_view keyName);

    /// Grants or revokes ViewScreen display permission. Revocation immediately unlocks cursor grab
    /// and clears the DXGI swapchain to pure black so zero stale Host pixels remain visible.
    [[nodiscard]] core::Status setViewScreenGranted(bool granted);

    /// Marks the session disconnected, unlocks cursor grab, and immediately clears to black.
    [[nodiscard]] core::Status notifyDisconnected(std::string_view reason = "Disconnected");

    /// Presents a decoded GPU video frame directly on the embedded DXGI Flip-Model swapchain
    /// (with same-pass ImGui HUD overlay). Drops frame and keeps screen black while disconnected
    /// or ViewScreen is revoked.
    [[nodiscard]] core::Status presentFrame(const core::GpuVideoFrame& frame);

    /// Pumps SDL3 window, focus, resize, and hotkey events. Returns false when window closed.
    [[nodiscard]] bool pumpEvents();

    /// Processes a single SDL_Event forwarded by an external unified SDL event pump (filters by
    /// this viewport's SDL_WindowID so launcher events are ignored). Returns false if closed.
    [[nodiscard]] bool handleSdlEvent(const void* sdlEvent);

    void shutdown() noexcept;

    [[nodiscard]] bool isInitialized() const noexcept;
    [[nodiscard]] std::uint32_t windowId() const noexcept;
    [[nodiscard]] ViewportDisplayMode displayMode() const noexcept;
    [[nodiscard]] bool isCursorLocked() const noexcept;
    [[nodiscard]] bool isHudVisible() const noexcept;
    [[nodiscard]] bool isBlanked() const noexcept;
    [[nodiscard]] bool isZeroCopyFlipModel() const noexcept;
    [[nodiscard]] input::GuestInputPipelineStats inputStats() const noexcept;
    [[nodiscard]] media::RendererStats rendererStats() const noexcept;
    [[nodiscard]] core::NativeGpuDeviceHandle nativeGpuDevice() const noexcept;
    [[nodiscard]] media::DisplayOutputInfo activeDisplay() const noexcept;
    [[nodiscard]] core::NativeWindowHandle nativeWindowHandle() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::ui
