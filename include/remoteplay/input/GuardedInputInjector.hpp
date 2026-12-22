#pragma once

#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/security/PermissionManager.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace remoteplay::input {

/// Fixed-size zero-allocation foreground window descriptor for hot-path guard checks.
struct ForegroundWindowInfo {
    std::uint64_t hwndValue{0U};
    std::uint32_t processId{0U};
    std::array<char, 64> windowClass{};
    std::array<char, 128> processImageName{};
    std::uint8_t windowClassLen{0U};
    std::uint8_t processImageNameLen{0U};
    bool valid{false};

    [[nodiscard]] std::string_view windowClassView() const noexcept {
        return {windowClass.data(), windowClassLen};
    }
    [[nodiscard]] std::string_view processImageNameView() const noexcept {
        return {processImageName.data(), processImageNameLen};
    }

    void setWindowClass(std::string_view cls) noexcept;
    void setProcessImageName(std::string_view img) noexcept;
};

class IForegroundWindowProvider {
public:
    virtual ~IForegroundWindowProvider() = default;
    [[nodiscard]] virtual ForegroundWindowInfo queryForegroundWindow() const noexcept = 0;
};

[[nodiscard]] std::unique_ptr<IForegroundWindowProvider> createPlatformForegroundWindowProvider();

struct ForegroundGuardConfig {
    bool enabled{false};
    /// When non-zero, remote input is ONLY injected while this PID owns the foreground window.
    std::uint32_t targetProcessId{0U};
    /// Optional case-insensitive executable stem/filename (e.g. "Game.exe") allowed when targetPid
    /// == 0.
    std::string targetProcessName{};
    bool blockDesktopShellWindows{true};
    bool blockOwnProcessWindows{true};
};

class ForegroundWindowGuard final {
public:
    explicit ForegroundWindowGuard(
        const ForegroundGuardConfig& config = {},
        std::unique_ptr<IForegroundWindowProvider> provider = nullptr) noexcept;

    void setConfig(const ForegroundGuardConfig& config);
    [[nodiscard]] ForegroundGuardConfig config() const;

    /// Returns true if remote input is currently permitted to reach the foreground window.
    [[nodiscard]] bool isRemoteInputAllowed() const noexcept;

private:
    ForegroundGuardConfig config_{};
    std::unique_ptr<IForegroundWindowProvider> provider_{};
    std::uint32_t ownProcessId_{0U};
};

struct GuardedInjectorStats {
    std::uint64_t injectedEvents{0U};
    std::uint64_t blockedByPermission{0U};
    std::uint64_t blockedByForegroundGuard{0U};
    std::uint64_t guardAutoReleases{0U};
    double lastInjectLatencyUs{0.0};
    double maxInjectLatencyUs{0.0};
};

/// Zero-trust Host input wrapper gating every injected keyboard/mouse event through
/// `security::PermissionManager` and `ForegroundWindowGuard`.
class GuardedInputInjector final : public IInputInjector {
public:
    GuardedInputInjector(std::unique_ptr<IInputInjector> inner,
                         std::shared_ptr<security::PermissionManager> permissions,
                         std::shared_ptr<ForegroundWindowGuard> foregroundGuard = nullptr);
    ~GuardedInputInjector() override;

    [[nodiscard]] core::Status keyDown(std::uint16_t scancode, bool extended) override;
    [[nodiscard]] core::Status keyUp(std::uint16_t scancode, bool extended) override;
    [[nodiscard]] core::Status mouseMoveRelative(std::int32_t dx, std::int32_t dy) override;
    [[nodiscard]] core::Status mouseMoveAbsolute(std::uint16_t normalizedX,
                                                 std::uint16_t normalizedY,
                                                 std::uint32_t monitorIndex) override;
    [[nodiscard]] core::Status mouseButton(MouseButton button, bool pressed) override;
    [[nodiscard]] core::Status mouseWheel(std::int16_t deltaX, std::int16_t deltaY) override;
    void releaseAllRemoteInputs() noexcept override;

    [[nodiscard]] GuardedInjectorStats stats() const noexcept;
    [[nodiscard]] IInputInjector* inner() const noexcept {
        return inner_.get();
    }

private:
    [[nodiscard]] bool checkGate(core::Permission perm) noexcept;
    void recordTiming(std::int64_t startUs) noexcept;

    std::unique_ptr<IInputInjector> inner_{};
    std::shared_ptr<security::PermissionManager> permissions_{};
    std::shared_ptr<ForegroundWindowGuard> foregroundGuard_{};
    std::uint64_t permListenerId_{0U};

    mutable std::atomic<bool> wasGuardBlocked_{false};
    std::atomic<std::uint64_t> injectedEvents_{0U};
    std::atomic<std::uint64_t> blockedByPermission_{0U};
    std::atomic<std::uint64_t> blockedByForegroundGuard_{0U};
    std::atomic<std::uint64_t> guardAutoReleases_{0U};
    std::atomic<double> lastInjectLatencyUs_{0.0};
    std::atomic<double> maxInjectLatencyUs_{0.0};
};

} // namespace remoteplay::input
