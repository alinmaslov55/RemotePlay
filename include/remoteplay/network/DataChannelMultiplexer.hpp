#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>

namespace remoteplay::network {

/// Reason why the multiplexer declared the remote peer dead and triggered Host input reset.
enum class DeadPeerReason : std::uint8_t {
    None = 0,
    HeartbeatTimeout = 1,
    PeerRequestedDisconnect = 2,
    ControlChannelClosed = 3,
    PeerConnectionLost = 4,
    MalformedPeerPolicyViolation = 5,
};

[[nodiscard]] std::string_view deadPeerReasonName(DeadPeerReason reason) noexcept;

/// Heartbeat watchdog parameters enforcing dead-peer detection within <= 2.0 seconds.
struct HeartbeatConfig {
    bool enabled{true};
    bool runBackgroundMonitor{true};
    std::uint32_t intervalMs{250U};     ///< Ping cadence over `control` channel
    std::uint32_t deadTimeoutMs{1500U}; ///< Clamped strictly <= 2000 ms (2.0 s acceptance gate)
};

struct DataChannelMuxConfig {
    /// True on the Offerer (creates all 4 canonical SCTP channels); false on Answerer (accepts
    /// them).
    bool isInitiator{true};
    HeartbeatConfig heartbeat{};
    /// Malformed/oversized inbound messages allowed before disconnecting a misbehaving peer.
    std::uint32_t maxMalformedStrikes{16U};
    /// Optional per-channel limit overrides (maxMessageBytes clamped to hard security ceilings).
    std::array<protocol::DataChannelSpec, protocol::kDataChannelCount> specs = {
        protocol::defaultChannelSpec(protocol::DataChannelKind::Control),
        protocol::defaultChannelSpec(protocol::DataChannelKind::InputRealtime),
        protocol::defaultChannelSpec(protocol::DataChannelKind::InputReliable),
        protocol::defaultChannelSpec(protocol::DataChannelKind::Telemetry),
    };
};

struct ChannelRuntimeStats {
    std::uint64_t messagesSent{0};
    std::uint64_t messagesReceived{0};
    std::uint64_t bytesSent{0};
    std::uint64_t bytesReceived{0};
    std::uint64_t rejectedOversizedTx{0};
    std::uint64_t rejectedOversizedRx{0};
    std::uint64_t droppedBackpressure{0};
    bool isOpen{false};
    bool isOrdered{true};
    std::optional<std::uint32_t> maxRetransmits{};
};

struct DataChannelMuxStats {
    std::array<ChannelRuntimeStats, protocol::kDataChannelCount> channels{};
    std::uint64_t heartbeatsSent{0};
    std::uint64_t heartbeatsReceived{0};
    std::uint64_t unknownChannelsRejected{0};
    std::uint64_t malformedStrikes{0};
    std::int64_t smoothedRttUs{0};
    bool deadPeerTriggered{false};
    DeadPeerReason lastDeadPeerReason{DeadPeerReason::None};
};

/// Abstract single-channel transport endpoint wrapped by DataChannelMultiplexer.
/// Production uses the built-in SCTP DataChannel adapter; tests may inject deterministic lossy
/// endpoints to verify 0 ms HoL delay under 5% loss and priority preemption.
class IChannelEndpoint {
public:
    using VoidCallback = std::function<void()>;
    using BinaryCallback = std::function<void(std::span<const std::byte>)>;

    virtual ~IChannelEndpoint() = default;

    [[nodiscard]] virtual core::Status sendBinary(std::span<const std::byte> payload) = 0;
    [[nodiscard]] virtual bool isOpen() const noexcept = 0;
    [[nodiscard]] virtual std::size_t bufferedAmount() const noexcept = 0;
    [[nodiscard]] virtual bool isOrdered() const noexcept = 0;
    [[nodiscard]] virtual std::optional<std::uint32_t> maxRetransmits() const noexcept = 0;
    [[nodiscard]] virtual std::string label() const = 0;

    virtual void onOpen(VoidCallback callback) = 0;
    virtual void onClosed(VoidCallback callback) = 0;
    virtual void onBinaryMessage(BinaryCallback callback) = 0;
    virtual void close() noexcept = 0;
};

/// Multi-channel SCTP DataChannel multiplexer managing `control`, `input-realtime`,
/// `input-reliable`, and `telemetry` with strict priority scheduling, per-channel DoS limits,
/// and a <= 2.0 s dead-peer heartbeat watchdog triggering immediate Host input reset.
class DataChannelMultiplexer final {
public:
    using VoidCallback = std::function<void()>;
    using ChannelCallback = std::function<void(protocol::DataChannelKind)>;
    using MessageCallback = std::function<void(std::span<const std::byte>)>;
    using TelemetryCallback = std::function<void(const protocol::TelemetryReportMessage&)>;
    using DisconnectCallback = std::function<void(const protocol::DisconnectMessage&)>;
    using PermissionCallback = std::function<void(const protocol::PermissionUpdateMessage&)>;
    using CursorVisibilityCallback = std::function<void(const protocol::CursorVisibilityMessage&)>;
    using CursorShapeCallback = std::function<void(const protocol::CursorShapeMessage&)>;
    using CursorPositionCallback = std::function<void(const protocol::CursorPositionMessage&)>;
    using QualityAlertCallback = std::function<void(const protocol::QualityAlertMessage&)>;
    using DeadPeerCallback = std::function<void(DeadPeerReason)>;

