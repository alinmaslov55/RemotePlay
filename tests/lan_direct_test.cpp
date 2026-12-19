#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/network/DataChannelMultiplexer.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/LanDiscovery.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/network/RtpMediaTransport.hpp"
#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"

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
#include <string>
#include <thread>
#include <vector>

namespace remoteplay::network {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] core::DeviceId makeTestDeviceId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 31U) + static_cast<std::uint8_t>(i * 7U));
    }
    return core::DeviceId(raw);
}

TEST(LanDirectTest, MdnsAndBeaconProtocol_RoundTripAndFuzzBounds) {
    // 1. mDNS PTR query build & match
    std::array<std::byte, 512> queryBuf{};
    const std::size_t queryLen = protocol::buildMdnsPtrQuery(queryBuf);
    ASSERT_GT(queryLen, 12U);
    EXPECT_TRUE(
        protocol::isMdnsQueryForRemotePlay(std::span<const std::byte>(queryBuf.data(), queryLen)));
    EXPECT_FALSE(
        protocol::isMdnsQueryForRemotePlay(std::span<const std::byte>(queryBuf.data(), 8U)));

    // 2. mDNS PTR+SRV+TXT+A service announcement round-trip
    protocol::LanHostAnnouncement src{};
    src.deviceId = makeTestDeviceId(0xA1U);
    src.deviceName = "GamingRig-4K";
    src.signalingPort = 49123U;
    src.capabilityFlags = protocol::kLanCapYuv444 | protocol::kLanCap10Bit |
                          protocol::kLanCapHdr10 | protocol::kLanCapLossless;
    src.tlsFingerprintSha256 = "01:23:45:67:89:AB:CD:EF:01:23:45:67:89:AB:CD:EF:01:23:45:67:89:AB:"
                               "CD:EF:01:23:45:67:89:AB:CD:EF";
    src.advertisedIpv4 = {192U, 168U, 1U, 42U};
    src.goodbye = false;

    std::array<std::byte, 1400> mdnsBuf{};
    const std::size_t mdnsLen = protocol::buildMdnsServiceAnnouncement(mdnsBuf, src, 120U);
    ASSERT_GT(mdnsLen, 40U);
    EXPECT_FALSE(
        protocol::isMdnsQueryForRemotePlay(std::span<const std::byte>(mdnsBuf.data(), mdnsLen)));

    protocol::LanHostAnnouncement parsedMdns{};
    ASSERT_TRUE(protocol::parseMdnsServiceAnnouncement(
        std::span<const std::byte>(mdnsBuf.data(), mdnsLen), parsedMdns));
    EXPECT_EQ(parsedMdns.deviceId, src.deviceId);
    EXPECT_EQ(parsedMdns.deviceName, src.deviceName);
    EXPECT_EQ(parsedMdns.signalingPort, src.signalingPort);
    EXPECT_EQ(parsedMdns.capabilityFlags, src.capabilityFlags);
    EXPECT_EQ(parsedMdns.tlsFingerprintSha256, src.tlsFingerprintSha256);
    EXPECT_EQ(parsedMdns.advertisedIpv4, src.advertisedIpv4);
    EXPECT_FALSE(parsedMdns.goodbye);

    // 3. mDNS TTL=0 Goodbye round-trip
    const std::size_t goodbyeLen = protocol::buildMdnsServiceAnnouncement(mdnsBuf, src, 0U);
    ASSERT_GT(goodbyeLen, 40U);
    protocol::LanHostAnnouncement parsedGoodbye{};
    ASSERT_TRUE(protocol::parseMdnsServiceAnnouncement(
        std::span<const std::byte>(mdnsBuf.data(), goodbyeLen), parsedGoodbye));
    EXPECT_TRUE(parsedGoodbye.goodbye);
    EXPECT_EQ(parsedGoodbye.deviceId, src.deviceId);

    // 4. Compact binary RPLD UDP Probe / Announce / Goodbye round-trip
    std::array<std::byte, 512> beaconBuf{};
    const std::size_t probeLen = protocol::serializeLanProbe(beaconBuf, makeTestDeviceId(0x22U));
    ASSERT_GT(probeLen, 16U);
    protocol::LanBeaconType parsedType{};
    protocol::LanHostAnnouncement parsedBeacon{};
    ASSERT_TRUE(protocol::parseLanBeacon(std::span<const std::byte>(beaconBuf.data(), probeLen),
                                         parsedType, parsedBeacon));
    EXPECT_EQ(parsedType, protocol::LanBeaconType::Probe);
    EXPECT_EQ(parsedBeacon.deviceId, makeTestDeviceId(0x22U));

    const std::size_t annLen = protocol::serializeLanAnnouncement(beaconBuf, src);
    ASSERT_GT(annLen, 40U);
    ASSERT_TRUE(protocol::parseLanBeacon(std::span<const std::byte>(beaconBuf.data(), annLen),
                                         parsedType, parsedBeacon));
    EXPECT_EQ(parsedType, protocol::LanBeaconType::Announce);
    EXPECT_EQ(parsedBeacon.deviceId, src.deviceId);
    EXPECT_EQ(parsedBeacon.deviceName, src.deviceName);
    EXPECT_EQ(parsedBeacon.signalingPort, src.signalingPort);
    EXPECT_EQ(parsedBeacon.capabilityFlags, src.capabilityFlags);
    EXPECT_EQ(parsedBeacon.tlsFingerprintSha256, src.tlsFingerprintSha256);
    EXPECT_EQ(parsedBeacon.advertisedIpv4, src.advertisedIpv4);
    EXPECT_FALSE(parsedBeacon.goodbye);

    src.goodbye = true;
    const std::size_t byeBeaconLen = protocol::serializeLanAnnouncement(beaconBuf, src);
    ASSERT_GT(byeBeaconLen, 40U);
    ASSERT_TRUE(protocol::parseLanBeacon(std::span<const std::byte>(beaconBuf.data(), byeBeaconLen),
                                         parsedType, parsedBeacon));
    EXPECT_EQ(parsedType, protocol::LanBeaconType::Goodbye);
    EXPECT_TRUE(parsedBeacon.goodbye);

    // 5. Fuzz / malformed bounds & crafted DNS compression pointer self-loop (0xC0 0x0C)
    std::array<std::byte, 32> maliciousLoop{};
    // DNS response header: flags = 0x8400, ancount = 1
    maliciousLoop[2] = std::byte{0x84};
    maliciousLoop[3] = std::byte{0x00};
    maliciousLoop[7] = std::byte{0x01};
    // Offset 12 points directly back to offset 12 (infinite compression loop if unchecked!)
    maliciousLoop[12] = std::byte{0xC0};
    maliciousLoop[13] = std::byte{0x0C};
    protocol::LanHostAnnouncement fuzzOut{};
    EXPECT_FALSE(protocol::parseMdnsServiceAnnouncement(maliciousLoop, fuzzOut));

    // Truncated slices across the valid mDNS & beacon packets must never crash or read OOB
    for (std::size_t trunc = 0U; trunc < mdnsLen; ++trunc) {
        protocol::LanHostAnnouncement tmp{};
        (void)protocol::parseMdnsServiceAnnouncement(
            std::span<const std::byte>(mdnsBuf.data(), trunc), tmp);
    }
    for (std::size_t trunc = 0U; trunc < annLen; ++trunc) {
        protocol::LanBeaconType tmpType{};
        protocol::LanHostAnnouncement tmp{};
        EXPECT_FALSE(protocol::parseLanBeacon(std::span<const std::byte>(beaconBuf.data(), trunc),
                                              tmpType, tmp));
    }
}

