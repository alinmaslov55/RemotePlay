#pragma once

#include <cstdint>

namespace remoteplay::input {

/// Layout-independent Windows/IBM PS/2 Set 1 hardware scan code paired with E0 extended flag.
/// Directly matches INP-001 wire KeyEventMessage (`scancode` + `kKeyFlagExtended`) and
/// INP-003 Windows `SendInput(KEYEVENTF_SCANCODE | KEYEVENTF_EXTENDEDKEY)`.
struct Set1Scancode {
    std::uint16_t scancode{0U};
    bool extended{false};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return scancode != 0U;
    }

    [[nodiscard]] constexpr bool operator==(const Set1Scancode&) const noexcept = default;
};

/// Deterministically maps an SDL3 physical `SDL_Scancode` (USB HID Usage Page 0x07) to a
/// layout-independent PS/2 Set 1 `{scancode, extended}` pair in O(1) with zero allocations.
/// Returns `{0, false}` for unknown/unmapped scancodes.
[[nodiscard]] Set1Scancode sdlScancodeToSet1(std::uint16_t sdlScancode) noexcept;

/// Converts an SDL_MouseButton index (`SDL_BUTTON_LEFT = 1 .. SDL_BUTTON_X2 = 5`) into a
/// compact `MouseButton` enum value (`Left = 0 .. XButton2 = 4`). Returns false if out of range.
[[nodiscard]] bool sdlMouseButtonToWire(std::uint8_t sdlButton,
                                        std::uint8_t& outWireButton) noexcept;

} // namespace remoteplay::input
