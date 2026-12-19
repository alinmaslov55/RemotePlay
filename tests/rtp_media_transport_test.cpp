#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/network/DelayGradientBwe.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PacketPacer.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/network/QosDscp.hpp"
#include "remoteplay/network/RtpMediaTransport.hpp"
#include "remoteplay/protocol/MediaFeedback.hpp"
#include "remoteplay/protocol/ReedSolomonFec.hpp"
#include "remoteplay/protocol/RtpMediaHeader.hpp"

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
#include <mutex>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <srtp2/srtp.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::network::test {

namespace {

[[nodiscard]] std::vector<std::byte> makeDeterministicPayload(std::size_t size,
                                                              std::uint32_t seed) {
    std::vector<std::byte> out(size);
    std::uint32_t state = seed * 2654435761U + 0x9E3779B9U;
    for (std::size_t i = 0; i < size; ++i) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        out[i] = static_cast<std::byte>(state & 0xFFU);
    }
    return out;
}

TEST(RtpMediaTransportTest, CauchyRsFec_ExactRecovery_SingleMultiBurstAndBoundarySizes) {
    struct Case {
        std::uint8_t k;
        std::uint8_t m;
        std::size_t shardLen;
    };
    const std::array<Case, 5> cases = {{
        {1U, 2U, 37U},
        {8U, 4U, 1352U},
        {32U, 8U, 1352U},
        {48U, 12U, 1025U},
        {64U, 16U, 513U},
    }};

    std::mt19937 rng(0xC0FFEE12U);

    for (const auto& c : cases) {
        const std::size_t total = static_cast<std::size_t>(c.k) + c.m;
        std::vector<std::vector<std::byte>> original(c.k);
        std::vector<std::vector<std::byte>> shards(total, std::vector<std::byte>(c.shardLen));
        std::vector<std::span<const std::byte>> dataViews(c.k);
        std::vector<std::span<std::byte>> parityViews(c.m);
        std::vector<std::span<std::byte>> allViews(total);

        for (std::uint8_t i = 0; i < c.k; ++i) {
            original[i] = makeDeterministicPayload(c.shardLen, 100U + i + c.k);
            std::memcpy(shards[i].data(), original[i].data(), c.shardLen);
            dataViews[i] = original[i];
        }
        for (std::uint8_t p = 0; p < c.m; ++p) {
            parityViews[p] = shards[c.k + p];
        }
        for (std::size_t i = 0; i < total; ++i) {
            allViews[i] = shards[i];
        }

        // Pre-prepare random drop mask outside the allocation counter scope
        std::array<bool, protocol::kMaxFecTotalShards> present{};
        present.fill(false);
        for (std::size_t i = 0; i < total; ++i) {
            present[i] = true;
        }
        std::vector<std::size_t> indices(total);
        for (std::size_t i = 0; i < total; ++i) {
            indices[i] = i;
        }
        std::shuffle(indices.begin(), indices.end(), rng);
        const std::size_t dropCount = std::min<std::size_t>(c.m, total - c.k);

        // Verify zero dynamic heap allocations during steady-state encode & decode
        std::size_t heapAllocs = 0U;
        {
            remoteplay::test::ScopedAllocationCounter allocCounter;
            auto encStatus =
                protocol::CauchyReedSolomon::encodeParity(dataViews, parityViews, c.shardLen);
            ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;

            for (std::size_t d = 0; d < dropCount; ++d) {
                const std::size_t idx = indices[d];
                present[idx] = false;
                std::memset(shards[idx].data(), 0xEE, c.shardLen);
            }

            auto decStatus = protocol::CauchyReedSolomon::decodeMissing(
                allViews, std::span<const bool>(present.data(), total), c.k, c.m, c.shardLen);
            ASSERT_TRUE(decStatus.has_value()) << decStatus.error().message;
            heapAllocs = allocCounter.allocations();
        }

        for (std::uint8_t i = 0; i < c.k; ++i) {
            ASSERT_EQ(std::memcmp(shards[i].data(), original[i].data(), c.shardLen), 0)
                << "Mismatch in recovered shard " << static_cast<int>(i) << " (K=" << int(c.k)
                << ", M=" << int(c.m) << ")";
        }
        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(heapAllocs, 0U)
                << "CauchyReedSolomon performed dynamic heap allocations during encode/decode";
        }
    }
}

