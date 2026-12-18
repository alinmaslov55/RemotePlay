#pragma once

#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace remoteplay::core {

/// Activation payload forwarded from a secondary launch to the primary profile instance.
struct IpcActivationCommand {
    std::optional<StartupMode> requestedMode{};
    std::string connectCode{};
    bool bringToFront{true};

    [[nodiscard]] bool operator==(const IpcActivationCommand&) const = default;
};

using IpcActivationCallback = std::function<void(const IpcActivationCommand&)>;

/// Profile-scoped single-instance lock + local IPC channel.
/// Different --profile values run independently for same-machine loopback testing.
class SingleInstanceGuard {
public:
    SingleInstanceGuard();
    ~SingleInstanceGuard();

    SingleInstanceGuard(const SingleInstanceGuard&) = delete;
    SingleInstanceGuard& operator=(const SingleInstanceGuard&) = delete;
    SingleInstanceGuard(SingleInstanceGuard&&) noexcept;
    SingleInstanceGuard& operator=(SingleInstanceGuard&&) noexcept;

    /// Attempts to claim ownership of the named profile lock.
    /// Returns true if this process is the primary instance, false if another instance owns it.
    [[nodiscard]] Result<bool> acquire(std::string_view profile);

    /// Starts the background IPC listener for receiving secondary-launch activation commands.
    /// Must only be called after acquire() returned true.
    [[nodiscard]] Status startIpcServer(IpcActivationCallback onActivate);

    /// Sends an activation command to the primary instance owning `profile`.
    [[nodiscard]] static Status sendActivationToPrimary(std::string_view profile,
                                                        const IpcActivationCommand& command);

    [[nodiscard]] bool isPrimary() const noexcept;
    [[nodiscard]] std::string_view profile() const noexcept;

    /// Stops IPC listener and releases all OS handles immediately.
    void release() noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::core
