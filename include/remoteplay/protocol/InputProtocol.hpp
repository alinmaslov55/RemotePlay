#pragma once

#include "remoteplay/protocol/RtpMediaHeader.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <variant>

namespace remoteplay::protocol {

inline constexpr std::uint8_t kInputWireVersion = 1U;
inline constexpr std::uint8_t kMaxGamepadSlots = 4U;
inline constexpr std::uint8_t kMouseButtonsMaskAll = 0x1FU;
inline constexpr std::uint8_t kGamepadSlotsMaskAll = 0x0FU;

inline constexpr std::uint8_t kKeyFlagDown = 1U << 0U;
inline constexpr std::uint8_t kKeyFlagExtended = 1U << 1U;
inline constexpr std::uint8_t kKeyFlagRepeat = 1U << 2U;
inline constexpr std::uint8_t kKeyFlagsValidMask = kKeyFlagDown | kKeyFlagExtended | kKeyFlagRepeat;

inline constexpr std::uint8_t kMouseButtonFlagPressed = 1U << 0U;
inline constexpr std::uint8_t kMouseWheelFlagHighRes = 1U << 0U;

enum class InputMessageType : std::uint8_t {
    KeyEvent = 1,
    MouseMoveRel = 2,
    MouseMoveAbs = 3,
    MouseButton = 4,
    MouseWheel = 5,
    GamepadState = 6,
    GamepadRumble = 7,
    InputStateSync = 8,
};

enum class MouseButtonWire : std::uint8_t {
    Left = 0,
    Right = 1,
    Middle = 2,
    XButton1 = 3,
    XButton2 = 4,
};

// Fixed compact little-endian wire sizes (zero padding, zero JSON, zero allocations).
inline constexpr std::size_t kKeyEventBytes = 10U;     // <= 12 bytes requirement
inline constexpr std::size_t kMouseMoveRelBytes = 16U; // <= 16 bytes requirement
inline constexpr std::size_t kMouseMoveAbsBytes = 16U;
inline constexpr std::size_t kMouseButtonBytes = 10U;
inline constexpr std::size_t kMouseWheelBytes = 12U;
inline constexpr std::size_t kGamepadStateBytes = 24U; // <= 24 bytes requirement
inline constexpr std::size_t kGamepadRumbleBytes = 20U;
inline constexpr std::size_t kInputStateSyncBytes = 80U;
inline constexpr std::size_t kMaxInputWirePacketBytes = kInputStateSyncBytes;

static_assert(kKeyEventBytes <= 12U);
static_assert(kMouseMoveRelBytes <= 16U);
static_assert(kGamepadStateBytes <= 24U);

/// Fixed 512-bit scancode bitset covering standard [0..255] and extended E0 [256..511] keys.
struct InputKeyBitset {
    std::array<std::uint64_t, 8> words{};

    [[nodiscard]] static constexpr std::size_t indexFor(std::uint16_t scancode,
                                                        bool extended) noexcept {
        return (extended ? 256U : 0U) + (static_cast<std::size_t>(scancode) & 0xFFU);
    }

    constexpr void set(std::uint16_t scancode, bool extended, bool pressed) noexcept {
        const std::size_t bitIdx = indexFor(scancode, extended);
        const std::size_t wordIdx = bitIdx >> 6U;
        const std::uint64_t mask = 1ULL << (bitIdx & 63U);
        if (pressed) {
            words[wordIdx] |= mask;
        } else {
            words[wordIdx] &= ~mask;
        }
    }

    [[nodiscard]] constexpr bool test(std::uint16_t scancode, bool extended) const noexcept {
        const std::size_t bitIdx = indexFor(scancode, extended);
        const std::size_t wordIdx = bitIdx >> 6U;
        const std::uint64_t mask = 1ULL << (bitIdx & 63U);
        return (words[wordIdx] & mask) != 0ULL;
    }

    constexpr void clear() noexcept {
        words.fill(0ULL);
    }

    [[nodiscard]] constexpr bool operator==(const InputKeyBitset&) const noexcept = default;
};

struct KeyEventMessage {
    std::uint8_t flags{0};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::uint16_t scancode{0};

    [[nodiscard]] constexpr bool isDown() const noexcept {
        return (flags & kKeyFlagDown) != 0U;
    }
    [[nodiscard]] constexpr bool isExtended() const noexcept {
        return (flags & kKeyFlagExtended) != 0U;
    }
    [[nodiscard]] constexpr bool operator==(const KeyEventMessage&) const noexcept = default;
};

struct MouseMoveRelMessage {
    std::uint8_t flags{0};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::int32_t dx{0};
    std::int32_t dy{0};

    [[nodiscard]] constexpr bool operator==(const MouseMoveRelMessage&) const noexcept = default;
};

struct MouseMoveAbsMessage {
    std::uint8_t flags{0};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::uint16_t normalizedX{0};
    std::uint16_t normalizedY{0};
    std::uint32_t monitorId{0};

    [[nodiscard]] constexpr bool operator==(const MouseMoveAbsMessage&) const noexcept = default;
};

struct MouseButtonMessage {
    bool pressed{false};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    MouseButtonWire button{MouseButtonWire::Left};

    [[nodiscard]] constexpr bool operator==(const MouseButtonMessage&) const noexcept = default;
};

struct MouseWheelMessage {
    bool highResolution{true};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::int16_t deltaX{0};
    std::int16_t deltaY{0};

