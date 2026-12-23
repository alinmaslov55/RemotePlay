#include "remoteplay/network/DataChannelMultiplexer.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace remoteplay::network {

namespace {

constexpr std::size_t kMaxPrioritizedQueueDepthPerLane = 256U;
constexpr std::size_t kHardMaxControlBytes = 65536U;
constexpr std::size_t kHardMaxInputRealtimeBytes = 1024U;
constexpr std::size_t kHardMaxInputReliableBytes = 16384U;
constexpr std::size_t kHardMaxTelemetryBytes = 16384U;

[[nodiscard]] constexpr std::size_t kindIndex(protocol::DataChannelKind kind) noexcept {
    return static_cast<std::size_t>(kind);
}

[[nodiscard]] constexpr std::size_t hardCeilingFor(protocol::DataChannelKind kind) noexcept {
    switch (kind) {
    case protocol::DataChannelKind::Control:
        return kHardMaxControlBytes;
    case protocol::DataChannelKind::InputRealtime:
        return kHardMaxInputRealtimeBytes;
    case protocol::DataChannelKind::InputReliable:
        return kHardMaxInputReliableBytes;
    case protocol::DataChannelKind::Telemetry:
        return kHardMaxTelemetryBytes;
    }
    return kHardMaxControlBytes;
}

/// Adapts a live NET-001 SCTP DataChannel to IChannelEndpoint.
class SctpDataChannelEndpoint final : public IChannelEndpoint {
public:
    explicit SctpDataChannelEndpoint(std::shared_ptr<DataChannel> dc) : dc_(std::move(dc)) {}

    core::Status sendBinary(std::span<const std::byte> payload) override {
        return dc_ ? dc_->sendBinary(payload)
                   : core::makeError(core::ErrorCode::InvalidState, "DataChannel unavailable");
    }

    bool isOpen() const noexcept override {
        return dc_ && dc_->isOpen();
    }

    std::size_t bufferedAmount() const noexcept override {
        return dc_ ? dc_->bufferedAmount() : 0U;
    }

    bool isOrdered() const noexcept override {
        return dc_ ? dc_->isOrdered() : true;
    }

    std::optional<std::uint32_t> maxRetransmits() const noexcept override {
        return dc_ ? dc_->maxRetransmits() : std::nullopt;
    }

    std::string label() const override {
        return dc_ ? dc_->label() : std::string{};
    }

    void onOpen(VoidCallback callback) override {
        if (dc_) {
            dc_->onOpen(std::move(callback));
        }
    }

    void onClosed(VoidCallback callback) override {
        if (dc_) {
            dc_->onClosed(std::move(callback));
        }
    }

    void onBinaryMessage(BinaryCallback callback) override {
        if (dc_) {
            dc_->onBinaryMessage(std::move(callback));
        }
    }

    void close() noexcept override {
        if (dc_) {
            dc_->close();
        }
    }

private:
    std::shared_ptr<DataChannel> dc_;
};

} // namespace

std::string_view deadPeerReasonName(DeadPeerReason reason) noexcept {
    switch (reason) {
    case DeadPeerReason::None:
        return "None";
    case DeadPeerReason::HeartbeatTimeout:
        return "HeartbeatTimeout";
    case DeadPeerReason::PeerRequestedDisconnect:
        return "PeerRequestedDisconnect";
    case DeadPeerReason::ControlChannelClosed:
        return "ControlChannelClosed";
    case DeadPeerReason::PeerConnectionLost:
        return "PeerConnectionLost";
    case DeadPeerReason::MalformedPeerPolicyViolation:
        return "MalformedPeerPolicyViolation";
    }
    return "Unknown";
}

struct DataChannelMultiplexer::Impl {
    struct LaneState {
        std::shared_ptr<IChannelEndpoint> endpoint{};
        std::deque<std::vector<std::byte>> outboundQueue{};
        std::atomic<std::uint64_t> messagesSent{0};
        std::atomic<std::uint64_t> messagesReceived{0};
        std::atomic<std::uint64_t> bytesSent{0};
        std::atomic<std::uint64_t> bytesReceived{0};
        std::atomic<std::uint64_t> rejectedOversizedTx{0};
        std::atomic<std::uint64_t> rejectedOversizedRx{0};
        std::atomic<std::uint64_t> droppedBackpressure{0};
        std::atomic<bool> isOpen{false};
    };

    DataChannelMuxConfig config{};
    mutable std::mutex mutex{};
    std::array<LaneState, protocol::kDataChannelCount> lanes{};

    std::atomic<bool> attached{false};
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> allOpenNotified{false};
    std::atomic<bool> controlEverOpened{false};
    std::atomic<bool> deadPeerFired{false};
    std::atomic<bool> suppressRepliesForTesting{false};

