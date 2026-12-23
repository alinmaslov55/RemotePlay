#include "remoteplay/input/GlobalHotkeyMonitor.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/ThreadUtils.hpp"
#include "remoteplay/security/PermissionManager.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <windows.h>

namespace remoteplay::input {

namespace {

constexpr int kKillSwitchHotkeyId = 0x5250;

[[nodiscard]] std::string toUpperTrimmed(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
        sv.remove_prefix(1U);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
        sv.remove_suffix(1U);
    }
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

[[nodiscard]] std::uint32_t parseVirtualKeyToken(std::string_view tok) noexcept {
    if (tok == "PAUSE" || tok == "BREAK") {
        return VK_PAUSE;
    }
    if (tok == "ESC" || tok == "ESCAPE") {
        return VK_ESCAPE;
    }
    if (tok == "SPACE") {
        return VK_SPACE;
    }
    if (tok == "ENTER" || tok == "RETURN") {
        return VK_RETURN;
    }
    if (tok == "TAB") {
        return VK_TAB;
    }
    if (tok == "BACKSPACE") {
        return VK_BACK;
    }
    if (tok == "DEL" || tok == "DELETE") {
        return VK_DELETE;
    }
    if (tok == "INS" || tok == "INSERT") {
        return VK_INSERT;
    }
    if (tok == "HOME") {
        return VK_HOME;
    }
    if (tok == "END") {
        return VK_END;
    }
    if (tok == "PGUP" || tok == "PAGEUP") {
        return VK_PRIOR;
    }
    if (tok == "PGDN" || tok == "PAGEDOWN") {
        return VK_NEXT;
    }
    if (tok == "SCROLLLOCK") {
        return VK_SCROLL;
    }
    if (tok == "PRINTSCREEN" || tok == "PRTSC") {
        return VK_SNAPSHOT;
    }
    if (tok.size() == 1U) {
        const char ch = tok[0];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) {
            return static_cast<std::uint32_t>(static_cast<unsigned char>(ch));
        }
    }
    if (tok.size() >= 2U && tok.size() <= 3U && tok[0] == 'F') {
        int num = 0;
        for (std::size_t i = 1U; i < tok.size(); ++i) {
            if (tok[i] < '0' || tok[i] > '9') {
                return 0U;
            }
            num = (num * 10) + (tok[i] - '0');
        }
        if (num >= 1 && num <= 24) {
            return static_cast<std::uint32_t>(VK_F1 + (num - 1));
        }
    }
    return 0U;
}

} // namespace

std::optional<GlobalHotkeySpec> parseGlobalHotkeyChord(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }

    GlobalHotkeySpec spec{};
    std::size_t start = 0U;
    while (start <= text.size()) {
        std::size_t plus = text.find('+', start);
        if (plus == std::string_view::npos) {
            plus = text.size();
        }
        const std::string tok = toUpperTrimmed(text.substr(start, plus - start));
        if (!tok.empty()) {
            if (tok == "CTRL" || tok == "CONTROL") {
                spec.winModifiers |= kHotkeyModCtrl;
            } else if (tok == "ALT") {
                spec.winModifiers |= kHotkeyModAlt;
            } else if (tok == "SHIFT") {
                spec.winModifiers |= kHotkeyModShift;
            } else if (tok == "WIN" || tok == "SUPER" || tok == "CMD" || tok == "META") {
                spec.winModifiers |= kHotkeyModWin;
            } else {
                if (spec.virtualKey != 0U) {
                    return std::nullopt;
                }
                spec.virtualKey = parseVirtualKeyToken(tok);
                if (spec.virtualKey == 0U) {
                    return std::nullopt;
                }
            }
        }
        if (plus == text.size()) {
            break;
        }
        start = plus + 1U;
    }

    if (!spec.valid() || spec.winModifiers == 0U) {
        return std::nullopt;
    }
    return spec;
}

struct GlobalHotkeyMonitor::Impl {
    GlobalHotkeySpec spec{};
    KillCallback callback{};

    std::jthread worker{};
    std::mutex startMutex{};
    std::condition_variable startCv{};
    bool startupFinished{false};
    core::Status startupStatus{};

    std::atomic<HWND> hwnd{nullptr};
    std::atomic<bool> running{false};
    std::atomic<bool> stopping{false};
    std::atomic<std::uint64_t> triggerCount{0U};
    std::atomic<double> lastDispatchLatencyUs{0.0};
    std::atomic<std::int64_t> lastFireUs{0};

    // Live raw-keyboard modifier state (for FSE games bypassing WM_HOTKEY)
    bool rawCtrlDown{false};
    bool rawAltDown{false};
    bool rawShiftDown{false};
    bool rawWinDown{false};
    bool targetKeyHeld{false};