    [[nodiscard]] constexpr bool operator==(const MouseWheelMessage&) const noexcept = default;
};

struct GamepadStateMessage {
    std::uint8_t controllerSlot{0};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::uint32_t buttonsMask{0};
    std::int16_t leftStickX{0};
    std::int16_t leftStickY{0};
    std::int16_t rightStickX{0};
    std::int16_t rightStickY{0};
    std::uint16_t leftTrigger{0};
    std::uint16_t rightTrigger{0};

    [[nodiscard]] constexpr bool operator==(const GamepadStateMessage&) const noexcept = default;
};

struct GamepadRumbleMessage {
    std::uint8_t controllerSlot{0};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::uint16_t lowFrequencyMotor{0};
    std::uint16_t highFrequencyMotor{0};
    std::uint16_t leftTriggerMotor{0};
    std::uint16_t rightTriggerMotor{0};
    std::uint32_t durationMs{0};

    [[nodiscard]] constexpr bool operator==(const GamepadRumbleMessage&) const noexcept = default;
};

struct InputStateSyncMessage {
    std::uint8_t flags{0};
    std::uint16_t sequence{0};
    std::uint32_t timestampUs{0};
    std::uint32_t syncEpoch{0};
    std::uint8_t mouseButtonsMask{0};
    std::uint8_t activeGamepadSlotsMask{0};
    InputKeyBitset keys{};

    [[nodiscard]] constexpr bool operator==(const InputStateSyncMessage&) const noexcept = default;
};

using InputWirePacket = std::variant<KeyEventMessage, MouseMoveRelMessage, MouseMoveAbsMessage,
                                     MouseButtonMessage, MouseWheelMessage, GamepadStateMessage,
                                     GamepadRumbleMessage, InputStateSyncMessage>;

[[nodiscard]] constexpr std::uint8_t
packInputHeaderByte(InputMessageType type, std::uint8_t version = kInputWireVersion) noexcept {
    return static_cast<std::uint8_t>(((version & 0x0FU) << 4U) |
                                     (static_cast<std::uint8_t>(type) & 0x0FU));
}

[[nodiscard]] inline bool peekInputMessageType(std::span<const std::byte> in,
                                               InputMessageType& outType,
                                               std::uint8_t* outVersion = nullptr) noexcept {
    if (in.empty()) {
        return false;
    }
    const auto hdr = static_cast<std::uint8_t>(in[0]);
    const auto ver = static_cast<std::uint8_t>(hdr >> 4U);
    const auto rawType = static_cast<std::uint8_t>(hdr & 0x0FU);
    if (ver != kInputWireVersion ||
        rawType < static_cast<std::uint8_t>(InputMessageType::KeyEvent) ||
        rawType > static_cast<std::uint8_t>(InputMessageType::InputStateSync)) {
        return false;
    }
    outType = static_cast<InputMessageType>(rawType);
    if (outVersion != nullptr) {
        *outVersion = ver;
    }
    return true;
}

// Per-message serializers return bytes written (0 on insufficient output buffer or invalid input).
[[nodiscard]] std::size_t serializeKeyEvent(std::span<std::byte> out,
                                            const KeyEventMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeMouseMoveRel(std::span<std::byte> out,
                                                const MouseMoveRelMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeMouseMoveAbs(std::span<std::byte> out,
                                                const MouseMoveAbsMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeMouseButton(std::span<std::byte> out,
                                               const MouseButtonMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeMouseWheel(std::span<std::byte> out,
                                              const MouseWheelMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeGamepadState(std::span<std::byte> out,
                                                const GamepadStateMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeGamepadRumble(std::span<std::byte> out,
                                                 const GamepadRumbleMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeInputStateSync(std::span<std::byte> out,
                                                  const InputStateSyncMessage& msg) noexcept;
[[nodiscard]] std::size_t serializeInputPacket(std::span<std::byte> out,
                                               const InputWirePacket& packet) noexcept;

// Strictly bounds-checked parsers returning false on malformed version/length/enum/reserved bits.
[[nodiscard]] bool parseKeyEvent(std::span<const std::byte> in, KeyEventMessage& out) noexcept;
[[nodiscard]] bool parseMouseMoveRel(std::span<const std::byte> in,
                                     MouseMoveRelMessage& out) noexcept;
[[nodiscard]] bool parseMouseMoveAbs(std::span<const std::byte> in,
                                     MouseMoveAbsMessage& out) noexcept;
[[nodiscard]] bool parseMouseButton(std::span<const std::byte> in,
                                    MouseButtonMessage& out) noexcept;
[[nodiscard]] bool parseMouseWheel(std::span<const std::byte> in, MouseWheelMessage& out) noexcept;
[[nodiscard]] bool parseGamepadState(std::span<const std::byte> in,
                                     GamepadStateMessage& out) noexcept;
[[nodiscard]] bool parseGamepadRumble(std::span<const std::byte> in,
                                      GamepadRumbleMessage& out) noexcept;
[[nodiscard]] bool parseInputStateSync(std::span<const std::byte> in,
                                       InputStateSyncMessage& out) noexcept;
[[nodiscard]] bool parseInputPacket(std::span<const std::byte> in, InputWirePacket& out) noexcept;

} // namespace remoteplay::protocol