    std::atomic<std::int64_t> lastPeerActivityUs{0};
    std::atomic<std::int64_t> lastPingSentUs{0};
    std::atomic<std::uint32_t> nextPingSeq{1U};
    std::atomic<std::uint64_t> heartbeatsSent{0};
    std::atomic<std::uint64_t> heartbeatsReceived{0};
    std::atomic<std::uint64_t> unknownChannelsRejected{0};
    std::atomic<std::uint64_t> malformedStrikes{0};
    std::atomic<std::int64_t> smoothedRttUs{0};
    std::atomic<DeadPeerReason> lastDeadReason{DeadPeerReason::None};

    ChannelCallback onChannelOpenCb{};
    VoidCallback onAllChannelsOpenCb{};
    MessageCallback onInputRealtimeCb{};
    MessageCallback onInputReliableCb{};
    MessageCallback onControlCb{};
    TelemetryCallback onTelemetryCb{};
    DisconnectCallback onDisconnectCb{};
    PermissionCallback onPermissionCb{};
    CursorVisibilityCallback onCursorVisibilityCb{};
    CursorShapeCallback onCursorShapeCb{};
    CursorPositionCallback onCursorPositionCb{};
    QualityAlertCallback onQualityAlertCb{};
    DeadPeerCallback onDeadPeerCb{};

    std::jthread monitorThread{};

