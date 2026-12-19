#pragma once

#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace remoteplay::guest {

/// Target host connection parameters for Guest mode.
struct ConnectTarget {
    std::string pairingCode{};
    std::string hostAddress{};
    std::uint16_t port{0};
    std::optional<core::DeviceId> targetDeviceId{};

    [[nodiscard]] bool operator==(const ConnectTarget&) const = default;
};

struct GuestStartOptions {
    core::AppConfig config{};
    bool allowLoopback{false};
    std::optional<ConnectTarget> initialTarget{};
};

/// Isolated Guest engine interface owning hardware video decoding, swapchain rendering,
/// audio playback, and local input capture hooks.
class IGuestEngine {
public:
    virtual ~IGuestEngine() = default;

    IGuestEngine(const IGuestEngine&) = delete;
    IGuestEngine& operator=(const IGuestEngine&) = delete;
    IGuestEngine(IGuestEngine&&) = delete;
    IGuestEngine& operator=(IGuestEngine&&) = delete;

    [[nodiscard]] virtual core::Status start(const GuestStartOptions& options) = 0;
    virtual void stop() noexcept = 0;

    [[nodiscard]] virtual core::Status connect(const ConnectTarget& target) = 0;
    virtual void disconnect() noexcept = 0;

    [[nodiscard]] virtual bool isRunning() const noexcept = 0;
    [[nodiscard]] virtual bool isConnected() const noexcept = 0;
    [[nodiscard]] virtual std::size_t activeResourceCount() const noexcept = 0;
    [[nodiscard]] virtual protocol::SessionState sessionState() const noexcept {
        if (!isRunning()) {
            return protocol::SessionState::Idle;
        }
        return isConnected() ? protocol::SessionState::Streaming
                             : protocol::SessionState::DiscoveringOrSignaling;
    }

protected:
    IGuestEngine() = default;
};

/// Default Guest engine implementation managing deterministic reverse-order teardown
/// of all Guest-only resources (input hooks -> session -> audio -> renderer -> decoder).
class DefaultGuestEngine final : public IGuestEngine {
public:
    DefaultGuestEngine() = default;
    ~DefaultGuestEngine() override;

    void attachVideoDecoder(std::unique_ptr<media::IVideoDecoder> decoder);
    void attachVideoRenderer(std::unique_ptr<media::IVideoRenderer> renderer);
    void attachAudioRenderer(std::unique_ptr<media::IAudioRenderer> audioRenderer);

    [[nodiscard]] core::Status start(const GuestStartOptions& options) override;
    void stop() noexcept override;

    [[nodiscard]] core::Status connect(const ConnectTarget& target) override;
    void disconnect() noexcept override;

    [[nodiscard]] bool isRunning() const noexcept override;
    [[nodiscard]] bool isConnected() const noexcept override;
    [[nodiscard]] std::size_t activeResourceCount() const noexcept override;
    [[nodiscard]] protocol::SessionState sessionState() const noexcept override;

private:
    bool running_{false};
    bool connected_{false};
    bool inputHooksActive_{false};
    std::optional<ConnectTarget> activeTarget_{};

    std::unique_ptr<media::IVideoDecoder> videoDecoder_{};
    std::unique_ptr<media::IVideoRenderer> videoRenderer_{};
    std::unique_ptr<media::IAudioRenderer> audioRenderer_{};
};

} // namespace remoteplay::guest
