#include "remoteplay/session/ApplicationController.hpp"

#include "remoteplay/core/Logging.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>

namespace remoteplay::session {

namespace {

[[nodiscard]] AppMode toAppMode(core::StartupMode mode) noexcept {
    switch (mode) {
    case core::StartupMode::Host:
        return AppMode::Host;
    case core::StartupMode::Guest:
        return AppMode::Guest;
    case core::StartupMode::Idle:
        return AppMode::Idle;
    }
    return AppMode::Idle;
}

[[nodiscard]] std::string_view appModeName(AppMode mode) noexcept {
    switch (mode) {
    case AppMode::Host:
        return "Host";
    case AppMode::Guest:
        return "Guest";
    case AppMode::Idle:
        return "Idle";
    }
    return "Idle";
}

[[nodiscard]] bool isLoopbackAddress(std::string_view address) {
    if (address.empty()) {
        return false;
    }
    std::string lower(address);
    std::ranges::transform(lower, lower.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower == "localhost" || lower == "127.0.0.1" || lower == "::1" || lower == "[::1]" ||
           lower.starts_with("127.");
}

} // namespace

ApplicationController::ApplicationController(ApplicationRuntimeConfig runtimeConfig)
    : appConfig_(std::move(runtimeConfig.appConfig)),
      cliOptions_(std::move(runtimeConfig.cliOptions)), localDeviceId_(runtimeConfig.localDeviceId),
      hostFactory_(std::move(runtimeConfig.hostFactory)),
      guestFactory_(std::move(runtimeConfig.guestFactory)) {
    if (!hostFactory_) {
        hostFactory_ = []() { return std::make_unique<host::DefaultHostEngine>(); };
    }
    if (!guestFactory_) {
        guestFactory_ = []() { return std::make_unique<guest::DefaultGuestEngine>(); };
    }
}

ApplicationController::~ApplicationController() {
    shutdown();
}

core::Status ApplicationController::applyStartupOptions() {
    if (!cliOptions_.connectCode.empty()) {
        guest::ConnectTarget target{};
        target.pairingCode = cliOptions_.connectCode;
        return connectToHost(target);
    }

    const auto desiredStartup = cliOptions_.mode.value_or(appConfig_.defaultMode);
    return switchMode(toAppMode(desiredStartup));
}

core::Status ApplicationController::switchMode(AppMode targetMode) {
    ModeChangedCallback cb;
    AppMode previousMode = AppMode::Idle;
    core::Status status;

    {
        std::scoped_lock lock(mutex_);
        previousMode = currentMode_;
        status = switchModeLocked(targetMode);
        if (status.has_value() && previousMode != currentMode_) {
            cb = modeChangedCallback_;
            targetMode = currentMode_;
        }
    }

    if (cb && previousMode != targetMode) {
        cb(previousMode, targetMode);
    }
    return status;
}

core::Status ApplicationController::connectToHost(const guest::ConnectTarget& target) {
    ModeChangedCallback cb;
    AppMode previousMode = AppMode::Idle;
    AppMode finalMode = AppMode::Idle;

    {
        std::scoped_lock lock(mutex_);
        auto validation = validateConnectTargetLocked(target);
        if (!validation.has_value()) {
            return validation;
        }

        previousMode = currentMode_;
        if (currentMode_ != AppMode::Guest) {
            auto switchStatus = switchModeLocked(AppMode::Guest);
            if (!switchStatus.has_value()) {
                return switchStatus;
            }
        }

        if (!guestEngine_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "Guest engine unavailable after mode switch");
        }

        auto connStatus = guestEngine_->connect(target);
        if (!connStatus.has_value()) {
            return connStatus;
        }

        finalMode = currentMode_;
        if (previousMode != finalMode) {
            cb = modeChangedCallback_;
        }
    }

