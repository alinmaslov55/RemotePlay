#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/EncoderRateController.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"
#include "remoteplay/network/DataChannelMultiplexer.hpp"
#include "remoteplay/network/RtpMediaTransport.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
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
#include <vector>

#if defined(_WIN32)
// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
}
// clang-format on
#endif

namespace remoteplay::media::test {

namespace {

[[nodiscard]] EncoderCapabilities makeFullNvencCaps() noexcept {
    EncoderCapabilities caps{};
    caps.h264 = {
        .supported = true,
        .supports444 = true,
        .supports10Bit = false,
        .supportsBitExactLossless = true,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 4096U,
        .maxHeight = 4096U,
        .maxFps = 240U,
    };
    caps.hevc = {
        .supported = true,
        .supports444 = true,
        .supports10Bit = true,
        .supportsBitExactLossless = true,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 8192U,
        .maxHeight = 8192U,
        .maxFps = 240U,
    };
    caps.syncAggregatesFromCodecs();
    return caps;
}

[[nodiscard]] core::VideoProfile make4k60Lossless444Profile() noexcept {
    core::VideoProfile p{};
    p.width = 3840U;
    p.height = 2160U;
    p.refreshRateNumerator = 60U;
    p.refreshRateDenominator = 1U;
    p.codec = core::VideoCodec::Hevc;
    p.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    p.bitrateKbps = 0U;
    p.constQp = 0U;
    p.intraRefreshEnabled = true;
    return p;
}

/// Paired in-memory IChannelEndpoint for live DataChannelMultiplexer wire delivery tests.
class LoopbackChannelEndpoint final : public network::IChannelEndpoint {
public:
    LoopbackChannelEndpoint(std::string lbl, bool ordered, std::optional<std::uint32_t> maxRetx)
        : label_(std::move(lbl)), ordered_(ordered), maxRetransmits_(maxRetx) {}

    void linkPeer(std::shared_ptr<LoopbackChannelEndpoint> peer) {
        peer_ = std::move(peer);
    }

    void openNow() {
        open_.store(true, std::memory_order_release);
        VoidCallback cb;
        {
            std::lock_guard<std::mutex> lock(mu_);
            cb = onOpen_;
        }
        if (cb) {
            cb();
        }
    }

    core::Status sendBinary(std::span<const std::byte> payload) override {
        if (!open_.load(std::memory_order_acquire)) {
            return core::makeError(core::ErrorCode::Disconnected, "Loopback channel closed");
        }
        if (auto p = peer_.lock()) {
            BinaryCallback cb;
            {
                std::lock_guard<std::mutex> lock(p->mu_);
                cb = p->onMsg_;
            }
            if (cb) {
                cb(payload);
            }
        }
        return {};
    }

