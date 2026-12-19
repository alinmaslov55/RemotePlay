#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/network/DataChannelMultiplexer.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

namespace remoteplay::network::test {

namespace {

/// Spy Host input injector verifying immediate releaseAllRemoteInputs() on dead peer.
class SpyInputInjector final : public input::IInputInjector {
public:
    core::Status keyDown(std::uint16_t, bool) override {
        heldKeys.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    core::Status keyUp(std::uint16_t, bool) override {
        return {};
    }
    core::Status mouseMoveRelative(std::int32_t, std::int32_t) override {
        return {};
    }
    core::Status mouseMoveAbsolute(std::uint16_t, std::uint16_t, std::uint32_t) override {
        return {};
    }
    core::Status mouseButton(input::MouseButton, bool pressed) override {
        if (pressed) {
            heldButtons.fetch_add(1U, std::memory_order_relaxed);
        }
        return {};
    }
    core::Status mouseWheel(std::int16_t, std::int16_t) override {
        return {};
    }

    void releaseAllRemoteInputs() noexcept override {
        heldKeys.store(0U, std::memory_order_release);
        heldButtons.store(0U, std::memory_order_release);
        releaseCount.fetch_add(1U, std::memory_order_acq_rel);
        releaseTimestampUs.store(core::nowUs(), std::memory_order_release);
    }

    std::atomic<std::uint32_t> heldKeys{0};
    std::atomic<std::uint32_t> heldButtons{0};
    std::atomic<std::uint32_t> releaseCount{0};
    std::atomic<std::int64_t> releaseTimestampUs{0};
};

/// Spy Host virtual gamepad verifying immediate neutral-state reset on dead peer.
class SpyVirtualGamepad final : public input::IVirtualGamepad {
public:
    core::Status connect(std::uint8_t) override {
        connected = true;
        return {};
    }
    void disconnect() noexcept override {
        connected = false;
    }
    bool isConnected() const noexcept override {
        return connected;
    }
    core::Status updateState(const input::GamepadStateInput& state) override {
        std::lock_guard<std::mutex> lock(mutex);
        lastState = state;
        ++updateCount;
        return {};
    }
    void setRumbleCallback(input::GamepadRumbleCallback) override {}

    bool connected{false};
    mutable std::mutex mutex;
    input::GamepadStateInput lastState{};
    std::uint32_t updateCount{0};
};

/// In-memory simulated IChannelEndpoint for deterministic loss, HoL, priority, and DoS tests.
class MockChannelEndpoint final : public IChannelEndpoint {
public:
    MockChannelEndpoint(std::string lbl, bool ordered, std::optional<std::uint32_t> maxRexmit)
        : label_(std::move(lbl)), ordered_(ordered), maxRetransmits_(maxRexmit) {}

    core::Status sendBinary(std::span<const std::byte> payload) override {
        if (!open_.load(std::memory_order_acquire)) {
            return core::makeError(core::ErrorCode::InvalidState, "Mock channel closed");
        }
        if (onSendHook) {
            onSendHook(payload);
        }
        if (auto peer = peer_.lock()) {
            peer->deliverFromPeer(payload);
        }
        return {};
    }

    bool isOpen() const noexcept override {
        return open_.load(std::memory_order_acquire);
    }

    std::size_t bufferedAmount() const noexcept override {
        return simulatedBufferedBytes.load(std::memory_order_acquire);
    }

    bool isOrdered() const noexcept override {
        return ordered_;
    }

    std::optional<std::uint32_t> maxRetransmits() const noexcept override {
        return maxRetransmits_;
    }

    std::string label() const override {
        return label_;
    }

    void onOpen(VoidCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex_);
        onOpenCb_ = std::move(callback);
    }

    void onClosed(VoidCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex_);
        onClosedCb_ = std::move(callback);
    }

    void onBinaryMessage(BinaryCallback callback) override {
        std::lock_guard<std::mutex> lock(mutex_);
        onMsgCb_ = std::move(callback);
    }

    void close() noexcept override {
        const bool wasOpen = open_.exchange(false, std::memory_order_acq_rel);
        VoidCallback cb;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cb = onClosedCb_;
        }
        if (wasOpen && cb) {
            cb();
        }
    }

    void setPeer(const std::shared_ptr<MockChannelEndpoint>& p) {
        peer_ = p;
    }

    void deliverFromPeer(std::span<const std::byte> payload) {
        if (!open_.load(std::memory_order_acquire)) {
            return;
        }
        BinaryCallback cb;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            cb = onMsgCb_;
        }
        if (cb) {
            cb(payload);
        }
    }

    std::function<void(std::span<const std::byte>)> onSendHook{};
    std::atomic<std::size_t> simulatedBufferedBytes{0U};