    if (cb && previousMode != finalMode) {
        cb(previousMode, finalMode);
    }
    return {};
}

core::Status
ApplicationController::validateConnectTarget(const guest::ConnectTarget& target) const {
    std::scoped_lock lock(mutex_);
    return validateConnectTargetLocked(target);
}

core::Status ApplicationController::handleIpcActivation(const core::IpcActivationCommand& command) {
    RP_LOG_INFO(core::LogCategory::Session,
                "Received secondary-instance IPC activation (connect_code='{}')",
                command.connectCode);

    if (!command.connectCode.empty()) {
        guest::ConnectTarget target{};
        target.pairingCode = command.connectCode;
        return connectToHost(target);
    }
    if (command.requestedMode.has_value()) {
        return switchMode(toAppMode(*command.requestedMode));
    }
    return {};
}

void ApplicationController::registerLocalAdvertisedPairingCode(std::string pairingCode) {
    std::scoped_lock lock(mutex_);
    localAdvertisedPairingCode_ = std::move(pairingCode);
}

void ApplicationController::setModeChangedCallback(ModeChangedCallback callback) {
    std::scoped_lock lock(mutex_);
    modeChangedCallback_ = std::move(callback);
}

void ApplicationController::shutdown() noexcept {
    std::scoped_lock lock(mutex_);
    teardownActiveEngineLocked();
    currentMode_ = AppMode::Idle;
}

AppMode ApplicationController::currentMode() const noexcept {
    std::scoped_lock lock(mutex_);
    return currentMode_;
}

bool ApplicationController::isHostEngineAlive() const noexcept {
    std::scoped_lock lock(mutex_);
    return hostEngine_ != nullptr && hostEngine_->isRunning();
}

bool ApplicationController::isGuestEngineAlive() const noexcept {
    std::scoped_lock lock(mutex_);
    return guestEngine_ != nullptr && guestEngine_->isRunning();
}

std::size_t ApplicationController::activeHostResources() const noexcept {
    std::scoped_lock lock(mutex_);
    return hostEngine_ ? hostEngine_->activeResourceCount() : 0U;
}

std::size_t ApplicationController::activeGuestResources() const noexcept {
    std::scoped_lock lock(mutex_);
    return guestEngine_ ? guestEngine_->activeResourceCount() : 0U;
}

bool ApplicationController::allowLoopback() const noexcept {
    return cliOptions_.allowLoopback;
}

const core::AppConfig& ApplicationController::appConfig() const noexcept {
    return appConfig_;
}

void ApplicationController::updateAppConfig(core::AppConfig newConfig) {
    std::scoped_lock lock(mutex_);
    appConfig_ = std::move(newConfig);
    if (hostEngine_) {
        hostEngine_->setAllowUnattendedTrusted(appConfig_.host.allowUnattendedTrusted);
        hostEngine_->updateKillSwitchChord(appConfig_.host.killSwitchChord);
    }
}

core::Status ApplicationController::setHostOnline(bool online) {
    ModeChangedCallback cb;
    AppMode previousMode = AppMode::Idle;
    AppMode finalMode = AppMode::Idle;
    core::Status status;

    {
        std::scoped_lock lock(mutex_);
        if (currentMode_ != AppMode::Host) {
            if (!online) {
                return {};
            }
            previousMode = currentMode_;
            status = switchModeLocked(AppMode::Host);
            finalMode = currentMode_;
            if (status.has_value() && previousMode != finalMode) {
                cb = modeChangedCallback_;
            }
        } else if (!online) {
            if (hostEngine_) {
                hostEngine_->stop();
                hostEngine_.reset();
            }
            RP_LOG_INFO(core::LogCategory::Session,
                        "Host toggled OFFLINE (Host Control Center remains active with 0 sockets/"
                        "GPU handles)");
        } else if (!hostEngine_ || !hostEngine_->isRunning()) {
            hostEngine_.reset();
            status = startHostEngineLocked();
        }
    }

    if (cb && previousMode != finalMode) {
        cb(previousMode, finalMode);
    }
    return status;
}

bool ApplicationController::isHostOnline() const noexcept {
    std::scoped_lock lock(mutex_);
    return currentMode_ == AppMode::Host && hostEngine_ != nullptr && hostEngine_->isRunning();
}

void ApplicationController::setActiveHostPermissions(core::PermissionFlags flags) {
    std::scoped_lock lock(mutex_);
    appConfig_.host.defaultPermissions = flags;
    if (hostEngine_) {
        hostEngine_->setActivePermissions(flags);
    }
}

void ApplicationController::setGuestPermissions(const core::DeviceId& guestId,
                                                core::PermissionFlags flags) {
    std::scoped_lock lock(mutex_);
    if (hostEngine_) {
        hostEngine_->setGuestPermissions(guestId, flags);
    }
}

void ApplicationController::triggerEmergencyInputKill() noexcept {
    std::scoped_lock lock(mutex_);
    if (hostEngine_) {
        hostEngine_->triggerEmergencyInputKill();
    }
}

void ApplicationController::resumeRemoteInput() noexcept {
    std::scoped_lock lock(mutex_);
    if (hostEngine_) {
        hostEngine_->resumeRemoteInput();
    }
}

void ApplicationController::terminateAllSessions() noexcept {
    ModeChangedCallback cb;
    AppMode previousMode = AppMode::Idle;
    {
        std::scoped_lock lock(mutex_);
        previousMode = currentMode_;
        if (hostEngine_) {
            hostEngine_->terminateAllSessions();
        }
        teardownActiveEngineLocked();
        currentMode_ = AppMode::Idle;
        if (previousMode != AppMode::Idle) {
            cb = modeChangedCallback_;
        }
    }
    if (cb && previousMode != AppMode::Idle) {
        cb(previousMode, AppMode::Idle);
    }
}

void ApplicationController::updateHostKillSwitchChord(std::string chord) {
    std::scoped_lock lock(mutex_);
    appConfig_.host.killSwitchChord = chord;
    if (hostEngine_) {
        hostEngine_->updateKillSwitchChord(std::move(chord));
    }
}

void ApplicationController::setEmergencyKillAlertCallback(EmergencyKillAlertCallback callback) {
    std::scoped_lock lock(mutex_);
    emergencyKillAlertCallback_ = std::move(callback);
    if (hostEngine_) {
        hostEngine_->setEmergencyKillAlertCallback(emergencyKillAlertCallback_);
    }
}

void ApplicationController::setIncomingApprovalCallback(IncomingApprovalCallback callback) {
    std::scoped_lock lock(mutex_);
    incomingApprovalCallback_ = std::move(callback);
    if (hostEngine_) {
        hostEngine_->setIncomingApprovalCallback(incomingApprovalCallback_);
    }
}

void ApplicationController::disconnectActiveHostGuest(std::string_view reason) noexcept {
    std::scoped_lock lock(mutex_);
    if (hostEngine_) {
        hostEngine_->disconnectActiveGuest(reason);
    }
}

void ApplicationController::setAllowUnattendedTrusted(bool allow) {
    std::scoped_lock lock(mutex_);
    appConfig_.host.allowUnattendedTrusted = allow;
    if (hostEngine_) {
        hostEngine_->setAllowUnattendedTrusted(allow);
    }
}

core::Status
ApplicationController::switchHostCaptureTarget(const host::CaptureTargetSelection& target) {
    std::scoped_lock lock(mutex_);
    appConfig_.host.captureMonitorIndex = target.monitorIndex;
    if (target.backend == media::VideoCaptureBackend::WindowsGraphicsCapture) {
        appConfig_.host.preferWgcCapture = true;
    } else if (target.backend == media::VideoCaptureBackend::DxgiDesktopDuplication) {
        appConfig_.host.preferWgcCapture = false;
    }
    if (!hostEngine_) {
        return {};
    }
    return hostEngine_->switchCaptureTarget(target);
}

host::HostRuntimeSnapshot ApplicationController::hostRuntimeSnapshot() const {
    std::scoped_lock lock(mutex_);
    if (!hostEngine_) {
        return {};
    }
    return hostEngine_->runtimeSnapshot();
}

core::Status ApplicationController::switchModeLocked(AppMode targetMode) {
    if (currentMode_ == targetMode) {
        return {};
    }

    const auto startTime = std::chrono::steady_clock::now();
    const AppMode fromMode = currentMode_;

    // Step 1: Strictly tear down and destroy previous mode engine before creating the next one.
    teardownActiveEngineLocked();
    currentMode_ = AppMode::Idle;

    // Step 2: Instantiate and start the target mode engine.
    if (targetMode == AppMode::Host) {
        if (auto st = startHostEngineLocked(); !st.has_value()) {
            return st;
        }
        currentMode_ = AppMode::Host;
    } else if (targetMode == AppMode::Guest) {
        guestEngine_ = guestFactory_();
        if (!guestEngine_) {
            return core::makeError(core::ErrorCode::InternalError,
                                   "GuestEngineFactory returned null");
        }

        guest::GuestStartOptions opts{};
        opts.config = appConfig_;
        opts.allowLoopback = cliOptions_.allowLoopback;

        auto st = guestEngine_->start(opts);
        if (!st.has_value()) {
            guestEngine_->stop();
            guestEngine_.reset();
            return st;
        }
        currentMode_ = AppMode::Guest;
    }

    const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - startTime)
                               .count();
    RP_LOG_INFO(core::LogCategory::Session, "Mode switched {} -> {} in {} us",
                appModeName(fromMode), appModeName(currentMode_), elapsedUs);
    return {};
}