    void sanitizeConfig(const DataChannelMuxConfig& in) {
        config = in;
        // Enforce hard <= 2.0 s acceptance ceiling on dead-peer timeout
        config.heartbeat.deadTimeoutMs =
            std::clamp<std::uint32_t>(config.heartbeat.deadTimeoutMs, 100U, 2000U);
        config.heartbeat.intervalMs = std::clamp<std::uint32_t>(
            config.heartbeat.intervalMs, 20U, std::max(20U, config.heartbeat.deadTimeoutMs / 2U));

        for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
            const auto kind = static_cast<protocol::DataChannelKind>(i);
            const auto def = protocol::defaultChannelSpec(kind);
            auto& spec = config.specs[i];
            spec.kind = kind;
            spec.label = def.label;
            spec.priority = def.priority;
            if (spec.maxMessageBytes == 0U || spec.maxMessageBytes > hardCeilingFor(kind)) {
                spec.maxMessageBytes = def.maxMessageBytes;
            }
            if (spec.maxBufferedBytes == 0U) {
                spec.maxBufferedBytes = def.maxBufferedBytes;
            }
        }
    }

    void resetCounters() noexcept {
        allOpenNotified.store(false, std::memory_order_release);
        controlEverOpened.store(false, std::memory_order_release);
        deadPeerFired.store(false, std::memory_order_release);
        lastPeerActivityUs.store(0, std::memory_order_release);
        lastPingSentUs.store(0, std::memory_order_release);
        nextPingSeq.store(1U, std::memory_order_release);
        heartbeatsSent.store(0U, std::memory_order_relaxed);
        heartbeatsReceived.store(0U, std::memory_order_relaxed);
        unknownChannelsRejected.store(0U, std::memory_order_relaxed);
        malformedStrikes.store(0U, std::memory_order_relaxed);
        smoothedRttUs.store(0, std::memory_order_relaxed);
        lastDeadReason.store(DeadPeerReason::None, std::memory_order_release);
        for (auto& lane : lanes) {
            lane.outboundQueue.clear();
            lane.messagesSent.store(0U, std::memory_order_relaxed);
            lane.messagesReceived.store(0U, std::memory_order_relaxed);
            lane.bytesSent.store(0U, std::memory_order_relaxed);
            lane.bytesReceived.store(0U, std::memory_order_relaxed);
            lane.rejectedOversizedTx.store(0U, std::memory_order_relaxed);
            lane.rejectedOversizedRx.store(0U, std::memory_order_relaxed);
            lane.droppedBackpressure.store(0U, std::memory_order_relaxed);
            lane.isOpen.store(false, std::memory_order_release);
        }
    }

    void triggerDeadPeer(DeadPeerReason reason) {
        if (shuttingDown.load(std::memory_order_acquire)) {
            return;
        }
        if (deadPeerFired.exchange(true, std::memory_order_acq_rel)) {
            return; // Guaranteed exactly-once
        }
        lastDeadReason.store(reason, std::memory_order_release);

        RP_LOG_WARN(core::LogCategory::Network,
                    "DataChannelMultiplexer detected dead peer (reason={}) — triggering immediate "
                    "input reset",
                    deadPeerReasonName(reason));

        DeadPeerCallback cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            cb = onDeadPeerCb;
        }
        if (cb) {
            cb(reason);
        }

        // On policy violation, proactively tear down all channels
        if (reason == DeadPeerReason::MalformedPeerPolicyViolation) {
            std::array<std::shared_ptr<IChannelEndpoint>, protocol::kDataChannelCount> toClose;
            {
                std::lock_guard<std::mutex> lock(mutex);
                for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
                    toClose[i] = lanes[i].endpoint;
                }
            }
            for (auto& ep : toClose) {
                if (ep) {
                    ep->close();
                }
            }
        }
    }

    void recordMalformedStrike(protocol::DataChannelKind kind, const char* detail) {
        const std::uint64_t strikes =
            malformedStrikes.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        RP_LOG_WARN(core::LogCategory::Security,
                    "Malformed inbound DataChannel message on '{}' ({}, strike {}/{})",
                    config.specs[kindIndex(kind)].label, detail, strikes,
                    config.maxMalformedStrikes);
        if (config.maxMalformedStrikes > 0U && strikes >= config.maxMalformedStrikes) {
            triggerDeadPeer(DeadPeerReason::MalformedPeerPolicyViolation);
        }
    }

    void handleChannelOpened(protocol::DataChannelKind kind) {
        auto& lane = lanes[kindIndex(kind)];
        lane.isOpen.store(true, std::memory_order_release);

        if (kind == protocol::DataChannelKind::Control) {
            const std::int64_t now = core::nowUs();
            lastPeerActivityUs.store(now, std::memory_order_release);
            controlEverOpened.store(true, std::memory_order_release);
        }

        ChannelCallback openCb;
        VoidCallback allOpenCb;
        bool triggerAllOpen = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            openCb = onChannelOpenCb;
            bool allOpen = true;
            for (const auto& l : lanes) {
                if (!l.isOpen.load(std::memory_order_acquire)) {
                    allOpen = false;
                    break;
                }
            }
            if (allOpen && !allOpenNotified.exchange(true, std::memory_order_acq_rel)) {
                triggerAllOpen = true;
                allOpenCb = onAllChannelsOpenCb;
            }
        }

        if (openCb) {
            openCb(kind);
        }
        if (triggerAllOpen && allOpenCb) {
            allOpenCb();
        }
    }

    void handleChannelClosed(protocol::DataChannelKind kind) {
        lanes[kindIndex(kind)].isOpen.store(false, std::memory_order_release);
        if (kind == protocol::DataChannelKind::Control &&
            controlEverOpened.load(std::memory_order_acquire) &&
            !shuttingDown.load(std::memory_order_acquire)) {
            triggerDeadPeer(DeadPeerReason::ControlChannelClosed);
        }
    }

    core::Status sendDirect(protocol::DataChannelKind kind, std::span<const std::byte> payload) {
        const std::size_t idx = kindIndex(kind);
        const auto& spec = config.specs[idx];
        auto& lane = lanes[idx];

        if (payload.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "DataChannel payload must not be empty");
        }
        if (payload.size() > spec.maxMessageBytes) {
            lane.rejectedOversizedTx.fetch_add(1U, std::memory_order_relaxed);
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "DataChannel TX payload exceeds channel maxMessageBytes");
        }

        std::shared_ptr<IChannelEndpoint> ep;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ep = lane.endpoint;
        }
        if (!ep || !ep->isOpen()) {
            return core::makeError(core::ErrorCode::InvalidState, "DataChannel is not open");
        }

        // Bufferbloat guard: shed unreliable messages immediately if SCTP send buffer exceeds
        // budget
        const bool unreliable = !spec.ordered && spec.maxRetransmits.has_value();
        if (ep->bufferedAmount() > spec.maxBufferedBytes) {
            lane.droppedBackpressure.fetch_add(1U, std::memory_order_relaxed);
            if (unreliable) {
                return {}; // Shed stale unreliable traffic silently instead of queuing lag
            }
            return core::makeError(core::ErrorCode::NetworkError,
                                   "Reliable DataChannel send buffer saturated");
        }

        auto status = ep->sendBinary(payload);
        if (status.has_value()) {
            lane.messagesSent.fetch_add(1U, std::memory_order_relaxed);
            lane.bytesSent.fetch_add(payload.size(), std::memory_order_relaxed);
        }
        return status;
    }

    void handleInboundMessage(protocol::DataChannelKind kind, std::span<const std::byte> payload) {
        if (shuttingDown.load(std::memory_order_acquire)) {
            return;
        }

        const std::size_t idx = kindIndex(kind);
        const auto& spec = config.specs[idx];
        auto& lane = lanes[idx];

        // Strict per-channel RX DoS bound
        if (payload.size() > spec.maxMessageBytes) {
            lane.rejectedOversizedRx.fetch_add(1U, std::memory_order_relaxed);
            recordMalformedStrike(kind, "oversized RX payload");
            return;
        }

        lane.messagesReceived.fetch_add(1U, std::memory_order_relaxed);
        lane.bytesReceived.fetch_add(payload.size(), std::memory_order_relaxed);

        const std::int64_t now = core::nowUs();

        switch (kind) {
        case protocol::DataChannelKind::Control: {
            lastPeerActivityUs.store(now, std::memory_order_release);

            protocol::ControlMessageType msgType{};
            std::uint16_t msgLen = 0U;
            if (protocol::peekControlMessageType(payload, msgType, msgLen)) {
                if (msgType == protocol::ControlMessageType::HeartbeatPing) {
                    protocol::HeartbeatPingMessage ping{};
                    if (protocol::parseHeartbeatPing(payload, ping)) {
                        heartbeatsReceived.fetch_add(1U, std::memory_order_relaxed);
                        if (!suppressRepliesForTesting.load(std::memory_order_acquire)) {
                            std::array<std::byte, protocol::kHeartbeatPongBytes> pongBuf{};
                            const protocol::HeartbeatPongMessage pong{
                                .sequence = ping.sequence,
                                .echoTimestampUs = ping.senderTimestampUs,
                                .responderTimestampUs = now,
                            };
                            if (protocol::serializeHeartbeatPong(pongBuf, pong)) {
                                (void)sendDirect(protocol::DataChannelKind::Control, pongBuf);
                            }
                        }
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::HeartbeatPong) {
                    protocol::HeartbeatPongMessage pong{};
                    if (protocol::parseHeartbeatPong(payload, pong)) {
                        heartbeatsReceived.fetch_add(1U, std::memory_order_relaxed);
                        if (now >= pong.echoTimestampUs && pong.echoTimestampUs > 0) {
                            const std::int64_t sampleRtt = now - pong.echoTimestampUs;
                            const std::int64_t prev = smoothedRttUs.load(std::memory_order_relaxed);
                            const std::int64_t updated =
                                (prev == 0) ? sampleRtt : ((prev * 7 + sampleRtt) / 8);
                            smoothedRttUs.store(updated, std::memory_order_relaxed);
                        }
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::DisconnectImmediate) {
                    protocol::DisconnectMessage disc{};
                    if (protocol::parseDisconnect(payload, disc)) {
                        DisconnectCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            cb = onDisconnectCb;
                        }
                        if (cb) {
                            cb(disc);
                        }
                        triggerDeadPeer(DeadPeerReason::PeerRequestedDisconnect);
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::PermissionUpdate) {
                    protocol::PermissionUpdateMessage perm{};
                    if (protocol::parsePermissionUpdate(payload, perm)) {
                        PermissionCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            cb = onPermissionCb;
                        }
                        if (cb) {
                            cb(perm);
                        }
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::CursorVisibility) {
                    protocol::CursorVisibilityMessage cur{};
                    if (protocol::parseCursorVisibility(payload, cur)) {
                        CursorVisibilityCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            cb = onCursorVisibilityCb;
                        }
                        if (cb) {
                            cb(cur);
                        }
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::CursorShape) {
                    protocol::CursorShapeMessage shape{};
                    if (protocol::parseCursorShape(payload, shape)) {
                        CursorShapeCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            cb = onCursorShapeCb;
                        }
                        if (cb) {
                            cb(shape);
                        }
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::CursorPosition) {
                    protocol::CursorPositionMessage pos{};
                    if (protocol::parseCursorPosition(payload, pos)) {
                        CursorPositionCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            cb = onCursorPositionCb;
                        }
                        if (cb) {
                            cb(pos);
                        }
                        return;
                    }
                } else if (msgType == protocol::ControlMessageType::QualityAlert) {
                    protocol::QualityAlertMessage alert{};
                    if (protocol::parseQualityAlert(payload, alert)) {
                        QualityAlertCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(mutex);
                            cb = onQualityAlertCb;
                        }
                        if (cb) {
                            cb(alert);
                        }
                        return;
                    }
                }
            }

            MessageCallback cb;
            {
                std::lock_guard<std::mutex> lock(mutex);
                cb = onControlCb;
            }
            if (cb) {
                cb(payload);
            }
            break;
        }
        case protocol::DataChannelKind::InputRealtime: {
            MessageCallback cb;
            {
                std::lock_guard<std::mutex> lock(mutex);
                cb = onInputRealtimeCb;
            }
            if (cb) {
                cb(payload);
            }
            break;
        }
        case protocol::DataChannelKind::InputReliable: {
            MessageCallback cb;
            {
                std::lock_guard<std::mutex> lock(mutex);
                cb = onInputReliableCb;
            }
            if (cb) {
                cb(payload);
            }
            break;
        }
        case protocol::DataChannelKind::Telemetry: {
            protocol::TelemetryReportMessage report{};
            if (!protocol::parseTelemetryReport(payload, report)) {
                recordMalformedStrike(kind, "invalid telemetry report length");
                return;
            }
            TelemetryCallback cb;
            {
                std::lock_guard<std::mutex> lock(mutex);
                cb = onTelemetryCb;
            }
            if (cb) {
                cb(report);
            }
            break;
        }
        }
    }

    void bindEndpoint(const std::weak_ptr<Impl>& selfWeak, protocol::DataChannelKind kind,
                      std::shared_ptr<IChannelEndpoint> ep) {
        const std::size_t idx = kindIndex(kind);
        {
            std::lock_guard<std::mutex> lock(mutex);
            lanes[idx].endpoint = ep;
        }

        ep->onOpen([selfWeak, kind]() {
            if (auto self = selfWeak.lock()) {
                self->handleChannelOpened(kind);
            }
        });

        ep->onClosed([selfWeak, kind]() {
            if (auto self = selfWeak.lock()) {
                self->handleChannelClosed(kind);
            }
        });

        ep->onBinaryMessage([selfWeak, kind](std::span<const std::byte> data) {
            if (auto self = selfWeak.lock()) {
                self->handleInboundMessage(kind, data);
            }
        });

        if (ep->isOpen()) {
            handleChannelOpened(kind);
        }
    }

    void tickHeartbeat(std::int64_t nowUs) {
        if (!config.heartbeat.enabled || shuttingDown.load(std::memory_order_acquire) ||
            deadPeerFired.load(std::memory_order_acquire)) {
            return;
        }
        if (!controlEverOpened.load(std::memory_order_acquire)) {
            return;
        }

        // 1) Check dead-peer timeout (guaranteed <= 2.0 s)
        const std::int64_t lastActivity = lastPeerActivityUs.load(std::memory_order_acquire);
        const std::int64_t timeoutUs =
            static_cast<std::int64_t>(config.heartbeat.deadTimeoutMs) * 1000LL;
        if (lastActivity > 0 && (nowUs - lastActivity) >= timeoutUs) {
            triggerDeadPeer(DeadPeerReason::HeartbeatTimeout);
            return;
        }

        // 2) Send periodic HeartbeatPing over `control` channel
        if (suppressRepliesForTesting.load(std::memory_order_acquire)) {
            return;
        }
        const std::int64_t intervalUs =
            static_cast<std::int64_t>(config.heartbeat.intervalMs) * 1000LL;
        const std::int64_t lastSent = lastPingSentUs.load(std::memory_order_acquire);
        if (lanes[kindIndex(protocol::DataChannelKind::Control)].isOpen.load(
                std::memory_order_acquire) &&
            (lastSent == 0 || (nowUs - lastSent) >= intervalUs)) {
            std::array<std::byte, protocol::kHeartbeatPingBytes> pingBuf{};
            const protocol::HeartbeatPingMessage ping{
                .sequence = nextPingSeq.fetch_add(1U, std::memory_order_relaxed),
                .senderTimestampUs = nowUs,
            };
            if (protocol::serializeHeartbeatPing(pingBuf, ping) &&
                sendDirect(protocol::DataChannelKind::Control, pingBuf).has_value()) {
                lastPingSentUs.store(nowUs, std::memory_order_release);
                heartbeatsSent.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    void startMonitorIfEnabled(const std::weak_ptr<Impl>& selfWeak) {
        if (!config.heartbeat.enabled || !config.heartbeat.runBackgroundMonitor) {
            return;
        }
        const std::uint32_t sleepMs =
            std::min<std::uint32_t>(25U, config.heartbeat.intervalMs / 2U);
        monitorThread = std::jthread([selfWeak, sleepMs](std::stop_token st) {
            while (!st.stop_requested()) {
                if (auto self = selfWeak.lock()) {
                    self->tickHeartbeat(core::nowUs());
                } else {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(std::max(5U, sleepMs)));
            }
        });
    }

    void teardown() noexcept {
        shuttingDown.store(true, std::memory_order_release);
        if (monitorThread.joinable()) {
            monitorThread.request_stop();
            monitorThread.join();
        }
        std::array<std::shared_ptr<IChannelEndpoint>, protocol::kDataChannelCount> toClose;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
                toClose[i] = std::move(lanes[i].endpoint);
                lanes[i].outboundQueue.clear();
                lanes[i].isOpen.store(false, std::memory_order_release);
            }
        }
        for (auto& ep : toClose) {
            if (ep) {
                ep->onOpen(nullptr);
                ep->onClosed(nullptr);
                ep->onBinaryMessage(nullptr);
                ep->close();
            }
        }
        attached.store(false, std::memory_order_release);
    }
};