TEST(RtpMediaTransportTest, PacketizationAndReassembly_SubMillisecondOverhead_And_ZeroAllocs) {
    constexpr std::size_t kFrameSizeBytes = 256U * 1024U + 417U; // Odd tail size (~256 KB frame)
    constexpr std::uint32_t kNumFrames = 80U;

    MediaTransportSender sender;
    MediaTransportReceiver receiver;

    std::uint32_t deliveredVideo = 0U;
    std::uint32_t deliveredAudio = 0U;
    std::vector<std::byte> expectedVideo = makeDeterministicPayload(kFrameSizeBytes, 777U);
    std::vector<std::byte> expectedAudio = makeDeterministicPayload(960U * 6U, 999U); // 5ms 24-bit

    MediaTransportReceiverConfig rxCfg{};
    rxCfg.maxFrameBytes = 512U * 1024U;
    rxCfg.maxBlocksPerFrame = 16U;
    rxCfg.enableFastNack = false;
    rxCfg.enableArrivalFeedback = false;

    ASSERT_TRUE(receiver
                    .initialize(
                        rxCfg,
                        [&](const core::EncodedVideoPacket& pkt) {
                            ASSERT_EQ(pkt.payload.size(), expectedVideo.size());
                            ASSERT_EQ(std::memcmp(pkt.payload.data(), expectedVideo.data(),
                                                  expectedVideo.size()),
                                      0);
                            ++deliveredVideo;
                        },
                        [&](const core::AudioFrameView& audio) {
                            ASSERT_EQ(audio.samples.size(), expectedAudio.size());
                            ASSERT_EQ(std::memcmp(audio.samples.data(), expectedAudio.data(),
                                                  expectedAudio.size()),
                                      0);
                            ++deliveredAudio;
                        },
                        nullptr)
                    .has_value());

    MediaTransportSenderConfig txCfg{};
    txCfg.pacer.enabled =
        false; // Direct synchronous dispatch to measure pure packetize+FEC+rx time
    txCfg.fec.enabled = true;
    txCfg.fec.maxDataShardsPerBlock = 32U;
    txCfg.fec.baseFecPercent = 15U;
    txCfg.fec.idrBoostPercent = 5U;

    ASSERT_TRUE(sender
                    .initialize(txCfg,
                                [&](std::span<const std::byte> pkt, TrafficClass) {
                                    ASSERT_LE(pkt.size(), txCfg.mtuBytes);
                                    receiver.onIncomingPacket(pkt);
                                })
                    .has_value());

    // Warmup 5 frames
    for (std::uint32_t i = 0; i < 5U; ++i) {
        core::EncodedVideoPacket v{};
        v.payload = expectedVideo;
        v.codec = core::VideoCodec::Hevc;
        v.frameIndex = i + 1U;
        v.isIdr = (i == 0U);
        ASSERT_TRUE(sender.sendVideoFrame(v).has_value());
    }
    deliveredVideo = 0U;

    const std::int64_t tStartUs = core::nowUs();
    std::size_t steadyHeapAllocs = 0U;
    {
        remoteplay::test::ScopedAllocationCounter allocCounter;
        for (std::uint32_t i = 0; i < kNumFrames; ++i) {
            core::EncodedVideoPacket v{};
            v.payload = expectedVideo;
            v.codec = (i % 3U == 0U)
                          ? core::VideoCodec::H264
                          : ((i % 3U == 1U) ? core::VideoCodec::Hevc : core::VideoCodec::Av1);
            v.frameIndex = 10U + i;
            v.isIdr = (i % 30U == 0U);
            ASSERT_TRUE(sender.sendVideoFrame(v).has_value());

            core::AudioFrameView a{};
            a.samples = expectedAudio;
            a.format.codec = (i % 2U == 0U) ? core::AudioCodec::RawPcm : core::AudioCodec::Opus;
            ASSERT_TRUE(sender.sendAudioFrame(a).has_value());
        }
        steadyHeapAllocs = allocCounter.allocations();
    }
    const std::int64_t totalUs = std::max<std::int64_t>(1, core::nowUs() - tStartUs);
    const double avgPerFrameMs =
        (static_cast<double>(totalUs) / static_cast<double>(kNumFrames)) / 1000.0;

    std::cout << "[NET-002 256KB Packetize+FEC+Reassemble] frames=" << deliveredVideo
              << " audio=" << deliveredAudio << " avg_overhead=" << avgPerFrameMs
              << " ms, heap_allocs=" << steadyHeapAllocs << "\n";

    EXPECT_EQ(deliveredVideo, kNumFrames);
    EXPECT_EQ(deliveredAudio, kNumFrames);
#if !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(avgPerFrameMs, 1.0) << "Packetization + FEC + reassembly exceeded < 1.0 ms gate!";
#else
    EXPECT_LT(avgPerFrameMs, 10.0);
#endif
    if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
        EXPECT_EQ(steadyHeapAllocs, 0U)
            << "Steady-state packetize/FEC/reassembly performed dynamic heap allocations";
    }

    sender.shutdown();
    receiver.shutdown();
}