core::Status ApplicationController::startHostEngineLocked() {
    hostEngine_ = hostFactory_();
    if (!hostEngine_) {
        return core::makeError(core::ErrorCode::InternalError, "HostEngineFactory returned null");
    }
    if (emergencyKillAlertCallback_) {
        hostEngine_->setEmergencyKillAlertCallback(emergencyKillAlertCallback_);
    }
    if (incomingApprovalCallback_) {
        hostEngine_->setIncomingApprovalCallback(incomingApprovalCallback_);
    }

    host::HostStartOptions opts{};
    opts.config = appConfig_;
    opts.localDeviceId = localDeviceId_;
    opts.headless = cliOptions_.headlessHost;
    opts.allowLoopback = cliOptions_.allowLoopback;

    auto st = hostEngine_->start(opts);
    if (!st.has_value()) {
        hostEngine_->stop();
        hostEngine_.reset();
        return st;
    }
    return {};
}

core::Status
ApplicationController::validateConnectTargetLocked(const guest::ConnectTarget& target) const {
    bool isSelfLoop = false;
    std::string reason;

    if (target.targetDeviceId.has_value() && !localDeviceId_.isZero() &&
        *target.targetDeviceId == localDeviceId_) {
        isSelfLoop = true;
        reason = "target DeviceId matches local machine identity";
    }

    if (!isSelfLoop && !target.pairingCode.empty()) {
        const bool matchesRegistered = !localAdvertisedPairingCode_.empty() &&
                                       target.pairingCode == localAdvertisedPairingCode_;
        const bool matchesActiveHost = hostEngine_ != nullptr &&
                                       !hostEngine_->activePairingCode().empty() &&
                                       target.pairingCode == hostEngine_->activePairingCode();
        if (matchesRegistered || matchesActiveHost) {
            isSelfLoop = true;
            reason = "target pairing code belongs to this local Host";
        }
    }

    if (!isSelfLoop && isLoopbackAddress(target.hostAddress)) {
        const std::uint16_t localPort =
            hostEngine_ ? hostEngine_->listeningPort() : appConfig_.host.lanDiscoveryPort;
        if (target.port == 0U || target.port == localPort) {
            isSelfLoop = true;
            reason = "target address is loopback (" + target.hostAddress + ")";
        }
    }

    if (isSelfLoop) {
        if (!cliOptions_.allowLoopback) {
            RP_LOG_WARN(core::LogCategory::Session,
                        "Blocked self-loop Guest connection ({}). Pass --allow-loopback "
                        "--profile=<id> for local developer testing.",
                        reason);
            return core::makeError(
                core::ErrorCode::SelfLoopBlocked,
                "Self-loop connection blocked (" + reason +
                    "); launch with --allow-loopback --profile=<id> for developer loopback tests");
        }

        RP_LOG_WARN(core::LogCategory::Session,
                    "Developer loopback override active (--allow-loopback): permitting "
                    "same-machine connection ({})",
                    reason);
    }

    return {};
}

void ApplicationController::teardownActiveEngineLocked() noexcept {
    if (hostEngine_) {
        hostEngine_->stop();
        hostEngine_.reset();
    }
    if (guestEngine_) {
        guestEngine_->stop();
        guestEngine_.reset();
    }
}

} // namespace remoteplay::session