private:
    std::string label_;
    bool ordered_{true};
    std::optional<std::uint32_t> maxRetransmits_{};
    std::atomic<bool> open_{true};
    std::weak_ptr<MockChannelEndpoint> peer_{};
    std::mutex mutex_;
    VoidCallback onOpenCb_;
    VoidCallback onClosedCb_;
    BinaryCallback onMsgCb_;
};

/// Connects two local PeerConnection instances over LanDirectOnly ICE/DTLS.
void connectLoopbackPeers(PeerConnection& host, PeerConnection& guest) {
    std::mutex m;
    std::condition_variable cv;
    std::optional<SessionDescription> offer;
    std::optional<SessionDescription> answer;
    std::vector<IceCandidate> hostCands;
    std::vector<IceCandidate> guestCands;
    bool hostConn = false;
    bool guestConn = false;

    host.onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(m);
        offer = d;
        cv.notify_all();
    });
    host.onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(m);
        hostCands.push_back(c);
        cv.notify_all();
    });
    host.onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(m);
        if (s == PeerConnectionState::Connected) {
            hostConn = true;
        }
        cv.notify_all();
    });
    guest.onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(m);
        answer = d;
        cv.notify_all();
    });
    guest.onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(m);
        guestCands.push_back(c);
        cv.notify_all();
    });
    guest.onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(m);
        if (s == PeerConnectionState::Connected) {
            guestConn = true;
        }
        cv.notify_all();
    });

    ASSERT_TRUE(host.startLocalOffer().has_value());
    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(
            cv.wait_for(lock, std::chrono::seconds(5), [&]() { return offer.has_value(); }));
    }
    ASSERT_TRUE(guest.setRemoteDescription(*offer).has_value());
    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(
            cv.wait_for(lock, std::chrono::seconds(5), [&]() { return answer.has_value(); }));
    }
    ASSERT_TRUE(host.setRemoteDescription(*answer).has_value());

    std::size_t rH = 0U;
    std::size_t rG = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<IceCandidate> toG;
        std::vector<IceCandidate> toH;
        bool done = false;
        {
            std::unique_lock<std::mutex> lock(m);
            cv.wait_for(lock, std::chrono::milliseconds(40), [&]() {
                return (hostConn && guestConn) || hostCands.size() > rH || guestCands.size() > rG;
            });
            while (rH < hostCands.size()) {
                toG.push_back(hostCands[rH++]);
            }
            while (rG < guestCands.size()) {
                toH.push_back(guestCands[rG++]);
            }
            done = hostConn && guestConn;
        }
        for (const auto& c : toG) {
            (void)guest.addRemoteCandidate(c);
        }
        for (const auto& c : toH) {
            (void)host.addRemoteCandidate(c);
        }
        if (done) {
            break;
        }
    }
    ASSERT_TRUE(hostConn && guestConn);
}