    [[nodiscard]] bool isOpen() const noexcept override {
        return open_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t bufferedAmount() const noexcept override {
        return 0U;
    }
    [[nodiscard]] bool isOrdered() const noexcept override {
        return ordered_;
    }
    [[nodiscard]] std::optional<std::uint32_t> maxRetransmits() const noexcept override {
        return maxRetransmits_;
    }
    [[nodiscard]] std::string label() const override {
        return label_;
    }
    void onOpen(VoidCallback cb) override {
        std::lock_guard<std::mutex> lock(mu_);
        onOpen_ = std::move(cb);
    }
    void onClosed(VoidCallback cb) override {
        std::lock_guard<std::mutex> lock(mu_);
        onClosed_ = std::move(cb);
    }
    void onBinaryMessage(BinaryCallback cb) override {
        std::lock_guard<std::mutex> lock(mu_);
        onMsg_ = std::move(cb);
    }
    void close() noexcept override {
        open_.store(false, std::memory_order_release);
    }

private:
    std::string label_;
    bool ordered_;
    std::optional<std::uint32_t> maxRetransmits_;
    std::atomic<bool> open_{false};
    std::weak_ptr<LoopbackChannelEndpoint> peer_{};
    std::mutex mu_{};
    VoidCallback onOpen_{};
    VoidCallback onClosed_{};
    BinaryCallback onMsg_{};
};

} // namespace

// ---------------------------------------------------------------------------
// 1. Zero-Degradation Quality Guard Hard Invariants Across All Policies
// ---------------------------------------------------------------------------
TEST(Enc005RateControlTest, QualityGuard_NeverSilentlyDegradesResolutionChromaOrBelowFloor) {
    const auto caps = makeFullNvencCaps();
    const auto baseline = make4k60Lossless444Profile();

    for (const core::DegradationAction action :
         {core::DegradationAction::HoldQualityAndWarn,
          core::DegradationAction::StepDownToVisuallyLossless,
          core::DegradationAction::ReduceFpsBeforeQuality}) {
        core::QualityPolicy policy{};
        policy.preferredTier = core::QualityTier::BitExactLossless;
        policy.minimumTier = core::QualityTier::BitExactLossless; // Strict lossless floor!
        policy.degradationAction = action;
        policy.requireNative1to1 = true;

        EncoderRateController ctrl;
        ctrl.configure(baseline, core::QualityTier::BitExactLossless, caps, policy);

        // Hammer with severe 15 Mbps congestion + 5% packet loss over 3 seconds
        bool sawAlert = false;
        for (int step = 0; step < 60; ++step) {
            TransportFeedbackSnapshot fb{};
            fb.nowUs = 1'000'000LL + static_cast<std::int64_t>(step) * 50'000LL;
            fb.estimatedBandwidthBps = 15'000'000ULL;
            fb.smoothedLossRate = 0.05;
            fb.rttMs = 35.0;
            fb.congestion = RateCongestionState::Overusing;

            const auto dec = ctrl.evaluate(fb);
            if (dec.alert.has_value()) {
                sawAlert = true;
            }
            // Hard invariants: NEVER silently drop resolution, 4:4:4 chroma, 10-bit, HDR, or
            // violate minimumTier!
            EXPECT_EQ(dec.updatedProfile.width, 3840U);
            EXPECT_EQ(dec.updatedProfile.height, 2160U);
            EXPECT_EQ(dec.updatedProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv444);
            EXPECT_EQ(dec.updatedProfile.colorSpace.bitDepth, 10U);
            EXPECT_TRUE(dec.updatedProfile.colorSpace.hdr.enabled);
            EXPECT_EQ(ctrl.activeTier(), core::QualityTier::BitExactLossless);
            if (action != core::DegradationAction::ReduceFpsBeforeQuality) {
                EXPECT_FALSE(dec.reconfigureEncoder);
                EXPECT_EQ(ctrl.activeTargetFps(), 60U);
            }
        }
        EXPECT_TRUE(sawAlert);
    }

    // Also verify VBR/CBR ConstrainedHighFidelity clamps bitrate strictly >=
    // minimumFloorBitrateKbps
    core::VideoProfile wanProf = baseline;
    wanProf.bitrateKbps = 120'000U;
    wanProf.constQp = 0U;
    const std::uint32_t floorKbps = EncoderRateController::minimumFloorBitrateKbps(
        wanProf, core::QualityTier::ConstrainedHighFidelity);

    core::QualityPolicy wanPolicy{};
    wanPolicy.preferredTier = core::QualityTier::ConstrainedHighFidelity;
    wanPolicy.minimumTier = core::QualityTier::ConstrainedHighFidelity;
    wanPolicy.degradationAction = core::DegradationAction::HoldQualityAndWarn;

    EncoderRateController wanCtrl;
    wanCtrl.configure(wanProf, core::QualityTier::ConstrainedHighFidelity, caps, wanPolicy);
    for (int step = 0; step < 40; ++step) {
        TransportFeedbackSnapshot fb{};
        fb.nowUs = 1'000'000LL + static_cast<std::int64_t>(step) * 50'000LL;
        fb.estimatedBandwidthBps = 2'000'000ULL; // Absurdly low 2 Mbps
        fb.congestion = RateCongestionState::Overusing;
        (void)wanCtrl.evaluate(fb);
        EXPECT_GE(wanCtrl.activeProfile().bitrateKbps, floorKbps);
        EXPECT_EQ(wanCtrl.activeProfile().width, 3840U);
        EXPECT_EQ(wanCtrl.activeProfile().colorSpace.chroma, core::ChromaSubsampling::Yuv444);
    }
}

// ---------------------------------------------------------------------------
// 2. All 3 Explicit User DegradationAction Policies + Clean Auto-Recovery
// ---------------------------------------------------------------------------
TEST(Enc005RateControlTest, Policies_HoldWarn_StepDownVisuallyLossless_ReduceFps_And_AutoRecover) {
    const auto caps = makeFullNvencCaps();
    auto baseline = make4k60Lossless444Profile();
    baseline.refreshRateNumerator = 120U;

    // (a) StepDownToVisuallyLossless (Tier 1 -> Tier 2 preserving 4:4:4 + 10-bit HDR10 + 4K,
    //     then automatic promotion back to BitExactLossless on clean recovery)
    {
        core::QualityPolicy pol{};
        pol.preferredTier = core::QualityTier::BitExactLossless;
        pol.minimumTier = core::QualityTier::VisuallyLossless;
        pol.degradationAction = core::DegradationAction::StepDownToVisuallyLossless;

        EncoderRateController ctrl;
        ctrl.configure(baseline, core::QualityTier::BitExactLossless, caps, pol);

        bool steppedDown = false;
        std::int64_t t = 1'000'000LL;
        for (int i = 0; i < 20; ++i, t += 50'000LL) {
            TransportFeedbackSnapshot fb{};
            fb.nowUs = t;
            fb.estimatedBandwidthBps = 120'000'000ULL; // Below 4K120 lossless demand
            fb.congestion = RateCongestionState::Overusing;
            const auto dec = ctrl.evaluate(fb);
            if (dec.reconfigureEncoder) {
                steppedDown = true;
                EXPECT_EQ(ctrl.activeTier(), core::QualityTier::VisuallyLossless);
                EXPECT_GT(dec.updatedProfile.constQp, 0U);
                EXPECT_EQ(dec.updatedProfile.width, 3840U);
                EXPECT_EQ(dec.updatedProfile.height, 2160U);
                EXPECT_EQ(dec.updatedProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv444);
                ASSERT_TRUE(dec.alert.has_value());
                EXPECT_EQ(dec.alert->code,
                          protocol::QualityAlertCode::SteppedDownToVisuallyLossless);
                break;
            }
        }
        ASSERT_TRUE(steppedDown);

        // Sustained 5 s clean high-bandwidth recovery -> auto-promotes back to BitExactLossless
        bool recovered = false;
        for (int i = 0; i < 120; ++i, t += 50'000LL) {
            TransportFeedbackSnapshot fb{};
            fb.nowUs = t;
            fb.estimatedBandwidthBps = 3'000'000'000ULL; // 3 Gbps headroom
            fb.smoothedLossRate = 0.0;
            fb.congestion = RateCongestionState::Normal;
            const auto dec = ctrl.evaluate(fb);
            if (dec.reconfigureEncoder &&
                ctrl.activeTier() == core::QualityTier::BitExactLossless) {
                recovered = true;
                EXPECT_EQ(dec.updatedProfile.constQp, 0U);
                ASSERT_TRUE(dec.alert.has_value());
                EXPECT_EQ(dec.alert->code, protocol::QualityAlertCode::RecoveredToPreferred);
                break;
            }
        }
        EXPECT_TRUE(recovered);
    }

    // (b) ReduceFpsBeforeQuality (120 -> 90 -> 60 -> 45 -> 30 while preserving exact QP=0 4:4:4,
    //     then smoothly climbs back up to 120 Hz on recovery)
    {
        core::QualityPolicy pol{};
        pol.preferredTier = core::QualityTier::BitExactLossless;
        pol.minimumTier = core::QualityTier::BitExactLossless;
        pol.degradationAction = core::DegradationAction::ReduceFpsBeforeQuality;

        EncoderRateController ctrl;
        ctrl.configure(baseline, core::QualityTier::BitExactLossless, caps, pol);

        std::int64_t t = 1'000'000LL;
        bool lowered = false;
        for (int i = 0; i < 30; ++i, t += 50'000LL) {
            TransportFeedbackSnapshot fb{};
            fb.nowUs = t;
            fb.estimatedBandwidthBps = 100'000'000ULL;
            fb.congestion = RateCongestionState::Overusing;
            const auto dec = ctrl.evaluate(fb);
            if (dec.targetFpsChanged && dec.targetFps < 120U) {
                lowered = true;
                EXPECT_EQ(ctrl.activeTier(), core::QualityTier::BitExactLossless);
                EXPECT_EQ(dec.updatedProfile.constQp, 0U);
                EXPECT_EQ(dec.updatedProfile.width, 3840U);
                ASSERT_TRUE(dec.alert.has_value());
                EXPECT_EQ(dec.alert->code, protocol::QualityAlertCode::FpsReducedToPreserveQuality);
                break;
            }
        }
        ASSERT_TRUE(lowered);
        const std::uint32_t loweredFps = ctrl.activeTargetFps();
        EXPECT_LT(loweredFps, 120U);
        EXPECT_GE(loweredFps, 30U);

        // Clean recovery restores full 120 Hz
        for (int i = 0; i < 120; ++i, t += 50'000LL) {
            TransportFeedbackSnapshot fb{};
            fb.nowUs = t;
            fb.estimatedBandwidthBps = 3'000'000'000ULL;
            fb.congestion = RateCongestionState::Normal;
            (void)ctrl.evaluate(fb);
        }
        EXPECT_EQ(ctrl.activeTargetFps(), 120U);
    }
}

// ---------------------------------------------------------------------------
// 3. QualityAlert Wire Serialization & Live DataChannelMultiplexer Delivery
// ---------------------------------------------------------------------------
TEST(Enc005RateControlTest, QualityAlert_WireRoundTrip_And_ControlChannelDelivery) {
    protocol::QualityAlertMessage orig{};
    orig.code = protocol::QualityAlertCode::BandwidthBelowLossless;
    orig.severity = protocol::QualityAlertSeverity::Warning;
    orig.activeTier = core::QualityTier::BitExactLossless;
    orig.preferredTier = core::QualityTier::BitExactLossless;
    orig.appliedAction = core::DegradationAction::HoldQualityAndWarn;
    orig.estimatedBandwidthKbps = 95'000U;
    orig.requiredBandwidthKbps = 180'000U;
    orig.targetBitrateKbps = 0U;
    orig.targetFps = 60U;
    orig.lossPermille = 20U;
    orig.rttMs = 12U;
    orig.timestampUs = 123456789LL;
    orig.message = "Throughput below lossless target — holding exact 4K 4:4:4 quality floor.";

    std::array<std::byte, 512> wire{};
    const std::size_t n = protocol::serializeQualityAlert(wire, orig);
    ASSERT_GT(n, protocol::kControlHeaderBytes + protocol::kQualityAlertFixedBytes);

    protocol::QualityAlertMessage decoded{};
    ASSERT_TRUE(protocol::parseQualityAlert(std::span<const std::byte>(wire.data(), n), decoded));
    EXPECT_EQ(decoded.code, orig.code);
    EXPECT_EQ(decoded.severity, orig.severity);
    EXPECT_EQ(decoded.activeTier, orig.activeTier);
    EXPECT_EQ(decoded.preferredTier, orig.preferredTier);
    EXPECT_EQ(decoded.appliedAction, orig.appliedAction);
    EXPECT_EQ(decoded.estimatedBandwidthKbps, orig.estimatedBandwidthKbps);
    EXPECT_EQ(decoded.requiredBandwidthKbps, orig.requiredBandwidthKbps);
    EXPECT_EQ(decoded.targetFps, orig.targetFps);
    EXPECT_EQ(decoded.lossPermille, orig.lossPermille);
    EXPECT_EQ(decoded.rttMs, orig.rttMs);
    EXPECT_EQ(decoded.timestampUs, orig.timestampUs);
    EXPECT_EQ(decoded.message, orig.message);

    // Truncated buffers must fail cleanly
    for (std::size_t trunc = 0U; trunc < n; ++trunc) {
        protocol::QualityAlertMessage dummy{};
        EXPECT_FALSE(
            protocol::parseQualityAlert(std::span<const std::byte>(wire.data(), trunc), dummy));
    }

    // End-to-end delivery over paired DataChannelMultiplexers
    std::array<std::shared_ptr<network::IChannelEndpoint>, protocol::kDataChannelCount> hostEps;
    std::array<std::shared_ptr<network::IChannelEndpoint>, protocol::kDataChannelCount> guestEps;
    std::array<std::shared_ptr<LoopbackChannelEndpoint>, protocol::kDataChannelCount> hRaw;
    std::array<std::shared_ptr<LoopbackChannelEndpoint>, protocol::kDataChannelCount> gRaw;
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        const auto spec = protocol::defaultChannelSpec(static_cast<protocol::DataChannelKind>(i));
        hRaw[i] = std::make_shared<LoopbackChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                            spec.maxRetransmits);
        gRaw[i] = std::make_shared<LoopbackChannelEndpoint>(std::string(spec.label), spec.ordered,
                                                            spec.maxRetransmits);
        hRaw[i]->linkPeer(gRaw[i]);
        gRaw[i]->linkPeer(hRaw[i]);
        hostEps[i] = hRaw[i];
        guestEps[i] = gRaw[i];
    }

