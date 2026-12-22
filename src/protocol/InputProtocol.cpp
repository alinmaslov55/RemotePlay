#include "remoteplay/protocol/InputProtocol.hpp"

#include <type_traits>

namespace remoteplay::protocol {

namespace {

[[nodiscard]] inline bool expectHeader(std::span<const std::byte> in, InputMessageType expected,
                                       std::size_t exactBytes) noexcept {
    InputMessageType actual{};
    return in.size() == exactBytes && peekInputMessageType(in, actual) && actual == expected;
}

} // namespace

std::size_t serializeKeyEvent(std::span<std::byte> out, const KeyEventMessage& msg) noexcept {
    if (out.size() < kKeyEventBytes || (msg.flags & ~kKeyFlagsValidMask) != 0U) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::KeyEvent));
    p[1] = static_cast<std::byte>(msg.flags);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe16(p + 8U, msg.scancode);
    return kKeyEventBytes;
}

bool parseKeyEvent(std::span<const std::byte> in, KeyEventMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::KeyEvent, kKeyEventBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto flags = static_cast<std::uint8_t>(p[1]);
    if ((flags & ~kKeyFlagsValidMask) != 0U) {
        return false;
    }
    out.flags = flags;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.scancode = readLe16(p + 8U);
    return true;
}

std::size_t serializeMouseMoveRel(std::span<std::byte> out,
                                  const MouseMoveRelMessage& msg) noexcept {
    if (out.size() < kMouseMoveRelBytes || msg.flags != 0U) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::MouseMoveRel));
    p[1] = static_cast<std::byte>(msg.flags);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe32(p + 8U, static_cast<std::uint32_t>(msg.dx));
    writeLe32(p + 12U, static_cast<std::uint32_t>(msg.dy));
    return kMouseMoveRelBytes;
}

bool parseMouseMoveRel(std::span<const std::byte> in, MouseMoveRelMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::MouseMoveRel, kMouseMoveRelBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto flags = static_cast<std::uint8_t>(p[1]);
    if (flags != 0U) {
        return false;
    }
    out.flags = flags;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.dx = static_cast<std::int32_t>(readLe32(p + 8U));
    out.dy = static_cast<std::int32_t>(readLe32(p + 12U));
    return true;
}

std::size_t serializeMouseMoveAbs(std::span<std::byte> out,
                                  const MouseMoveAbsMessage& msg) noexcept {
    if (out.size() < kMouseMoveAbsBytes || msg.flags != 0U) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::MouseMoveAbs));
    p[1] = static_cast<std::byte>(msg.flags);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe16(p + 8U, msg.normalizedX);
    writeLe16(p + 10U, msg.normalizedY);
    writeLe32(p + 12U, msg.monitorId);
    return kMouseMoveAbsBytes;
}

bool parseMouseMoveAbs(std::span<const std::byte> in, MouseMoveAbsMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::MouseMoveAbs, kMouseMoveAbsBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto flags = static_cast<std::uint8_t>(p[1]);
    if (flags != 0U) {
        return false;
    }
    out.flags = flags;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.normalizedX = readLe16(p + 8U);
    out.normalizedY = readLe16(p + 10U);
    out.monitorId = readLe32(p + 12U);
    return true;
}

std::size_t serializeMouseButton(std::span<std::byte> out, const MouseButtonMessage& msg) noexcept {
    if (out.size() < kMouseButtonBytes ||
        static_cast<std::uint8_t>(msg.button) >
            static_cast<std::uint8_t>(MouseButtonWire::XButton2)) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::MouseButton));
    p[1] = static_cast<std::byte>(msg.pressed ? kMouseButtonFlagPressed : 0U);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    p[8] = static_cast<std::byte>(msg.button);
    p[9] = std::byte{0};
    return kMouseButtonBytes;
}

bool parseMouseButton(std::span<const std::byte> in, MouseButtonMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::MouseButton, kMouseButtonBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto flags = static_cast<std::uint8_t>(p[1]);
    const auto rawBtn = static_cast<std::uint8_t>(p[8]);
    const auto reserved = static_cast<std::uint8_t>(p[9]);
    if ((flags & ~kMouseButtonFlagPressed) != 0U ||
        rawBtn > static_cast<std::uint8_t>(MouseButtonWire::XButton2) || reserved != 0U) {
        return false;
    }
    out.pressed = (flags & kMouseButtonFlagPressed) != 0U;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.button = static_cast<MouseButtonWire>(rawBtn);
    return true;
}