TEST(DataChannelMuxTest, FourChannels_LiveSctpPeerConnection_ReliabilityAndDelivery) {
    PeerConnectionConfig pcCfg{};
    pcCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;

    auto hostPcRes = PeerConnection::create(pcCfg);
    auto guestPcRes = PeerConnection::create(pcCfg);
    ASSERT_TRUE(hostPcRes.has_value());
    ASSERT_TRUE(guestPcRes.has_value());
    auto& hostPc = *hostPcRes;
    auto& guestPc = *guestPcRes;

    DataChannelMultiplexer hostMux;
    DataChannelMultiplexer guestMux;

    std::mutex m;
    std::condition_variable cv;
    bool hostAllOpen = false;
    bool guestAllOpen = false;
    std::atomic<std::uint32_t> rxRealtimeCount{0};
    std::atomic<std::uint32_t> rxReliableCount{0};
    std::atomic<std::uint32_t> rxTelemetryCount{0};
    std::atomic<std::uint32_t> rxPermMask{0};

    hostMux.onAllChannelsOpen([&]() {
        std::lock_guard<std::mutex> lock(m);
        hostAllOpen = true;
        cv.notify_all();
    });
    guestMux.onAllChannelsOpen([&]() {
        std::lock_guard<std::mutex> lock(m);
        guestAllOpen = true;
        cv.notify_all();
    });

    hostMux.onInputRealtime([&](std::span<const std::byte> data) {
        if (data.size() == 16U) {
            rxRealtimeCount.fetch_add(1U, std::memory_order_acq_rel);
            std::lock_guard<std::mutex> lock(m);
            cv.notify_all();
        }
    });
    hostMux.onInputReliable([&](std::span<const std::byte> data) {
        if (data.size() == 12U) {
            rxReliableCount.fetch_add(1U, std::memory_order_acq_rel);
            std::lock_guard<std::mutex> lock(m);
            cv.notify_all();
        }
    });
    hostMux.onTelemetry([&](const protocol::TelemetryReportMessage& r) {
        if (r.fpsX100 == 12000U && r.videoBitrateKbps == 85000U) {
            rxTelemetryCount.fetch_add(1U, std::memory_order_acq_rel);
            std::lock_guard<std::mutex> lock(m);
            cv.notify_all();
        }
    });
    guestMux.onPermissionUpdateReceived([&](const protocol::PermissionUpdateMessage& p) {
        rxPermMask.store(p.permissionMask, std::memory_order_release);
        std::lock_guard<std::mutex> lock(m);
        cv.notify_all();
    });

    DataChannelMuxConfig hostCfg{};
    hostCfg.isInitiator = true;
    hostCfg.heartbeat.intervalMs = 100U;
    hostCfg.heartbeat.deadTimeoutMs = 1500U;

    DataChannelMuxConfig guestCfg{};
    guestCfg.isInitiator = false;
    guestCfg.heartbeat.intervalMs = 100U;
    guestCfg.heartbeat.deadTimeoutMs = 1500U;

    ASSERT_TRUE(hostMux.attachToPeerConnection(*hostPc, hostCfg).has_value());
    ASSERT_TRUE(guestMux.attachToPeerConnection(*guestPc, guestCfg).has_value());

    connectLoopbackPeers(*hostPc, *guestPc);

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                                [&]() { return hostAllOpen && guestAllOpen; }));
    }

    // Verify exact negotiated SCTP reliability semantics on all 4 channels (Host & Guest)
    const auto hStats = hostMux.stats();
    const auto gStats = guestMux.stats();
    for (const auto& s : {hStats, gStats}) {
        // control: Ordered, Reliable
        EXPECT_TRUE(s.channels[0].isOpen);
        EXPECT_TRUE(s.channels[0].isOrdered);
        EXPECT_FALSE(s.channels[0].maxRetransmits.has_value());

        // input-realtime: Unordered, Unreliable (maxRetransmits == 0)
        EXPECT_TRUE(s.channels[1].isOpen);
        EXPECT_FALSE(s.channels[1].isOrdered);
        ASSERT_TRUE(s.channels[1].maxRetransmits.has_value());
        EXPECT_EQ(*s.channels[1].maxRetransmits, 0U);

        // input-reliable: Ordered, Reliable
        EXPECT_TRUE(s.channels[2].isOpen);
        EXPECT_TRUE(s.channels[2].isOrdered);
        EXPECT_FALSE(s.channels[2].maxRetransmits.has_value());

        // telemetry: Unordered, Unreliable (maxRetransmits == 0)
        EXPECT_TRUE(s.channels[3].isOpen);
        EXPECT_FALSE(s.channels[3].isOrdered);
        ASSERT_TRUE(s.channels[3].maxRetransmits.has_value());
        EXPECT_EQ(*s.channels[3].maxRetransmits, 0U);
    }

    // Exercise all 4 channels live over encrypted DTLS+SCTP
    const std::array<std::byte, 16> mousePkt{};
    const std::array<std::byte, 12> keyPkt{};
    ASSERT_TRUE(guestMux.send(protocol::DataChannelKind::InputRealtime, mousePkt).has_value());
    ASSERT_TRUE(guestMux.send(protocol::DataChannelKind::InputReliable, keyPkt).has_value());

    protocol::TelemetryReportMessage rep{};
    rep.timestampUs = core::nowUs();
    rep.fpsX100 = 12000U;
    rep.videoBitrateKbps = 85000U;
    ASSERT_TRUE(guestMux.sendTelemetry(rep).has_value());

    const auto perms = core::PermissionFlags::fullRemoteGaming();
    ASSERT_TRUE(hostMux.sendPermissionUpdate(perms.raw(), 7U).has_value());

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5), [&]() {
            return rxRealtimeCount.load() == 1U && rxReliableCount.load() == 1U &&
                   rxTelemetryCount.load() == 1U && rxPermMask.load() == perms.raw();
        }));
    }

    // Wait briefly for live HeartbeatPing <-> HeartbeatPong exchange
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const auto postHb = hostMux.stats();
    EXPECT_GE(postHb.heartbeatsSent, 1U);
    EXPECT_GE(postHb.heartbeatsReceived, 1U);
    EXPECT_TRUE(hostMux.isPeerAlive());
    EXPECT_TRUE(guestMux.isPeerAlive());

    hostMux.shutdown();
    guestMux.shutdown();
    hostPc->close();
    guestPc->close();
}

