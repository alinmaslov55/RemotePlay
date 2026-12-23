#include "remoteplay/input/WindowsInputInjector.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/input/PipeSecurity.hpp"
#include "remoteplay/protocol/ElevationPipeProtocol.hpp"
#include "remoteplay/security/PermissionManager.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <vector>
#include <windows.h>

namespace remoteplay::input {

namespace {

struct MonitorRectCache {
    LONG left{0};
    LONG top{0};
    LONG width{1920};
    LONG height{1080};
};

struct EnumCtx {
    std::uint32_t targetIdx{0U};
    std::uint32_t curIdx{0U};
    bool found{false};
    MonitorRectCache rect{};
};

BOOL CALLBACK monitorEnumProc(HMONITOR, HDC, LPRECT lprcMonitor, LPARAM dwData) noexcept {
    auto* ctx = reinterpret_cast<EnumCtx*>(dwData);
    if (ctx == nullptr || lprcMonitor == nullptr) {
        return FALSE;
    }
    if (ctx->curIdx == ctx->targetIdx) {
        ctx->rect.left = lprcMonitor->left;
        ctx->rect.top = lprcMonitor->top;
        ctx->rect.width = std::max<LONG>(1, lprcMonitor->right - lprcMonitor->left);
        ctx->rect.height = std::max<LONG>(1, lprcMonitor->bottom - lprcMonitor->top);
        ctx->found = true;
        return FALSE;
    }
    ++ctx->curIdx;
    return TRUE;
}

[[nodiscard]] MonitorRectCache queryMonitorRect(std::uint32_t monitorIndex) noexcept {
    EnumCtx ctx{};
    ctx.targetIdx = monitorIndex;
    (void)::EnumDisplayMonitors(nullptr, nullptr, monitorEnumProc, reinterpret_cast<LPARAM>(&ctx));
    if (ctx.found) {
        return ctx.rect;
    }
    MonitorRectCache fallback{};
    fallback.left = 0;
    fallback.top = 0;
    fallback.width = std::max<LONG>(1, ::GetSystemMetrics(SM_CXSCREEN));
    fallback.height = std::max<LONG>(1, ::GetSystemMetrics(SM_CYSCREEN));
    return fallback;
}

[[nodiscard]] std::pair<LONG, LONG>
mapMonitorNormalizedToVirtualDesktop(std::uint16_t normX, std::uint16_t normY,
                                     std::uint32_t monitorIndex) noexcept {
    const MonitorRectCache mon = queryMonitorRect(monitorIndex);
    const LONG vLeft = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
    const LONG vTop = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
    const LONG vWidth = std::max<LONG>(1, ::GetSystemMetrics(SM_CXVIRTUALSCREEN));
    const LONG vHeight = std::max<LONG>(1, ::GetSystemMetrics(SM_CYVIRTUALSCREEN));

    const double px = static_cast<double>(mon.left) +
                      (static_cast<double>(normX) / 65535.0) * static_cast<double>(mon.width);
    const double py = static_cast<double>(mon.top) +
                      (static_cast<double>(normY) / 65535.0) * static_cast<double>(mon.height);

    const double vu =
        std::clamp((px - static_cast<double>(vLeft)) / static_cast<double>(vWidth), 0.0, 1.0);
    const double vv =
        std::clamp((py - static_cast<double>(vTop)) / static_cast<double>(vHeight), 0.0, 1.0);

    return {
        static_cast<LONG>(std::clamp(std::llround(vu * 65535.0), 0LL, 65535LL)),
        static_cast<LONG>(std::clamp(std::llround(vv * 65535.0), 0LL, 65535LL)),
    };
}

[[nodiscard]] INPUT makeKeyboardInput(std::uint16_t scancode, bool extended, bool down) noexcept {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = 0;
    in.ki.wScan = scancode;
    in.ki.dwFlags = KEYEVENTF_SCANCODE;
    if (extended) {
        in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    }
    if (!down) {
        in.ki.dwFlags |= KEYEVENTF_KEYUP;
    }
    return in;
}

[[nodiscard]] INPUT makeMouseButtonInput(MouseButton button, bool down) noexcept {
    INPUT in{};
    in.type = INPUT_MOUSE;
    switch (button) {
    case MouseButton::Left:
        in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
        break;
    case MouseButton::Right:
        in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
        break;
    case MouseButton::Middle:
        in.mi.dwFlags = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
        break;
    case MouseButton::XButton1:
        in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        in.mi.mouseData = XBUTTON1;
        break;
    case MouseButton::XButton2:
        in.mi.dwFlags = down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP;
        in.mi.mouseData = XBUTTON2;
        break;
    }
    return in;
}

} // namespace

std::unique_ptr<IInputInjector> createPlatformInputInjector(const InputInjectorConfig& config) {
    return std::make_unique<WindowsInputInjector>(config);
}

WindowsInputInjector::WindowsInputInjector(InputInjectorConfig config)
    : config_(std::move(config)) {}

WindowsInputInjector::~WindowsInputInjector() {
    releaseAllRemoteInputs();
    std::lock_guard<std::mutex> lock(stateMutex_);
    closePipeLocked();
}

void WindowsInputInjector::syncDesktopIfNeeded() noexcept {
    if (!switchToInputDesktop_) {
        return;
    }
    HDESK inputDesk =
        ::OpenInputDesktop(0, FALSE, DESKTOP_HOOKCONTROL | DESKTOP_WRITEOBJECTS | GENERIC_WRITE);
    if (inputDesk != nullptr) {
        (void)::SetThreadDesktop(inputDesk);
        ::CloseDesktop(inputDesk);
    }
}

void WindowsInputInjector::closePipeLocked() noexcept {
    if (pipeHandle_ != nullptr && pipeHandle_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(static_cast<HANDLE>(pipeHandle_));
    }
    pipeHandle_ = nullptr;
    pipeConnected_.store(false, std::memory_order_release);
}

void WindowsInputInjector::tryReconnectPipeLocked() noexcept {
    if (!config_.tryElevationServicePipe || config_.forceDirectSendInputOnly) {
        return;
    }
    if (pipeHandle_ != nullptr && pipeHandle_ != INVALID_HANDLE_VALUE) {
        return;
    }

    const std::int64_t nowUs = core::nowUs();
    if (lastPipeAttemptUs_ != 0 && (nowUs - lastPipeAttemptUs_) < 2'000'000LL) {
        return;
    }
    lastPipeAttemptUs_ = nowUs;

    const std::wstring name =
        config_.customPipeName.empty() ? defaultElevationPipeName() : config_.customPipeName;

    HANDLE pipe = ::CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    (void)::SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
    pipeHandle_ = pipe;
    pipeConnected_.store(true, std::memory_order_release);
}

core::Status WindowsInputInjector::trySendViaPipeLocked(const protocol::InputWirePacket& packet) {
    tryReconnectPipeLocked();
    if (pipeHandle_ == nullptr || pipeHandle_ == INVALID_HANDLE_VALUE) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "Elevation service pipe not connected");
    }

    std::array<std::byte, protocol::kMaxInputWirePacketBytes> payload{};
    const std::size_t payloadLen = protocol::serializeInputPacket(payload, packet);
    if (payloadLen == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Failed to serialize input wire packet");
    }

    std::array<std::byte, protocol::kMaxElevationPipeFrameBytes> frame{};
    const std::size_t frameLen = protocol::serializeElevationPipeFrame(
        frame, protocol::ElevatedPipeOp::InjectInput, pipeSeq_++,
        std::span<const std::byte>(payload.data(), payloadLen));
    if (frameLen == 0U) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize elevation pipe frame");
    }

    DWORD written = 0;
    if (::WriteFile(static_cast<HANDLE>(pipeHandle_), frame.data(), static_cast<DWORD>(frameLen),
                    &written, nullptr) == FALSE ||
        written != frameLen) {
        closePipeLocked();
        return core::makeError(core::ErrorCode::NetworkError,
                               "Elevation service pipe WriteFile failed");
    }

    pipeInjects_.fetch_add(1U, std::memory_order_relaxed);
    return {};
}

