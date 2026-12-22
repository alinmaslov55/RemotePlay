#include "remoteplay/core/Logging.hpp"
#include "remoteplay/ui/SystemTray.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <string>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {

namespace {

#ifdef _WIN32

constexpr UINT kTrayCallbackMsg = WM_APP + 101U;
constexpr UINT kTrayIconId = 0x5250U;

constexpr UINT_PTR kMenuShow = 1001U;
constexpr UINT_PTR kMenuHide = 1002U;
constexpr UINT_PTR kMenuHost = 1003U;
constexpr UINT_PTR kMenuGuest = 1004U;
constexpr UINT_PTR kMenuIdle = 1005U;
constexpr UINT_PTR kMenuKillSwitch = 1006U;
constexpr UINT_PTR kMenuExit = 1007U;
constexpr UINT_PTR kMenuTerminateAll = 1008U;

std::atomic<std::uint32_t> g_trayWindowSeq{1U};

[[nodiscard]] std::wstring utf8ToWide(std::string_view s) {
    if (s.empty()) {
        return {};
    }
    const int needed =
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

[[nodiscard]] std::string defaultTooltipFor(session::AppMode mode, protocol::SessionState state) {
    std::string modeStr = "Idle";
    if (mode == session::AppMode::Host) {
        modeStr = "Host Mode";
    } else if (mode == session::AppMode::Guest) {
        modeStr = "Guest Mode";
    }
    return "RemotePlay - " + modeStr + " (" + std::string(protocol::sessionStateName(state)) + ")";
}

class WindowsSystemTray final : public ISystemTray {
public:
    WindowsSystemTray() = default;
    ~WindowsSystemTray() override {
        shutdown();
    }

    core::Status initialize(ActionCallback onAction, std::string_view initialTooltip) override {
        shutdown();

        onAction_ = std::move(onAction);
        hInstance_ = GetModuleHandleW(nullptr);
        className_ = L"RemotePlayTrayMsgWnd_" +
                     std::to_wstring(g_trayWindowSeq.fetch_add(1U, std::memory_order_relaxed));

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &WindowsSystemTray::wndProc;
        wc.hInstance = hInstance_;
        wc.lpszClassName = className_.c_str();
        if (RegisterClassExW(&wc) == 0) {
            return core::makeError(core::ErrorCode::InternalError,
                                   "RegisterClassExW failed for WindowsSystemTray");
        }
        classRegistered_ = true;

        hwnd_ = CreateWindowExW(0, className_.c_str(), L"RemotePlayTray", 0, 0, 0, 0, 0,
                                HWND_MESSAGE, nullptr, hInstance_, this);
        if (hwnd_ == nullptr) {
            shutdown();
            return core::makeError(core::ErrorCode::InternalError,
                                   "CreateWindowExW(HWND_MESSAGE) failed for WindowsSystemTray");
        }

        hIcon_ = LoadIconW(nullptr, IDI_SHIELD);
        if (hIcon_ == nullptr) {
            hIcon_ = LoadIconW(nullptr, IDI_APPLICATION);
        }

        std::memset(&nid_, 0, sizeof(nid_));
        nid_.cbSize = sizeof(nid_);
        nid_.hWnd = hwnd_;
        nid_.uID = kTrayIconId;
        nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid_.uCallbackMessage = kTrayCallbackMsg;
        nid_.hIcon = hIcon_;

        const std::wstring tip =
            utf8ToWide(initialTooltip.empty()
                           ? defaultTooltipFor(session::AppMode::Idle, protocol::SessionState::Idle)
                           : initialTooltip);
        copyTip(tip);

        if (!Shell_NotifyIconW(NIM_ADD, &nid_)) {
            shutdown();
            return core::makeError(core::ErrorCode::InternalError,
                                   "Shell_NotifyIconW(NIM_ADD) failed");
        }
        iconAdded_ = true;

        nid_.uVersion = NOTIFYICON_VERSION_4;
        (void)Shell_NotifyIconW(NIM_SETVERSION, &nid_);

        RP_LOG_INFO(core::LogCategory::Ui,
                    "Windows System Tray icon registered (Shell_NotifyIconW)");
        return {};
    }

    void updateStatus(session::AppMode mode, protocol::SessionState sessionState,
                      std::string_view tooltipOverride) noexcept override {
        currentMode_ = mode;
        currentState_ = sessionState;
        if (!iconAdded_) {
            return;
        }

        const std::string tipUtf8 = tooltipOverride.empty() ? defaultTooltipFor(mode, sessionState)
                                                            : std::string(tooltipOverride);
        if (tipUtf8 == lastTooltip_) {
            return;
        }
        lastTooltip_ = tipUtf8;

        const std::wstring tipW = utf8ToWide(tipUtf8);
        copyTip(tipW);
        nid_.uFlags = NIF_TIP | NIF_SHOWTIP;
        (void)Shell_NotifyIconW(NIM_MODIFY, &nid_);
    }

    void showToastNotification(std::string_view title, std::string_view message,
                               bool warning) noexcept override {
        if (!iconAdded_ || hwnd_ == nullptr) {
            return;
        }
        std::memset(nid_.szInfoTitle, 0, sizeof(nid_.szInfoTitle));
        std::memset(nid_.szInfo, 0, sizeof(nid_.szInfo));
        const std::wstring titleW = utf8ToWide(title);
        const std::wstring msgW = utf8ToWide(message);
        const std::size_t maxTitle = (sizeof(nid_.szInfoTitle) / sizeof(nid_.szInfoTitle[0])) - 1U;
        const std::size_t maxMsg = (sizeof(nid_.szInfo) / sizeof(nid_.szInfo[0])) - 1U;
        const std::size_t copyTitle = (std::min)(titleW.size(), maxTitle);
        const std::size_t copyMsg = (std::min)(msgW.size(), maxMsg);
        if (copyTitle > 0U) {
            std::wmemcpy(nid_.szInfoTitle, titleW.data(), copyTitle);
        }
        if (copyMsg > 0U) {
            std::wmemcpy(nid_.szInfo, msgW.data(), copyMsg);
        }
        nid_.uFlags = NIF_INFO;
        nid_.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
        (void)Shell_NotifyIconW(NIM_MODIFY, &nid_);
    }

    void pumpEvents() noexcept override {
        if (hwnd_ == nullptr) {
            return;
        }
        MSG msg{};
        while (PeekMessageW(&msg, hwnd_, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    void shutdown() noexcept override {
        if (iconAdded_) {
            (void)Shell_NotifyIconW(NIM_DELETE, &nid_);
            iconAdded_ = false;
        }
        if (hwnd_ != nullptr) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
        if (classRegistered_) {
            UnregisterClassW(className_.c_str(), hInstance_);
            classRegistered_ = false;
        }
        hIcon_ = nullptr;
        onAction_ = nullptr;
        lastTooltip_.clear();
    }

    [[nodiscard]] bool isActive() const noexcept override {
        return iconAdded_;
    }

private:
    void copyTip(const std::wstring& tip) noexcept {
        constexpr std::size_t kMaxChars = (sizeof(nid_.szTip) / sizeof(nid_.szTip[0])) - 1U;
        const std::size_t n = std::min(tip.size(), kMaxChars);
        std::wmemset(nid_.szTip, L'\0', kMaxChars + 1U);
        if (n > 0U) {
            std::wmemcpy(nid_.szTip, tip.data(), n);
        }
    }

    void emit(TrayAction action) noexcept {
        if (onAction_) {
            onAction_(action);
        }
    }

    void showContextMenu() {
        HMENU menu = CreatePopupMenu();
        if (menu == nullptr) {
            return;
        }

        AppendMenuW(menu, MF_STRING, kMenuShow, L"Show / Restore RemotePlay");
        SetMenuDefaultItem(menu, static_cast<UINT>(kMenuShow), FALSE);
        AppendMenuW(menu, MF_STRING, kMenuHide, L"Hide to System Tray");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(
            menu, MF_STRING | (currentMode_ == session::AppMode::Host ? MF_CHECKED : MF_UNCHECKED),
            kMenuHost, L"Host Mode (Stream This PC)");
        AppendMenuW(
            menu, MF_STRING | (currentMode_ == session::AppMode::Guest ? MF_CHECKED : MF_UNCHECKED),
            kMenuGuest, L"Guest Mode (Connect to Host)");
        AppendMenuW(
            menu, MF_STRING | (currentMode_ == session::AppMode::Idle ? MF_CHECKED : MF_UNCHECKED),
            kMenuIdle, L"Idle");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(menu, MF_STRING, kMenuKillSwitch,
                    currentMode_ == session::AppMode::Host
                        ? L"Emergency Kill Remote Input (Stop Input Now)"
                        : L"Disconnect Active Session");
        if (currentMode_ == session::AppMode::Host) {
            AppendMenuW(menu, MF_STRING, kMenuTerminateAll,
                        L"Terminate All Sessions (Stop Hosting)");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit RemotePlay");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd_);

        const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(
            menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd_, nullptr));
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        DestroyMenu(menu);

        switch (cmd) {
        case kMenuShow:
            emit(TrayAction::ShowOrRestore);
            break;
        case kMenuHide:
            emit(TrayAction::HideToTray);
            break;
        case kMenuHost:
            emit(TrayAction::SwitchToHost);
            break;
        case kMenuGuest:
            emit(TrayAction::SwitchToGuest);
            break;
        case kMenuIdle:
            emit(TrayAction::SwitchToIdle);
            break;
        case kMenuKillSwitch:
            emit(TrayAction::EmergencyKillSwitchOrDisconnect);
            break;
        case kMenuTerminateAll:
            emit(TrayAction::TerminateAllSessions);
            break;
        case kMenuExit:
            emit(TrayAction::ExitApplication);
            break;
        default:
            break;
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        auto* self = reinterpret_cast<WindowsSystemTray*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self != nullptr && msg == kTrayCallbackMsg) {
            const UINT eventId = LOWORD(lParam);
            if (eventId == WM_RBUTTONUP || eventId == WM_CONTEXTMENU) {
                self->showContextMenu();
                return 0;
            }
            if (eventId == WM_LBUTTONDBLCLK || eventId == NIN_SELECT) {
                self->emit(TrayAction::ShowOrRestore);
                return 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    HINSTANCE hInstance_{nullptr};
    HWND hwnd_{nullptr};
    HICON hIcon_{nullptr};
    std::wstring className_{};
    NOTIFYICONDATAW nid_{};
    bool classRegistered_{false};
    bool iconAdded_{false};
    session::AppMode currentMode_{session::AppMode::Idle};
    protocol::SessionState currentState_{protocol::SessionState::Idle};
    std::string lastTooltip_{};
    ActionCallback onAction_{};
};

#endif

} // namespace

std::unique_ptr<ISystemTray> createPlatformSystemTray() {
#ifdef _WIN32
    return std::make_unique<WindowsSystemTray>();
#else
    return nullptr;
#endif
}

} // namespace remoteplay::ui