DataChannelMultiplexer::DataChannelMultiplexer() : impl_(std::make_shared<Impl>()) {}

DataChannelMultiplexer::~DataChannelMultiplexer() {
    shutdown();
}

core::Status DataChannelMultiplexer::attachToPeerConnection(PeerConnection& pc,
                                                            const DataChannelMuxConfig& config) {
    shutdown();

    impl_->shuttingDown.store(false, std::memory_order_release);
    impl_->sanitizeConfig(config);
    impl_->resetCounters();

    const std::weak_ptr<Impl> selfWeak = impl_;

    if (impl_->config.isInitiator) {
        for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
            const auto& spec = impl_->config.specs[i];
            DataChannelConfig dcCfg{};
            dcCfg.label = std::string(spec.label);
            dcCfg.ordered = spec.ordered;
            dcCfg.maxRetransmits = spec.maxRetransmits;

            auto dcRes = pc.createDataChannel(dcCfg);
            if (!dcRes.has_value()) {
                shutdown();
                return std::unexpected(std::move(dcRes.error()));
            }
            auto endpoint = std::make_shared<SctpDataChannelEndpoint>(std::move(*dcRes));
            impl_->bindEndpoint(selfWeak, spec.kind, std::move(endpoint));
        }
    }

    // Always guard against unexpected/rogue incoming DataChannels on both Offerer and Answerer
    pc.onDataChannel([selfWeak](std::shared_ptr<DataChannel> dc) {
        auto self = selfWeak.lock();
        if (!self || !dc) {
            return;
        }
        const std::string lbl = dc->label();
        const auto kindOpt = protocol::parseDataChannelLabel(lbl);
        if (!kindOpt.has_value()) {
            self->unknownChannelsRejected.fetch_add(1U, std::memory_order_relaxed);
            RP_LOG_WARN(core::LogCategory::Security,
                        "Rejected rogue DataChannel with unrecognized label '{}'", lbl);
            dc->close();
            return;
        }

        const std::size_t idx = kindIndex(*kindOpt);
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            if (self->lanes[idx].endpoint != nullptr) {
                self->unknownChannelsRejected.fetch_add(1U, std::memory_order_relaxed);
                RP_LOG_WARN(core::LogCategory::Security,
                            "Rejected duplicate DataChannel for canonical label '{}'", lbl);
                dc->close();
                return;
            }
        }

        const auto& spec = self->config.specs[idx];
        if (dc->isOrdered() != spec.ordered) {
            RP_LOG_WARN(core::LogCategory::Security,
                        "Remote DataChannel '{}' ordering mismatch (expected ordered={}, got {})",
                        lbl, spec.ordered, dc->isOrdered());
        }

        auto endpoint = std::make_shared<SctpDataChannelEndpoint>(std::move(dc));
        self->bindEndpoint(selfWeak, *kindOpt, std::move(endpoint));
    });

    impl_->attached.store(true, std::memory_order_release);
    impl_->startMonitorIfEnabled(selfWeak);
    return {};
}