core::Status WindowsInputInjector::injectWirePacketDirect(const protocol::InputWirePacket& packet) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return injectWirePacketDirectLocked(packet);
}

core::Status
WindowsInputInjector::injectWirePacketDirectLocked(const protocol::InputWirePacket& packet) {
    syncDesktopIfNeeded();

    std::array<INPUT, 2> inputs{};
    UINT count = 0U;

    if (const auto* k = std::get_if<protocol::KeyEventMessage>(&packet)) {
        heldKeys_.set(k->scancode, k->isExtended(), k->isDown());
        inputs[0] = makeKeyboardInput(k->scancode, k->isExtended(), k->isDown());
        count = 1U;
    } else if (const auto* rel = std::get_if<protocol::MouseMoveRelMessage>(&packet)) {
        inputs[0].type = INPUT_MOUSE;
        inputs[0].mi.dx = rel->dx;
        inputs[0].mi.dy = rel->dy;
        inputs[0].mi.dwFlags = MOUSEEVENTF_MOVE;
        count = 1U;
    } else if (const auto* abs = std::get_if<protocol::MouseMoveAbsMessage>(&packet)) {
        const auto [vx, vy] = mapMonitorNormalizedToVirtualDesktop(
            abs->normalizedX, abs->normalizedY, abs->monitorId);
        inputs[0].type = INPUT_MOUSE;
        inputs[0].mi.dx = vx;
        inputs[0].mi.dy = vy;
        inputs[0].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
        count = 1U;
    } else if (const auto* btn = std::get_if<protocol::MouseButtonMessage>(&packet)) {
        const auto bit = static_cast<std::uint8_t>(1U << static_cast<std::uint8_t>(btn->button));
        if (btn->pressed) {
            heldMouseMask_ |= bit;
        } else {
            heldMouseMask_ &= ~bit;
        }
        inputs[0] = makeMouseButtonInput(static_cast<MouseButton>(btn->button), btn->pressed);
        count = 1U;
    } else if (const auto* wh = std::get_if<protocol::MouseWheelMessage>(&packet)) {
        if (wh->deltaY != 0) {
            inputs[count].type = INPUT_MOUSE;
            inputs[count].mi.dwFlags = MOUSEEVENTF_WHEEL;
            inputs[count].mi.mouseData = static_cast<DWORD>(static_cast<std::int32_t>(wh->deltaY));
            ++count;
        }
        if (wh->deltaX != 0) {
            inputs[count].type = INPUT_MOUSE;
            inputs[count].mi.dwFlags = MOUSEEVENTF_HWHEEL;
            inputs[count].mi.mouseData = static_cast<DWORD>(static_cast<std::int32_t>(wh->deltaX));
            ++count;
        }
        if (count == 0U) {
            return {};
        }
    } else {
        return {};
    }

    const UINT sent = ::SendInput(count, inputs.data(), sizeof(INPUT));
    if (sent == count) {
        directInjects_.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }

    const DWORD err = ::GetLastError();
    if (err == ERROR_ACCESS_DENIED) {
        uipiBlockedCount_.fetch_add(1U, std::memory_order_relaxed);
        return core::makeError(core::ErrorCode::PermissionDenied,
                               "Win32 SendInput blocked by UIPI (elevation service required)");
    }

    injectErrors_.fetch_add(1U, std::memory_order_relaxed);
    return core::makeError(core::ErrorCode::InternalError,
                           "Win32 SendInput failed with error " + std::to_string(err));
}