    struct Impl;

    DataChannelMultiplexer();
    ~DataChannelMultiplexer();

    DataChannelMultiplexer(const DataChannelMultiplexer&) = delete;
    DataChannelMultiplexer& operator=(const DataChannelMultiplexer&) = delete;
    DataChannelMultiplexer(DataChannelMultiplexer&&) = delete;
    DataChannelMultiplexer& operator=(DataChannelMultiplexer&&) = delete;

    /// Attaches to a live NET-001 PeerConnection (creating the 4 SCTP channels if initiator, or
    /// binding & validating incoming canonical channels if responder).
    [[nodiscard]] core::Status attachToPeerConnection(PeerConnection& pc,
                                                      const DataChannelMuxConfig& config);

    /// Attaches 4 custom IChannelEndpoint instances indexed by DataChannelKind (for unit/loss
    /// tests).
    [[nodiscard]] core::Status attachCustomEndpoints(
        std::array<std::shared_ptr<IChannelEndpoint>, protocol::kDataChannelCount> endpoints,
        const DataChannelMuxConfig& config);

    void shutdown() noexcept;

    /// Validates strict maxMessageBytes & backpressure limits, then sends immediately on `channel`.
    [[nodiscard]] core::Status send(protocol::DataChannelKind channel,
                                    std::span<const std::byte> payload);

    /// Enqueues a validated message into the strict-priority outbound scheduler.
    [[nodiscard]] core::Status enqueuePrioritized(protocol::DataChannelKind channel,
                                                  std::span<const std::byte> payload);

    /// Drains queued outbound messages strictly in priority order:
    /// Control (0) -> InputRealtime (1) -> InputReliable (2) -> Telemetry (3).
    std::size_t flushPrioritized(std::size_t maxMessages = 64U);

    // Typed convenience senders over `control` and `telemetry`
    [[nodiscard]] core::Status sendDisconnectImmediate(std::uint16_t reasonCode = 0U);
    [[nodiscard]] core::Status sendPermissionUpdate(std::uint32_t permissionMask,
                                                    std::uint32_t epoch);
    [[nodiscard]] core::Status sendCursorVisibility(bool visible, std::uint32_t sequence);
    [[nodiscard]] core::Status sendCursorShape(const protocol::CursorShapeMessage& shape);
    [[nodiscard]] core::Status sendCursorPosition(const protocol::CursorPositionMessage& pos);
    [[nodiscard]] core::Status sendQualityAlert(const protocol::QualityAlertMessage& alert);
    [[nodiscard]] core::Status sendTelemetry(const protocol::TelemetryReportMessage& report);

    // Callbacks (safe to register before attach or at runtime)
    void onChannelOpen(ChannelCallback callback);
    void onAllChannelsOpen(VoidCallback callback);
    void onInputRealtime(MessageCallback callback);
    void onInputReliable(MessageCallback callback);
    void onControlMessage(MessageCallback callback);
    void onTelemetry(TelemetryCallback callback);
    void onDisconnectReceived(DisconnectCallback callback);
    void onPermissionUpdateReceived(PermissionCallback callback);
    void onCursorVisibilityReceived(CursorVisibilityCallback callback);
    void onCursorShapeReceived(CursorShapeCallback callback);
    void onCursorPositionReceived(CursorPositionCallback callback);
    void onQualityAlertReceived(QualityAlertCallback callback);
    /// Guaranteed exactly-once callback firing within <= 2.0 s on dead peer / disconnect so Host
    /// immediately calls IInputInjector::releaseAllRemoteInputs() and resets virtual gamepads.
    void onDeadPeer(DeadPeerCallback callback);

    /// Advances heartbeat ping & timeout checks (called automatically by monitor thread or
    /// manually).
    void tickHeartbeat(std::int64_t nowUs);

    /// Test helper: when true, suppresses automatic HeartbeatPong replies to simulate a network
    /// blackhole.
    void setSuppressHeartbeatRepliesForTesting(bool suppress) noexcept;

    [[nodiscard]] bool isChannelOpen(protocol::DataChannelKind channel) const noexcept;
    [[nodiscard]] bool allChannelsOpen() const noexcept;
    [[nodiscard]] bool isPeerAlive() const noexcept;
    [[nodiscard]] DataChannelMuxStats stats() const noexcept;

private:
    std::shared_ptr<Impl> impl_;
};

} // namespace remoteplay::network
