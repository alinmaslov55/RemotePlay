#pragma once

#include <cstdint>
#include <string_view>

namespace remoteplay::core {

/// Pipeline role determining OS real-time scheduling / Windows MMCSS task class.
enum class ThreadRole : std::uint8_t {
    Default = 0,
    Capture, ///< MMCSS "Games"
    Encode,  ///< MMCSS "Games"
    Decode,  ///< MMCSS "Games"
    Render,  ///< MMCSS "DisplayPostProcessing"
    Audio,   ///< MMCSS "Pro Audio"
    Network, ///< MMCSS "Games"
    Input,   ///< MMCSS "Games"
};

/// Returns the Windows MMCSS task profile name associated with a ThreadRole.
[[nodiscard]] std::string_view mmcssProfileName(ThreadRole role) noexcept;

/// Assigns a human-readable OS thread name (visible in Visual Studio, WPA, and Tracy).
void setCurrentThreadName(std::string_view name) noexcept;

/// RAII guard elevating the current thread via Windows MMCSS (AvSetMmThreadCharacteristicsW)
/// and reverting cleanly on scope exit.
class ScopedThreadPriority {
public:
    explicit ScopedThreadPriority(ThreadRole role, std::string_view threadName = {}) noexcept;
    ~ScopedThreadPriority() noexcept;

    ScopedThreadPriority(const ScopedThreadPriority&) = delete;
    ScopedThreadPriority& operator=(const ScopedThreadPriority&) = delete;
    ScopedThreadPriority(ScopedThreadPriority&&) = delete;
    ScopedThreadPriority& operator=(ScopedThreadPriority&&) = delete;

    [[nodiscard]] bool isElevated() const noexcept {
        return elevated_;
    }

    [[nodiscard]] ThreadRole role() const noexcept {
        return role_;
    }

private:
    ThreadRole role_{ThreadRole::Default};
    void* nativeMmcssHandle_{nullptr};
    bool elevated_{false};
};

} // namespace remoteplay::core