TEST(DataChannelMuxTest, InputRealtime_FivePercentLoss_ZeroHeadOfLineDelay) {
    // Compare simulated 5% packet loss on `input-realtime` (unordered, maxRetransmits=0)
    // vs. an ordered reliable baseline experiencing a 30 ms retransmission RTT stall.
    constexpr std::uint32_t kTotalMousePackets = 1000U;
    constexpr double kLossProbability = 0.05;
    constexpr std::int64_t kSimulatedReliableRetransmitRttUs = 30'000LL; // 30 ms HoL stall

    auto makeEndpoints = []() {
        std::array<std::shared_ptr<MockChannelEndpoint>, protocol::kDataChannelCount> eps;
        for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
            const auto spec =
                protocol::defaultChannelSpec(static_cast<protocol::DataChannelKind>(i));
            eps[i] = std::make_shared<MockChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                           spec.maxRetransmits);
        }
        return eps;
    };

    auto guestEps = makeEndpoints();
    auto hostEps = makeEndpoints();
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        if (i != static_cast<std::size_t>(protocol::DataChannelKind::InputRealtime)) {
            guestEps[i]->setPeer(hostEps[i]);
            hostEps[i]->setPeer(guestEps[i]);
        }
    }

    // Wire a deterministic 5% random packet dropper ONLY on `input-realtime`
    std::mt19937 rng(0x55551234U);
    std::uniform_real_distribution<double> dist(0.0, 1.0);
    std::uint32_t droppedPackets = 0U;
    std::vector<bool> wasDropped(kTotalMousePackets, false);

    guestEps[static_cast<std::size_t>(protocol::DataChannelKind::InputRealtime)]->onSendHook =
        [&](std::span<const std::byte> pkt) {
            std::uint32_t seq = 0U;
            std::memcpy(&seq, pkt.data(), sizeof(seq));
            if (dist(rng) < kLossProbability) {
                ++droppedPackets;
                if (seq < wasDropped.size()) {
                    wasDropped[seq] = true;
                }
                return; // Drop immediately — ZERO retransmission, ZERO HoL blocking!
            }
            hostEps[static_cast<std::size_t>(protocol::DataChannelKind::InputRealtime)]
                ->deliverFromPeer(pkt);
        };

    DataChannelMultiplexer guestMux;
    DataChannelMultiplexer hostMux;
    DataChannelMuxConfig cfg{};
    cfg.heartbeat.enabled = false;

    std::array<std::shared_ptr<IChannelEndpoint>, protocol::kDataChannelCount> gArr = {
        guestEps[0], guestEps[1], guestEps[2], guestEps[3]};
    std::array<std::shared_ptr<IChannelEndpoint>, protocol::kDataChannelCount> hArr = {
        hostEps[0], hostEps[1], hostEps[2], hostEps[3]};

    ASSERT_TRUE(guestMux.attachCustomEndpoints(gArr, cfg).has_value());
    ASSERT_TRUE(hostMux.attachCustomEndpoints(hArr, cfg).has_value());

    std::uint32_t deliveredCount = 0U;
    std::uint32_t postDropPacketsChecked = 0U;
    std::int64_t maxPostDropHolDelayUs = 0LL;
    std::int64_t reliableBaselineMaxHolUs = 0LL;

    hostMux.onInputRealtime([&](std::span<const std::byte> pkt) {
        ASSERT_EQ(pkt.size(), 16U);
        std::uint32_t seq = 0U;
        std::int64_t sendTimeUs = 0LL;
        std::memcpy(&seq, pkt.data(), sizeof(seq));
        std::memcpy(&sendTimeUs, pkt.data() + 4U, sizeof(sendTimeUs));

        const std::int64_t deliveryDelayUs = std::max<std::int64_t>(0, core::nowUs() - sendTimeUs);
        ++deliveredCount;

        if (seq > 0U && wasDropped[seq - 1U]) {
            ++postDropPacketsChecked;
            maxPostDropHolDelayUs = std::max(maxPostDropHolDelayUs, deliveryDelayUs);
            // Under an ordered reliable TCP/SCTP channel, packet `seq` would be blocked behind
            // missing `seq-1` for the full retransmit RTT (30,000 us)!
            reliableBaselineMaxHolUs =
                std::max(reliableBaselineMaxHolUs, kSimulatedReliableRetransmitRttUs);
        }
    });

    std::array<std::byte, 16> mousePkt{};
    for (std::uint32_t seq = 0U; seq < kTotalMousePackets; ++seq) {
        const std::int64_t tNow = core::nowUs();
        std::memcpy(mousePkt.data(), &seq, sizeof(seq));
        std::memcpy(mousePkt.data() + 4U, &tNow, sizeof(tNow));
        ASSERT_TRUE(guestMux.send(protocol::DataChannelKind::InputRealtime, mousePkt).has_value());
    }

    std::cout << "[NET-003 5% Loss input-realtime] sent=" << kTotalMousePackets
              << " delivered=" << deliveredCount << " dropped=" << droppedPackets
              << " post_drop_checked=" << postDropPacketsChecked
              << " max_post_drop_delay=" << maxPostDropHolDelayUs
              << " us (reliable_HoL_baseline=" << reliableBaselineMaxHolUs << " us)\n";

    EXPECT_GE(droppedPackets, 30U);
    EXPECT_LE(droppedPackets, 80U);
    EXPECT_EQ(deliveredCount + droppedPackets, kTotalMousePackets);
    EXPECT_GT(postDropPacketsChecked, 25U);
    EXPECT_LT(maxPostDropHolDelayUs, 500LL)
        << "Simulated 5% loss introduced head-of-line delay to subsequent mouse packets!";

    guestMux.shutdown();
    hostMux.shutdown();
}