core::Status WindowsInputInjector::dispatchPacket(const protocol::InputWirePacket& packet) {
    if (security::g_remoteInputKilled.load(std::memory_order_acquire)) {
        return core::makeError(core::ErrorCode::PermissionDenied,
                               "Remote input halted by emergency kill switch");
    }

    std::lock_guard<std::mutex> lock(stateMutex_);

    // Keep held-key tracking in sync regardless of direct vs pipe transport
    if (const auto* k = std::get_if<protocol::KeyEventMessage>(&packet)) {
        heldKeys_.set(k->scancode, k->isExtended(), k->isDown());
    } else if (const auto* btn = std::get_if<protocol::MouseButtonMessage>(&packet)) {
        const auto bit = static_cast<std::uint8_t>(1U << static_cast<std::uint8_t>(btn->button));
        if (btn->pressed) {
            heldMouseMask_ |= bit;
        } else {
            heldMouseMask_ &= ~bit;
        }
    }

    if (!config_.forceDirectSendInputOnly && config_.tryElevationServicePipe) {
        tryReconnectPipeLocked();
        if (pipeHandle_ != nullptr && pipeHandle_ != INVALID_HANDLE_VALUE) {
            if (trySendViaPipeLocked(packet).has_value()) {
                return {};
            }
        }
    }

    auto st = injectWirePacketDirectLocked(packet);
    if (!st.has_value() && st.error().code == core::ErrorCode::PermissionDenied &&
        !config_.forceDirectSendInputOnly && config_.tryElevationServicePipe) {
        lastPipeAttemptUs_ = 0; // UIPI denied -> probe elevation service immediately
        if (trySendViaPipeLocked(packet).has_value()) {
            return {};
        }
    }
    return st;
}