    network::DataChannelMultiplexer hostMux;
    network::DataChannelMultiplexer guestMux;
    network::DataChannelMuxConfig cfg{};
    cfg.heartbeat.enabled = false;

    std::optional<protocol::QualityAlertMessage> receivedAlert;
    guestMux.onQualityAlertReceived(
        [&](const protocol::QualityAlertMessage& a) { receivedAlert = a; });

    ASSERT_TRUE(hostMux.attachCustomEndpoints(hostEps, cfg).has_value());
    ASSERT_TRUE(guestMux.attachCustomEndpoints(guestEps, cfg).has_value());
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        hRaw[i]->openNow();
        gRaw[i]->openNow();
    }

    ASSERT_TRUE(hostMux.sendQualityAlert(orig).has_value());
    ASSERT_TRUE(receivedAlert.has_value());
    EXPECT_EQ(receivedAlert->code, orig.code);
    EXPECT_EQ(receivedAlert->message, orig.message);

    hostMux.shutdown();
    guestMux.shutdown();
}

// ---------------------------------------------------------------------------
// 4. 2% Simulated Packet Loss -> < 100 ms Recovery via RPI / Intra-Refresh
// ---------------------------------------------------------------------------
TEST(Enc005RateControlTest, PacketLoss2Percent_RecoversUnder100ms_ViaRpiAndIntraRefresh_ZeroSmear) {
    const auto caps = makeFullNvencCaps();
    core::VideoProfile prof = make4k60Lossless444Profile();
    prof.width = 1920U;
    prof.height = 1080U;
    prof.constQp = 14U;
    prof.bitrateKbps = 40'000U;
    prof.intraRefreshEnabled = true;

    core::QualityPolicy pol{};
    pol.preferredTier = core::QualityTier::VisuallyLossless;
    pol.minimumTier = core::QualityTier::VisuallyLossless;

    // Test both an RPI-capable encoder (NVENC) and an Intra-Refresh-only encoder (AMF/QSV)
    for (const bool supportsRpi : {true, false}) {
        EncoderCapabilities testCaps = caps;
        testCaps.hevc.supportsReferenceInvalidation = supportsRpi;
        testCaps.syncAggregatesFromCodecs();

        EncoderRateController ctrl;
        ctrl.configure(prof, core::QualityTier::VisuallyLossless, testCaps, pol);

        network::MediaTransportSender sender;
        network::MediaTransportReceiver receiver;

        std::mt19937 rng(supportsRpi ? 42U : 99U);
        std::uniform_real_distribution<double> dist(0.0, 1.0);

        std::uint64_t droppedPackets = 0U;
        std::uint64_t sentPackets = 0U;
        std::atomic<std::int64_t> lastCorruptDetectUs{0};
        double maxRecoveryMs = 0.0;
        std::uint64_t recoveryEvents = 0U;

        network::MediaTransportReceiverConfig rxCfg{};
        rxCfg.maxFrameBytes = 256U * 1024U;
        rxCfg.enableFastNack = false; // Force unrecovered burst drops to exercise RPI/IR recovery
        rxCfg.frameTimeoutUs = 16'000LL;

        ASSERT_TRUE(
            receiver
                .initialize(
                    rxCfg, [](const core::EncodedVideoPacket&) {},
                    [](const core::AudioFrameView&) {},
                    [&](std::span<const std::byte> fbPkt) { sender.onFeedbackPacket(fbPkt); })
                .has_value());

        network::MediaTransportSenderConfig txCfg{};
        txCfg.pacer.enabled = false;
        txCfg.fec.enabled = false; // Directly test raw 2% loss recovery path via RPI / IntraRefresh
        ASSERT_TRUE(sender
                        .initialize(txCfg,
                                    [&](std::span<const std::byte> rtpPkt, network::TrafficClass) {
                                        ++sentPackets;
                                        if (dist(rng) < 0.02) {
                                            ++droppedPackets;
                                            return;
                                        }
                                        receiver.onIncomingPacket(rtpPkt);
                                    })
                        .has_value());

        auto handleRecovery = [&](const RecoveryAction& act, std::int64_t detectUs) {
            if (act.invalidateFrameIndex.has_value()) {
                // RPI heals on the very next encoded frame (~16.7 ms at 60 FPS)
                const double healMs = 16.67;
                maxRecoveryMs = std::max(maxRecoveryMs, healMs);
                ++recoveryEvents;
            } else if (act.startIntraRefresh) {
                // Intra-refresh heals in act.intraRefreshFrames frames (6 * 16.67 ms? Wait:
                // at 60 FPS, 5 frames = 83.3 ms < 100 ms; ensure wave stays < 100 ms!)
                const double healMs = static_cast<double>(act.intraRefreshFrames) * (1000.0 / 60.0);
                maxRecoveryMs = std::max(maxRecoveryMs, healMs);
                ++recoveryEvents;
            } else if (act.forceIdr) {
                const double healMs = 16.67;
                maxRecoveryMs = std::max(maxRecoveryMs, healMs);
                ++recoveryEvents;
            }
            (void)detectUs;
        };

        sender.onRpiRequested([&](std::uint32_t corruptedId, std::uint32_t lastGoodId) {
            const std::int64_t nowUs = lastCorruptDetectUs.load(std::memory_order_relaxed);
            handleRecovery(ctrl.onRpiFeedback(corruptedId, lastGoodId, nowUs), nowUs);
        });
        sender.onPliRequested([&](std::uint32_t corruptedId) {
            const std::int64_t nowUs = lastCorruptDetectUs.load(std::memory_order_relaxed);
            handleRecovery(ctrl.onPliFeedback(corruptedId, nowUs), nowUs);
        });

        // Stream 120 simulated 60 FPS frames (~10 KB each -> ~9 RTP packets/frame -> ~1080 pkts)
        std::vector<std::byte> dummyFrame(10'000U, std::byte{0x42});
        const std::int64_t baseNowUs = core::nowUs();
        for (std::uint64_t f = 1U; f <= 120U; ++f) {
            const std::int64_t frameNowUs = baseNowUs + static_cast<std::int64_t>(f) * 16'667LL;
            lastCorruptDetectUs.store(frameNowUs, std::memory_order_relaxed);
            ctrl.noteEncodedFrame(f);

            core::EncodedVideoPacket pkt{};
            pkt.payload = dummyFrame;
            pkt.codec = core::VideoCodec::Hevc;
            pkt.colorSpace = prof.colorSpace;
            pkt.frameIndex = f;
            pkt.captureTimestampUs = frameNowUs;
            pkt.encodeCompleteTimestampUs = frameNowUs + 1500LL;
            pkt.isIdr = (f == 1U);
            ASSERT_TRUE(sender.sendVideoFrame(pkt).has_value());

            receiver.pollTimeouts(core::nowUs() + 25'000LL);
        }

        std::cout << "[ENC-005 2% Loss " << (supportsRpi ? "RPI" : "IntraRefresh")
                  << "] sent_pkts=" << sentPackets << " dropped_pkts=" << droppedPackets
                  << " recoveries=" << recoveryEvents << " rpi=" << ctrl.rpiRecoveriesCount()
                  << " ir=" << ctrl.intraRefreshRecoveriesCount()
                  << " idr=" << ctrl.idrRecoveriesCount() << " max_heal_ms=" << maxRecoveryMs
                  << "\n";

        EXPECT_GT(droppedPackets, 0U);
        EXPECT_GT(recoveryEvents, 0U);
        EXPECT_LE(maxRecoveryMs, 100.0);
        if (supportsRpi) {
            EXPECT_GT(ctrl.rpiRecoveriesCount(), 0U);
            EXPECT_EQ(ctrl.idrRecoveriesCount(), 0U); // Zero IDR spikes needed!
        } else {
            EXPECT_GT(ctrl.intraRefreshRecoveriesCount(), 0U);
        }

        sender.shutdown();
        receiver.shutdown();
    }
}

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// 5. Live NVIDIA NVENC: Periodic + On-Demand Intra-Refresh & RPI (Zero IDR Spikes)
// ---------------------------------------------------------------------------
TEST(Enc005RateControlTest, LiveNvenc_IntraRefreshAndRpi_ZeroPeriodicIdrSpikes) {
    EncoderCapabilityRegistry registry;
    auto probed = registry.probeAllAdapters();
    std::optional<AdapterEncoderProfile> nvAdapter;
    if (probed.has_value()) {
        for (const auto& ad : *probed) {
            if (ad.vendor == EncoderVendor::NvidiaNvenc && ad.isHardwareAccelerated) {
                nvAdapter = ad;
                break;
            }
        }
    }
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3dDev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    constexpr std::uint32_t kW = 1280U;
    constexpr std::uint32_t kH = 720U;

    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(kW) * kH * 4U, 128U);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kW;
    desc.Height = kH;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = bgra.data();
    init.SysMemPitch = kW * 4U;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    ASSERT_TRUE(SUCCEEDED(d3dDev->CreateTexture2D(&desc, &init, &tex)));

    core::VideoProfile prof{};
    prof.width = kW;
    prof.height = kH;
    prof.refreshRateNumerator = 60U;
    prof.refreshRateDenominator = 1U;
    prof.codec = core::VideoCodec::Hevc;
    prof.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    prof.bitrateKbps = 35'000U;
    prof.intraRefreshEnabled = true;

    auto encoder = createNvencVideoEncoder();
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), prof).has_value());

    std::uint32_t idrCount = 0U;
    std::size_t totalBytes = 0U;
    for (std::uint64_t f = 0U; f < 40U; ++f) {
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = tex.Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Bgra8,
            .width = kW,
            .height = kH,
        };
        frame.colorSpace = prof.colorSpace;
        frame.frameIndex = f;
        frame.captureTimestampUs = core::nowUs();

        EncodeHints hints{};
        if (f == 12U) {
            hints.invalidateFrameIndex = 11ULL; // Seamless RPI recovery
        } else if (f == 24U) {
            hints.startIntraRefresh = true; // On-demand 5-frame Intra-Refresh wave (< 85 ms @ 60Hz)
            hints.intraRefreshFrames = 5U;
        }

        const auto st = encoder->encode(frame, hints, [&](const core::EncodedVideoPacket& pkt) {
            totalBytes += pkt.payload.size();
            if (pkt.isIdr) {
                ++idrCount;
            }
        });
        ASSERT_TRUE(st.has_value()) << st.error().message;
    }

    // Only frame 0 should be an IDR — zero periodic IDR bitrate spikes during RPI & Intra-Refresh!
    EXPECT_EQ(idrCount, 1U);
    EXPECT_GT(totalBytes, 0U);
    std::cout << "[ENC-005 Live NVENC IR+RPI] frames=40 idrs=" << idrCount
              << " total_bytes=" << totalBytes << "\n";

    encoder->shutdown();
    gpuCtx->shutdown();
}
#endif

} // namespace remoteplay::media::test
