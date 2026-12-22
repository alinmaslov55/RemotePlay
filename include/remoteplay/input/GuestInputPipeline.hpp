#pragma once

#include "remoteplay/input/InputStateSync.hpp"
#include "remoteplay/input/MouseCoalescer.hpp"
#include "remoteplay/input/ScancodeMap.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>

namespace remoteplay::input {

struct GuestInputPipelineConfig {
    MouseTrackingMode mouseMode{MouseTrackingMode::Auto};
    bool grabSystemShortcuts{true};
    std::int64_t mouseCoalesceWindowUs{1000LL};  ///< 1 ms lossless coalescing window
    std::int64_t stateSyncIntervalUs{250'000LL}; ///< 250 ms periodic full-state sync
};

struct RawKeyEventInput {
    std::uint16_t sdlScancode{0U};
    bool down{false};
    bool repeat{false};
    std::int64_t timestampUs{0};
};

struct RawMouseMotionInput {
    float x{0.0F};
    float y{0.0F};
    std::int32_t dx{0};
    std::int32_t dy{0};
    std::int64_t timestampUs{0};
};

struct RawMouseButtonInput {
    std::uint8_t sdlButton{0U};
    bool down{false};
    float x{0.0F};
    float y{0.0F};
    std::int64_t timestampUs{0};
};

struct RawMouseWheelInput {
    std::int16_t deltaX{0};
    std::int16_t deltaY{0};
    bool highResolution{true};
    std::int64_t timestampUs{0};
};

struct GuestGrabState {
    bool relativeMouse{false};
    bool grabMouse{false};
    bool grabKeyboard{false};
    bool manualReleased{false};

    [[nodiscard]] constexpr bool operator==(const GuestGrabState&) const noexcept = default;
};

struct GuestInputPipelineStats {
    MouseCoalescerStats mouse{};
    std::uint64_t keyEventsSent{0U};
    std::uint64_t buttonEventsSent{0U};
    std::uint64_t wheelEventsSent{0U};
    std::uint64_t stateSyncsSent{0U};
    std::uint64_t suppressedHotkeyKeys{0U};
    std::uint64_t modeSwitches{0U};
    double lastCaptureToSendUs{0.0};
    double maxCaptureToSendUs{0.0};
    MouseTrackingMode activeEffectiveMode{MouseTrackingMode::Absolute};
    GuestGrabState grabState{};
};

/// Zero-steady-state-allocation Guest input pipeline converting SDL3 raw keyboard scancodes and
/// high-polling (1000-8000 Hz) relative/absolute mouse events into compact wire packets.
/// Drives automatic Relative<->Absolute switching from Host cursor visibility and provides an
/// immediate failsafe escape/focus-loss release without stuck Host modifiers.
class GuestInputPipeline final {
public:
    using SendCallback =
        std::function<void(protocol::DataChannelKind channel, std::span<const std::byte> bytes)>;
    using GrabStateCallback = std::function<void(const GuestGrabState& state)>;

    explicit GuestInputPipeline(const GuestInputPipelineConfig& config = {}) noexcept;

    void setSendCallback(SendCallback callback);
    void setGrabStateCallback(GrabStateCallback callback);

    void setConfig(const GuestInputPipelineConfig& config) noexcept;
    void setEnabled(bool enabled, std::int64_t nowUs) noexcept;
    void setInputPermissions(bool keyboardAllowed, bool mouseAllowed, std::int64_t nowUs) noexcept;
    void setViewportFocused(bool focused, std::int64_t nowUs) noexcept;
    void setHostCursorVisible(bool visible, std::int64_t nowUs) noexcept;
    void setViewportBounds(float viewportWidth, float viewportHeight,
                           const VideoContentRect& contentRect = {}) noexcept;

    /// Clears manual escape release when user clicks/re-engages the stream canvas.
    void activateCapture(std::int64_t nowUs) noexcept;

    /// Invoked immediately when a local escape/hotkey chord triggers: suppresses the key's
    /// matching key-up, releases cursor/keyboard grab (when `releaseGrab`), and sends a zeroed
    /// InputStateSync so held chord modifiers (e.g. Ctrl+Alt+Shift) never stick on the Host.
    void handleLocalHotkeyTriggered(std::uint16_t chordKeySdlScancode, bool releaseGrab,
                                    std::int64_t nowUs) noexcept;

    void suppressKeyUpOnce(std::uint16_t sdlScancode) noexcept;

    void onKeyEvent(const RawKeyEventInput& ev) noexcept;
    void onMouseMotion(const RawMouseMotionInput& ev) noexcept;
    void onMouseButton(const RawMouseButtonInput& ev) noexcept;
    void onMouseWheel(const RawMouseWheelInput& ev) noexcept;

    /// Flushes any due 1 ms coalesced relative mouse delta and sends periodic InputStateSync.
    void tick(std::int64_t nowUs) noexcept;

    /// Forces immediate flush of any pending relative mouse deltas without waiting for 1 ms window.
    void flushMouse(std::int64_t nowUs) noexcept;

    void resetAllRemoteState(std::int64_t nowUs) noexcept;

    [[nodiscard]] MouseTrackingMode effectiveMouseMode() const noexcept;
    [[nodiscard]] GuestGrabState grabState() const noexcept;
    [[nodiscard]] bool isHostCursorVisible() const noexcept {
        return hostCursorVisible_;
    }
    [[nodiscard]] GuestInputPipelineStats stats() const noexcept;

private:
    [[nodiscard]] std::uint32_t nextWireTimestampUs(std::int64_t nowUs) const noexcept;
    void updateGrabState(std::int64_t nowUs) noexcept;
    void flushRelativeMotion(std::int64_t nowUs, bool force) noexcept;
    void sendStateSyncNow(std::int64_t nowUs) noexcept;
    void emitPacket(protocol::DataChannelKind channel, const protocol::InputWirePacket& packet,
                    std::int64_t captureStartUs) noexcept;
    [[nodiscard]] bool consumeSuppressedKeyUp(std::uint16_t sdlScancode) noexcept;

    GuestInputPipelineConfig config_{};
    SendCallback sendCb_{};
    GrabStateCallback grabCb_{};

    GuestInputStateTracker tracker_{};
    MouseMotionCoalescer coalescer_{};

    float viewportWidth_{1280.0F};
    float viewportHeight_{720.0F};
    VideoContentRect contentRect_{};

    bool enabled_{false};
    bool keyboardAllowed_{true};
    bool mouseAllowed_{true};
    bool viewportFocused_{false};
    bool hostCursorVisible_{true};
    bool manualReleased_{false};
    GuestGrabState currentGrab_{};
    MouseTrackingMode lastEffectiveMode_{MouseTrackingMode::Absolute};

    std::uint16_t realtimeSeq_{1U};
    std::uint16_t reliableSeq_{1U};
    std::uint32_t syncEpoch_{1U};
    std::int64_t baseTimestampUs_{0};
    std::int64_t lastStateSyncUs_{0};

    std::array<std::uint16_t, 8> suppressedKeyUps_{};
    std::array<std::byte, protocol::kMaxInputWirePacketBytes> scratch_{};
    GuestInputPipelineStats stats_{};
};

} // namespace remoteplay::input