TEST(DataChannelMuxTest,
     HeartbeatDeadPeerDetection_WithinTwoSeconds_TriggersImmediateHostInputReset) {
    // Subtest A: Live PeerConnection silent network blackhole -> Host detects dead peer <= 2.0 s
    // and immediately resets IInputInjector + IVirtualGamepad!
    {
        PeerConnectionConfig pcCfg{};
        pcCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
        auto hostPcRes = PeerConnection::create(pcCfg);
        auto guestPcRes = PeerConnection::create(pcCfg);
        ASSERT_TRUE(hostPcRes.has_value());
        ASSERT_TRUE(guestPcRes.has_value());
        auto& hostPc = *hostPcRes;
        auto& guestPc = *guestPcRes;

        SpyInputInjector hostInjector;
        SpyVirtualGamepad hostGamepad;
        ASSERT_TRUE(hostGamepad.connect(0U).has_value());
        ASSERT_TRUE(hostInjector.keyDown(0x11U, false).has_value()); // Hold 'W'
        ASSERT_TRUE(hostInjector.keyDown(0x2AU, false).has_value()); // Hold 'Shift'
        ASSERT_TRUE(hostInjector.mouseButton(input::MouseButton::Left, true).has_value());
        ASSERT_TRUE(hostGamepad
                        .updateState(input::GamepadStateInput{
                            .buttonsMask = 0x1001U, .leftStickX = 28000, .rightTrigger = 65535U})
                        .has_value());

        DataChannelMultiplexer hostMux;
        DataChannelMultiplexer guestMux;

        std::mutex m;
        std::condition_variable cv;
        bool hostAllOpen = false;
        bool guestAllOpen = false;
        std::atomic<bool> deadDetected{false};
        std::atomic<DeadPeerReason> deadReason{DeadPeerReason::None};

        hostMux.onAllChannelsOpen([&]() {
            std::lock_guard<std::mutex> lock(m);
            hostAllOpen = true;
            cv.notify_all();
        });
        guestMux.onAllChannelsOpen([&]() {
            std::lock_guard<std::mutex> lock(m);
            guestAllOpen = true;
            cv.notify_all();
        });
        hostMux.onDeadPeer([&](DeadPeerReason reason) {
            // Immediate Host input reset on dead peer detection!
            hostInjector.releaseAllRemoteInputs();
            (void)hostGamepad.updateState(input::GamepadStateInput{});
            deadReason.store(reason, std::memory_order_release);
            deadDetected.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(m);
            cv.notify_all();
        });

        DataChannelMuxConfig hostCfg{};
        hostCfg.isInitiator = true;
        hostCfg.heartbeat.intervalMs = 200U;
        hostCfg.heartbeat.deadTimeoutMs = 1200U; // Strictly <= 2.0 s

        DataChannelMuxConfig guestCfg{};
        guestCfg.isInitiator = false;
        guestCfg.heartbeat.intervalMs = 200U;
        guestCfg.heartbeat.deadTimeoutMs = 1200U;

        ASSERT_TRUE(hostMux.attachToPeerConnection(*hostPc, hostCfg).has_value());
        ASSERT_TRUE(guestMux.attachToPeerConnection(*guestPc, guestCfg).has_value());

        connectLoopbackPeers(*hostPc, *guestPc);
        {
            std::unique_lock<std::mutex> lock(m);
            ASSERT_TRUE(cv.wait_for(lock, std::chrono::seconds(5),
                                    [&]() { return hostAllOpen && guestAllOpen; }));
        }

        // Confirm healthy heartbeats keep peer alive & inputs held
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        EXPECT_TRUE(hostMux.isPeerAlive());
        EXPECT_EQ(hostInjector.heldKeys.load(), 2U);
        EXPECT_EQ(hostInjector.releaseCount.load(), 0U);

        // Simulate true silent network blackhole (SCTP channel stays open; Guest neither pings
        // nor replies to HeartbeatPing) -> Host MUST detect HeartbeatTimeout within <= 2.0 s!
        guestMux.setSuppressHeartbeatRepliesForTesting(true);
        const std::int64_t tBlackholeStartUs = core::nowUs();

        {
            std::unique_lock<std::mutex> lock(m);
            ASSERT_TRUE(cv.wait_for(lock, std::chrono::milliseconds(2500),
                                    [&]() { return deadDetected.load(); }));
        }

        const double detectTimeMs =
            static_cast<double>(hostInjector.releaseTimestampUs.load() - tBlackholeStartUs) /
            1000.0;

        std::cout << "[NET-003 Heartbeat Dead-Peer Detection] reason="
                  << deadPeerReasonName(deadReason.load())
                  << ", detect_and_reset_ms=" << detectTimeMs << " ms (gate <= 2000 ms)\n";

        EXPECT_TRUE(deadDetected.load());
        EXPECT_EQ(deadReason.load(), DeadPeerReason::HeartbeatTimeout);
        EXPECT_FALSE(hostMux.isPeerAlive());
        EXPECT_LE(detectTimeMs, 2000.0)
            << "Dead peer detection + Host input reset exceeded <= 2.0 s acceptance gate!";
        EXPECT_EQ(hostInjector.releaseCount.load(), 1U);
        EXPECT_EQ(hostInjector.heldKeys.load(), 0U);
        EXPECT_EQ(hostInjector.heldButtons.load(), 0U);
        {
            std::lock_guard<std::mutex> lock(hostGamepad.mutex);
            EXPECT_EQ(hostGamepad.lastState, input::GamepadStateInput{});
        }

        guestMux.shutdown();
        hostMux.shutdown();
        hostPc->close();
        guestPc->close();
    }

    // Subtest B: Immediate Disconnect message triggers instant (< 50 ms) Host input reset
    {
        std::array<std::shared_ptr<MockChannelEndpoint>, protocol::kDataChannelCount> hEps;
        std::array<std::shared_ptr<MockChannelEndpoint>, protocol::kDataChannelCount> gEps;
        for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
            const auto spec =
                protocol::defaultChannelSpec(static_cast<protocol::DataChannelKind>(i));
            hEps[i] = std::make_shared<MockChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                            spec.maxRetransmits);
            gEps[i] = std::make_shared<MockChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                            spec.maxRetransmits);
            hEps[i]->setPeer(gEps[i]);
            gEps[i]->setPeer(hEps[i]);
        }

        SpyInputInjector hostInjector;
        ASSERT_TRUE(hostInjector.keyDown(0x1EU, false).has_value());

        DataChannelMultiplexer hostMux;
        DataChannelMultiplexer guestMux;
        DeadPeerReason observedReason = DeadPeerReason::None;
        hostMux.onDeadPeer([&](DeadPeerReason r) {
            observedReason = r;
            hostInjector.releaseAllRemoteInputs();
        });

        DataChannelMuxConfig cfg{};
        cfg.heartbeat.enabled = false;
        ASSERT_TRUE(
            hostMux.attachCustomEndpoints({hEps[0], hEps[1], hEps[2], hEps[3]}, cfg).has_value());
        ASSERT_TRUE(
            guestMux.attachCustomEndpoints({gEps[0], gEps[1], gEps[2], gEps[3]}, cfg).has_value());

        const std::int64_t t0 = core::nowUs();
        ASSERT_TRUE(guestMux.sendDisconnectImmediate(42U).has_value());
        const double ms = static_cast<double>(hostInjector.releaseTimestampUs.load() - t0) / 1000.0;

        EXPECT_EQ(observedReason, DeadPeerReason::PeerRequestedDisconnect);
        EXPECT_EQ(hostInjector.releaseCount.load(), 1U);
        EXPECT_EQ(hostInjector.heldKeys.load(), 0U);
        EXPECT_LT(ms, 50.0);

        hostMux.shutdown();
        guestMux.shutdown();
    }
}