    void fireKillSwitch(std::int64_t triggerStartUs) noexcept {
        const std::int64_t prevFire = lastFireUs.load(std::memory_order_acquire);
        if (prevFire != 0 && (triggerStartUs - prevFire) < 50'000LL) {
            return; // Debounce duplicate WM_HOTKEY + WM_INPUT delivery on same press
        }
        lastFireUs.store(triggerStartUs, std::memory_order_release);

        // 1. Wait-free atomic cutoff halts all Host input injection immediately (< 1 us)
        security::g_remoteInputKilled.store(true, std::memory_order_release);
        triggerCount.fetch_add(1U, std::memory_order_relaxed);

        // 2. Invoke Host release callback synchronously on this high-priority thread
        if (callback) {
            callback(triggerStartUs);
        }

        const std::int64_t doneUs = core::nowUs();
        if (doneUs >= triggerStartUs) {
            lastDispatchLatencyUs.store(static_cast<double>(doneUs - triggerStartUs),
                                        std::memory_order_relaxed);
        }
    }

    void processRawKeyboard(HRAWINPUT rawHandle) noexcept {
        RAWINPUTHEADER hdr{};
        UINT size = sizeof(RAWINPUT);
        std::array<std::byte, 64> rawBuf{};
        size = static_cast<UINT>(rawBuf.size());
        if (::GetRawInputData(rawHandle, RID_INPUT, rawBuf.data(), &size, sizeof(hdr)) ==
            static_cast<UINT>(-1)) {
            return;
        }
        const auto* raw = reinterpret_cast<const RAWINPUT*>(rawBuf.data());
        if (raw->header.dwType != RIM_TYPEKEYBOARD) {
            return;
        }

        const USHORT vkey = raw->data.keyboard.VKey;
        const bool isBreak = (raw->data.keyboard.Flags & RI_KEY_BREAK) != 0;
        const bool isDown = !isBreak;

        if (vkey == VK_CONTROL || vkey == VK_LCONTROL || vkey == VK_RCONTROL) {
            rawCtrlDown = isDown;
        } else if (vkey == VK_MENU || vkey == VK_LMENU || vkey == VK_RMENU) {
            rawAltDown = isDown;
        } else if (vkey == VK_SHIFT || vkey == VK_LSHIFT || vkey == VK_RSHIFT) {
            rawShiftDown = isDown;
        } else if (vkey == VK_LWIN || vkey == VK_RWIN) {
            rawWinDown = isDown;
        }

        if (vkey == spec.virtualKey) {
            if (!isDown) {
                targetKeyHeld = false;
                return;
            }
            if (targetKeyHeld) {
                return;
            }
            targetKeyHeld = true;

            const bool ctrlNow = rawCtrlDown || ((::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
            const bool altNow = rawAltDown || ((::GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
            const bool shiftNow = rawShiftDown || ((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
            const bool winNow = rawWinDown || ((::GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) ||
                                ((::GetAsyncKeyState(VK_RWIN) & 0x8000) != 0);
            const std::uint32_t currentMods =
                (altNow ? kHotkeyModAlt : 0U) | (ctrlNow ? kHotkeyModCtrl : 0U) |
                (shiftNow ? kHotkeyModShift : 0U) | (winNow ? kHotkeyModWin : 0U);
            if ((currentMods & spec.winModifiers) == spec.winModifiers) {
                fireKillSwitch(core::nowUs());
            }
        }
    }

    static LRESULT CALLBACK wndProc(HWND wnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            ::SetWindowLongPtrW(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return ::DefWindowProcW(wnd, msg, wParam, lParam);
        }

        auto* self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(wnd, GWLP_USERDATA));
        if (self != nullptr && !self->stopping.load(std::memory_order_acquire)) {
            if (msg == WM_HOTKEY && static_cast<int>(wParam) == kKillSwitchHotkeyId) {
                self->fireKillSwitch(core::nowUs());
                return 0;
            }
            if (msg == WM_INPUT) {
                self->processRawKeyboard(reinterpret_cast<HRAWINPUT>(lParam));
                return 0;
            }
            if (msg == WM_CLOSE) {
                ::DestroyWindow(wnd);
                return 0;
            }
        }
        if (msg == WM_DESTROY) {
            ::PostQuitMessage(0);
            return 0;
        }
        return ::DefWindowProcW(wnd, msg, wParam, lParam);
    }

    void runLoop() {
        core::ScopedThreadPriority priorityGuard(core::ThreadRole::Input, "RP-KillSwitchHotkey");
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        static std::atomic<std::uint32_t> s_classSeq{1U};
        const HINSTANCE hInst = ::GetModuleHandleW(nullptr);
        const std::wstring clsName =
            L"RemotePlayGlobalHotkey_" +
            std::to_wstring(s_classSeq.fetch_add(1U, std::memory_order_relaxed));

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &Impl::wndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = clsName.c_str();
        if (::RegisterClassExW(&wc) == 0) {
            {
                std::lock_guard<std::mutex> lock(startMutex);
                startupStatus = core::makeError(core::ErrorCode::InternalError,
                                                "RegisterClassExW failed for GlobalHotkeyMonitor");
                startupFinished = true;
            }
            startCv.notify_all();
            return;
        }

        HWND wnd = ::CreateWindowExW(0, clsName.c_str(), L"RemotePlayKillHotkey", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, nullptr, hInst, this);
        if (wnd == nullptr) {
            (void)::UnregisterClassW(clsName.c_str(), hInst);
            {
                std::lock_guard<std::mutex> lock(startMutex);
                startupStatus = core::makeError(core::ErrorCode::InternalError,
                                                "CreateWindowExW failed for GlobalHotkeyMonitor");
                startupFinished = true;
            }
            startCv.notify_all();
            return;
        }

        const bool regHotkeyOk =
            (::RegisterHotKey(wnd, kKillSwitchHotkeyId,
                              static_cast<UINT>(spec.winModifiers | MOD_NOREPEAT),
                              static_cast<UINT>(spec.virtualKey)) != FALSE);

        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
        rid.usUsage = 0x06;     // HID_USAGE_GENERIC_KEYBOARD
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = wnd;
        const bool regRawOk = (::RegisterRawInputDevices(&rid, 1, sizeof(rid)) != FALSE);

        hwnd.store(wnd, std::memory_order_release);
        running.store(true, std::memory_order_release);

        {
            std::lock_guard<std::mutex> lock(startMutex);
            startupStatus = {};
            startupFinished = true;
        }
        startCv.notify_all();

        RP_LOG_INFO(core::LogCategory::Security,
                    "GlobalHotkeyMonitor active (vk=0x{:X}, mods=0x{:X}, hotkey={}, rawSink={})",
                    spec.virtualKey, spec.winModifiers, regHotkeyOk, regRawOk);

        MSG msg{};
        while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }

        (void)::UnregisterHotKey(wnd, kKillSwitchHotkeyId);
        rid.dwFlags = RIDEV_REMOVE;
        rid.hwndTarget = nullptr;
        (void)::RegisterRawInputDevices(&rid, 1, sizeof(rid));

        hwnd.store(nullptr, std::memory_order_release);
        running.store(false, std::memory_order_release);
        (void)::UnregisterClassW(clsName.c_str(), hInst);
    }
};

GlobalHotkeyMonitor::GlobalHotkeyMonitor() : impl_(std::make_unique<Impl>()) {}

GlobalHotkeyMonitor::~GlobalHotkeyMonitor() {
    stop();
}

core::Status GlobalHotkeyMonitor::start(std::string_view chordText, KillCallback onTrigger) {
    stop();

    auto parsed = parseGlobalHotkeyChord(chordText);
    if (!parsed.has_value()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Invalid global kill-switch hotkey chord: '" +
                                   std::string(chordText) + "'");
    }

    impl_->spec = *parsed;
    impl_->callback = std::move(onTrigger);
    impl_->stopping.store(false, std::memory_order_release);
    impl_->startupFinished = false;
    impl_->startupStatus = {};
    impl_->lastFireUs.store(0, std::memory_order_release);
    impl_->rawCtrlDown = false;
    impl_->rawAltDown = false;
    impl_->rawShiftDown = false;
    impl_->rawWinDown = false;
    impl_->targetKeyHeld = false;

    impl_->worker = std::jthread([this]() { impl_->runLoop(); });

    {
        std::unique_lock<std::mutex> lock(impl_->startMutex);
        impl_->startCv.wait(lock, [this]() { return impl_->startupFinished; });
        if (!impl_->startupStatus.has_value()) {
            lock.unlock();
            stop();
            return impl_->startupStatus;
        }
    }
    return {};
}

void GlobalHotkeyMonitor::stop() noexcept {
    if (!impl_) {
        return;
    }
    impl_->stopping.store(true, std::memory_order_release);
    if (HWND wnd = impl_->hwnd.load(std::memory_order_acquire); wnd != nullptr) {
        (void)::PostMessageW(wnd, WM_CLOSE, 0, 0);
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
}

bool GlobalHotkeyMonitor::isRunning() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

GlobalHotkeySpec GlobalHotkeyMonitor::activeSpec() const noexcept {
    return impl_ ? impl_->spec : GlobalHotkeySpec{};
}

std::uint64_t GlobalHotkeyMonitor::triggerCount() const noexcept {
    return impl_ ? impl_->triggerCount.load(std::memory_order_relaxed) : 0U;
}

double GlobalHotkeyMonitor::lastDispatchLatencyUs() const noexcept {
    return impl_ ? impl_->lastDispatchLatencyUs.load(std::memory_order_relaxed) : 0.0;
}

void GlobalHotkeyMonitor::simulateHardwareKeyForTesting(std::uint32_t winModifiers,
                                                        std::uint32_t virtualKey) noexcept {
    if (!impl_ || !impl_->spec.valid()) {
        return;
    }
    const std::int64_t t0 = core::nowUs();
    if (virtualKey == impl_->spec.virtualKey &&
        (winModifiers & impl_->spec.winModifiers) == impl_->spec.winModifiers) {
        impl_->fireKillSwitch(t0);
    }
}

} // namespace remoteplay::input
