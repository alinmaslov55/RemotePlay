#include "remoteplay/host/LiveHostEngine.hpp"

#include "remoteplay/core/Logging.hpp"
#include "remoteplay/security/PermissionManager.hpp"

namespace remoteplay::host {

LiveHostEngine::LiveHostEngine(LiveHostEngineConfig config) : config_(std::move(config)) {}

LiveHostEngine::~LiveHostEngine() {
    stop();
}

core::Status LiveHostEngine::start(const HostStartOptions& options) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (running_) {
        return core::makeError(core::ErrorCode::AlreadyInitialized,
                               "LiveHostEngine is already running");
    }

    auto session = std::make_unique<HostSession>();

    HostSessionConfig sessCfg{};
    sessCfg.hostDeviceId = (config_.hostIdentity && config_.hostIdentity->isValid())
                               ? config_.hostIdentity->deviceId()
                               : options.localDeviceId;
    sessCfg.hostDeviceName = options.config.deviceName;
    sessCfg.qualityPolicy = options.config.quality;
    sessCfg.monitorIndex = options.config.host.captureMonitorIndex;
    sessCfg.captureBackend = options.config.host.preferWgcCapture
                                 ? media::VideoCaptureBackend::WindowsGraphicsCapture
                                 : media::VideoCaptureBackend::Auto;
    sessCfg.excludeSelfWindows = options.config.host.excludeSelfFromCapture;
    sessCfg.maxBandwidthKbps = options.config.video.bitrateKbps;
    sessCfg.signalingListenPort = config_.signalingListenPort;
    sessCfg.enableLanDiscovery = config_.enableLanDiscovery;
    sessCfg.enableMdns = config_.enableLanDiscovery;
    sessCfg.enableUdpBeacon = config_.enableLanDiscovery;
    sessCfg.udpBeaconPort = (config_.udpBeaconPortOverride != 0U)
                                ? config_.udpBeaconPortOverride
                                : options.config.host.lanDiscoveryPort;
    sessCfg.allowLoopback = options.allowLoopback;
    sessCfg.requireTrustedOrPairing = config_.requireTrustedOrPairing;
    sessCfg.enablePacketPacing = true;
    sessCfg.enableHeartbeatMonitor = true;
    sessCfg.enableAudioCapture = options.config.host.enableAudioCapture;
    sessCfg.audioTargetProcessId = options.config.host.audioTargetProcessId;
    sessCfg.enableInputInjection = true;
    sessCfg.initialPermissions = options.config.host.defaultPermissions;
    sessCfg.allowUnattendedTrusted = options.config.host.allowUnattendedTrusted;
    sessCfg.gameFocusGuard = options.config.host.gameFocusGuard;

    HostSessionDependencies deps{};
    deps.hostIdentity = config_.hostIdentity;
    deps.pairingCodeManager = config_.pairingCodeManager;
    deps.trustedDeviceStore = config_.trustedDeviceStore;
    {
        std::lock_guard<std::mutex> alock(approvalMutex_);
        if (incomingApprovalCallback_) {
            deps.incomingApprovalHandler = incomingApprovalCallback_;
        }
    }

    // Auto-generate an initial 8-char expiring pairing code so Guests can pair right away.
    cachedPairingCode_.clear();
    if (config_.pairingCodeManager) {
        if (auto active = config_.pairingCodeManager->activeCodeInfo(); active.has_value()) {
            cachedPairingCode_ = active->code;
        } else if (config_.autoGeneratePairingCodeOnStart) {
            if (auto gen = config_.pairingCodeManager->generateCode(); gen.has_value()) {
                cachedPairingCode_ = gen->code;
            }
        }
    }

    auto st = session->start(sessCfg, std::move(deps));
    if (!st.has_value()) {
        session->stop();
        return st;
    }

    const std::uint16_t port = session->signalingPort();
    std::string killChord = options.config.host.killSwitchChord.empty()
                                ? std::string("Ctrl+Alt+Shift+Pause")
                                : options.config.host.killSwitchChord;
    session_ = std::move(session);
    activeKillChord_ = killChord;
    running_ = true;
    lock.unlock();