TEST(RtpMediaTransportTest,
     LossRecovery_1To3PercentRandomUdpLoss_100PercentFramesRecoveredZeroCorruption) {
    constexpr std::uint32_t kTotalFrames = 200U;
    constexpr double kLossRate = 0.03; // 3.0% random UDP packet loss

    std::mt19937 rng(0x20261218U);
    std::uniform_real_distribution<double> dist(0.0, 1.0);

    std::vector<std::vector<std::byte>> sentFrames(kTotalFrames);
    for (std::uint32_t f = 0; f < kTotalFrames; ++f) {
        // Mix of large 160 KB keyframes and 64 KB P-frames with odd unaligned lengths
        const std::size_t sz = (f % 30U == 0U) ? (160U * 1024U + 313U) : (64U * 1024U + 77U);
        sentFrames[f] = makeDeterministicPayload(sz, 5000U + f);
    }

    MediaTransportSender sender;
    MediaTransportReceiver receiver;

    std::uint32_t deliveredCount = 0U;
    std::uint32_t byteMismatches = 0U;
    std::uint64_t droppedPackets = 0U;

    MediaTransportReceiverConfig rxCfg{};
    rxCfg.maxFrameBytes = 512U * 1024U;
    rxCfg.maxBlocksPerFrame = 16U;
    rxCfg.enableFastNack = false; // Prove 100% 0-RTT FEC recovery even WITHOUT NACK retransmits!
    rxCfg.enableArrivalFeedback = true;

    ASSERT_TRUE(receiver
                    .initialize(
                        rxCfg,
                        [&](const core::EncodedVideoPacket& pkt) {
                            const std::size_t idx = static_cast<std::size_t>(pkt.frameIndex - 1U);
                            ASSERT_LT(idx, sentFrames.size());
                            if (pkt.payload.size() != sentFrames[idx].size() ||
                                std::memcmp(pkt.payload.data(), sentFrames[idx].data(),
                                            sentFrames[idx].size()) != 0) {
                                ++byteMismatches;
                            }
                            ++deliveredCount;
                        },
                        nullptr,
                        [&](std::span<const std::byte> fb) { sender.onFeedbackPacket(fb); })
                    .has_value());

    MediaTransportSenderConfig txCfg{};
    txCfg.pacer.enabled = false;
    txCfg.fec.enabled = true;
    txCfg.fec.maxDataShardsPerBlock = 32U;
    txCfg.fec.baseFecPercent = 25U; // 8 parity shards per 32 data shards (heals 3% loss in 0 RTT)
    txCfg.fec.idrBoostPercent = 10U;
    txCfg.fec.minParityShards = 4U;
    txCfg.fec.maxParityShards = 16U;

    ASSERT_TRUE(sender
                    .initialize(txCfg,
                                [&](std::span<const std::byte> pkt, TrafficClass) {
                                    if (dist(rng) < kLossRate) {
                                        ++droppedPackets;
                                        return; // Drop packet!
                                    }
                                    receiver.onIncomingPacket(pkt);
                                })
                    .has_value());
    sender.setObservedLossRateOverride(kLossRate);

    for (std::uint32_t f = 0; f < kTotalFrames; ++f) {
        core::EncodedVideoPacket v{};
        v.payload = sentFrames[f];
        v.codec = core::VideoCodec::Hevc;
        v.frameIndex = f + 1U;
        v.isIdr = (f % 30U == 0U);
        ASSERT_TRUE(sender.sendVideoFrame(v).has_value());
    }

    const auto rxStats = receiver.stats();
    std::cout << "[NET-002 3% Random Loss 0-RTT FEC] frames=" << deliveredCount << "/"
              << kTotalFrames << " fec_recovered=" << rxStats.framesRecoveredByFec
              << " dropped_pkts=" << droppedPackets << " byte_mismatches=" << byteMismatches
              << "\n";

    EXPECT_GT(droppedPackets, 200U);
    EXPECT_GT(rxStats.framesRecoveredByFec, 100U);
    EXPECT_EQ(deliveredCount, kTotalFrames)
        << "Did not recover 100% of frames under 3% random UDP packet loss!";
    EXPECT_EQ(byteMismatches, 0U) << "Visual/bitstream corruption detected after FEC recovery!";

    sender.shutdown();
    receiver.shutdown();
}