TEST(LanDirectTest, LanDiscovery_HostAdvertiserAndGuestBrowser_DiscoversUnder1500ms) {
    const core::DeviceId hostId = makeTestDeviceId(0x51U);
    const core::DeviceId guestId = makeTestDeviceId(0x52U);
    constexpr std::uint16_t kTestBeaconPort = 48915U;
    const std::string kHostFp = "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:"
                                "00:11:22:33:44:55:66:77:88:99";

    LanHostAdvertiser advertiser;
    LanAdvertiserConfig advCfg{};
    advCfg.deviceId = hostId;
    advCfg.deviceName = "Workstation-Host";
    advCfg.signalingPort = 51234U;
    advCfg.capabilityFlags =
        protocol::kLanCapYuv444 | protocol::kLanCap10Bit | protocol::kLanCapLossless;
    advCfg.tlsFingerprintSha256 = kHostFp;
    advCfg.enableMdns = true;
    advCfg.enableUdpBeacon = true;
    advCfg.udpBeaconPort = kTestBeaconPort;
    advCfg.announceIntervalMs = 500U;
    advCfg.enableMulticastLoopback = true;

    ASSERT_TRUE(advertiser.start(advCfg).has_value());

    std::mutex m;
    std::condition_variable cv;
    std::optional<DiscoveredLanHost> foundHost;
    bool lostHost = false;

    LanHostBrowser browser;
    browser.onHostDiscovered([&](const DiscoveredLanHost& h) {
        if (h.deviceId != hostId) {
            return;
        }
        std::lock_guard<std::mutex> lock(m);
        foundHost = h;
        cv.notify_all();
    });
    browser.onHostLost([&](const core::DeviceId& id) {
        if (id != hostId) {
            return;
        }
        std::lock_guard<std::mutex> lock(m);
        lostHost = true;
        cv.notify_all();
    });

    LanBrowserConfig brCfg{};
    brCfg.localDeviceId = guestId;
    brCfg.enableMdns = true;
    brCfg.enableUdpBeacon = true;
    brCfg.udpBeaconPort = kTestBeaconPort;
    brCfg.probeIntervalMs = 200U;
    brCfg.hostTtlMs = 4000U;

    const std::int64_t tStartUs = core::nowUs();
    ASSERT_TRUE(browser.start(brCfg).has_value());

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, 1500ms, [&]() { return foundHost.has_value(); }))
            << "Guest did not discover LAN Host within 1.5 seconds";
    }
    const double discoverMs = static_cast<double>(core::nowUs() - tStartUs) / 1000.0;
    std::cout << "[NET-004 Discovery] host_discovered_ms=" << discoverMs
              << ", addr=" << foundHost->address << ", port=" << foundHost->signalingPort
              << ", via_mdns=" << (foundHost->viaMdns ? "true" : "false") << "\n";

    EXPECT_LT(discoverMs, 1500.0);
    EXPECT_EQ(foundHost->deviceId, hostId);
    EXPECT_EQ(foundHost->deviceName, "Workstation-Host");
    EXPECT_EQ(foundHost->signalingPort, 51234U);
    EXPECT_EQ(foundHost->capabilityFlags, advCfg.capabilityFlags);
    EXPECT_EQ(foundHost->tlsFingerprintSha256, kHostFp);
    EXPECT_FALSE(foundHost->address.empty());

    // Stop advertiser -> immediate Goodbye must notify onHostLost swiftly
    const std::int64_t tStopUs = core::nowUs();
    advertiser.stop();
    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, 1000ms, [&]() { return lostHost; }))
            << "Guest did not receive Goodbye / onHostLost after Host stopped";
    }
    const double goodbyeMs = static_cast<double>(core::nowUs() - tStopUs) / 1000.0;
    std::cout << "[NET-004 Goodbye] host_lost_ms=" << goodbyeMs << "\n";
    EXPECT_LT(goodbyeMs, 1000.0);

    browser.stop();
}