core::Status DataChannelMultiplexer::attachCustomEndpoints(
    std::array<std::shared_ptr<IChannelEndpoint>, protocol::kDataChannelCount> endpoints,
    const DataChannelMuxConfig& config) {
    shutdown();

    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        if (!endpoints[i]) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "All 4 IChannelEndpoint slots must be non-null");
        }
    }

    impl_->shuttingDown.store(false, std::memory_order_release);
    impl_->sanitizeConfig(config);
    impl_->resetCounters();

    const std::weak_ptr<Impl> selfWeak = impl_;
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        impl_->bindEndpoint(selfWeak, static_cast<protocol::DataChannelKind>(i),
                            std::move(endpoints[i]));
    }

    impl_->attached.store(true, std::memory_order_release);
    impl_->startMonitorIfEnabled(selfWeak);
    return {};
}

void DataChannelMultiplexer::shutdown() noexcept {
    if (impl_) {
        impl_->teardown();
    }
}

core::Status DataChannelMultiplexer::send(protocol::DataChannelKind channel,
                                          std::span<const std::byte> payload) {
    if (!impl_ || !impl_->attached.load(std::memory_order_acquire)) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "DataChannelMultiplexer is not attached");
    }
    return impl_->sendDirect(channel, payload);
}

core::Status DataChannelMultiplexer::enqueuePrioritized(protocol::DataChannelKind channel,
                                                        std::span<const std::byte> payload) {
    if (!impl_ || !impl_->attached.load(std::memory_order_acquire)) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "DataChannelMultiplexer is not attached");
    }
    const std::size_t idx = kindIndex(channel);
    const auto& spec = impl_->config.specs[idx];
    auto& lane = impl_->lanes[idx];

    if (payload.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "DataChannel payload must not be empty");
    }
    if (payload.size() > spec.maxMessageBytes) {
        lane.rejectedOversizedTx.fetch_add(1U, std::memory_order_relaxed);
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Queued DataChannel payload exceeds channel maxMessageBytes");
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (lane.outboundQueue.size() >= kMaxPrioritizedQueueDepthPerLane) {
        lane.droppedBackpressure.fetch_add(1U, std::memory_order_relaxed);
        if (!spec.ordered && spec.maxRetransmits.has_value()) {
            // Shed oldest stale unreliable packet to keep input-realtime / telemetry fresh
            lane.outboundQueue.pop_front();
        } else {
            return core::makeError(core::ErrorCode::NetworkError,
                                   "Reliable DataChannel outbound priority queue full");
        }
    }
    lane.outboundQueue.emplace_back(payload.begin(), payload.end());
    return {};
}