TEST(RtpMediaTransportTest, FastNackDeadlineCutoff_And_RpiPliSignaling) {
    MediaTransportSender sender;
    MediaTransportReceiver receiver;

    const std::vector<std::byte> frame1Data = makeDeterministicPayload(20U * 1024U + 19U, 101U);
    const std::vector<std::byte> frame2Data = makeDeterministicPayload(20U * 1024U + 37U, 202U);
    const std::vector<std::byte> frame3Data = makeDeterministicPayload(20U * 1024U + 51U, 303U);

    std::vector<std::uint64_t> deliveredFrameIds;
    std::vector<std::vector<std::byte>> deliveredPayloads;
    std::atomic<std::uint32_t> rpiCorruptedId{0U};
    std::atomic<std::uint32_t> rpiLastGoodId{0U};

    MediaTransportReceiverConfig rxCfg{};
    rxCfg.maxFrameBytes = 128U * 1024U;
    rxCfg.maxBlocksPerFrame = 8U;
    rxCfg.enableFastNack = true;
    rxCfg.frameTimeoutUs = 15000LL; // 15 ms timeout -> triggers RPI

    std::vector<std::vector<std::byte>> queuedFeedback;
    ASSERT_TRUE(receiver
                    .initialize(
                        rxCfg,
                        [&](const core::EncodedVideoPacket& pkt) {
                            deliveredFrameIds.push_back(pkt.frameIndex);
                            deliveredPayloads.emplace_back(pkt.payload.begin(), pkt.payload.end());
                        },
                        nullptr,
                        [&](std::span<const std::byte> fb) {
                            queuedFeedback.emplace_back(fb.begin(), fb.end());
                        })
                    .has_value());

    MediaTransportSenderConfig txCfg{};
    txCfg.pacer.enabled = false;
    txCfg.maxNackDeadlineUs = 20000LL; // 20 ms strict deadline
    txCfg.fec.enabled = false;         // Force Fast NACK & RPI path deterministically

    bool dropBurstOnFrame2 = false;
    std::uint32_t frame2Dropped = 0U;
    bool dropHeavyOnFrame3 = false;
    std::uint32_t frame3Dropped = 0U;

    ASSERT_TRUE(
        sender
            .initialize(txCfg,
                        [&](std::span<const std::byte> pkt, TrafficClass) {
                            protocol::RtpHeader rtp{};
                            protocol::MediaFrameSubheader sub{};
                            ASSERT_TRUE(protocol::parseMediaPacketHeader(pkt, rtp, sub));
                            const bool isRtx = (sub.flags & protocol::kMediaFlagRetransmit) != 0U;

                            if (dropBurstOnFrame2 && sub.frameId == 2U && !isRtx &&
                                sub.shardIndex >= 3U && sub.shardIndex <= 5U) {
                                ++frame2Dropped;
                                return; // Drop 3 contiguous packets (no FEC -> needs Fast NACK!)
                            }
                            if (dropHeavyOnFrame3 && sub.frameId == 3U && !isRtx &&
                                sub.shardIndex >= 2U && sub.shardIndex <= 6U) {
                                ++frame3Dropped;
                                return; // Drop 5 packets and hold feedback past deadline!
                            }
                            receiver.onIncomingPacket(pkt);
                        })
            .has_value());

    sender.onRpiRequested([&](std::uint32_t corruptedId, std::uint32_t lastGoodId) {
        rpiCorruptedId.store(corruptedId);
        rpiLastGoodId.store(lastGoodId);
    });

    // 1) Frame 1 (IDR) arrives cleanly -> sets lastGoodFrameId = 1
    core::EncodedVideoPacket f1{
        .payload = frame1Data, .codec = core::VideoCodec::Hevc, .frameIndex = 1U, .isIdr = true};
    ASSERT_TRUE(sender.sendVideoFrame(f1).has_value());
    ASSERT_EQ(deliveredFrameIds.size(), 1U);
    EXPECT_EQ(deliveredFrameIds[0], 1U);

    // 2) Frame 2 loses 3 packets -> Receiver emits Fast NACK -> Sender retransmits within deadline!
    queuedFeedback.clear();
    dropBurstOnFrame2 = true;
    core::EncodedVideoPacket f2{
        .payload = frame2Data, .codec = core::VideoCodec::Hevc, .frameIndex = 2U, .isIdr = false};
    ASSERT_TRUE(sender.sendVideoFrame(f2).has_value());
    EXPECT_EQ(frame2Dropped, 3U);
    EXPECT_EQ(deliveredFrameIds.size(), 1U); // Still missing 3 shards before NACK

    ASSERT_FALSE(queuedFeedback.empty());
    for (const auto& fb : queuedFeedback) {
        sender.onFeedbackPacket(fb);
    }
    EXPECT_EQ(deliveredFrameIds.size(), 2U);
    EXPECT_EQ(deliveredFrameIds[1], 2U);
    EXPECT_EQ(deliveredPayloads[1], frame2Data);
    EXPECT_GE(sender.stats().nackRetransmitsSent, 3U);
    EXPECT_GE(receiver.stats().framesRecoveredByNack, 1U);

    // 3) Frame 3 loses 5 packets, NACK arrives AFTER maxNackDeadlineUs -> suppressed + RPI emitted!
    queuedFeedback.clear();
    dropBurstOnFrame2 = false;
    dropHeavyOnFrame3 = true;
    core::EncodedVideoPacket f3{
        .payload = frame3Data, .codec = core::VideoCodec::Hevc, .frameIndex = 3U, .isIdr = false};
    ASSERT_TRUE(sender.sendVideoFrame(f3).has_value());
    EXPECT_EQ(frame3Dropped, 5U);
    ASSERT_FALSE(queuedFeedback.empty());

    // Sleep past 20 ms NACK deadline so Sender MUST suppress stale retransmissions
    std::this_thread::sleep_for(std::chrono::milliseconds(26));
    const std::uint64_t rtxBefore = sender.stats().nackRetransmitsSent;
    for (const auto& fb : queuedFeedback) {
        sender.onFeedbackPacket(fb);
    }
    EXPECT_EQ(sender.stats().nackRetransmitsSent, rtxBefore);
    EXPECT_GT(sender.stats().nackExpiredSuppressed, 0U);

    // Poll Receiver timeout -> emits RPI(corrupted=3, lastGood=2) to Host!
    queuedFeedback.clear();
    receiver.pollTimeouts(core::nowUs() + 20000LL);
    ASSERT_FALSE(queuedFeedback.empty());
    for (const auto& fb : queuedFeedback) {
        sender.onFeedbackPacket(fb);
    }
    EXPECT_EQ(rpiCorruptedId.load(), 3U);
    EXPECT_EQ(rpiLastGoodId.load(), 2U);
    EXPECT_GE(sender.stats().rpiRequestsReceived, 1U);

    sender.shutdown();
    receiver.shutdown();
}

