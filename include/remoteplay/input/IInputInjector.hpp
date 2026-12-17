#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstdint>

namespace remoteplay::input {

enum class MouseButton : std::uint8_t {
    Left = 0,
    Right = 1,
    Middle = 2,
    XButton1 = 3,
    XButton2 = 4,
};

/// Platform-independent Host keyboard & mouse injection interface (SendInput / uinput / CGEvent).
class IInputInjector {
public:
    virtual ~IInputInjector() = default;

    IInputInjector(const IInputInjector&) = delete;
    IInputInjector& operator=(const IInputInjector&) = delete;
    IInputInjector(IInputInjector&&) = delete;
    IInputInjector& operator=(IInputInjector&&) = delete;

    [[nodiscard]] virtual core::Status keyDown(std::uint16_t scancode, bool extended) = 0;
    [[nodiscard]] virtual core::Status keyUp(std::uint16_t scancode, bool extended) = 0;

    [[nodiscard]] virtual core::Status mouseMoveRelative(std::int32_t dx, std::int32_t dy) = 0;
    [[nodiscard]] virtual core::Status mouseMoveAbsolute(std::uint16_t normalizedX,
                                                         std::uint16_t normalizedY,
                                                         std::uint32_t monitorIndex) = 0;

    [[nodiscard]] virtual core::Status mouseButton(MouseButton button, bool pressed) = 0;
    [[nodiscard]] virtual core::Status mouseWheel(std::int16_t deltaX, std::int16_t deltaY) = 0;

    /// Immediately releases all remotely pressed keys and mouse buttons without affecting local
    /// Host hardware input.
    virtual void releaseAllRemoteInputs() noexcept = 0;

protected:
    IInputInjector() = default;
};

} // namespace remoteplay::input