std::size_t DataChannelMultiplexer::flushPrioritized(std::size_t maxMessages) {
    if (!impl_ || !impl_->attached.load(std::memory_order_acquire)) {
        return 0U;
    }

    std::size_t flushed = 0U;
    while (flushed < maxMessages) {
        std::optional<protocol::DataChannelKind> chosenKind;
        std::vector<std::byte> msg;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            // Strict priority order: Control (0) -> InputRealtime (1) -> InputReliable (2) ->
            // Telemetry (3)
            for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
                if (!impl_->lanes[i].outboundQueue.empty() &&
                    impl_->lanes[i].isOpen.load(std::memory_order_acquire)) {
                    chosenKind = static_cast<protocol::DataChannelKind>(i);
                    msg = std::move(impl_->lanes[i].outboundQueue.front());
                    impl_->lanes[i].outboundQueue.pop_front();
                    break;
                }
            }
        }
        if (!chosenKind.has_value()) {
            break;
        }
        if (impl_->sendDirect(*chosenKind, msg).has_value()) {
            ++flushed;
        }
    }
    return flushed;
}

core::Status DataChannelMultiplexer::sendDisconnectImmediate(std::uint16_t reasonCode) {
    std::array<std::byte, protocol::kDisconnectMessageBytes> buf{};
    const protocol::DisconnectMessage msg{
        .reasonCode = reasonCode,
        .senderTimestampUs = core::nowUs(),
    };
    if (!protocol::serializeDisconnect(buf, msg)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize DisconnectMessage");
    }
    return send(protocol::DataChannelKind::Control, buf);
}

