#include "remoteplay/media/CaptureTargets.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

// clang-format off
#include <windows.h>
#include <dwmapi.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <windows.graphics.capture.h>
#include <winstring.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

#ifndef WDA_EXCLUDEFROMCAPTURE
constexpr DWORD kWdaExcludeFromCapture = 0x00000011UL;
#else
constexpr DWORD kWdaExcludeFromCapture = WDA_EXCLUDEFROMCAPTURE;
#endif

[[nodiscard]] std::string wideToUtf8(const wchar_t* wide, int len = -1) {
    if (wide == nullptr || (len == 0) || (len < 0 && *wide == L'\0')) {
        return {};
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide, len, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    const std::size_t outLen = (len < 0) ? static_cast<std::size_t>(std::max(0, needed - 1))
                                         : static_cast<std::size_t>(needed);
    std::string out(outLen, '\0');
    if (outLen > 0U) {
        (void)::WideCharToMultiByte(CP_UTF8, 0, wide, len, out.data(), needed, nullptr, nullptr);
    }
    return out;
}

[[nodiscard]] std::string queryProcessBaseName(DWORD pid) {
    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc == nullptr) {
        return {};
    }
    wchar_t pathBuf[MAX_PATH * 2]{};
    DWORD len = static_cast<DWORD>(std::size(pathBuf));
    std::string name;
    if (::QueryFullProcessImageNameW(proc, 0U, pathBuf, &len) != FALSE && len > 0U) {
        const std::wstring_view full(pathBuf, len);
        const std::size_t slash = full.find_last_of(L"\\/");
        const std::wstring_view base =
            (slash == std::wstring_view::npos) ? full : full.substr(slash + 1U);
        name = wideToUtf8(base.data(), static_cast<int>(base.size()));
    }
    ::CloseHandle(proc);
    return name;
}

[[nodiscard]] std::uint32_t findMonitorIndexForHmonitor(HMONITOR targetMon,
                                                        const std::vector<DisplayOutputInfo>& all) {
    if (targetMon == nullptr || all.empty()) {
        return 0U;
    }
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (::GetMonitorInfoW(targetMon, &mi) == FALSE) {
        return 0U;
    }
    const std::string devName = wideToUtf8(mi.szDevice);
    for (const auto& d : all) {
        if (d.monitorName == devName) {
            return d.monitorIndex;
        }
    }
    return 0U;
}

struct EnumWindowsContext {
    std::vector<CapturableWindowInfo>* results{nullptr};
    const std::vector<DisplayOutputInfo>* displays{nullptr};
    DWORD selfPid{0U};
    bool excludeSelf{true};
};

BOOL CALLBACK enumWindowsProc(HWND hwnd, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumWindowsContext*>(lParam);
    if (ctx == nullptr || ctx->results == nullptr) {
        return FALSE;
    }
    if (::IsWindowVisible(hwnd) == FALSE) {
        return TRUE;
    }
    if (::GetAncestor(hwnd, GA_ROOT) != hwnd) {
        return TRUE;
    }

    const LONG_PTR exStyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exStyle & WS_EX_TOOLWINDOW) != 0) {
        return TRUE;
    }

    // Skip DWM-cloaked UWP/virtual-desktop background windows
    DWORD cloaked = 0U;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0U) {
        return TRUE;
    }

    const int titleLen = ::GetWindowTextLengthW(hwnd);
    if (titleLen <= 0) {
        return TRUE;
    }

    DWORD pid = 0U;
    (void)::GetWindowThreadProcessId(hwnd, &pid);
    if (ctx->excludeSelf && pid == ctx->selfPid) {
        return TRUE;
    }

    std::wstring titleW(static_cast<std::size_t>(titleLen) + 1U, L'\0');
    const int copied = ::GetWindowTextW(hwnd, titleW.data(), titleLen + 1);
    if (copied <= 0) {
        return TRUE;
    }

    RECT rc{};
    if (::GetWindowRect(hwnd, &rc) == FALSE) {
        return TRUE;
    }
    const std::int32_t w = rc.right - rc.left;
    const std::int32_t h = rc.bottom - rc.top;
    const bool minimized = (::IsIconic(hwnd) != FALSE);
    if (!minimized && (w < 32 || h < 32)) {
        return TRUE;
    }

    CapturableWindowInfo info{};
    info.handle.ptr = hwnd;
    info.handle.backend = core::WindowBackend::Win32Hwnd;
    info.processId = static_cast<std::uint32_t>(pid);
    info.title = wideToUtf8(titleW.data(), copied);
    info.processName = queryProcessBaseName(pid);
    info.width = static_cast<std::uint32_t>(std::max<std::int32_t>(0, w));
    info.height = static_cast<std::uint32_t>(std::max<std::int32_t>(0, h));
    info.isMinimized = minimized;
    if (ctx->displays != nullptr) {
        const HMONITOR hmon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        info.monitorIndex = findMonitorIndexForHmonitor(hmon, *ctx->displays);
    }

    ctx->results->push_back(std::move(info));
    return TRUE;
}

} // namespace