TEST(DataChannelMuxTest, PriorityPreemption_MaxMessageSizeBounds_And_DoSGuards) {
    // 1) Strict Priority Flush Order (Control > InputRealtime > InputReliable > Telemetry)
    //    + TX/RX maxMessageSize DoS bounds + strike-based disconnect
    {
        std::array<std::shared_ptr<MockChannelEndpoint>, protocol::kDataChannelCount> txEps;
        std::array<std::shared_ptr<MockChannelEndpoint>, protocol::kDataChannelCount> rxEps;
        std::vector<protocol::DataChannelKind> dispatchOrder;

        for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
            const auto kind = static_cast<protocol::DataChannelKind>(i);
            const auto spec = protocol::defaultChannelSpec(kind);
            txEps[i] = std::make_shared<MockChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                             spec.maxRetransmits);
            rxEps[i] = std::make_shared<MockChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                             spec.maxRetransmits);
            txEps[i]->setPeer(rxEps[i]);
            rxEps[i]->setPeer(txEps[i]);
            txEps[i]->onSendHook = [&, kind](std::span<const std::byte>) {
                dispatchOrder.push_back(kind);
            };
        }

        DataChannelMultiplexer txMux;
        DataChannelMultiplexer rxMux;
        DataChannelMuxConfig cfg{};
        cfg.heartbeat.enabled = false;
        cfg.maxMalformedStrikes = 4U;

        DeadPeerReason rxPolicyReason = DeadPeerReason::None;
        rxMux.onDeadPeer([&](DeadPeerReason r) { rxPolicyReason = r; });

        ASSERT_TRUE(
            txMux.attachCustomEndpoints({txEps[0], txEps[1], txEps[2], txEps[3]}, cfg).has_value());
        ASSERT_TRUE(
            rxMux.attachCustomEndpoints({rxEps[0], rxEps[1], rxEps[2], rxEps[3]}, cfg).has_value());

        // Enqueue in REVERSE priority order: Telemetry -> InputReliable -> InputRealtime -> Control
        const std::array<std::byte, 48> telBytes{};
        const std::array<std::byte, 16> relBytes{};
        const std::array<std::byte, 16> rtBytes{};
        const std::array<std::byte, 16> ctrlBytes{};

        ASSERT_TRUE(
            txMux.enqueuePrioritized(protocol::DataChannelKind::Telemetry, telBytes).has_value());
        ASSERT_TRUE(
            txMux.enqueuePrioritized(protocol::DataChannelKind::Telemetry, telBytes).has_value());
        ASSERT_TRUE(txMux.enqueuePrioritized(protocol::DataChannelKind::InputReliable, relBytes)
                        .has_value());
        ASSERT_TRUE(txMux.enqueuePrioritized(protocol::DataChannelKind::InputRealtime, rtBytes)
                        .has_value());
        ASSERT_TRUE(
            txMux.enqueuePrioritized(protocol::DataChannelKind::Control, ctrlBytes).has_value());

        const std::size_t flushed = txMux.flushPrioritized(16U);
        ASSERT_EQ(flushed, 5U);
        ASSERT_EQ(dispatchOrder.size(), 5U);
        EXPECT_EQ(dispatchOrder[0], protocol::DataChannelKind::Control);
        EXPECT_EQ(dispatchOrder[1], protocol::DataChannelKind::InputRealtime);
        EXPECT_EQ(dispatchOrder[2], protocol::DataChannelKind::InputReliable);
        EXPECT_EQ(dispatchOrder[3], protocol::DataChannelKind::Telemetry);
        EXPECT_EQ(dispatchOrder[4], protocol::DataChannelKind::Telemetry);

        // TX oversized bounds rejected immediately
        std::vector<std::byte> oversizedRealtime(257U, std::byte{0x11});
        auto rtOversizeRes =
            txMux.send(protocol::DataChannelKind::InputRealtime, oversizedRealtime);
        ASSERT_FALSE(rtOversizeRes.has_value());
        EXPECT_EQ(rtOversizeRes.error().code, core::ErrorCode::InvalidArgument);

        std::vector<std::byte> oversizedControl(16385U, std::byte{0x22});
        auto ctrlOversizeRes = txMux.send(protocol::DataChannelKind::Control, oversizedControl);
        ASSERT_FALSE(ctrlOversizeRes.has_value());
        EXPECT_EQ(ctrlOversizeRes.error().code, core::ErrorCode::InvalidArgument);

        // Bufferbloat shedding on unreliable Telemetry channel when bufferedAmount exceeds cap
        txEps[static_cast<std::size_t>(protocol::DataChannelKind::Telemetry)]
            ->simulatedBufferedBytes.store(100'000U);
        ASSERT_TRUE(txMux.send(protocol::DataChannelKind::Telemetry, telBytes).has_value());
        EXPECT_EQ(txMux.stats().channels[3].droppedBackpressure, 1U);

        // Inbound oversized DoS attack from malformed peer -> dropped & triggers disconnect on
        // strike 4
        std::atomic<std::uint32_t> rxCallbackInvoked{0};
        rxMux.onInputRealtime([&](std::span<const std::byte>) { rxCallbackInvoked.fetch_add(1U); });

        for (int strike = 0; strike < 4; ++strike) {
            rxEps[static_cast<std::size_t>(protocol::DataChannelKind::InputRealtime)]
                ->deliverFromPeer(oversizedRealtime);
        }
        EXPECT_EQ(rxCallbackInvoked.load(), 0U);
        EXPECT_EQ(rxMux.stats().channels[1].rejectedOversizedRx, 4U);
        EXPECT_EQ(rxPolicyReason, DeadPeerReason::MalformedPeerPolicyViolation);
        EXPECT_FALSE(rxMux.isPeerAlive());

        txMux.shutdown();
        rxMux.shutdown();
    }

    // 2) Live PeerConnection rogue/unknown DataChannel label rejected automatically
    {
        PeerConnectionConfig pcCfg{};
        pcCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
        auto hostPcRes = PeerConnection::create(pcCfg);
        auto guestPcRes = PeerConnection::create(pcCfg);
        ASSERT_TRUE(hostPcRes.has_value());
        ASSERT_TRUE(guestPcRes.has_value());

        DataChannelMultiplexer hostMux;
        DataChannelMuxConfig hostCfg{};
        hostCfg.isInitiator = false;
        hostCfg.heartbeat.enabled = false;
        ASSERT_TRUE(hostMux.attachToPeerConnection(**hostPcRes, hostCfg).has_value());

        // Malicious/misconfigured peer opens an unrecognized channel label "evil-spam"
        auto rogueDcRes =
            (*guestPcRes)
                ->createDataChannel(DataChannelConfig{.label = "evil-spam", .ordered = true});
        ASSERT_TRUE(rogueDcRes.has_value());

        connectLoopbackPeers(**guestPcRes, **hostPcRes);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (std::chrono::steady_clock::now() < deadline &&
               hostMux.stats().unknownChannelsRejected == 0U) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        EXPECT_GE(hostMux.stats().unknownChannelsRejected, 1U);

        hostMux.shutdown();
        (*hostPcRes)->close();
        (*guestPcRes)->close();
    }
}