TEST(LanDirectTest, TlsDirectSignaling_PinVerification_And_SelfLoopGuard) {
    const core::DeviceId hostId = makeTestDeviceId(0x61U);
    const core::DeviceId guestId = makeTestDeviceId(0x62U);

    std::atomic<std::uint32_t> offersReceived{0};

    LanDirectSignalingServer server;
    LanSignalingServerConfig srvCfg{};
    srvCfg.hostDeviceId = hostId;
    srvCfg.hostDeviceName = "TlsTest-Host";
    srvCfg.bindAddress = "127.0.0.1";
    srvCfg.listenPort = 0U;
    srvCfg.allowLoopback = false;

    auto startRes = server.start(srvCfg, [&](const LanSignalingOffer& offer) {
        offersReceived.fetch_add(1U, std::memory_order_relaxed);
        LanSignalingAnswer ans{};
        ans.accepted = true;
        ans.hostDeviceId = hostId;
        ans.hostDeviceName = "TlsTest-Host";
        ans.answerSdp.type = SdpType::Answer;
        ans.answerSdp.sdp = "v=0\r\ns=RemotePlay-Answer\r\n";
        ans.answerSdp.fingerprint = offer.offerSdp.fingerprint;
        return ans;
    });
    ASSERT_TRUE(startRes.has_value()) << startRes.error().message;
    ASSERT_NE(server.listeningPort(), 0U);
    const std::string serverFp = server.tlsFingerprintSha256();
    ASSERT_FALSE(serverFp.empty());

    LanSignalingOffer validOffer{};
    validOffer.guestDeviceId = guestId;
    validOffer.guestDeviceName = "TlsTest-Guest";
    validOffer.offerSdp.type = SdpType::Offer;
    validOffer.offerSdp.sdp = "v=0\r\ns=RemotePlay-Offer\r\n";

    // 1. Mismatched TLS fingerprint MUST fail closed with AuthFailed before Offer hits handler!
    LanSignalingClientConfig badPinCfg{};
    badPinCfg.hostAddress = "127.0.0.1";
    badPinCfg.hostPort = server.listeningPort();
    badPinCfg.expectedHostTlsFingerprintSha256 = "FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:"
                                                 "FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF:FF";
    auto badPinRes = LanDirectSignalingClient::exchangeOffer(badPinCfg, validOffer);
    ASSERT_FALSE(badPinRes.has_value());
    EXPECT_EQ(badPinRes.error().code, core::ErrorCode::AuthFailed);
    EXPECT_EQ(offersReceived.load(std::memory_order_relaxed), 0U);

    // 2. Self-loop (guestDeviceId == hostDeviceId with allowLoopback == false) MUST be blocked!
    LanSignalingClientConfig goodPinCfg{};
    goodPinCfg.hostAddress = "127.0.0.1";
    goodPinCfg.hostPort = server.listeningPort();
    goodPinCfg.expectedHostTlsFingerprintSha256 = serverFp;

    LanSignalingOffer selfOffer = validOffer;
    selfOffer.guestDeviceId = hostId;
    auto selfRes = LanDirectSignalingClient::exchangeOffer(goodPinCfg, selfOffer);
    ASSERT_FALSE(selfRes.has_value());
    EXPECT_EQ(selfRes.error().code, core::ErrorCode::SelfLoopBlocked);
    EXPECT_EQ(offersReceived.load(std::memory_order_relaxed), 0U);

    // 3. Matching TLS 1.3 fingerprint & distinct Guest DeviceId succeeds in 1 round-trip
    auto okRes = LanDirectSignalingClient::exchangeOffer(goodPinCfg, validOffer);
    ASSERT_TRUE(okRes.has_value()) << okRes.error().message;
    EXPECT_TRUE(okRes->accepted);
    EXPECT_EQ(okRes->hostDeviceId, hostId);
    EXPECT_EQ(okRes->answerSdp.type, SdpType::Answer);
    EXPECT_EQ(offersReceived.load(std::memory_order_relaxed), 1U);

    server.stop();
}

