#include "remoteplay/host/HostEngine.hpp"

#include "remoteplay/core/Logging.hpp"
#include "remoteplay/security/PermissionManager.hpp"

namespace remoteplay::host {

DefaultHostEngine::~DefaultHostEngine() {
    stop();
}

void DefaultHostEngine::attachVideoCapture(std::unique_ptr<media::IVideoCapture> capture) {
    videoCapture_ = std::move(capture);
}

void DefaultHostEngine::attachVideoEncoder(std::unique_ptr<media::IVideoEncoder> encoder) {
    videoEncoder_ = std::move(encoder);
}

void DefaultHostEngine::attachAudioCapture(std::unique_ptr<media::IAudioCapture> audioCapture) {
    audioCapture_ = std::move(audioCapture);
}

void DefaultHostEngine::attachInputInjector(std::unique_ptr<input::IInputInjector> injector) {
    inputInjector_ = std::move(injector);
}

void DefaultHostEngine::attachVirtualGamepad(std::unique_ptr<input::IVirtualGamepad> gamepad) {
    if (gamepad) {
        virtualGamepads_.push_back(std::move(gamepad));
    }
}

core::Status DefaultHostEngine::start(const HostStartOptions& options) {
    if (running_) {
        return core::makeError(core::ErrorCode::AlreadyInitialized,
                               "Host engine is already running");
    }

    listeningPort_ = options.config.host.lanDiscoveryPort;
    activeSocketCount_ = 1U; // Phase 0 placeholder slot for LAN discovery/session socket
    activePairingCode_.clear();
    running_ = true;

    RP_LOG_INFO(core::LogCategory::Session,
                "Host engine started (headless={}, lan_port={}, allow_loopback={})",
                options.headless, listeningPort_, options.allowLoopback);
    return {};
}

void DefaultHostEngine::stop() noexcept {
    if (!running_ && activeResourceCount() == 0U) {
        return;
    }

    // Strict reverse-dependency teardown:
    // 1. Listening sockets & pairing tokens
    activeSocketCount_ = 0U;
    listeningPort_ = 0U;
    activePairingCode_.clear();

    // 2. Virtual gamepads & remote input injector (release all held inputs first)
    for (auto& pad : virtualGamepads_) {
        if (pad) {
            pad->disconnect();
        }
    }
    virtualGamepads_.clear();

    if (inputInjector_) {
        inputInjector_->releaseAllRemoteInputs();
        inputInjector_.reset();
    }
    security::g_remoteInputKilled.store(false, std::memory_order_release);

    // 3. Audio capture, video encoder, and screen capture
    if (audioCapture_) {
        audioCapture_->stop();
        audioCapture_.reset();
    }
    if (videoEncoder_) {
        videoEncoder_->shutdown();
        videoEncoder_.reset();
    }
    if (videoCapture_) {
        videoCapture_->shutdown();
        videoCapture_.reset();
    }

    if (running_) {
        running_ = false;
        RP_LOG_INFO(core::LogCategory::Session, "Host engine stopped and all resources released");
    }
}

bool DefaultHostEngine::isRunning() const noexcept {
    return running_;
}

std::size_t DefaultHostEngine::activeResourceCount() const noexcept {
    std::size_t count = activeSocketCount_;
    if (videoCapture_) {
        ++count;
    }
    if (videoEncoder_) {
        ++count;
    }
    if (audioCapture_) {
        ++count;
    }
    if (inputInjector_) {
        ++count;
    }
    count += virtualGamepads_.size();
    return count;
}

std::string_view DefaultHostEngine::activePairingCode() const noexcept {
    return activePairingCode_;
}

std::uint16_t DefaultHostEngine::listeningPort() const noexcept {
    return listeningPort_;
}

protocol::SessionState DefaultHostEngine::sessionState() const noexcept {
    return running_ ? protocol::SessionState::DiscoveringOrSignaling : protocol::SessionState::Idle;
}

} // namespace remoteplay::host
