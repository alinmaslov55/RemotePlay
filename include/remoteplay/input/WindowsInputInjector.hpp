#pragma once

#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/InputInjectorFactory.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>

namespace remoteplay::input {

struct WindowsInjectorStats {
    std::uint64_t directInjects{0U};
    std::uint64_t pipeInjects{0U};
    std::uint64_t uipiBlockedCount{0U};
    std::uint64_t injectErrors{0U};
    bool pipeConnected{false};
};

/// Win32 SendInput keyboard & mouse injector supporting Set 1 scancodes (+ EXTENDEDKEY),
/// raw relative deltas, multi-monitor virtual desktop absolute mapping, XButton1/XButton2,
/// fine wheel deltas, and transparent forwarding over RemotePlayService's DACL-locked Named Pipe
/// when running into UIPI-elevated windows or UAC prompts.
class WindowsInputInjector final : public IInputInjector {
public:
    explicit WindowsInputInjector(InputInjectorConfig config = {});
    ~WindowsInputInjector() override;

    [[nodiscard]] core::Status keyDown(std::uint16_t scancode, bool extended) override;
    [[nodiscard]] core::Status keyUp(std::uint16_t scancode, bool extended) override;
    [[nodiscard]] core::Status mouseMoveRelative(std::int32_t dx, std::int32_t dy) override;
    [[nodiscard]] core::Status mouseMoveAbsolute(std::uint16_t normalizedX,
                                                 std::uint16_t normalizedY,
                                                 std::uint32_t monitorIndex) override;
    [[nodiscard]] core::Status mouseButton(MouseButton button, bool pressed) override;
    [[nodiscard]] core::Status mouseWheel(std::int16_t deltaX, std::int16_t deltaY) override;
    void releaseAllRemoteInputs() noexcept override;

    /// Injects an INP-001 wire packet directly via Win32 SendInput (used by RemotePlayService).
    [[nodiscard]] core::Status injectWirePacketDirect(const protocol::InputWirePacket& packet);

    /// Synchronizes thread desktop to current OS input desktop (Default or UAC Winlogon) before
    /// SendInput when invoked from an elevated LocalSystem input agent.
    void setSwitchToInputDesktop(bool enabled) noexcept {
        switchToInputDesktop_ = enabled;
    }

    [[nodiscard]] WindowsInjectorStats stats() const noexcept;

private:
    [[nodiscard]] core::Status dispatchPacket(const protocol::InputWirePacket& packet);
    [[nodiscard]] core::Status
    injectWirePacketDirectLocked(const protocol::InputWirePacket& packet);
    [[nodiscard]] core::Status trySendViaPipeLocked(const protocol::InputWirePacket& packet);
    void tryReconnectPipeLocked() noexcept;
    void closePipeLocked() noexcept;
    void syncDesktopIfNeeded() noexcept;

    mutable std::mutex stateMutex_{};
    InputInjectorConfig config_{};
    void* pipeHandle_{nullptr};
    std::int64_t lastPipeAttemptUs_{0};
    std::uint32_t pipeSeq_{1U};
    bool switchToInputDesktop_{false};

    protocol::InputKeyBitset heldKeys_{};
    std::uint8_t heldMouseMask_{0U};

    std::atomic<std::uint64_t> directInjects_{0U};
    std::atomic<std::uint64_t> pipeInjects_{0U};
    std::atomic<std::uint64_t> uipiBlockedCount_{0U};
    std::atomic<std::uint64_t> injectErrors_{0U};
    std::atomic<bool> pipeConnected_{false};
};

} // namespace remoteplay::input