    startHotkeyMonitorIfEnabled(std::move(killChord));

    RP_LOG_INFO(core::LogCategory::Session,
                "LiveHostEngine started (headless={}, signaling_port={}, lan_udp_port={}, "
                "require_trust={}, allow_loopback={})",
                options.headless, port, sessCfg.udpBeaconPort, sessCfg.requireTrustedOrPairing,
                sessCfg.allowLoopback);
    return {};
}

void LiveHostEngine::stop() noexcept {
    {
        std::lock_guard<std::mutex> hlock(hotkeyMutex_);
        hotkeyMonitor_.stop();
    }

    std::unique_ptr<HostSession> toStop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ && !session_) {
            security::g_remoteInputKilled.store(false, std::memory_order_release);
            return;
        }
        toStop = std::move(session_);
        running_ = false;
        cachedPairingCode_.clear();
    }

    if (config_.pairingCodeManager) {
        config_.pairingCodeManager->invalidateActiveCode();
    }
    if (toStop) {
        toStop->stop();
        toStop.reset();
    }
    security::g_remoteInputKilled.store(false, std::memory_order_release);

    RP_LOG_INFO(core::LogCategory::Session,
                "LiveHostEngine stopped and all GPU/network/pairing resources released");
}

bool LiveHostEngine::isRunning() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ && session_ != nullptr;
}

std::size_t LiveHostEngine::activeResourceCount() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->activeResourceCount() : 0U;
}

std::string_view LiveHostEngine::activePairingCode() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cachedPairingCode_;
}

std::uint16_t LiveHostEngine::listeningPort() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->signalingPort() : 0U;
}

protocol::SessionState LiveHostEngine::sessionState() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->state() : protocol::SessionState::Idle;
}

HostRuntimeSnapshot LiveHostEngine::runtimeSnapshot() const {
    HostRuntimeSnapshot snap{};
    std::lock_guard<std::mutex> lock(mutex_);
    snap.running = running_ && session_ != nullptr;
    if (session_) {
        const auto st = session_->stats();
        snap.sessionState = st.state;
        snap.signalingPort = session_->signalingPort();
        snap.activeGuestDeviceId = st.activeGuestDeviceId;
        snap.activeGuestName = st.activeGuestName;
        snap.activeGuestVisualFingerprint = st.activeGuestVisualFingerprint;
        snap.activePermissionsMask = st.activePermissionsMask;
        snap.emergencyInputKilled = st.emergencyInputKilled;
        snap.sessionStartedAtUs = st.sessionStartedAtUs;
        snap.transportRoute = st.transportRoute;
        snap.rttMs = st.rttMs;
        snap.activeGuestSlot = st.activeGuestSlot;
        snap.activeGuestTrusted = st.activeGuestTrusted;
        snap.activeCodecSummary = st.activeCodecSummary;
        snap.lastExplanation = st.lastExplanation;
        snap.framesCaptured = st.framesCaptured;
        snap.framesEncoded = st.framesEncoded;
        snap.encodedBytesTotal = st.encodedBytesTotal;
        snap.audioFramesSent = st.audioFramesSent;
        snap.inputPacketsDroppedByPermission = st.inputPacketsDroppedByPermission;
        snap.droppedFrames = st.mailboxDroppedFrames;
        snap.activeCaptureBackend = st.activeCaptureBackend;
        snap.activeMonitorIndex = st.activeMonitorIndex;
        snap.lastCaptureSwitchMs = st.lastCaptureSwitchMs;
    }
    if (config_.pairingCodeManager) {
        if (auto info = config_.pairingCodeManager->activeCodeInfo(); info.has_value()) {
            snap.activePairingCode = info->code;
        }
    } else {
        snap.activePairingCode = cachedPairingCode_;
    }
    return snap;
}

std::string LiveHostEngine::tlsFingerprintSha256() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->tlsFingerprintSha256() : std::string{};
}