core::Status DataChannelMultiplexer::sendPermissionUpdate(std::uint32_t permissionMask,
                                                          std::uint32_t epoch) {
    std::array<std::byte, protocol::kPermissionUpdateBytes> buf{};
    const protocol::PermissionUpdateMessage msg{
        .permissionMask = permissionMask,
        .epoch = epoch,
    };
    if (!protocol::serializePermissionUpdate(buf, msg)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize PermissionUpdateMessage");
    }
    return send(protocol::DataChannelKind::Control, buf);
}

core::Status DataChannelMultiplexer::sendCursorVisibility(bool visible, std::uint32_t sequence) {
    std::array<std::byte, protocol::kCursorVisibilityBytes> buf{};
    const protocol::CursorVisibilityMessage msg{
        .visible = visible,
        .sequence = sequence,
    };
    if (!protocol::serializeCursorVisibility(buf, msg)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize CursorVisibilityMessage");
    }
    return send(protocol::DataChannelKind::Control, buf);
}

core::Status DataChannelMultiplexer::sendCursorShape(const protocol::CursorShapeMessage& shape) {
    constexpr std::size_t kMaxBuf = protocol::kControlHeaderBytes +
                                    protocol::kCursorShapeHeaderBytes +
                                    protocol::kMaxCursorShapePayloadBytes;
    std::vector<std::byte> buf(kMaxBuf);
    const std::size_t n = protocol::serializeCursorShape(buf, shape);
    if (n == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Failed to serialize CursorShapeMessage");
    }
    return send(protocol::DataChannelKind::Control, std::span<const std::byte>(buf.data(), n));
}

core::Status
DataChannelMultiplexer::sendCursorPosition(const protocol::CursorPositionMessage& pos) {
    std::array<std::byte, protocol::kCursorPositionBytes> buf{};
    if (!protocol::serializeCursorPosition(buf, pos)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize CursorPositionMessage");
    }
    return send(protocol::DataChannelKind::Control, buf);
}

core::Status DataChannelMultiplexer::sendQualityAlert(const protocol::QualityAlertMessage& alert) {
    std::array<std::byte, protocol::kControlHeaderBytes + protocol::kQualityAlertFixedBytes +
                              protocol::kMaxQualityAlertMessageBytes>
        buf{};
    const std::size_t n = protocol::serializeQualityAlert(buf, alert);
    if (n == 0U) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize QualityAlertMessage");
    }
    return send(protocol::DataChannelKind::Control, std::span<const std::byte>(buf.data(), n));
}

core::Status DataChannelMultiplexer::sendTelemetry(const protocol::TelemetryReportMessage& report) {
    std::array<std::byte, protocol::kTelemetryReportBytes> buf{};
    if (!protocol::serializeTelemetryReport(buf, report)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize TelemetryReportMessage");
    }
    return send(protocol::DataChannelKind::Telemetry, buf);
}

