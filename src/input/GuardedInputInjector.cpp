#include "remoteplay/input/GuardedInputInjector.hpp"

#include "remoteplay/core/Clock.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

namespace remoteplay::input {

namespace {

[[nodiscard]] bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

class Win32ForegroundWindowProvider final : public IForegroundWindowProvider {
public:
    ForegroundWindowInfo queryForegroundWindow() const noexcept override {
        ForegroundWindowInfo info{};
#ifdef _WIN32
        HWND hwnd = ::GetForegroundWindow();
        if (hwnd == nullptr) {
            return info;
        }
        info.valid = true;
        info.hwndValue = reinterpret_cast<std::uint64_t>(hwnd);
        DWORD pid = 0;
        (void)::GetWindowThreadProcessId(hwnd, &pid);
        info.processId = static_cast<std::uint32_t>(pid);

        wchar_t clsBuf[64]{};
        const int clsLen = ::GetClassNameW(hwnd, clsBuf, static_cast<int>(std::size(clsBuf)));
        if (clsLen > 0) {
            char asciiCls[64]{};
            const int n =
                ::WideCharToMultiByte(CP_UTF8, 0, clsBuf, clsLen, asciiCls,
                                      static_cast<int>(std::size(asciiCls)), nullptr, nullptr);
            if (n > 0) {
                info.setWindowClass(std::string_view(asciiCls, static_cast<std::size_t>(n)));
            }
        }

        if (pid != 0U) {
            HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (proc != nullptr) {
                wchar_t pathBuf[MAX_PATH]{};
                DWORD pathLen = static_cast<DWORD>(std::size(pathBuf));
                if (::QueryFullProcessImageNameW(proc, 0, pathBuf, &pathLen) != FALSE &&
                    pathLen > 0) {
                    const wchar_t* baseName = pathBuf;
                    for (DWORD i = pathLen; i > 0; --i) {
                        if (pathBuf[i - 1] == L'\\' || pathBuf[i - 1] == L'/') {
                            baseName = &pathBuf[i];
                            break;
                        }
                    }
                    char utf8Name[128]{};
                    const int n = ::WideCharToMultiByte(CP_UTF8, 0, baseName, -1, utf8Name,
                                                        static_cast<int>(std::size(utf8Name)),
                                                        nullptr, nullptr);
                    if (n > 1) {
                        info.setProcessImageName(
                            std::string_view(utf8Name, static_cast<std::size_t>(n - 1)));
                    }
                }
                ::CloseHandle(proc);
            }
        }
#endif
        return info;
    }
};

} // namespace

void ForegroundWindowInfo::setWindowClass(std::string_view cls) noexcept {
    const std::size_t n = std::min(cls.size(), windowClass.size());
    std::memcpy(windowClass.data(), cls.data(), n);
    windowClassLen = static_cast<std::uint8_t>(n);
}

void ForegroundWindowInfo::setProcessImageName(std::string_view img) noexcept {
    const std::size_t n = std::min(img.size(), processImageName.size());
    std::memcpy(processImageName.data(), img.data(), n);
    processImageNameLen = static_cast<std::uint8_t>(n);
}

std::unique_ptr<IForegroundWindowProvider> createPlatformForegroundWindowProvider() {
    return std::make_unique<Win32ForegroundWindowProvider>();
}

ForegroundWindowGuard::ForegroundWindowGuard(
    const ForegroundGuardConfig& config,
    std::unique_ptr<IForegroundWindowProvider> provider) noexcept
    : config_(config),
      provider_(provider ? std::move(provider) : createPlatformForegroundWindowProvider()) {
#ifdef _WIN32
    ownProcessId_ = static_cast<std::uint32_t>(::GetCurrentProcessId());
#endif
}

void ForegroundWindowGuard::setConfig(const ForegroundGuardConfig& config) {
    config_ = config;
}

ForegroundGuardConfig ForegroundWindowGuard::config() const {
    return config_;
}

bool ForegroundWindowGuard::isRemoteInputAllowed() const noexcept {
    if (!config_.enabled) {
        return true;
    }
    if (!provider_) {
        return true;
    }

    const ForegroundWindowInfo fg = provider_->queryForegroundWindow();
    if (!fg.valid) {
        return false;
    }

    if (config_.blockOwnProcessWindows && ownProcessId_ != 0U && fg.processId == ownProcessId_) {
        return false;
    }

    if (config_.blockDesktopShellWindows) {
        const auto cls = fg.windowClassView();
        if (cls == "Progman" || cls == "WorkerW" || cls == "Shell_TrayWnd" ||
            cls == "Shell_SecondaryTrayWnd") {
            return false;
        }
    }

    if (config_.targetProcessId != 0U) {
        return fg.processId == config_.targetProcessId;
    }

    if (!config_.targetProcessName.empty()) {
        return equalsIgnoreCaseAscii(fg.processImageNameView(), config_.targetProcessName);
    }

    return true;
}

GuardedInputInjector::GuardedInputInjector(std::unique_ptr<IInputInjector> inner,
                                           std::shared_ptr<security::PermissionManager> permissions,
                                           std::shared_ptr<ForegroundWindowGuard> foregroundGuard)
    : inner_(std::move(inner)), permissions_(std::move(permissions)),
      foregroundGuard_(std::move(foregroundGuard)) {
    if (permissions_) {
        permListenerId_ = permissions_->addChangeListener(
            [this](core::PermissionFlags prev, core::PermissionFlags curr, std::uint32_t) {
                const bool lostKbd =
                    prev.has(core::Permission::Keyboard) && !curr.has(core::Permission::Keyboard);
                const bool lostMouse =
                    prev.has(core::Permission::Mouse) && !curr.has(core::Permission::Mouse);
                if (lostKbd || lostMouse) {
                    releaseAllRemoteInputs();
                }
            });
    }
}

GuardedInputInjector::~GuardedInputInjector() {
    if (permissions_ && permListenerId_ != 0U) {
        permissions_->removeChangeListener(permListenerId_);
        permListenerId_ = 0U;
    }
    releaseAllRemoteInputs();
}

bool GuardedInputInjector::checkGate(core::Permission perm) noexcept {
    if (!inner_) {
        return false;
    }
    if (security::g_remoteInputKilled.load(std::memory_order_acquire)) {
        blockedByPermission_.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    if (permissions_ && !permissions_->has(perm)) {
        blockedByPermission_.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    if (foregroundGuard_ && !foregroundGuard_->isRemoteInputAllowed()) {
        blockedByForegroundGuard_.fetch_add(1U, std::memory_order_relaxed);
        if (!wasGuardBlocked_.exchange(true, std::memory_order_acq_rel)) {
            inner_->releaseAllRemoteInputs();
            guardAutoReleases_.fetch_add(1U, std::memory_order_relaxed);
        }
        return false;
    }
    wasGuardBlocked_.store(false, std::memory_order_release);
    return true;
}

void GuardedInputInjector::recordTiming(std::int64_t startUs) noexcept {
    injectedEvents_.fetch_add(1U, std::memory_order_relaxed);
    const std::int64_t endUs = core::nowUs();
    if (endUs >= startUs) {
        const double us = static_cast<double>(endUs - startUs);
        lastInjectLatencyUs_.store(us, std::memory_order_relaxed);
        double curMax = maxInjectLatencyUs_.load(std::memory_order_relaxed);
        while (us > curMax &&
               !maxInjectLatencyUs_.compare_exchange_weak(curMax, us, std::memory_order_relaxed)) {
        }
    }
}

core::Status GuardedInputInjector::keyDown(std::uint16_t scancode, bool extended) {
    const std::int64_t t0 = core::nowUs();
    if (!checkGate(core::Permission::Keyboard)) {
        return {};
    }
    auto st = inner_->keyDown(scancode, extended);
    recordTiming(t0);
    return st;
}

core::Status GuardedInputInjector::keyUp(std::uint16_t scancode, bool extended) {
    const std::int64_t t0 = core::nowUs();
    if (!checkGate(core::Permission::Keyboard)) {
        return {};
    }
    auto st = inner_->keyUp(scancode, extended);
    recordTiming(t0);
    return st;
}

core::Status GuardedInputInjector::mouseMoveRelative(std::int32_t dx, std::int32_t dy) {
    const std::int64_t t0 = core::nowUs();
    if (!checkGate(core::Permission::Mouse)) {
        return {};
    }
    auto st = inner_->mouseMoveRelative(dx, dy);
    recordTiming(t0);
    return st;
}

core::Status GuardedInputInjector::mouseMoveAbsolute(std::uint16_t normalizedX,
                                                     std::uint16_t normalizedY,
                                                     std::uint32_t monitorIndex) {
    const std::int64_t t0 = core::nowUs();
    if (!checkGate(core::Permission::Mouse)) {
        return {};
    }
    auto st = inner_->mouseMoveAbsolute(normalizedX, normalizedY, monitorIndex);
    recordTiming(t0);
    return st;
}

core::Status GuardedInputInjector::mouseButton(MouseButton button, bool pressed) {
    const std::int64_t t0 = core::nowUs();
    if (!checkGate(core::Permission::Mouse)) {
        return {};
    }
    auto st = inner_->mouseButton(button, pressed);
    recordTiming(t0);
    return st;
}

core::Status GuardedInputInjector::mouseWheel(std::int16_t deltaX, std::int16_t deltaY) {
    const std::int64_t t0 = core::nowUs();
    if (!checkGate(core::Permission::Mouse)) {
        return {};
    }
    auto st = inner_->mouseWheel(deltaX, deltaY);
    recordTiming(t0);
    return st;
}

void GuardedInputInjector::releaseAllRemoteInputs() noexcept {
    if (inner_) {
        inner_->releaseAllRemoteInputs();
    }
}

GuardedInjectorStats GuardedInputInjector::stats() const noexcept {
    return GuardedInjectorStats{
        .injectedEvents = injectedEvents_.load(std::memory_order_relaxed),
        .blockedByPermission = blockedByPermission_.load(std::memory_order_relaxed),
        .blockedByForegroundGuard = blockedByForegroundGuard_.load(std::memory_order_relaxed),
        .guardAutoReleases = guardAutoReleases_.load(std::memory_order_relaxed),
        .lastInjectLatencyUs = lastInjectLatencyUs_.load(std::memory_order_relaxed),
        .maxInjectLatencyUs = maxInjectLatencyUs_.load(std::memory_order_relaxed),
    };
}

} // namespace remoteplay::input