TEST(RtpMediaTransportTest, MicrosecondPacketPacer_SpreadWindow_Preemption_And_QosDscp) {
#ifdef _WIN32
    WSADATA wsa{};
    ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
    {
        SOCKET s4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        SOCKET s6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        ASSERT_NE(s4, INVALID_SOCKET);
        ASSERT_NE(s6, INVALID_SOCKET);

        SocketQosTagging qos4;
        auto r4 =
            qos4.applyToSocket(static_cast<std::uintptr_t>(s4), false, TrafficClass::VideoAf41);
        ASSERT_TRUE(r4.has_value()) << r4.error().message;
        EXPECT_EQ(r4->appliedDscp, 34U);
        EXPECT_TRUE(r4->qos2FlowActive || r4->ipTosApplied);

        SocketQosTagging qos6;
        auto r6 =
            qos6.applyToSocket(static_cast<std::uintptr_t>(s6), true, TrafficClass::InputControlEf);
        ASSERT_TRUE(r6.has_value()) << r6.error().message;
        EXPECT_EQ(r6->appliedDscp, 46U);

        qos4.release();
        qos6.release();
        closesocket(s4);
        closesocket(s6);
    }
    WSACleanup();
#endif

    // Verify high-resolution microsecond pacer spreads a 160-packet burst across ~55% of 16.67 ms
    // AND immediately preempts video when an Input/Control EF packet arrives mid-burst.
    constexpr std::uint32_t kVideoPackets = 160U;
    constexpr std::uint32_t kFrameIntervalUs = 16667U;

    core::FixedBlockPool pool(1408U, 512U);
    PacketPacer pacer;

    std::atomic<std::int64_t> firstVideoUs{0};
    std::atomic<std::int64_t> lastVideoUs{0};
    std::atomic<std::uint32_t> videoCount{0};
    std::atomic<std::int64_t> hiDispatchUs{0};
    std::atomic<std::uint32_t> videoCountAtHiDispatch{0};

    PacketPacerConfig pCfg{};
    pCfg.enabled = true;
    pCfg.burstSpreadFraction = 0.55; // ~9.17 ms target spread
    pCfg.defaultFrameIntervalUs = kFrameIntervalUs;

    ASSERT_TRUE(pacer
                    .start(pCfg,
                           [&](std::span<const std::byte>, TrafficClass tc) {
                               const std::int64_t now = core::nowUs();
                               if (tc == TrafficClass::InputControlEf) {
                                   hiDispatchUs.store(now, std::memory_order_release);
                                   videoCountAtHiDispatch.store(
                                       videoCount.load(std::memory_order_acquire),
                                       std::memory_order_release);
                               } else {
                                   const std::uint32_t c =
                                       videoCount.fetch_add(1U, std::memory_order_acq_rel);
                                   if (c == 0U) {
                                       firstVideoUs.store(now, std::memory_order_release);
                                   }
                                   lastVideoUs.store(now, std::memory_order_release);
                               }
                           })
                    .has_value());

    // Allow worker thread to enter its steady-state loop before timing the burst spread.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    const std::int64_t frameStartUs = core::nowUs();
    for (std::uint32_t i = 0; i < kVideoPackets; ++i) {
        auto b = pool.acquire();
        ASSERT_TRUE(b.valid());
        b.setSize(1380U);
        const std::int64_t relUs =
            pacer.computeReleaseTimeUs(frameStartUs, i, kVideoPackets, kFrameIntervalUs);
        ASSERT_TRUE(pacer.enqueueVideoPacket(b.intoShared(), relUs));
    }

    // Wait accurately using QPC until ~1.5 ms into the video burst (avoiding OS 15.6 ms sleep_for),
    // then inject a high-priority Input packet to verify genuine mid-burst preemption!
    const std::int64_t injectTargetUs = frameStartUs + 1500LL;
    while (core::nowUs() < injectTargetUs && videoCount.load(std::memory_order_acquire) < 30U) {
        std::this_thread::yield();
    }
    auto hiBuf = pool.acquire();
    ASSERT_TRUE(hiBuf.valid());
    hiBuf.setSize(16U);
    const std::int64_t hiEnqueueUs = core::nowUs();
    ASSERT_TRUE(pacer.enqueueHighPriority(hiBuf.intoShared(), TrafficClass::InputControlEf));

    pacer.flush(2000U);
    const auto pStats = pacer.stats();
    pacer.stop();

    const double spreadMs = static_cast<double>(lastVideoUs.load() - firstVideoUs.load()) / 1000.0;
    const double hiLatencyMs = static_cast<double>(hiDispatchUs.load() - hiEnqueueUs) / 1000.0;

    std::cout << "[NET-002 Microsecond Pacer] spread=" << spreadMs << " ms (target ~9.17 ms), "
              << "input_preempt_latency=" << hiLatencyMs
              << " ms, video_at_preempt=" << videoCountAtHiDispatch.load() << "/" << kVideoPackets
              << ", preemptions=" << pStats.highPriorityPreemptions
              << ", highResTimer=" << (pStats.highResTimerActive ? "on" : "off") << "\n";

    EXPECT_EQ(videoCount.load(), kVideoPackets);
    EXPECT_GT(hiDispatchUs.load(), 0);
    EXPECT_LT(videoCountAtHiDispatch.load(), kVideoPackets)
        << "High-priority Input packet did NOT preempt the queued video burst!";
    EXPECT_LT(hiLatencyMs, 2.0) << "Input preemption latency exceeded 2.0 ms!";
    EXPECT_GE(spreadMs, 6.0);
    EXPECT_LE(spreadMs, 15.0);
}

