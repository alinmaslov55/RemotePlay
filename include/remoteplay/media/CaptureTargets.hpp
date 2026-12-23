#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/NativeHandles.hpp"
#include "remoteplay/media/GpuContext.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace remoteplay::media {

/// Metadata describing a visible, non-cloaked top-level application window eligible for WGC
/// single-window streaming.
struct CapturableWindowInfo {
    core::NativeWindowHandle handle{};
    std::uint32_t processId{0U};
    std::string title{};
    std::string processName{};
    std::uint32_t width{0U};
    std::uint32_t height{0U};
    std::uint32_t monitorIndex{0U};
    bool isMinimized{false};
};

/// Enumerates visible, titled, non-cloaked top-level desktop windows (excluding RemotePlay's own
/// process windows by default).
[[nodiscard]] std::vector<CapturableWindowInfo>
enumerateCapturableWindows(bool excludeCurrentProcess = true);

/// Excludes or re-includes a native window from desktop capture using
/// `SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE)` on Windows 10 2004+.
[[nodiscard]] core::Status setWindowExcludedFromCapture(core::NativeWindowHandle window,
                                                        bool exclude) noexcept;

/// Queries whether `window` currently has `WDA_EXCLUDEFROMCAPTURE` active.
[[nodiscard]] bool isWindowExcludedFromCapture(core::NativeWindowHandle window) noexcept;

/// Returns true if the OS runtime supports `Windows.Graphics.Capture` (`GraphicsCaptureSession`).
[[nodiscard]] bool isWindowsGraphicsCaptureSupported() noexcept;

/// Queries current physical client/window dimensions of `window` (returns false if closed/invalid).
[[nodiscard]] bool queryWindowCaptureSize(core::NativeWindowHandle window, std::uint32_t& outWidth,
                                          std::uint32_t& outHeight) noexcept;

/// Resolves the active `DisplayOutputInfo` for the monitor hosting `window` (or monitor 0).
[[nodiscard]] std::optional<DisplayOutputInfo>
resolveDisplayForWindow(core::NativeWindowHandle window);

} // namespace remoteplay::media
