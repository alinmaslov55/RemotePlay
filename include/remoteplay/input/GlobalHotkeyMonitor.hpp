#pragma once

#include "remoteplay/core/Error.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace remoteplay::input {

/// Modifier bitflags matching Win32 MOD_ALT / MOD_CONTROL / MOD_SHIFT / MOD_WIN.
inline constexpr std::uint32_t kHotkeyModAlt = 0x0001U;
inline constexpr std::uint32_t kHotkeyModCtrl = 0x0002U;
inline constexpr std::uint32_t kHotkeyModShift = 0x0004U;
inline constexpr std::uint32_t kHotkeyModWin = 0x0008U;

struct GlobalHotkeySpec {
    std::uint32_t winModifiers{0U};
    std::uint32_t virtualKey{0U};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return virtualKey != 0U;
    }

    [[nodiscard]] constexpr bool operator==(const GlobalHotkeySpec&) const noexcept = default;
};

/// Parses human-readable global hotkey strings such as `"Ctrl+Alt+Shift+Pause"` or
/// `"Ctrl+Alt+F12"` into Win32 modifiers + VK code. Returns nullopt on invalid input.
[[nodiscard]] std::optional<GlobalHotkeySpec> parseGlobalHotkeyChord(std::string_view text);

/// Dedicated high-priority OS-level hardware hotkey monitor for the SEC-005 Emergency Kill Switch.
/// Uses both RegisterHotKey(MOD_NOREPEAT) and kernel Raw Input (RIDEV_INPUTSINK) on a
/// THREAD_PRIORITY_HIGHEST message-only thread so physical keypresses halt remote input in < 5 ms
/// even during Fullscreen Exclusive games or 100% Host CPU/GPU contention.
class GlobalHotkeyMonitor final {
public:
    using KillCallback = std::function<void(std::int64_t triggerTimestampUs)>;

    GlobalHotkeyMonitor();
    ~GlobalHotkeyMonitor();

    GlobalHotkeyMonitor(const GlobalHotkeyMonitor&) = delete;
    GlobalHotkeyMonitor& operator=(const GlobalHotkeyMonitor&) = delete;
    GlobalHotkeyMonitor(GlobalHotkeyMonitor&&) = delete;
    GlobalHotkeyMonitor& operator=(GlobalHotkeyMonitor&&) = delete;

    [[nodiscard]] core::Status start(std::string_view chordText, KillCallback onTrigger);
    void stop() noexcept;

    [[nodiscard]] bool isRunning() const noexcept;
    [[nodiscard]] GlobalHotkeySpec activeSpec() const noexcept;
    [[nodiscard]] std::uint64_t triggerCount() const noexcept;
    [[nodiscard]] double lastDispatchLatencyUs() const noexcept;

    /// Injects a synthetic physical key-down match through the exact atomic kill-switch dispatch
    /// path (setting `security::g_remoteInputKilled` + firing `onTrigger` cleanly in tests).
    void simulateHardwareKeyForTesting(std::uint32_t winModifiers,
                                       std::uint32_t virtualKey) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::input