TEST(LanDirectTest, EndToEnd_OfflineLanDiscovery_To_LiveEncryptedVideoFrame_Under2500ms) {
    ASSERT_TRUE(initializeNetworkRuntime().has_value());
    ASSERT_TRUE(isSrtpMediaSupported());

    const core::DeviceId hostId = makeTestDeviceId(0x71U);
    const core::DeviceId guestId = makeTestDeviceId(0x72U);
    constexpr std::uint16_t kTestBeaconPort = 48918U;
    constexpr std::uint32_t kVideoSsrc = 0x52505601U;

    // Shared Host state populated when Guest connects over TLS 1.3 LAN signaling
    std::mutex hostStateMutex;
    std::condition_variable hostStateCv;
    std::unique_ptr<PeerConnection> hostPc;
    DataChannelMultiplexer hostMux;
    std::shared_ptr<MediaTrack> hostVideoTrack;
    bool hostConnected = false;
    bool hostVideoOpen = false;
    bool hostAllChannelsOpen = false;

    // 1. Start Host direct TLS 1.3 signaling server (ephemeral port, zero Internet dependency)
    LanDirectSignalingServer sigServer;
    LanSignalingServerConfig srvCfg{};
    srvCfg.hostDeviceId = hostId;
    srvCfg.hostDeviceName = "Offline-LAN-Host";
    srvCfg.bindAddress = "0.0.0.0";
    srvCfg.listenPort = 0U;
    srvCfg.allowLoopback = false;

    auto srvStatus =
        sigServer.start(srvCfg, [&](const LanSignalingOffer& offer) -> LanSignalingAnswer {
            LanSignalingAnswer ans{};
            ans.hostDeviceId = hostId;
            ans.hostDeviceName = "Offline-LAN-Host";

            PeerConnectionConfig pcCfg{};
            pcCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
            pcCfg.mtu = 1200U;
            pcCfg.expectedRemoteFingerprint = offer.offerSdp.fingerprint;

            auto pcRes = PeerConnection::create(pcCfg);
            if (!pcRes.has_value()) {
                ans.accepted = false;
                ans.rejectReason = pcRes.error().message;
                return ans;
            }
            auto pc = std::move(*pcRes);

            pc->onStateChange([&](PeerConnectionState s) {
                if (s == PeerConnectionState::Connected) {
                    std::lock_guard<std::mutex> lock(hostStateMutex);
                    hostConnected = true;
                    hostStateCv.notify_all();
                }
            });
            pc->onMediaTrack([&](std::shared_ptr<MediaTrack> track) {
                track->onOpen([&]() {
                    std::lock_guard<std::mutex> lock(hostStateMutex);
                    hostVideoOpen = true;
                    hostStateCv.notify_all();
                });
                std::lock_guard<std::mutex> lock(hostStateMutex);
                hostVideoTrack = std::move(track);
                if (hostVideoTrack->isOpen()) {
                    hostVideoOpen = true;
                }
                hostStateCv.notify_all();
            });

            DataChannelMuxConfig muxCfg{};
            muxCfg.isInitiator = false;
            muxCfg.heartbeat.enabled = true;
            muxCfg.heartbeat.runBackgroundMonitor = false;
            hostMux.onAllChannelsOpen([&]() {
                std::lock_guard<std::mutex> lock(hostStateMutex);
                hostAllChannelsOpen = true;
                hostStateCv.notify_all();
            });
            if (auto st = hostMux.attachToPeerConnection(*pc, muxCfg); !st.has_value()) {
                ans.accepted = false;
                ans.rejectReason = st.error().message;
                return ans;
            }

            auto gathered = createLanDirectAnswer(*pc, offer, 400U);
            if (!gathered.has_value()) {
                ans.accepted = false;
                ans.rejectReason = gathered.error().message;
                return ans;
            }

            {
                std::lock_guard<std::mutex> lock(hostStateMutex);
                hostPc = std::move(pc);
            }

            ans.accepted = true;
            ans.answerSdp = std::move(gathered->description);
            ans.hostCandidates = std::move(gathered->hostCandidates);
            return ans;
        });
    ASSERT_TRUE(srvStatus.has_value()) << srvStatus.error().message;

    // 2. Start Host LAN Advertiser (mDNS + UDP multicast beacon)
    LanHostAdvertiser advertiser;
    LanAdvertiserConfig advCfg{};
    advCfg.deviceId = hostId;
    advCfg.deviceName = "Offline-LAN-Host";
    advCfg.signalingPort = sigServer.listeningPort();
    advCfg.capabilityFlags =
        protocol::kLanCapYuv444 | protocol::kLanCap10Bit | protocol::kLanCapLossless;
    advCfg.tlsFingerprintSha256 = sigServer.tlsFingerprintSha256();
    advCfg.enableMdns = true;
    advCfg.enableUdpBeacon = true;
    advCfg.udpBeaconPort = kTestBeaconPort;
    advCfg.announceIntervalMs = 500U;
    advCfg.enableMulticastLoopback = true;
    ASSERT_TRUE(advertiser.start(advCfg).has_value());

    // 3. Guest starts LAN discovery completely offline (zero IP typing!)
    std::mutex guestMutex;
    std::condition_variable guestCv;
    std::optional<DiscoveredLanHost> discoveredHost;

    LanHostBrowser browser;
    browser.onHostDiscovered([&](const DiscoveredLanHost& h) {
        if (h.deviceId != hostId) {
            return;
        }
        std::lock_guard<std::mutex> lock(guestMutex);
        discoveredHost = h;
        guestCv.notify_all();
    });

    LanBrowserConfig brCfg{};
    brCfg.localDeviceId = guestId;
    brCfg.enableMdns = true;
    brCfg.enableUdpBeacon = true;
    brCfg.udpBeaconPort = kTestBeaconPort;
    brCfg.probeIntervalMs = 200U;

    const std::int64_t tTotalStartUs = core::nowUs();
    ASSERT_TRUE(browser.start(brCfg).has_value());

    {
        std::unique_lock<std::mutex> lock(guestMutex);
        ASSERT_TRUE(guestCv.wait_for(lock, 1500ms, [&]() { return discoveredHost.has_value(); }))
            << "Offline Guest failed to discover LAN Host in < 1.5s";
    }
    const std::int64_t tDiscoveredUs = core::nowUs();
    const double discoverMs = static_cast<double>(tDiscoveredUs - tTotalStartUs) / 1000.0;

    // 4. Guest creates LanDirectOnly PeerConnection + 4 DataChannels + SRTP Video Track
    PeerConnectionConfig guestPcCfg{};
    guestPcCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
    guestPcCfg.mtu = 1200U;
    auto guestPcRes = PeerConnection::create(guestPcCfg);
    ASSERT_TRUE(guestPcRes.has_value()) << guestPcRes.error().message;
    auto& guestPc = *guestPcRes;

    bool guestConnected = false;
    bool guestVideoOpen = false;
    bool guestAllChannelsOpen = false;

    guestPc->onStateChange([&](PeerConnectionState s) {
        if (s == PeerConnectionState::Connected) {
            std::lock_guard<std::mutex> lock(guestMutex);
            guestConnected = true;
            guestCv.notify_all();
        }
    });

    // Wire NET-002 MediaTransportReceiver on Guest BEFORE SRTP packets arrive
    MediaTransportReceiver mediaReceiver;
    std::vector<std::byte> receivedVideoPayload;
    std::uint64_t receivedFrameIndex = 0U;
    bool receivedVideoFrame = false;

    MediaTransportReceiverConfig rxCfg{};
    rxCfg.mtuBytes = 1200U;
    rxCfg.enableFastNack = true;
    rxCfg.enableArrivalFeedback = false;
    ASSERT_TRUE(mediaReceiver
                    .initialize(
                        rxCfg,
                        [&](const core::EncodedVideoPacket& frame) {
                            std::lock_guard<std::mutex> lock(guestMutex);
                            receivedVideoPayload.assign(frame.payload.begin(), frame.payload.end());
                            receivedFrameIndex = frame.frameIndex;
                            receivedVideoFrame = true;
                            guestCv.notify_all();
                        },
                        [](const core::AudioFrameView&) {}, [](std::span<const std::byte>) {})
                    .has_value());

    MediaTrackConfig videoCfg{};
    videoCfg.mid = "video";
    videoCfg.isVideo = true;
    videoCfg.direction = MediaTrackDirection::SendRecv;
    videoCfg.payloadType = 96U;
    videoCfg.ssrc = kVideoSsrc;
    videoCfg.codecName = "H265";
    auto guestVideoRes = guestPc->addMediaTrack(videoCfg);
    ASSERT_TRUE(guestVideoRes.has_value()) << guestVideoRes.error().message;
    auto guestVideoTrack = *guestVideoRes;

    guestVideoTrack->onOpen([&]() {
        std::lock_guard<std::mutex> lock(guestMutex);
        guestVideoOpen = true;
        guestCv.notify_all();
    });
    guestVideoTrack->onRtpPacket(
        [&](std::span<const std::byte> rtpPkt) { mediaReceiver.onIncomingPacket(rtpPkt); });

    DataChannelMultiplexer guestMux;
    DataChannelMuxConfig guestMuxCfg{};
    guestMuxCfg.isInitiator = true;
    guestMuxCfg.heartbeat.enabled = true;
    guestMuxCfg.heartbeat.runBackgroundMonitor = false;
    guestMux.onAllChannelsOpen([&]() {
        std::lock_guard<std::mutex> lock(guestMutex);
        guestAllChannelsOpen = true;
        guestCv.notify_all();
    });
    ASSERT_TRUE(guestMux.attachToPeerConnection(*guestPc, guestMuxCfg).has_value());

    // 5. Fast-path LanDirectOnly Offer + pinned TLS 1.3 direct LAN signaling exchange
    const std::int64_t tHandshakeStartUs = core::nowUs();
    auto offerRes = gatherLanDirectOffer(*guestPc, 400U);
    ASSERT_TRUE(offerRes.has_value()) << offerRes.error().message;

    LanSignalingOffer lanOffer{};
    lanOffer.guestDeviceId = guestId;
    lanOffer.guestDeviceName = "Offline-LAN-Guest";
    lanOffer.offerSdp = std::move(offerRes->description);
    lanOffer.hostCandidates = std::move(offerRes->hostCandidates);

    LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = discoveredHost->address;
    cliCfg.hostPort = discoveredHost->signalingPort;
    cliCfg.expectedHostTlsFingerprintSha256 = discoveredHost->tlsFingerprintSha256;

    auto ansRes = LanDirectSignalingClient::exchangeOffer(cliCfg, lanOffer);
    ASSERT_TRUE(ansRes.has_value()) << ansRes.error().message;
    ASSERT_TRUE(ansRes->accepted) << ansRes->rejectReason;

    ASSERT_TRUE(guestPc->setRemoteDescription(ansRes->answerSdp).has_value());
    for (const auto& hostCand : ansRes->hostCandidates) {
        (void)guestPc->addRemoteCandidate(hostCand);
    }

    // 6. Wait for direct LAN ICE + DTLS-SRTP + SCTP 4-channel readiness
    {
        std::unique_lock<std::mutex> lock(guestMutex);
        ASSERT_TRUE(guestCv.wait_for(lock, 2000ms, [&]() {
            return guestConnected && guestVideoOpen && guestAllChannelsOpen;
        })) << "Guest PeerConnection / SRTP / SCTP did not become ready";
    }
    {
        std::unique_lock<std::mutex> lock(hostStateMutex);
        ASSERT_TRUE(hostStateCv.wait_for(lock, 2000ms, [&]() {
            return hostConnected && hostVideoOpen && hostAllChannelsOpen;
        })) << "Host PeerConnection / SRTP / SCTP did not become ready";
    }
    const std::int64_t tConnectedUs = core::nowUs();
    const double handshakeConnectMs =
        static_cast<double>(tConnectedUs - tHandshakeStartUs) / 1000.0;

    // Verify LanDirectOnly selected a direct LAN candidate pair (zero STUN/TURN servers!)
    auto selectedPair = guestPc->selectedCandidatePair();
    ASSERT_TRUE(selectedPair.has_value());
    EXPECT_TRUE(selectedPair->isDirectLan);

    // 7. Host sends a live 64 KB encoded HEVC 4:4:4 IDR frame via NET-002 over encrypted DTLS-SRTP!
    MediaTransportSender mediaSender;
    MediaTransportSenderConfig txCfg{};
    txCfg.videoSsrc = kVideoSsrc;
    txCfg.mtuBytes = 1200U;
    txCfg.pacer.enabled = false; // Immediate send for first IDR latency verification
    txCfg.fec.minParityShards = 2U;
    ASSERT_TRUE(
        mediaSender
            .initialize(txCfg, [&](std::span<const std::byte> rtpPkt,
                                   TrafficClass) { (void)hostVideoTrack->sendRtpPacket(rtpPkt); })
            .has_value());

    std::vector<std::byte> testIdrPayload(64U * 1024U);
    for (std::size_t i = 0; i < testIdrPayload.size(); ++i) {
        testIdrPayload[i] = static_cast<std::byte>((i * 73U + 19U) & 0xFFU);
    }

    core::EncodedVideoPacket idrFrame{};
    idrFrame.payload = testIdrPayload;
    idrFrame.codec = core::VideoCodec::Hevc;
    idrFrame.frameIndex = 1U;
    idrFrame.captureTimestampUs = core::nowUs();
    idrFrame.encodeCompleteTimestampUs = idrFrame.captureTimestampUs;
    idrFrame.isIdr = true;

    ASSERT_TRUE(mediaSender.sendVideoFrame(idrFrame).has_value());

    {
        std::unique_lock<std::mutex> lock(guestMutex);
        ASSERT_TRUE(guestCv.wait_for(lock, 1500ms, [&]() { return receivedVideoFrame; }))
            << "Guest did not receive first encrypted live video frame";
    }
    const std::int64_t tFirstFrameUs = core::nowUs();
    const double totalToVideoMs = static_cast<double>(tFirstFrameUs - tTotalStartUs) / 1000.0;

    std::cout << "[NET-004 E2E Offline LAN] discovery_ms=" << discoverMs
              << ", tls_ice_dtls_connect_ms=" << handshakeConnectMs
              << ", total_to_live_video_ms=" << totalToVideoMs
              << ", idr_bytes=" << receivedVideoPayload.size() << "\n";

    // Strict acceptance criteria verification
    EXPECT_EQ(receivedFrameIndex, 1U);
    ASSERT_EQ(receivedVideoPayload.size(), testIdrPayload.size());
    EXPECT_EQ(
        std::memcmp(receivedVideoPayload.data(), testIdrPayload.data(), testIdrPayload.size()), 0);
    EXPECT_LT(discoverMs, 1500.0);
    EXPECT_LT(totalToVideoMs, 2500.0);
#if !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(handshakeConnectMs, 300.0);
#else
    EXPECT_LT(handshakeConnectMs, 1000.0);
#endif

    // Clean teardown in reverse dependency order
    mediaSender.shutdown();
    mediaReceiver.shutdown();
    guestMux.shutdown();
    hostMux.shutdown();
    if (guestVideoTrack) {
        guestVideoTrack->onRtpPacket(nullptr);
        guestVideoTrack->close();
    }
    if (hostVideoTrack) {
        hostVideoTrack->close();
    }
    guestPc->close();
    if (hostPc) {
        hostPc->close();
    }
    browser.stop();
    advertiser.stop();
    sigServer.stop();
}

} // namespace
} // namespace remoteplay::network