core::Status LiveHostEngine::switchCaptureTarget(const CaptureTargetSelection& target) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!session_) {
        return core::makeError(core::ErrorCode::InvalidState, "LiveHostEngine is not running");
    }
    return session_->switchCaptureTarget(target);
}

void LiveHostEngine::setActivePermissions(core::PermissionFlags flags) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_) {
        session_->setActiveGuestPermissions(flags);
    }
}

void LiveHostEngine::setGuestPermissions(const core::DeviceId& guestId,
                                         core::PermissionFlags flags) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_) {
        session_->setGuestPermissions(guestId, flags);
    }
}

void LiveHostEngine::triggerEmergencyInputKill() noexcept {
    security::g_remoteInputKilled.store(true, std::memory_order_release);
    std::string chordCopy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        chordCopy = activeKillChord_;
        if (session_) {
            session_->triggerEmergencyInputKillSwitch();
        }
    }
    notifyEmergencyKillAlert(chordCopy, true);
}

void LiveHostEngine::resumeRemoteInput() noexcept {
    security::g_remoteInputKilled.store(false, std::memory_order_release);
    std::string chordCopy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        chordCopy = activeKillChord_;
        if (session_) {
            session_->clearEmergencyInputKillSwitch();
        }
    }
    notifyEmergencyKillAlert(chordCopy, false);
}

void LiveHostEngine::terminateAllSessions() noexcept {
    security::g_remoteInputKilled.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_) {
            session_->triggerEmergencyInputKillSwitch();
        }
    }
    RP_LOG_WARN(core::LogCategory::Security,
                "SEC-005 Terminate All Sessions triggered — closing all peers, stopping capture/"
                "encode, and unplugging virtual gamepads");
    stop();
}

void LiveHostEngine::updateKillSwitchChord(std::string chord) {
    if (chord.empty()) {
        chord = "Ctrl+Alt+Shift+Pause";
    }
    bool shouldRestart = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeKillChord_ = chord;
        shouldRestart = running_;
    }
    if (shouldRestart) {
        startHotkeyMonitorIfEnabled(std::move(chord));
    }
}

void LiveHostEngine::setEmergencyKillAlertCallback(EmergencyKillAlertCallback cb) {
    std::lock_guard<std::mutex> lock(alertMutex_);
    alertCallback_ = std::move(cb);
}

void LiveHostEngine::disconnectActiveGuest(std::string_view reason) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_) {
        session_->disconnectActiveGuest(reason);
    }
}

void LiveHostEngine::setAllowUnattendedTrusted(bool allow) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (session_) {
        session_->setAllowUnattendedTrusted(allow);
    }
}

void LiveHostEngine::setIncomingApprovalCallback(IncomingApprovalCallback cb) {
    std::lock_guard<std::mutex> lock(approvalMutex_);
    incomingApprovalCallback_ = std::move(cb);
}

void LiveHostEngine::startHotkeyMonitorIfEnabled(std::string chord) {
    if (!config_.enableGlobalHotkeyMonitor) {
        return;
    }
    std::lock_guard<std::mutex> hlock(hotkeyMutex_);
    hotkeyMonitor_.stop();
    auto st = hotkeyMonitor_.start(
        std::move(chord), [this](std::int64_t /*triggerUs*/) { triggerEmergencyInputKill(); });
    if (!st.has_value()) {
        RP_LOG_WARN(core::LogCategory::Security, "GlobalHotkeyMonitor failed to start: {}",
                    st.error().message);
    }
}

void LiveHostEngine::notifyEmergencyKillAlert(std::string_view chordUsed, bool killed) const {
    EmergencyKillAlertCallback cb;
    {
        std::lock_guard<std::mutex> lock(alertMutex_);
        cb = alertCallback_;
    }
    if (cb) {
        cb(chordUsed, killed);
    }
}

std::shared_ptr<security::PermissionManager> LiveHostEngine::permissionManager() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->permissionManager() : nullptr;
}

} // namespace remoteplay::host