void DataChannelMultiplexer::onChannelOpen(ChannelCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onChannelOpenCb = std::move(callback);
}

void DataChannelMultiplexer::onAllChannelsOpen(VoidCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onAllChannelsOpenCb = std::move(callback);
}

void DataChannelMultiplexer::onInputRealtime(MessageCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onInputRealtimeCb = std::move(callback);
}

void DataChannelMultiplexer::onInputReliable(MessageCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onInputReliableCb = std::move(callback);
}

void DataChannelMultiplexer::onControlMessage(MessageCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onControlCb = std::move(callback);
}

void DataChannelMultiplexer::onTelemetry(TelemetryCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onTelemetryCb = std::move(callback);
}

void DataChannelMultiplexer::onDisconnectReceived(DisconnectCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onDisconnectCb = std::move(callback);
}

void DataChannelMultiplexer::onPermissionUpdateReceived(PermissionCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onPermissionCb = std::move(callback);
}

void DataChannelMultiplexer::onCursorVisibilityReceived(CursorVisibilityCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onCursorVisibilityCb = std::move(callback);
}

void DataChannelMultiplexer::onCursorShapeReceived(CursorShapeCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onCursorShapeCb = std::move(callback);
}

void DataChannelMultiplexer::onCursorPositionReceived(CursorPositionCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onCursorPositionCb = std::move(callback);
}

void DataChannelMultiplexer::onQualityAlertReceived(QualityAlertCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onQualityAlertCb = std::move(callback);
}

void DataChannelMultiplexer::onDeadPeer(DeadPeerCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->onDeadPeerCb = std::move(callback);
}

void DataChannelMultiplexer::tickHeartbeat(std::int64_t nowUs) {
    if (impl_) {
        impl_->tickHeartbeat(nowUs);
    }
}

void DataChannelMultiplexer::setSuppressHeartbeatRepliesForTesting(bool suppress) noexcept {
    if (impl_) {
        impl_->suppressRepliesForTesting.store(suppress, std::memory_order_release);
    }
}

bool DataChannelMultiplexer::isChannelOpen(protocol::DataChannelKind channel) const noexcept {
    return impl_ && impl_->lanes[kindIndex(channel)].isOpen.load(std::memory_order_acquire);
}

bool DataChannelMultiplexer::allChannelsOpen() const noexcept {
    if (!impl_) {
        return false;
    }
    for (const auto& lane : impl_->lanes) {
        if (!lane.isOpen.load(std::memory_order_acquire)) {
            return false;
        }
    }
    return true;
}

bool DataChannelMultiplexer::isPeerAlive() const noexcept {
    return impl_ && impl_->attached.load(std::memory_order_acquire) &&
           !impl_->deadPeerFired.load(std::memory_order_acquire);
}

DataChannelMuxStats DataChannelMultiplexer::stats() const noexcept {
    DataChannelMuxStats out{};
    if (!impl_) {
        return out;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        const auto& lane = impl_->lanes[i];
        auto& cs = out.channels[i];
        cs.messagesSent = lane.messagesSent.load(std::memory_order_relaxed);
        cs.messagesReceived = lane.messagesReceived.load(std::memory_order_relaxed);
        cs.bytesSent = lane.bytesSent.load(std::memory_order_relaxed);
        cs.bytesReceived = lane.bytesReceived.load(std::memory_order_relaxed);
        cs.rejectedOversizedTx = lane.rejectedOversizedTx.load(std::memory_order_relaxed);
        cs.rejectedOversizedRx = lane.rejectedOversizedRx.load(std::memory_order_relaxed);
        cs.droppedBackpressure = lane.droppedBackpressure.load(std::memory_order_relaxed);
        cs.isOpen = lane.isOpen.load(std::memory_order_acquire);
        if (lane.endpoint) {
            cs.isOrdered = lane.endpoint->isOrdered();
            cs.maxRetransmits = lane.endpoint->maxRetransmits();
        }
    }
    out.heartbeatsSent = impl_->heartbeatsSent.load(std::memory_order_relaxed);
    out.heartbeatsReceived = impl_->heartbeatsReceived.load(std::memory_order_relaxed);
    out.unknownChannelsRejected = impl_->unknownChannelsRejected.load(std::memory_order_relaxed);
    out.malformedStrikes = impl_->malformedStrikes.load(std::memory_order_relaxed);
    out.smoothedRttUs = impl_->smoothedRttUs.load(std::memory_order_relaxed);
    out.deadPeerTriggered = impl_->deadPeerFired.load(std::memory_order_acquire);
    out.lastDeadPeerReason = impl_->lastDeadReason.load(std::memory_order_acquire);
    return out;
}

} // namespace remoteplay::network
