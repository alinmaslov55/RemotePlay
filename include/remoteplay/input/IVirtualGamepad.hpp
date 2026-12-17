#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstdint>
#include <functional>

namespace remoteplay::input {

/// Standardized 16-bit full-precision gamepad input snapshot.
struct GamepadStateInput {
    std::uint32_t buttonsMask{0};
    std::int16_t leftStickX{0};
    std::int16_t leftStickY{0};
    std::int16_t rightStickX{0};
    std::int16_t rightStickY{0};
    std::uint16_t leftTrigger{0};
    std::uint16_t rightTrigger{0};

    [[nodiscard]] constexpr bool operator==(const GamepadStateInput&) const noexcept = default;
};

/// Haptic rumble feedback produced by the Host game and relayed to the Guest controller.
struct GamepadRumbleOutput {
    std::uint16_t lowFrequencyMotor{0};
    std::uint16_t highFrequencyMotor{0};
    std::uint16_t leftTriggerMotor{0};
    std::uint16_t rightTriggerMotor{0};
    std::uint32_t durationMs{0};

    [[nodiscard]] constexpr bool operator==(const GamepadRumbleOutput&) const noexcept = default;
};

using GamepadRumbleCallback = std::function<void(const GamepadRumbleOutput&)>;

/// Platform-independent Host virtual gamepad interface (XInput/VHF on Windows, uinput on Linux).
class IVirtualGamepad {
public:
    virtual ~IVirtualGamepad() = default;

    IVirtualGamepad(const IVirtualGamepad&) = delete;
    IVirtualGamepad& operator=(const IVirtualGamepad&) = delete;
    IVirtualGamepad(IVirtualGamepad&&) = delete;
    IVirtualGamepad& operator=(IVirtualGamepad&&) = delete;

    [[nodiscard]] virtual core::Status connect(std::uint8_t playerSlotIndex) = 0;
    virtual void disconnect() noexcept = 0;
    [[nodiscard]] virtual bool isConnected() const noexcept = 0;

    [[nodiscard]] virtual core::Status updateState(const GamepadStateInput& state) = 0;
    virtual void setRumbleCallback(GamepadRumbleCallback callback) = 0;

protected:
    IVirtualGamepad() = default;
};

} // namespace remoteplay::input