TEST(RtpMediaTransportTest, DelayGradientBwe_CongestionDetection_And_MultiGbpsUnboundedCap) {
    DelayGradientBweConfig cfg{};
    cfg.initialBitrateBps = 100'000'000ULL;
    cfg.maxBitrateBps = 10'000'000'000ULL; // 10 Gbps ceiling (zero artificial browser cap)

    DelayGradientBwe bwe(cfg);

    // 1) Clean 2.5 Gbps LAN link -> BWE ramps cleanly past 500 Mbps - 2.5 Gbps!
    std::int64_t sendUs = 1'000'000LL;
    std::int64_t recvUs = 1'001'000LL;
    for (int i = 0; i < 40; ++i) {
        sendUs += 10'000LL; // 10 ms window
        recvUs += 10'000LL; // 0 delay gradient
        // 3.125 MB per 10 ms == 2.5 Gbps
        bwe.onArrivalSample(sendUs, recvUs, 3'125'000U, 10'000U, 0.0, sendUs + 2000LL);
    }
    const auto lanEst = bwe.estimate();
    EXPECT_EQ(lanEst.signal, CongestionSignal::Normal);
    EXPECT_GT(lanEst.estimatedBitrateBps, 2'000'000'000ULL)
        << "DelayGradientBwe failed to scale past 2 Gbps on clean LAN!";

    // 2) Rising queuing delay gradient (+20 ms/sample) -> detects Overusing and backs off!
    const std::uint64_t peakBps = lanEst.estimatedBitrateBps;
    for (int i = 0; i < 8; ++i) {
        sendUs += 10'000LL;
        recvUs += 30'000LL; // +20 ms queue growth per 10 ms window
        bwe.onArrivalSample(sendUs, recvUs, 250'000U, 30'000U, 0.02, sendUs + 25'000LL);
    }
    const auto congEst = bwe.estimate();
    EXPECT_EQ(congEst.signal, CongestionSignal::Overusing);
    EXPECT_LT(congEst.estimatedBitrateBps, peakBps);
    EXPECT_GT(congEst.smoothedDelayGradientMs, 5.0);
}

TEST(RtpMediaTransportTest, EncryptedSrtpThroughput_500Mbps_And_LivePeerConnectionE2E) {
    // -----------------------------------------------------------------------
    // Phase A: Real libsrtp[openssl] AES-256-GCM + MediaTransportSender/Receiver >= 500 Mbps gate
    // -----------------------------------------------------------------------
    // Guard global libsrtp initialization: libdatachannel may have already called srtp_init()
    // when PeerConnectionTest ran earlier in the same process.
    const srtp_err_status_t srtpInitSt = srtp_init();
    ASSERT_TRUE(srtpInitSt == srtp_err_status_ok || srtpInitSt == srtp_err_status_bad_param);

    // 32-byte AES-256 key + 12-byte GCM salt = 44 bytes (RFC 7714)
    std::array<std::uint8_t, 44> masterKey{};
    for (std::size_t i = 0; i < masterKey.size(); ++i) {
        masterKey[i] = static_cast<std::uint8_t>(0xA0U + i);
    }

    srtp_policy_t txPolicy{};
    srtp_crypto_policy_set_aes_gcm_256_16_auth(&txPolicy.rtp);
    srtp_crypto_policy_set_aes_gcm_256_16_auth(&txPolicy.rtcp);
    txPolicy.ssrc.type = ssrc_any_outbound;
    txPolicy.key = masterKey.data();
    txPolicy.next = nullptr;

    srtp_policy_t rxPolicy{};
    srtp_crypto_policy_set_aes_gcm_256_16_auth(&rxPolicy.rtp);
    srtp_crypto_policy_set_aes_gcm_256_16_auth(&rxPolicy.rtcp);
    rxPolicy.ssrc.type = ssrc_any_inbound;
    rxPolicy.key = masterKey.data();
    rxPolicy.next = nullptr;

    srtp_t srtpTx = nullptr;
    srtp_t srtpRx = nullptr;
    ASSERT_EQ(srtp_create(&srtpTx, &txPolicy), srtp_err_status_ok);
    ASSERT_EQ(srtp_create(&srtpRx, &rxPolicy), srtp_err_status_ok);

    constexpr std::size_t kFrameBytes = 256U * 1024U;
    constexpr std::uint32_t kSrtpFrames = 100U; // 25.6 MB == 204.8 Mbits
    const std::vector<std::byte> srcFrame = makeDeterministicPayload(kFrameBytes, 0xBEEFU);

    MediaTransportSender srtpSender;
    MediaTransportReceiver srtpReceiver;
    std::uint32_t srtpDelivered = 0U;
    std::array<std::byte, 2048U> cryptoScratch{};

    MediaTransportReceiverConfig srtpRxCfg{};
    srtpRxCfg.maxFrameBytes = 512U * 1024U;
    srtpRxCfg.maxBlocksPerFrame = 16U;
    srtpRxCfg.enableFastNack = false;
    srtpRxCfg.enableArrivalFeedback = false;

    ASSERT_TRUE(srtpReceiver
                    .initialize(
                        srtpRxCfg,
                        [&](const core::EncodedVideoPacket& pkt) {
                            ASSERT_EQ(pkt.payload.size(), srcFrame.size());
                            ++srtpDelivered;
                        },
                        nullptr, nullptr)
                    .has_value());

    MediaTransportSenderConfig srtpTxCfg{};
    srtpTxCfg.pacer.enabled = false;
    srtpTxCfg.fec.enabled = true;
    srtpTxCfg.fec.maxDataShardsPerBlock = 32U;
    srtpTxCfg.fec.baseFecPercent = 10U;

    ASSERT_TRUE(
        srtpSender
            .initialize(srtpTxCfg,
                        [&](std::span<const std::byte> plainRtp, TrafficClass) {
                            ASSERT_LE(plainRtp.size() + SRTP_MAX_TRAILER_LEN, cryptoScratch.size());
                            std::memcpy(cryptoScratch.data(), plainRtp.data(), plainRtp.size());
                            int len = static_cast<int>(plainRtp.size());
                            ASSERT_EQ(srtp_protect(srtpTx, cryptoScratch.data(), &len),
                                      srtp_err_status_ok);
                            ASSERT_EQ(srtp_unprotect(srtpRx, cryptoScratch.data(), &len),
                                      srtp_err_status_ok);
                            srtpReceiver.onIncomingPacket(std::span<const std::byte>(
                                cryptoScratch.data(), static_cast<std::size_t>(len)));
                        })
            .has_value());

    const std::int64_t tStartUs = core::nowUs();
    for (std::uint32_t f = 0; f < kSrtpFrames; ++f) {
        core::EncodedVideoPacket v{};
        v.payload = srcFrame;
        v.codec = core::VideoCodec::Hevc;
        v.frameIndex = f + 1U;
        v.isIdr = (f == 0U);
        ASSERT_TRUE(srtpSender.sendVideoFrame(v).has_value());
    }
    const std::int64_t elapsedUs = std::max<std::int64_t>(1, core::nowUs() - tStartUs);
    const double srtpMbps =
        (static_cast<double>(kSrtpFrames) * static_cast<double>(kFrameBytes) * 8.0) /
        static_cast<double>(elapsedUs);
    const double avgFrameMs =
        (static_cast<double>(elapsedUs) / static_cast<double>(kSrtpFrames)) / 1000.0;

    std::cout << "[NET-002 Encrypted SRTP AES-256-GCM + FEC Pipeline] frames=" << srtpDelivered
              << "/" << kSrtpFrames << " throughput=" << srtpMbps
              << " Mbps, avg_frame_ms=" << avgFrameMs << " ms\n";

    EXPECT_EQ(srtpDelivered, kSrtpFrames);
#if !defined(__SANITIZE_ADDRESS__)
    EXPECT_GE(srtpMbps, 500.0) << "Encrypted SRTP + FEC pipeline below 500 Mbps!";
#else
    EXPECT_GE(srtpMbps, 100.0);
#endif

    srtpSender.shutdown();
    srtpReceiver.shutdown();
    srtp_dealloc(srtpTx);
    srtp_dealloc(srtpRx);

    // -----------------------------------------------------------------------
    // Phase B: Live NET-001 PeerConnection DTLS-SRTP MediaTrack + 2% Packet Loss 0-RTT FEC E2E
    // -----------------------------------------------------------------------
    ASSERT_TRUE(isSrtpMediaSupported());

    PeerConnectionConfig pcCfg{};
    pcCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
    pcCfg.mtu = 1400U;

    auto hostRes = PeerConnection::create(pcCfg);
    auto guestRes = PeerConnection::create(pcCfg);
    ASSERT_TRUE(hostRes.has_value());
    ASSERT_TRUE(guestRes.has_value());
    auto& hostPc = *hostRes;
    auto& guestPc = *guestRes;

    std::mutex sigMutex;
    std::condition_variable sigCv;
    std::optional<SessionDescription> offer;
    std::optional<SessionDescription> answer;
    std::vector<IceCandidate> hostCands;
    std::vector<IceCandidate> guestCands;
    bool hostConn = false;
    bool guestConn = false;

    hostPc->onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(sigMutex);
        offer = d;
        sigCv.notify_all();
    });
    hostPc->onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(sigMutex);
        hostCands.push_back(c);
        sigCv.notify_all();
    });
    hostPc->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sigMutex);
        if (s == PeerConnectionState::Connected) {
            hostConn = true;
        }
        sigCv.notify_all();
    });
    guestPc->onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(sigMutex);
        answer = d;
        sigCv.notify_all();
    });
    guestPc->onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(sigMutex);
        guestCands.push_back(c);
        sigCv.notify_all();
    });
    guestPc->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sigMutex);
        if (s == PeerConnectionState::Connected) {
            guestConn = true;
        }
        sigCv.notify_all();
    });

    MediaTrackConfig trackCfg{};
    trackCfg.mid = "video";
    trackCfg.isVideo = true;
    trackCfg.direction = MediaTrackDirection::SendRecv;
    trackCfg.payloadType = protocol::kPtVideoData;
    trackCfg.ssrc = 0x52505601U;
    trackCfg.codecName = "H265";

    auto hostTrackRes = hostPc->addMediaTrack(trackCfg);
    ASSERT_TRUE(hostTrackRes.has_value());
    auto hostTrack = *hostTrackRes;

    std::mutex rxMutex;
    std::condition_variable rxCv;
    bool hostTrackOpen = false;
    std::shared_ptr<MediaTrack> guestTrack;

    constexpr std::uint32_t kLiveFrames = 20U;
    std::vector<std::vector<std::byte>> livePayloads(kLiveFrames);
    for (std::uint32_t i = 0; i < kLiveFrames; ++i) {
        livePayloads[i] = makeDeterministicPayload(48U * 1024U + i * 17U, 8800U + i);
    }

    MediaTransportReceiver liveReceiver;
    std::atomic<std::uint32_t> liveDelivered{0U};
    std::atomic<std::uint32_t> liveMismatches{0U};
    std::mt19937 liveRng(0x1337U);
    std::uniform_real_distribution<double> liveDist(0.0, 1.0);

    MediaTransportReceiverConfig liveRxCfg{};
    liveRxCfg.maxFrameBytes = 256U * 1024U;
    liveRxCfg.maxBlocksPerFrame = 8U;
    liveRxCfg.enableFastNack = false;

    ASSERT_TRUE(liveReceiver
                    .initialize(
                        liveRxCfg,
                        [&](const core::EncodedVideoPacket& pkt) {
                            const std::size_t idx = static_cast<std::size_t>(pkt.frameIndex - 1U);
                            if (idx >= livePayloads.size() ||
                                pkt.payload.size() != livePayloads[idx].size() ||
                                std::memcmp(pkt.payload.data(), livePayloads[idx].data(),
                                            livePayloads[idx].size()) != 0) {
                                liveMismatches.fetch_add(1U);
                            }
                            const std::uint32_t c = liveDelivered.fetch_add(1U) + 1U;
                            if (c == kLiveFrames) {
                                std::lock_guard<std::mutex> lock(rxMutex);
                                rxCv.notify_all();
                            }
                        },
                        nullptr, nullptr)
                    .has_value());

    hostTrack->onOpen([&]() {
        std::lock_guard<std::mutex> lock(rxMutex);
        hostTrackOpen = true;
        rxCv.notify_all();
    });
    guestPc->onMediaTrack([&](std::shared_ptr<MediaTrack> track) {
        track->onRtpPacket([&](std::span<const std::byte> pkt) {
            if (liveDist(liveRng) < 0.02) {
                return; // Inject 2% packet loss over live encrypted DTLS-SRTP link!
            }
            liveReceiver.onIncomingPacket(pkt);
        });
        std::lock_guard<std::mutex> lock(rxMutex);
        guestTrack = std::move(track);
        rxCv.notify_all();
    });

    ASSERT_TRUE(hostPc->startLocalOffer().has_value());
    {
        std::unique_lock<std::mutex> lock(sigMutex);
        ASSERT_TRUE(
            sigCv.wait_for(lock, std::chrono::seconds(5), [&]() { return offer.has_value(); }));
    }
    ASSERT_TRUE(guestPc->setRemoteDescription(*offer).has_value());
    {
        std::unique_lock<std::mutex> lock(sigMutex);
        ASSERT_TRUE(
            sigCv.wait_for(lock, std::chrono::seconds(5), [&]() { return answer.has_value(); }));
    }
    ASSERT_TRUE(hostPc->setRemoteDescription(*answer).has_value());

    std::size_t rH = 0U;
    std::size_t rG = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<IceCandidate> toG;
        std::vector<IceCandidate> toH;
        bool connected = false;
        {
            std::unique_lock<std::mutex> lock(sigMutex);
            sigCv.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                return (hostConn && guestConn) || hostCands.size() > rH || guestCands.size() > rG;
            });
            while (rH < hostCands.size()) {
                toG.push_back(hostCands[rH++]);
            }
            while (rG < guestCands.size()) {
                toH.push_back(guestCands[rG++]);
            }
            connected = hostConn && guestConn;
        }
        for (const auto& c : toG) {
            (void)guestPc->addRemoteCandidate(c);
        }
        for (const auto& c : toH) {
            (void)hostPc->addRemoteCandidate(c);
        }
        if (connected) {
            break;
        }
    }
    ASSERT_TRUE(hostConn && guestConn);
    {
        std::unique_lock<std::mutex> lock(rxMutex);
        ASSERT_TRUE(rxCv.wait_for(lock, std::chrono::seconds(5),
                                  [&]() { return hostTrackOpen && guestTrack != nullptr; }));
    }

    MediaTransportSender liveSender;
    MediaTransportSenderConfig liveTxCfg{};
    liveTxCfg.videoSsrc = 0x52505601U;
    liveTxCfg.pacer.enabled = false;
    liveTxCfg.fec.enabled = true;
    liveTxCfg.fec.maxDataShardsPerBlock = 32U;
    liveTxCfg.fec.baseFecPercent = 25U;
    liveTxCfg.fec.minParityShards = 4U;

    ASSERT_TRUE(
        liveSender
            .initialize(liveTxCfg, [&](std::span<const std::byte> rtpPkt,
                                       TrafficClass) { (void)hostTrack->sendRtpPacket(rtpPkt); })
            .has_value());

    for (std::uint32_t i = 0; i < kLiveFrames; ++i) {
        core::EncodedVideoPacket v{};
        v.payload = livePayloads[i];
        v.codec = core::VideoCodec::Hevc;
        v.frameIndex = i + 1U;
        v.isIdr = (i == 0U);
        ASSERT_TRUE(liveSender.sendVideoFrame(v).has_value());
    }

    {
        std::unique_lock<std::mutex> lock(rxMutex);
        EXPECT_TRUE(rxCv.wait_for(lock, std::chrono::seconds(8),
                                  [&]() { return liveDelivered.load() == kLiveFrames; }));
    }

    std::cout << "[NET-002 Live PeerConnection DTLS-SRTP + 2% Loss FEC] delivered="
              << liveDelivered.load() << "/" << kLiveFrames
              << " fec_recovered=" << liveReceiver.stats().framesRecoveredByFec
              << " mismatches=" << liveMismatches.load() << "\n";

    EXPECT_EQ(liveDelivered.load(), kLiveFrames);
    EXPECT_EQ(liveMismatches.load(), 0U);
    EXPECT_GT(liveReceiver.stats().framesRecoveredByFec, 0U);

    liveSender.shutdown();
    liveReceiver.shutdown();
    hostPc->close();
    guestPc->close();
}

} // namespace

} // namespace remoteplay::network::test