TEST(DataChannelMuxTest, ProtocolSerialization_ZeroHeapAllocations) {
    std::array<std::byte, 64> buf{};
    std::size_t allocs = 0U;
    {
        remoteplay::test::ScopedAllocationCounter counter;
        for (std::uint32_t i = 0; i < 1000U; ++i) {
            protocol::HeartbeatPingMessage ping{.sequence = i, .senderTimestampUs = 1000LL + i};
            protocol::HeartbeatPingMessage parsedPing{};
            ASSERT_TRUE(protocol::serializeHeartbeatPing(buf, ping));
            ASSERT_TRUE(protocol::parseHeartbeatPing(buf, parsedPing));
            ASSERT_EQ(parsedPing.sequence, ping.sequence);

            protocol::HeartbeatPongMessage pong{
                .sequence = i, .echoTimestampUs = 1000LL + i, .responderTimestampUs = 1200LL + i};
            protocol::HeartbeatPongMessage parsedPong{};
            ASSERT_TRUE(protocol::serializeHeartbeatPong(buf, pong));
            ASSERT_TRUE(protocol::parseHeartbeatPong(buf, parsedPong));
            ASSERT_EQ(parsedPong.echoTimestampUs, pong.echoTimestampUs);

            protocol::TelemetryReportMessage rep{
                .timestampUs = 5000LL + i,
                .rttUs = 850U,
                .glassToGlassUs = 6500U,
                .fpsX100 = 12000U,
                .videoBitrateKbps = 150000U,
                .lossPermille = 5U,
                .qualityTier = 1U,
                .fecRecoveredFrames = i,
            };
            protocol::TelemetryReportMessage parsedRep{};
            ASSERT_TRUE(protocol::serializeTelemetryReport(buf, rep));
            ASSERT_TRUE(protocol::parseTelemetryReport(buf, parsedRep));
            ASSERT_EQ(parsedRep.videoBitrateKbps, rep.videoBitrateKbps);
        }
        allocs = counter.allocations();
    }

    if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
        EXPECT_EQ(allocs, 0U) << "DataChannel protocol serialization performed heap allocations";
    }
}

} // namespace

} // namespace remoteplay::network::test