std::vector<CapturableWindowInfo> enumerateCapturableWindows(bool excludeCurrentProcess) {
    std::vector<CapturableWindowInfo> windows;
    std::vector<DisplayOutputInfo> displays;
    if (auto ctx = createPlatformGpuContext()) {
        if (auto dispRes = ctx->enumerateDisplays(); dispRes.has_value()) {
            displays = std::move(*dispRes);
        }
    }

    EnumWindowsContext enumCtx{};
    enumCtx.results = &windows;
    enumCtx.displays = &displays;
    enumCtx.selfPid = ::GetCurrentProcessId();
    enumCtx.excludeSelf = excludeCurrentProcess;

    (void)::EnumWindows(&enumWindowsProc, reinterpret_cast<LPARAM>(&enumCtx));
    return windows;
}

core::Status setWindowExcludedFromCapture(core::NativeWindowHandle window, bool exclude) noexcept {
    if (!window.valid()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "setWindowExcludedFromCapture requires a valid HWND");
    }
    auto* hwnd = static_cast<HWND>(window.ptr);
    if (::IsWindow(hwnd) == FALSE) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Target HWND is no longer a valid window");
    }
    const DWORD affinity = exclude ? kWdaExcludeFromCapture : WDA_NONE;
    if (::SetWindowDisplayAffinity(hwnd, affinity) == FALSE) {
        return core::makeError(core::ErrorCode::Unsupported,
                               "SetWindowDisplayAffinity failed (Win32 error " +
                                   std::to_string(::GetLastError()) + ")");
    }
    return {};
}

bool isWindowExcludedFromCapture(core::NativeWindowHandle window) noexcept {
    if (!window.valid()) {
        return false;
    }
    auto* hwnd = static_cast<HWND>(window.ptr);
    DWORD affinity = WDA_NONE;
    if (::GetWindowDisplayAffinity(hwnd, &affinity) == FALSE) {
        return false;
    }
    return affinity == kWdaExcludeFromCapture;
}

bool isWindowsGraphicsCaptureSupported() noexcept {
    static std::once_flag roOnce;
    std::call_once(roOnce, []() noexcept { (void)::RoInitialize(RO_INIT_MULTITHREADED); });

    bool supported = false;
    HSTRING className = nullptr;
    const wchar_t kClassName[] = L"Windows.Graphics.Capture.GraphicsCaptureSession";
    if (SUCCEEDED(::WindowsCreateString(kClassName, static_cast<UINT32>(std::size(kClassName) - 1U),
                                        &className))) {
        ComPtr<ABI::Windows::Graphics::Capture::IGraphicsCaptureSessionStatics> statics;
        if (SUCCEEDED(::RoGetActivationFactory(className, IID_PPV_ARGS(&statics))) && statics) {
            boolean isSup = 0;
            if (SUCCEEDED(statics->IsSupported(&isSup))) {
                supported = (isSup != 0);
            }
        }
        (void)::WindowsDeleteString(className);
    }
    return supported;
}

bool queryWindowCaptureSize(core::NativeWindowHandle window, std::uint32_t& outWidth,
                            std::uint32_t& outHeight) noexcept {
    outWidth = 0U;
    outHeight = 0U;
    if (!window.valid()) {
        return false;
    }
    auto* hwnd = static_cast<HWND>(window.ptr);
    if (::IsWindow(hwnd) == FALSE) {
        return false;
    }
    RECT rc{};
    if (::GetClientRect(hwnd, &rc) == FALSE) {
        return false;
    }
    if (rc.right <= rc.left || rc.bottom <= rc.top) {
        if (::GetWindowRect(hwnd, &rc) == FALSE || rc.right <= rc.left || rc.bottom <= rc.top) {
            return false;
        }
    }
    outWidth = static_cast<std::uint32_t>(rc.right - rc.left);
    outHeight = static_cast<std::uint32_t>(rc.bottom - rc.top);
    return outWidth > 0U && outHeight > 0U;
}

std::optional<DisplayOutputInfo> resolveDisplayForWindow(core::NativeWindowHandle window) {
    auto ctx = createPlatformGpuContext();
    if (!ctx) {
        return std::nullopt;
    }
    auto dispRes = ctx->enumerateDisplays();
    if (!dispRes.has_value() || dispRes->empty()) {
        return std::nullopt;
    }
    if (!window.valid()) {
        return (*dispRes)[0];
    }
    const HMONITOR hmon =
        ::MonitorFromWindow(static_cast<HWND>(window.ptr), MONITOR_DEFAULTTONEAREST);
    const std::uint32_t monIdx = findMonitorIndexForHmonitor(hmon, *dispRes);
    for (const auto& d : *dispRes) {
        if (d.monitorIndex == monIdx) {
            return d;
        }
    }
    return (*dispRes)[0];
}

} // namespace remoteplay::media
