#include "remoteplay/host/LiveHostEngine.hpp"

#include "remoteplay/core/Logging.hpp"

namespace remoteplay::host {

LiveHostEngine::LiveHostEngine(LiveHostEngineConfig config) : config_(std::move(config)) {}

LiveHostEngine::~LiveHostEngine() {
    stop();
}

core::Status LiveHostEngine::start(const HostStartOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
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
    sessCfg.monitorIndex = 0U;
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
    sessCfg.gameFocusGuard = options.config.host.gameFocusGuard;

    HostSessionDependencies deps{};
    deps.hostIdentity = config_.hostIdentity;
    deps.pairingCodeManager = config_.pairingCodeManager;
    deps.trustedDeviceStore = config_.trustedDeviceStore;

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
    session_ = std::move(session);
    running_ = true;

    RP_LOG_INFO(core::LogCategory::Session,
                "LiveHostEngine started (headless={}, signaling_port={}, lan_udp_port={}, "
                "require_trust={}, allow_loopback={})",
                options.headless, port, sessCfg.udpBeaconPort, sessCfg.requireTrustedOrPairing,
                sessCfg.allowLoopback);
    return {};
}

void LiveHostEngine::stop() noexcept {
    std::unique_ptr<HostSession> toStop;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ && !session_) {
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
        snap.activePermissionsMask = st.activePermissionsMask;
        snap.activeCodecSummary = st.activeCodecSummary;
        snap.lastExplanation = st.lastExplanation;
        snap.framesCaptured = st.framesCaptured;
        snap.framesEncoded = st.framesEncoded;
        snap.droppedFrames = st.mailboxDroppedFrames;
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

std::shared_ptr<security::PermissionManager> LiveHostEngine::permissionManager() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_ ? session_->permissionManager() : nullptr;
}

} // namespace remoteplay::host
