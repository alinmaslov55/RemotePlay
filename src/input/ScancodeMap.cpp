#include "remoteplay/input/ScancodeMap.hpp"

#include <array>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_scancode.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::input {

namespace {

constexpr std::size_t kTableSize = 300U;

consteval std::array<Set1Scancode, kTableSize> buildSdlToSet1Table() noexcept {
    std::array<Set1Scancode, kTableSize> table{};
    auto bind = [&](std::size_t sdlCode, std::uint16_t set1, bool ext = false) {
        if (sdlCode < kTableSize) {
            table[sdlCode] = Set1Scancode{set1, ext};
        }
    };

    // Letters (physical ANSI/ISO US-QWERTY positions — independent of OS layout e.g. AZERTY/QWERTZ)
    bind(SDL_SCANCODE_A, 0x1EU);
    bind(SDL_SCANCODE_B, 0x30U);
    bind(SDL_SCANCODE_C, 0x2EU);
    bind(SDL_SCANCODE_D, 0x20U);
    bind(SDL_SCANCODE_E, 0x12U);
    bind(SDL_SCANCODE_F, 0x21U);
    bind(SDL_SCANCODE_G, 0x22U);
    bind(SDL_SCANCODE_H, 0x23U);
    bind(SDL_SCANCODE_I, 0x17U);
    bind(SDL_SCANCODE_J, 0x24U);
    bind(SDL_SCANCODE_K, 0x25U);
    bind(SDL_SCANCODE_L, 0x26U);
    bind(SDL_SCANCODE_M, 0x32U);
    bind(SDL_SCANCODE_N, 0x31U);
    bind(SDL_SCANCODE_O, 0x18U);
    bind(SDL_SCANCODE_P, 0x19U);
    bind(SDL_SCANCODE_Q, 0x10U);
    bind(SDL_SCANCODE_R, 0x13U);
    bind(SDL_SCANCODE_S, 0x1FU);
    bind(SDL_SCANCODE_T, 0x14U);
    bind(SDL_SCANCODE_U, 0x16U);
    bind(SDL_SCANCODE_V, 0x2FU);
    bind(SDL_SCANCODE_W, 0x11U);
    bind(SDL_SCANCODE_X, 0x2DU);
    bind(SDL_SCANCODE_Y, 0x15U);
    bind(SDL_SCANCODE_Z, 0x2CU);

    // Number row
    bind(SDL_SCANCODE_1, 0x02U);
    bind(SDL_SCANCODE_2, 0x03U);
    bind(SDL_SCANCODE_3, 0x04U);
    bind(SDL_SCANCODE_4, 0x05U);
    bind(SDL_SCANCODE_5, 0x06U);
    bind(SDL_SCANCODE_6, 0x07U);
    bind(SDL_SCANCODE_7, 0x08U);
    bind(SDL_SCANCODE_8, 0x09U);
    bind(SDL_SCANCODE_9, 0x0AU);
    bind(SDL_SCANCODE_0, 0x0BU);

    // Control & punctuation keys
    bind(SDL_SCANCODE_RETURN, 0x1CU);
    bind(SDL_SCANCODE_ESCAPE, 0x01U);
    bind(SDL_SCANCODE_BACKSPACE, 0x0EU);
    bind(SDL_SCANCODE_TAB, 0x0FU);
    bind(SDL_SCANCODE_SPACE, 0x39U);
    bind(SDL_SCANCODE_MINUS, 0x0CU);
    bind(SDL_SCANCODE_EQUALS, 0x0DU);
    bind(SDL_SCANCODE_LEFTBRACKET, 0x1AU);
    bind(SDL_SCANCODE_RIGHTBRACKET, 0x1BU);
    bind(SDL_SCANCODE_BACKSLASH, 0x2BU);
    bind(SDL_SCANCODE_NONUSHASH, 0x2BU);
    bind(SDL_SCANCODE_SEMICOLON, 0x27U);
    bind(SDL_SCANCODE_APOSTROPHE, 0x28U);
    bind(SDL_SCANCODE_GRAVE, 0x29U);
    bind(SDL_SCANCODE_COMMA, 0x33U);
    bind(SDL_SCANCODE_PERIOD, 0x34U);
    bind(SDL_SCANCODE_SLASH, 0x35U);
    bind(SDL_SCANCODE_CAPSLOCK, 0x3AU);
    bind(SDL_SCANCODE_NONUSBACKSLASH, 0x56U);

    // Function keys F1..F24
    bind(SDL_SCANCODE_F1, 0x3BU);
    bind(SDL_SCANCODE_F2, 0x3CU);
    bind(SDL_SCANCODE_F3, 0x3DU);
    bind(SDL_SCANCODE_F4, 0x3EU);
    bind(SDL_SCANCODE_F5, 0x3FU);
    bind(SDL_SCANCODE_F6, 0x40U);
    bind(SDL_SCANCODE_F7, 0x41U);
    bind(SDL_SCANCODE_F8, 0x42U);
    bind(SDL_SCANCODE_F9, 0x43U);
    bind(SDL_SCANCODE_F10, 0x44U);
    bind(SDL_SCANCODE_F11, 0x57U);
    bind(SDL_SCANCODE_F12, 0x58U);
    bind(SDL_SCANCODE_F13, 0x64U);
    bind(SDL_SCANCODE_F14, 0x65U);
    bind(SDL_SCANCODE_F15, 0x66U);
    bind(SDL_SCANCODE_F16, 0x67U);
    bind(SDL_SCANCODE_F17, 0x68U);
    bind(SDL_SCANCODE_F18, 0x69U);
    bind(SDL_SCANCODE_F19, 0x6AU);
    bind(SDL_SCANCODE_F20, 0x6BU);
    bind(SDL_SCANCODE_F21, 0x6CU);
    bind(SDL_SCANCODE_F22, 0x6DU);
    bind(SDL_SCANCODE_F23, 0x6EU);
    bind(SDL_SCANCODE_F24, 0x76U);

    // Navigation & system keys
    bind(SDL_SCANCODE_PRINTSCREEN, 0x37U, true);
    bind(SDL_SCANCODE_SCROLLLOCK, 0x46U);
    bind(SDL_SCANCODE_PAUSE, 0x45U, false);
    bind(SDL_SCANCODE_INSERT, 0x52U, true);
    bind(SDL_SCANCODE_HOME, 0x47U, true);
    bind(SDL_SCANCODE_PAGEUP, 0x49U, true);
    bind(SDL_SCANCODE_DELETE, 0x53U, true);
    bind(SDL_SCANCODE_END, 0x4FU, true);
    bind(SDL_SCANCODE_PAGEDOWN, 0x51U, true);
    bind(SDL_SCANCODE_RIGHT, 0x4DU, true);
    bind(SDL_SCANCODE_LEFT, 0x4BU, true);
    bind(SDL_SCANCODE_DOWN, 0x50U, true);
    bind(SDL_SCANCODE_UP, 0x48U, true);

    // Keypad
    bind(SDL_SCANCODE_NUMLOCKCLEAR, 0x45U, true);
    bind(SDL_SCANCODE_KP_DIVIDE, 0x35U, true);
    bind(SDL_SCANCODE_KP_MULTIPLY, 0x37U);
    bind(SDL_SCANCODE_KP_MINUS, 0x4AU);
    bind(SDL_SCANCODE_KP_PLUS, 0x4EU);
    bind(SDL_SCANCODE_KP_ENTER, 0x1CU, true);
    bind(SDL_SCANCODE_KP_1, 0x4FU);
    bind(SDL_SCANCODE_KP_2, 0x50U);
    bind(SDL_SCANCODE_KP_3, 0x51U);
    bind(SDL_SCANCODE_KP_4, 0x4BU);
    bind(SDL_SCANCODE_KP_5, 0x4CU);
    bind(SDL_SCANCODE_KP_6, 0x4DU);
    bind(SDL_SCANCODE_KP_7, 0x47U);
    bind(SDL_SCANCODE_KP_8, 0x48U);
    bind(SDL_SCANCODE_KP_9, 0x49U);
    bind(SDL_SCANCODE_KP_0, 0x52U);
    bind(SDL_SCANCODE_KP_PERIOD, 0x53U);
    bind(SDL_SCANCODE_APPLICATION, 0x5DU, true);

    // Left / Right modifiers
    bind(SDL_SCANCODE_LCTRL, 0x1DU, false);
    bind(SDL_SCANCODE_LSHIFT, 0x2AU, false);
    bind(SDL_SCANCODE_LALT, 0x38U, false);
    bind(SDL_SCANCODE_LGUI, 0x5BU, true);
    bind(SDL_SCANCODE_RCTRL, 0x1DU, true);
    bind(SDL_SCANCODE_RSHIFT, 0x36U, false);
    bind(SDL_SCANCODE_RALT, 0x38U, true);
    bind(SDL_SCANCODE_RGUI, 0x5CU, true);

    return table;
}

inline constexpr auto kSdlToSet1Table = buildSdlToSet1Table();

} // namespace

Set1Scancode sdlScancodeToSet1(std::uint16_t sdlScancode) noexcept {
    if (sdlScancode >= kTableSize) {
        return {};
    }
    return kSdlToSet1Table[sdlScancode];
}

bool sdlMouseButtonToWire(std::uint8_t sdlButton, std::uint8_t& outWireButton) noexcept {
    switch (sdlButton) {
    case SDL_BUTTON_LEFT:
        outWireButton = 0U;
        return true;
    case SDL_BUTTON_RIGHT:
        outWireButton = 1U;
        return true;
    case SDL_BUTTON_MIDDLE:
        outWireButton = 2U;
        return true;
    case SDL_BUTTON_X1:
        outWireButton = 3U;
        return true;
    case SDL_BUTTON_X2:
        outWireButton = 4U;
        return true;
    default:
        return false;
    }
}

} // namespace remoteplay::input
