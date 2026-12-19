#include "remoteplay/guest/GuestEngine.hpp"

#include "remoteplay/core/Logging.hpp"

namespace remoteplay::guest {

DefaultGuestEngine::~DefaultGuestEngine() {
    stop();
}

void DefaultGuestEngine::attachVideoDecoder(std::unique_ptr<media::IVideoDecoder> decoder) {
    videoDecoder_ = std::move(decoder);
}

void DefaultGuestEngine::attachVideoRenderer(std::unique_ptr<media::IVideoRenderer> renderer) {
    videoRenderer_ = std::move(renderer);
}

void DefaultGuestEngine::attachAudioRenderer(std::unique_ptr<media::IAudioRenderer> audioRenderer) {
    audioRenderer_ = std::move(audioRenderer);
}

core::Status DefaultGuestEngine::start(const GuestStartOptions& options) {
    if (running_) {
        return core::makeError(core::ErrorCode::AlreadyInitialized,
                               "Guest engine is already running");
    }

    running_ = true;
    inputHooksActive_ = true; // Phase 0 placeholder for Guest SDL3 input capture hook
    RP_LOG_INFO(core::LogCategory::Session, "Guest engine started (allow_loopback={})",
                options.allowLoopback);

    if (options.initialTarget.has_value()) {
        auto st = connect(*options.initialTarget);
        if (!st.has_value()) {
            stop();
            return st;
        }
    }

    return {};
}

void DefaultGuestEngine::stop() noexcept {
    if (!running_ && activeResourceCount() == 0U) {
        return;
    }

    // Strict reverse-dependency teardown:
    // 1. Input hooks & active network connection
    inputHooksActive_ = false;
    disconnect();

    // 2. Audio renderer, swapchain video renderer, hardware decoder
    if (audioRenderer_) {
        audioRenderer_->shutdown();
        audioRenderer_.reset();
    }
    if (videoRenderer_) {
        videoRenderer_->shutdown();
        videoRenderer_.reset();
    }
    if (videoDecoder_) {
        videoDecoder_->shutdown();
        videoDecoder_.reset();
    }

    if (running_) {
        running_ = false;
        RP_LOG_INFO(core::LogCategory::Session, "Guest engine stopped and all resources released");
    }
}

core::Status DefaultGuestEngine::connect(const ConnectTarget& target) {
    if (!running_) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "Guest engine must be started before connecting");
    }
    if (target.pairingCode.empty() && target.hostAddress.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "ConnectTarget requires either a pairingCode or hostAddress");
    }

    activeTarget_ = target;
    connected_ = true;
    RP_LOG_INFO(core::LogCategory::Session, "Guest engine queued connection (code='{}', host='{}')",
                target.pairingCode, target.hostAddress);
    return {};
}

void DefaultGuestEngine::disconnect() noexcept {
    if (connected_) {
        connected_ = false;
        activeTarget_.reset();
        RP_LOG_INFO(core::LogCategory::Session, "Guest engine disconnected from remote host");
    }
}

bool DefaultGuestEngine::isRunning() const noexcept {
    return running_;
}

bool DefaultGuestEngine::isConnected() const noexcept {
    return connected_;
}

std::size_t DefaultGuestEngine::activeResourceCount() const noexcept {
    std::size_t count = inputHooksActive_ ? 1U : 0U;
    if (videoDecoder_) {
        ++count;
    }
    if (videoRenderer_) {
        ++count;
    }
    if (audioRenderer_) {
        ++count;
    }
    return count;
}

protocol::SessionState DefaultGuestEngine::sessionState() const noexcept {
    if (!running_) {
        return protocol::SessionState::Idle;
    }
    return connected_ ? protocol::SessionState::Streaming
                      : protocol::SessionState::DiscoveringOrSignaling;
}

} // namespace remoteplay::guest