core::Status WindowsInputInjector::keyDown(std::uint16_t scancode, bool extended) {
    protocol::KeyEventMessage msg{};
    msg.flags = protocol::kKeyFlagDown | (extended ? protocol::kKeyFlagExtended : 0U);
    msg.scancode = scancode;
    return dispatchPacket(msg);
}

core::Status WindowsInputInjector::keyUp(std::uint16_t scancode, bool extended) {
    protocol::KeyEventMessage msg{};
    msg.flags = extended ? protocol::kKeyFlagExtended : 0U;
    msg.scancode = scancode;
    return dispatchPacket(msg);
}

core::Status WindowsInputInjector::mouseMoveRelative(std::int32_t dx, std::int32_t dy) {
    protocol::MouseMoveRelMessage msg{};
    msg.dx = dx;
    msg.dy = dy;
    return dispatchPacket(msg);
}

core::Status WindowsInputInjector::mouseMoveAbsolute(std::uint16_t normalizedX,
                                                     std::uint16_t normalizedY,
                                                     std::uint32_t monitorIndex) {
    protocol::MouseMoveAbsMessage msg{};
    msg.normalizedX = normalizedX;
    msg.normalizedY = normalizedY;
    msg.monitorId = monitorIndex;
    return dispatchPacket(msg);
}

core::Status WindowsInputInjector::mouseButton(MouseButton button, bool pressed) {
    protocol::MouseButtonMessage msg{};
    msg.button = static_cast<protocol::MouseButtonWire>(button);
    msg.pressed = pressed;
    return dispatchPacket(msg);
}

core::Status WindowsInputInjector::mouseWheel(std::int16_t deltaX, std::int16_t deltaY) {
    protocol::MouseWheelMessage msg{};
    msg.deltaX = deltaX;
    msg.deltaY = deltaY;
    msg.highResolution = true;
    return dispatchPacket(msg);
}

void WindowsInputInjector::releaseAllRemoteInputs() noexcept {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (pipeHandle_ != nullptr && pipeHandle_ != INVALID_HANDLE_VALUE) {
        std::array<std::byte, protocol::kElevationPipeHeaderBytes> frame{};
        const std::size_t n = protocol::serializeElevationPipeFrame(
            frame, protocol::ElevatedPipeOp::ReleaseAll, pipeSeq_++);
        DWORD written = 0;
        if (n > 0U && ::WriteFile(static_cast<HANDLE>(pipeHandle_), frame.data(),
                                  static_cast<DWORD>(n), &written, nullptr) == FALSE) {
            closePipeLocked();
        }
    }

    syncDesktopIfNeeded();
    std::array<INPUT, 64> batch{};
    UINT batchCount = 0U;

    auto flushBatch = [&]() noexcept {
        if (batchCount > 0U) {
            (void)::SendInput(batchCount, batch.data(), sizeof(INPUT));
            batchCount = 0U;
        }
    };

    for (std::size_t w = 0; w < heldKeys_.words.size(); ++w) {
        std::uint64_t word = heldKeys_.words[w];
        while (word != 0ULL) {
            const unsigned bit = static_cast<unsigned>(std::countr_zero(word));
            const std::size_t idx = (w << 6U) + bit;
            const auto scancode = static_cast<std::uint16_t>(idx & 0xFFU);
            const bool extended = (idx >= 256U);
            batch[batchCount++] = makeKeyboardInput(scancode, extended, false);
            if (batchCount == batch.size()) {
                flushBatch();
            }
            word &= (word - 1ULL);
        }
    }
    heldKeys_.clear();

    for (std::uint8_t b = 0U; b < 5U; ++b) {
        if ((heldMouseMask_ & (1U << b)) != 0U) {
            batch[batchCount++] = makeMouseButtonInput(static_cast<MouseButton>(b), false);
            if (batchCount == batch.size()) {
                flushBatch();
            }
        }
    }
    heldMouseMask_ = 0U;
    flushBatch();
}

WindowsInjectorStats WindowsInputInjector::stats() const noexcept {
    return WindowsInjectorStats{
        .directInjects = directInjects_.load(std::memory_order_relaxed),
        .pipeInjects = pipeInjects_.load(std::memory_order_relaxed),
        .uipiBlockedCount = uipiBlockedCount_.load(std::memory_order_relaxed),
        .injectErrors = injectErrors_.load(std::memory_order_relaxed),
        .pipeConnected = pipeConnected_.load(std::memory_order_acquire),
    };
}

} // namespace remoteplay::input