std::size_t serializeMouseWheel(std::span<std::byte> out, const MouseWheelMessage& msg) noexcept {
    if (out.size() < kMouseWheelBytes) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::MouseWheel));
    p[1] = static_cast<std::byte>(msg.highResolution ? kMouseWheelFlagHighRes : 0U);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe16(p + 8U, static_cast<std::uint16_t>(msg.deltaX));
    writeLe16(p + 10U, static_cast<std::uint16_t>(msg.deltaY));
    return kMouseWheelBytes;
}

bool parseMouseWheel(std::span<const std::byte> in, MouseWheelMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::MouseWheel, kMouseWheelBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto flags = static_cast<std::uint8_t>(p[1]);
    if ((flags & ~kMouseWheelFlagHighRes) != 0U) {
        return false;
    }
    out.highResolution = (flags & kMouseWheelFlagHighRes) != 0U;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.deltaX = static_cast<std::int16_t>(readLe16(p + 8U));
    out.deltaY = static_cast<std::int16_t>(readLe16(p + 10U));
    return true;
}

std::size_t serializeGamepadState(std::span<std::byte> out,
                                  const GamepadStateMessage& msg) noexcept {
    if (out.size() < kGamepadStateBytes || msg.controllerSlot >= kMaxGamepadSlots) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::GamepadState));
    p[1] = static_cast<std::byte>(msg.controllerSlot);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe32(p + 8U, msg.buttonsMask);
    writeLe16(p + 12U, static_cast<std::uint16_t>(msg.leftStickX));
    writeLe16(p + 14U, static_cast<std::uint16_t>(msg.leftStickY));
    writeLe16(p + 16U, static_cast<std::uint16_t>(msg.rightStickX));
    writeLe16(p + 18U, static_cast<std::uint16_t>(msg.rightStickY));
    writeLe16(p + 20U, msg.leftTrigger);
    writeLe16(p + 22U, msg.rightTrigger);
    return kGamepadStateBytes;
}

bool parseGamepadState(std::span<const std::byte> in, GamepadStateMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::GamepadState, kGamepadStateBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto slot = static_cast<std::uint8_t>(p[1]);
    if (slot >= kMaxGamepadSlots) {
        return false;
    }
    out.controllerSlot = slot;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.buttonsMask = readLe32(p + 8U);
    out.leftStickX = static_cast<std::int16_t>(readLe16(p + 12U));
    out.leftStickY = static_cast<std::int16_t>(readLe16(p + 14U));
    out.rightStickX = static_cast<std::int16_t>(readLe16(p + 16U));
    out.rightStickY = static_cast<std::int16_t>(readLe16(p + 18U));
    out.leftTrigger = readLe16(p + 20U);
    out.rightTrigger = readLe16(p + 22U);
    return true;
}

std::size_t serializeGamepadRumble(std::span<std::byte> out,
                                   const GamepadRumbleMessage& msg) noexcept {
    if (out.size() < kGamepadRumbleBytes || msg.controllerSlot >= kMaxGamepadSlots) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::GamepadRumble));
    p[1] = static_cast<std::byte>(msg.controllerSlot);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe16(p + 8U, msg.lowFrequencyMotor);
    writeLe16(p + 10U, msg.highFrequencyMotor);
    writeLe16(p + 12U, msg.leftTriggerMotor);
    writeLe16(p + 14U, msg.rightTriggerMotor);
    writeLe32(p + 16U, msg.durationMs);
    return kGamepadRumbleBytes;
}

bool parseGamepadRumble(std::span<const std::byte> in, GamepadRumbleMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::GamepadRumble, kGamepadRumbleBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto slot = static_cast<std::uint8_t>(p[1]);
    if (slot >= kMaxGamepadSlots) {
        return false;
    }
    out.controllerSlot = slot;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.lowFrequencyMotor = readLe16(p + 8U);
    out.highFrequencyMotor = readLe16(p + 10U);
    out.leftTriggerMotor = readLe16(p + 12U);
    out.rightTriggerMotor = readLe16(p + 14U);
    out.durationMs = readLe32(p + 16U);
    return true;
}

std::size_t serializeInputStateSync(std::span<std::byte> out,
                                    const InputStateSyncMessage& msg) noexcept {
    if (out.size() < kInputStateSyncBytes || msg.flags != 0U ||
        (msg.mouseButtonsMask & ~kMouseButtonsMaskAll) != 0U ||
        (msg.activeGamepadSlotsMask & ~kGamepadSlotsMaskAll) != 0U) {
        return 0U;
    }
    std::byte* p = out.data();
    p[0] = static_cast<std::byte>(packInputHeaderByte(InputMessageType::InputStateSync));
    p[1] = static_cast<std::byte>(msg.flags);
    writeLe16(p + 2U, msg.sequence);
    writeLe32(p + 4U, msg.timestampUs);
    writeLe32(p + 8U, msg.syncEpoch);
    p[12] = static_cast<std::byte>(msg.mouseButtonsMask);
    p[13] = static_cast<std::byte>(msg.activeGamepadSlotsMask);
    writeLe16(p + 14U, 0U);
    for (std::size_t i = 0U; i < msg.keys.words.size(); ++i) {
        writeLe64(p + 16U + i * sizeof(std::uint64_t), msg.keys.words[i]);
    }
    return kInputStateSyncBytes;
}

bool parseInputStateSync(std::span<const std::byte> in, InputStateSyncMessage& out) noexcept {
    if (!expectHeader(in, InputMessageType::InputStateSync, kInputStateSyncBytes)) {
        return false;
    }
    const std::byte* p = in.data();
    const auto flags = static_cast<std::uint8_t>(p[1]);
    const auto mouseMask = static_cast<std::uint8_t>(p[12]);
    const auto slotMask = static_cast<std::uint8_t>(p[13]);
    const auto reserved = readLe16(p + 14U);
    if (flags != 0U || (mouseMask & ~kMouseButtonsMaskAll) != 0U ||
        (slotMask & ~kGamepadSlotsMaskAll) != 0U || reserved != 0U) {
        return false;
    }
    out.flags = flags;
    out.sequence = readLe16(p + 2U);
    out.timestampUs = readLe32(p + 4U);
    out.syncEpoch = readLe32(p + 8U);
    out.mouseButtonsMask = mouseMask;
    out.activeGamepadSlotsMask = slotMask;
    for (std::size_t i = 0U; i < out.keys.words.size(); ++i) {
        out.keys.words[i] = readLe64(p + 16U + i * sizeof(std::uint64_t));
    }
    return true;
}

std::size_t serializeInputPacket(std::span<std::byte> out, const InputWirePacket& packet) noexcept {
    return std::visit(
        [&](const auto& msg) noexcept -> std::size_t {
            using T = std::decay_t<decltype(msg)>;
            if constexpr (std::is_same_v<T, KeyEventMessage>) {
                return serializeKeyEvent(out, msg);
            } else if constexpr (std::is_same_v<T, MouseMoveRelMessage>) {
                return serializeMouseMoveRel(out, msg);
            } else if constexpr (std::is_same_v<T, MouseMoveAbsMessage>) {
                return serializeMouseMoveAbs(out, msg);
            } else if constexpr (std::is_same_v<T, MouseButtonMessage>) {
                return serializeMouseButton(out, msg);
            } else if constexpr (std::is_same_v<T, MouseWheelMessage>) {
                return serializeMouseWheel(out, msg);
            } else if constexpr (std::is_same_v<T, GamepadStateMessage>) {
                return serializeGamepadState(out, msg);
            } else if constexpr (std::is_same_v<T, GamepadRumbleMessage>) {
                return serializeGamepadRumble(out, msg);
            } else {
                return serializeInputStateSync(out, msg);
            }
        },
        packet);
}

bool parseInputPacket(std::span<const std::byte> in, InputWirePacket& out) noexcept {
    InputMessageType type{};
    if (!peekInputMessageType(in, type)) {
        return false;
    }
    switch (type) {
    case InputMessageType::KeyEvent: {
        KeyEventMessage msg{};
        if (!parseKeyEvent(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::MouseMoveRel: {
        MouseMoveRelMessage msg{};
        if (!parseMouseMoveRel(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::MouseMoveAbs: {
        MouseMoveAbsMessage msg{};
        if (!parseMouseMoveAbs(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::MouseButton: {
        MouseButtonMessage msg{};
        if (!parseMouseButton(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::MouseWheel: {
        MouseWheelMessage msg{};
        if (!parseMouseWheel(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::GamepadState: {
        GamepadStateMessage msg{};
        if (!parseGamepadState(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::GamepadRumble: {
        GamepadRumbleMessage msg{};
        if (!parseGamepadRumble(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    case InputMessageType::InputStateSync: {
        InputStateSyncMessage msg{};
        if (!parseInputStateSync(in, msg)) {
            return false;
        }
        out = msg;
        return true;
    }
    }
    return false;
}

} // namespace remoteplay::protocol
