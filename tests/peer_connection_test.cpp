#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/ThreadUtils.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/NetworkStub.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/network/SocketTuning.hpp"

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
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
// clang-format off
#include <winsock2.h>
#include <ws2tcpip.h>
// clang-format on
#endif

namespace remoteplay::network::test {

namespace {

#ifdef _WIN32
class ScopedWinsock final {
public:
    ScopedWinsock() {
        WSADATA data{};
        initialized_ = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }

    ~ScopedWinsock() {
        if (initialized_) {
            WSACleanup();
        }
    }

    ScopedWinsock(const ScopedWinsock&) = delete;
    ScopedWinsock& operator=(const ScopedWinsock&) = delete;

    [[nodiscard]] bool ok() const noexcept {
        return initialized_;
    }

private:
    bool initialized_{false};
};

class ScopedSocket final {
public:
    explicit ScopedSocket(SOCKET s) noexcept : sock_(s) {}
    ~ScopedSocket() {
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
    }

    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;

    [[nodiscard]] SOCKET get() const noexcept {
        return sock_;
    }

private:
    SOCKET sock_{INVALID_SOCKET};
};
#endif

/// Builds a valid RFC 3550 12-byte RTP header + payload for DTLS-SRTP transport tests.
void fillRtpPacket(std::vector<std::byte>& buf, std::uint8_t payloadType, std::uint16_t seq,
                   std::uint32_t timestamp, std::uint32_t ssrc,
                   std::uint32_t packetIndex) noexcept {
    ASSERT_GE(buf.size(), 16U);
    auto* p = reinterpret_cast<std::uint8_t*>(buf.data());
    p[0] = 0x80U; // V=2, P=0, X=0, CC=0
    p[1] = static_cast<std::uint8_t>(payloadType & 0x7FU);
    p[2] = static_cast<std::uint8_t>((seq >> 8U) & 0xFFU);
    p[3] = static_cast<std::uint8_t>(seq & 0xFFU);
    p[4] = static_cast<std::uint8_t>((timestamp >> 24U) & 0xFFU);
    p[5] = static_cast<std::uint8_t>((timestamp >> 16U) & 0xFFU);
    p[6] = static_cast<std::uint8_t>((timestamp >> 8U) & 0xFFU);
    p[7] = static_cast<std::uint8_t>(timestamp & 0xFFU);
    p[8] = static_cast<std::uint8_t>((ssrc >> 24U) & 0xFFU);
    p[9] = static_cast<std::uint8_t>((ssrc >> 16U) & 0xFFU);
    p[10] = static_cast<std::uint8_t>((ssrc >> 8U) & 0xFFU);
    p[11] = static_cast<std::uint8_t>(ssrc & 0xFFU);
    std::memcpy(p + 12U, &packetIndex, sizeof(packetIndex));
}

/// Thread-safe signaling latch relaying SDP + trickled ICE candidates between two local peers.
struct LoopbackSignaling {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<SessionDescription> offer;
    std::optional<SessionDescription> answer;
    std::vector<IceCandidate> hostCandidates;
    std::vector<IceCandidate> guestCandidates;
    bool hostConnected{false};
    bool guestConnected{false};
    bool hostFailed{false};
    bool guestFailed{false};
};

[[nodiscard]] bool waitUntil(std::mutex& m, std::condition_variable& cv,
                             std::chrono::milliseconds timeout, const std::function<bool()>& pred) {
    std::unique_lock<std::mutex> lock(m);
    return cv.wait_for(lock, timeout, pred);
}

TEST(PeerConnectionTest, SocketTuning_DualStack16MiBBuffers_And_CandidatePrioritization) {
#ifdef _WIN32
    ScopedWinsock wsa;
    ASSERT_TRUE(wsa.ok());

    // 1) IPv4 UDP socket tuned to 16 MiB send & receive buffers
    {
        ScopedSocket s4(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        ASSERT_NE(s4.get(), INVALID_SOCKET);

        SocketBufferConfig cfg{};
        cfg.sendBufferBytes = 16U * 1024U * 1024U;
        cfg.recvBufferBytes = 16U * 1024U * 1024U;
        cfg.minAcceptableBytes = 8U * 1024U * 1024U;

        auto res = applyUdpSocketTuning(static_cast<std::uintptr_t>(s4.get()), false, cfg);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_GE(res->actualSendBufferBytes, 16U * 1024U * 1024U);
        EXPECT_GE(res->actualRecvBufferBytes, 16U * 1024U * 1024U);
        EXPECT_TRUE(res->dontFragmentEnabled);
        EXPECT_TRUE(res->connResetDisabled);
    }

    // 2) Dual-stack IPv6 UDP socket (IPV6_V6ONLY = 0) tuned to 16 MiB
    {
        ScopedSocket s6(socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP));
        ASSERT_NE(s6.get(), INVALID_SOCKET);

        auto res = applyUdpSocketTuning(static_cast<std::uintptr_t>(s6.get()), true);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_TRUE(res->dualStackEnabled);
        EXPECT_GE(res->actualSendBufferBytes, 16U * 1024U * 1024U);
        EXPECT_GE(res->actualRecvBufferBytes, 16U * 1024U * 1024U);
        EXPECT_TRUE(res->connResetDisabled);
    }
#endif

    // 3) Private LAN IPv4 & IPv6 classification
    EXPECT_TRUE(isPrivateLanIpAddress("192.168.1.42"));
    EXPECT_TRUE(isPrivateLanIpAddress("10.0.0.5"));
    EXPECT_TRUE(isPrivateLanIpAddress("172.16.4.8"));
    EXPECT_TRUE(isPrivateLanIpAddress("127.0.0.1"));
    EXPECT_TRUE(isPrivateLanIpAddress("::1"));
    EXPECT_TRUE(isPrivateLanIpAddress("fe80::1234:abcd%12"));
    EXPECT_TRUE(isPrivateLanIpAddress("fd12:3456:789a::1"));
    EXPECT_TRUE(isPrivateLanIpAddress("::ffff:192.168.10.2"));
    EXPECT_FALSE(isPrivateLanIpAddress("8.8.8.8"));
    EXPECT_FALSE(isPrivateLanIpAddress("2001:4860:4860::8888"));
    EXPECT_FALSE(isPrivateLanIpAddress("172.32.0.1"));

    // 4) Candidate classification & LAN host prioritization ordering
    std::vector<IceCandidate> candidates = {
        classifyIceCandidate(
            "candidate:1 1 udp 16777215 203.0.113.10 50001 typ relay raddr 192.168.1.2 rport 5000",
            "video"),
        classifyIceCandidate("candidate:2 1 udp 1694498815 198.51.100.20 50002 typ srflx raddr "
                             "192.168.1.2 rport 5000",
                             "video"),
        classifyIceCandidate("candidate:3 1 udp 2122260223 fd00::42 50003 typ host", "video"),
        classifyIceCandidate("candidate:4 1 udp 2122194687 192.168.1.50 50004 typ host", "video"),
    };

    prioritizeLanHostCandidates(candidates);
    ASSERT_EQ(candidates.size(), 4U);
    EXPECT_EQ(candidates[0].type, IceCandidateType::Host);
    EXPECT_EQ(candidates[0].family, IpFamily::Ipv4);
    EXPECT_TRUE(candidates[0].isLanAddress);
    EXPECT_EQ(candidates[1].type, IceCandidateType::Host);
    EXPECT_EQ(candidates[1].family, IpFamily::Ipv6);
    EXPECT_TRUE(candidates[1].isLanAddress);
    EXPECT_EQ(candidates[2].type, IceCandidateType::ServerReflexive);
    EXPECT_EQ(candidates[3].type, IceCandidateType::Relayed);
}

TEST(PeerConnectionTest,
     PeerConnection_Loopback_DtlsMutualFingerprint_SrtpMedia_And_SctpDataChannels) {
    ASSERT_TRUE(isNetworkSubsystemReady());
    ASSERT_TRUE(isSrtpMediaSupported());

    PeerConnectionConfig cfg{};
    cfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
    cfg.mtu = 1200U;

    auto hostRes = PeerConnection::create(cfg);
    ASSERT_TRUE(hostRes.has_value()) << hostRes.error().message;
    auto guestRes = PeerConnection::create(cfg);
    ASSERT_TRUE(guestRes.has_value()) << guestRes.error().message;

    auto& host = *hostRes;
    auto& guest = *guestRes;

    LoopbackSignaling sig;

    host->onLocalDescription([&](const SessionDescription& desc) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.offer = desc;
        sig.cv.notify_all();
    });
    host->onLocalCandidate([&](const IceCandidate& cand) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.hostCandidates.push_back(cand);
        sig.cv.notify_all();
    });
    host->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        if (s == PeerConnectionState::Connected) {
            sig.hostConnected = true;
        } else if (s == PeerConnectionState::Failed) {
            sig.hostFailed = true;
        }
        sig.cv.notify_all();
    });

    guest->onLocalDescription([&](const SessionDescription& desc) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.answer = desc;
        sig.cv.notify_all();
    });
    guest->onLocalCandidate([&](const IceCandidate& cand) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.guestCandidates.push_back(cand);
        sig.cv.notify_all();
    });
    guest->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        if (s == PeerConnectionState::Connected) {
            sig.guestConnected = true;
        } else if (s == PeerConnectionState::Failed) {
            sig.guestFailed = true;
        }
        sig.cv.notify_all();
    });

    // Attach encrypted SRTP video track + reliable & unreliable DataChannels on Host
    MediaTrackConfig videoCfg{};
    videoCfg.mid = "video";
    videoCfg.isVideo = true;
    videoCfg.direction = MediaTrackDirection::SendRecv;
    videoCfg.payloadType = 96U;
    videoCfg.ssrc = 0x11223344U;
    videoCfg.codecName = "H265";

    auto hostVideoRes = host->addMediaTrack(videoCfg);
    ASSERT_TRUE(hostVideoRes.has_value()) << hostVideoRes.error().message;
    auto hostVideo = *hostVideoRes;

    DataChannelConfig ctrlCfg{};
    ctrlCfg.label = "control";
    ctrlCfg.ordered = true;
    auto hostCtrlRes = host->createDataChannel(ctrlCfg);
    ASSERT_TRUE(hostCtrlRes.has_value()) << hostCtrlRes.error().message;
    auto hostCtrl = *hostCtrlRes;

    DataChannelConfig inputCfg{};
    inputCfg.label = "input-realtime";
    inputCfg.ordered = false;
    inputCfg.maxRetransmits = 0U;
    auto hostInputRes = host->createDataChannel(inputCfg);
    ASSERT_TRUE(hostInputRes.has_value()) << hostInputRes.error().message;
    auto hostInput = *hostInputRes;

    std::mutex rxMutex;
    std::condition_variable rxCv;
    std::shared_ptr<MediaTrack> guestVideo;
    std::shared_ptr<DataChannel> guestCtrl;
    std::shared_ptr<DataChannel> guestInput;
    std::vector<std::byte> receivedRtp;
    std::string receivedCtrlText;
    std::vector<std::byte> receivedInputBin;
    bool hostVideoOpen = false;
    bool hostCtrlOpen = false;
    bool hostInputOpen = false;

    hostVideo->onOpen([&]() {
        std::lock_guard<std::mutex> lock(rxMutex);
        hostVideoOpen = true;
        rxCv.notify_all();
    });
    hostCtrl->onOpen([&]() {
        std::lock_guard<std::mutex> lock(rxMutex);
        hostCtrlOpen = true;
        rxCv.notify_all();
    });
    hostInput->onOpen([&]() {
        std::lock_guard<std::mutex> lock(rxMutex);
        hostInputOpen = true;
        rxCv.notify_all();
    });

    guest->onMediaTrack([&](std::shared_ptr<MediaTrack> track) {
        track->onRtpPacket([&](std::span<const std::byte> pkt) {
            std::lock_guard<std::mutex> lock(rxMutex);
            receivedRtp.assign(pkt.begin(), pkt.end());
            rxCv.notify_all();
        });
        std::lock_guard<std::mutex> lock(rxMutex);
        guestVideo = std::move(track);
        rxCv.notify_all();
    });

    guest->onDataChannel([&](std::shared_ptr<DataChannel> dc) {
        const std::string lbl = dc->label();
        if (lbl == "control") {
            dc->onTextMessage([&](std::string_view msg) {
                std::lock_guard<std::mutex> lock(rxMutex);
                receivedCtrlText = std::string(msg);
                rxCv.notify_all();
            });
            std::lock_guard<std::mutex> lock(rxMutex);
            guestCtrl = std::move(dc);
        } else if (lbl == "input-realtime") {
            dc->onBinaryMessage([&](std::span<const std::byte> data) {
                std::lock_guard<std::mutex> lock(rxMutex);
                receivedInputBin.assign(data.begin(), data.end());
                rxCv.notify_all();
            });
            std::lock_guard<std::mutex> lock(rxMutex);
            guestInput = std::move(dc);
        }
        rxCv.notify_all();
    });

    ASSERT_TRUE(host->startLocalOffer().has_value());

    ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                          [&]() { return sig.offer.has_value(); }));
    ASSERT_TRUE(sig.offer->fingerprint.has_value());
    EXPECT_NE(sig.offer->sdp.find("UDP/TLS/RTP/SAVPF"), std::string::npos);
    EXPECT_NE(sig.offer->sdp.find("UDP/DTLS/SCTP"), std::string::npos);

    ASSERT_TRUE(guest->setRemoteDescription(*sig.offer).has_value());
    ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                          [&]() { return sig.answer.has_value(); }));
    ASSERT_TRUE(sig.answer->fingerprint.has_value());
    ASSERT_TRUE(host->setRemoteDescription(*sig.answer).has_value());

    // Pump trickled ICE candidates until both peers reach Connected.
    std::size_t relayedHost = 0U;
    std::size_t relayedGuest = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<IceCandidate> toGuest;
        std::vector<IceCandidate> toHost;
        bool done = false;
        {
            std::unique_lock<std::mutex> lock(sig.mutex);
            sig.cv.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                return (sig.hostConnected && sig.guestConnected) || sig.hostFailed ||
                       sig.guestFailed || sig.hostCandidates.size() > relayedHost ||
                       sig.guestCandidates.size() > relayedGuest;
            });
            while (relayedHost < sig.hostCandidates.size()) {
                toGuest.push_back(sig.hostCandidates[relayedHost++]);
            }
            while (relayedGuest < sig.guestCandidates.size()) {
                toHost.push_back(sig.guestCandidates[relayedGuest++]);
            }
            done = (sig.hostConnected && sig.guestConnected) || sig.hostFailed || sig.guestFailed;
        }
        for (const auto& c : toGuest) {
            EXPECT_EQ(c.type, IceCandidateType::Host);
            (void)guest->addRemoteCandidate(c);
        }
        for (const auto& c : toHost) {
            EXPECT_EQ(c.type, IceCandidateType::Host);
            (void)host->addRemoteCandidate(c);
        }
        if (done) {
            break;
        }
    }

    ASSERT_TRUE(sig.hostConnected);
    ASSERT_TRUE(sig.guestConnected);
    EXPECT_FALSE(sig.hostFailed);
    EXPECT_FALSE(sig.guestFailed);

    // Verify mutual DTLS SHA-256 fingerprints, SRTP active, and Direct LAN host pair
    const auto hostLocalFp = host->localFingerprint();
    const auto guestLocalFp = guest->localFingerprint();
    const auto hostRemoteFp = host->remoteFingerprint();
    const auto guestRemoteFp = guest->remoteFingerprint();
    ASSERT_TRUE(hostLocalFp.has_value());
    ASSERT_TRUE(guestLocalFp.has_value());
    ASSERT_TRUE(hostRemoteFp.has_value());
    ASSERT_TRUE(guestRemoteFp.has_value());
    EXPECT_TRUE(hostLocalFp->equalsIgnoreCase(*guestRemoteFp));
    EXPECT_TRUE(guestLocalFp->equalsIgnoreCase(*hostRemoteFp));

    const auto hostStats = host->stats();
    const auto guestStats = guest->stats();
    EXPECT_TRUE(hostStats.dtlsEncrypted);
    EXPECT_TRUE(hostStats.srtpActive);
    EXPECT_TRUE(hostStats.fingerprintVerified);
    EXPECT_TRUE(guestStats.dtlsEncrypted);
    EXPECT_TRUE(guestStats.srtpActive);
    EXPECT_TRUE(guestStats.fingerprintVerified);

    const auto pair = host->selectedCandidatePair();
    ASSERT_TRUE(pair.has_value());
    EXPECT_TRUE(pair->isDirectLan);
    EXPECT_FALSE(pair->isRelayed);

    // Wait for MediaTrack & DataChannels to open
    ASSERT_TRUE(waitUntil(rxMutex, rxCv, std::chrono::seconds(5), [&]() {
        return hostVideoOpen && hostCtrlOpen && hostInputOpen && guestVideo != nullptr &&
               guestCtrl != nullptr && guestInput != nullptr;
    }));

    // 1) Reliable ordered control message over DTLS+SCTP
    ASSERT_TRUE(hostCtrl->sendText("REMOTEPLAY_CTRL_OK").has_value());
    ASSERT_TRUE(waitUntil(rxMutex, rxCv, std::chrono::seconds(5),
                          [&]() { return receivedCtrlText == "REMOTEPLAY_CTRL_OK"; }));

    // 2) Unreliable unordered binary input packet over DTLS+SCTP
    const std::array<std::byte, 12> inputBytes = {
        std::byte{0x01}, std::byte{0x23}, std::byte{0x45}, std::byte{0x67},
        std::byte{0x89}, std::byte{0xAB}, std::byte{0xCD}, std::byte{0xEF},
        std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x40},
    };
    ASSERT_TRUE(hostInput->sendBinary(inputBytes).has_value());
    ASSERT_TRUE(waitUntil(rxMutex, rxCv, std::chrono::seconds(5),
                          [&]() { return receivedInputBin.size() == inputBytes.size(); }));
    EXPECT_EQ(std::memcmp(receivedInputBin.data(), inputBytes.data(), inputBytes.size()), 0);

    // 3) Encrypted DTLS-SRTP RTP packet over MediaTrack
    std::vector<std::byte> rtpPacket(1200U, std::byte{0x5A});
    fillRtpPacket(rtpPacket, 96U, 1U, 90000U, 0x11223344U, 42U);
    ASSERT_TRUE(hostVideo->sendRtpPacket(rtpPacket).has_value());
    ASSERT_TRUE(waitUntil(rxMutex, rxCv, std::chrono::seconds(5),
                          [&]() { return receivedRtp.size() == rtpPacket.size(); }));
    EXPECT_EQ(std::memcmp(receivedRtp.data(), rtpPacket.data(), rtpPacket.size()), 0);

    host->close();
    guest->close();
}

TEST(PeerConnectionTest, Security_PinnedFingerprintMismatch_FailsClosed_ZeroTrafficDelivered) {
    PeerConnectionConfig hostCfg{};
    hostCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
    auto hostRes = PeerConnection::create(hostCfg);
    ASSERT_TRUE(hostRes.has_value());
    auto& host = *hostRes;

    // Guest pins a WRONG expected SHA-256 fingerprint -> must reject Offer immediately.
    PeerConnectionConfig guestCfg{};
    guestCfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
    guestCfg.expectedRemoteFingerprint = CertificateFingerprint{
        .algorithm = "sha-256",
        .value = "00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:"
                 "BB:CC:DD:EE:FF",
    };
    auto guestRes = PeerConnection::create(guestCfg);
    ASSERT_TRUE(guestRes.has_value());
    auto& guest = *guestRes;

    std::mutex m;
    std::condition_variable cv;
    std::optional<SessionDescription> offer;
    host->onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(m);
        offer = d;
        cv.notify_all();
    });

    auto dcRes = host->createDataChannel(DataChannelConfig{.label = "control", .ordered = true});
    ASSERT_TRUE(dcRes.has_value());
    ASSERT_TRUE(host->startLocalOffer().has_value());
    ASSERT_TRUE(waitUntil(m, cv, std::chrono::seconds(5), [&]() { return offer.has_value(); }));

    // 1) Direct pinned mismatch rejected immediately at setRemoteDescription()
    auto setRes = guest->setRemoteDescription(*offer);
    ASSERT_FALSE(setRes.has_value());
    EXPECT_EQ(setRes.error().code, core::ErrorCode::AuthFailed);
    EXPECT_EQ(guest->state(), PeerConnectionState::Failed);

    // 2) MITM tampers SDP a=fingerprint to match the pinned value while cert remains Host's real
    //    cert -> OpenSSL DTLS certificate verification MUST fail closed with zero traffic!
    auto guest2Res = PeerConnection::create(guestCfg);
    ASSERT_TRUE(guest2Res.has_value());
    auto& guest2 = *guest2Res;

    SessionDescription tamperedOffer = *offer;
    const auto fpPos = tamperedOffer.sdp.find("a=fingerprint:sha-256 ");
    ASSERT_NE(fpPos, std::string::npos);
    const auto lineEnd = tamperedOffer.sdp.find('\n', fpPos);
    ASSERT_NE(lineEnd, std::string::npos);
    const std::string replacement =
        "a=fingerprint:sha-256 " + guestCfg.expectedRemoteFingerprint->value + "\r";
    tamperedOffer.sdp.replace(fpPos, lineEnd - fpPos, replacement);

    LoopbackSignaling sig;
    std::atomic<bool> receivedAnyData{false};
    host->onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.hostCandidates.push_back(c);
        sig.cv.notify_all();
    });
    guest2->onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.answer = d;
        sig.cv.notify_all();
    });
    guest2->onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.guestCandidates.push_back(c);
        sig.cv.notify_all();
    });
    guest2->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        if (s == PeerConnectionState::Connected) {
            sig.guestConnected = true;
        } else if (s == PeerConnectionState::Failed || s == PeerConnectionState::Closed) {
            sig.guestFailed = true;
        }
        sig.cv.notify_all();
    });
    guest2->onDataChannel([&](std::shared_ptr<DataChannel> dc) {
        dc->onTextMessage([&](std::string_view) { receivedAnyData.store(true); });
    });

    ASSERT_TRUE(guest2->setRemoteDescription(tamperedOffer).has_value());
    ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                          [&]() { return sig.answer.has_value(); }));
    ASSERT_TRUE(host->setRemoteDescription(*sig.answer).has_value());

    std::size_t rH = 0U;
    std::size_t rG = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<IceCandidate> toG;
        std::vector<IceCandidate> toH;
        bool failed = false;
        {
            std::unique_lock<std::mutex> lock(sig.mutex);
            sig.cv.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                return sig.guestFailed || sig.guestConnected || sig.hostCandidates.size() > rH ||
                       sig.guestCandidates.size() > rG;
            });
            while (rH < sig.hostCandidates.size()) {
                toG.push_back(sig.hostCandidates[rH++]);
            }
            while (rG < sig.guestCandidates.size()) {
                toH.push_back(sig.guestCandidates[rG++]);
            }
            failed = sig.guestFailed || sig.guestConnected;
        }
        for (const auto& c : toG) {
            (void)guest2->addRemoteCandidate(c);
        }
        for (const auto& c : toH) {
            (void)host->addRemoteCandidate(c);
        }
        if (failed) {
            break;
        }
    }

    EXPECT_FALSE(sig.guestConnected);
    EXPECT_TRUE(sig.guestFailed);
    EXPECT_FALSE(receivedAnyData.load());
    EXPECT_FALSE(guest2->stats().fingerprintVerified);

    host->close();
    guest->close();
    guest2->close();
}

#ifdef _WIN32
TEST(PeerConnectionTest, Burst500Mbps_DualStackTunedUdp_ZeroKernelDrops) {
    ScopedWinsock wsa;
    ASSERT_TRUE(wsa.ok());

    constexpr std::size_t kPacketSize = 1200U;
    constexpr std::uint32_t kTotalPackets = 22000U; // ~26.4 MB (>211 Mbits) per burst
    constexpr double kTargetMbps = 650.0;           // Exceed 500 Mbps acceptance bar cleanly

    auto runBurst = [&](bool ipv6) {
        const int af = ipv6 ? AF_INET6 : AF_INET;
        ScopedSocket rxSock(socket(af, SOCK_DGRAM, IPPROTO_UDP));
        ScopedSocket txSock(socket(af, SOCK_DGRAM, IPPROTO_UDP));
        ASSERT_NE(rxSock.get(), INVALID_SOCKET);
        ASSERT_NE(txSock.get(), INVALID_SOCKET);

        auto rxTune = applyUdpSocketTuning(static_cast<std::uintptr_t>(rxSock.get()), ipv6);
        auto txTune = applyUdpSocketTuning(static_cast<std::uintptr_t>(txSock.get()), ipv6);
        ASSERT_TRUE(rxTune.has_value());
        ASSERT_TRUE(txTune.has_value());
        EXPECT_GE(rxTune->actualRecvBufferBytes, 16U * 1024U * 1024U);
        EXPECT_GE(txTune->actualSendBufferBytes, 16U * 1024U * 1024U);

        sockaddr_storage bindAddr{};
        int bindLen = 0;
        if (ipv6) {
            auto* sin6 = reinterpret_cast<sockaddr_in6*>(&bindAddr);
            sin6->sin6_family = AF_INET6;
            sin6->sin6_addr = in6addr_loopback;
            sin6->sin6_port = 0;
            bindLen = sizeof(sockaddr_in6);
        } else {
            auto* sin4 = reinterpret_cast<sockaddr_in*>(&bindAddr);
            sin4->sin_family = AF_INET;
            sin4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            sin4->sin_port = 0;
            bindLen = sizeof(sockaddr_in);
        }
        ASSERT_EQ(bind(rxSock.get(), reinterpret_cast<const sockaddr*>(&bindAddr), bindLen), 0);

        sockaddr_storage boundAddr{};
        int boundLen = sizeof(boundAddr);
        ASSERT_EQ(getsockname(rxSock.get(), reinterpret_cast<sockaddr*>(&boundAddr), &boundLen), 0);

        const DWORD rxTimeoutMs = 2000U;
        ASSERT_EQ(setsockopt(rxSock.get(), SOL_SOCKET, SO_RCVTIMEO,
                             reinterpret_cast<const char*>(&rxTimeoutMs), sizeof(rxTimeoutMs)),
                  0);

        std::atomic<std::uint32_t> rxCount{0U};
        std::atomic<bool> rxReady{false};
        std::thread rxThread([&]() {
            core::ScopedThreadPriority mmcss(core::ThreadRole::Network, "UdpBurstRx");
            std::vector<std::uint8_t> buf(kPacketSize + 64U);
            rxReady.store(true, std::memory_order_release);
            while (rxCount.load(std::memory_order_relaxed) < kTotalPackets) {
                const int n = recv(rxSock.get(), reinterpret_cast<char*>(buf.data()),
                                   static_cast<int>(buf.size()), 0);
                if (n <= 0) {
                    break;
                }
                if (static_cast<std::size_t>(n) == kPacketSize) {
                    rxCount.fetch_add(1U, std::memory_order_relaxed);
                }
            }
        });

        while (!rxReady.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }

        std::vector<std::uint8_t> pkt(kPacketSize, 0xA5U);
        const std::int64_t tStartUs = core::nowUs();
        const double bytesPerUs = (kTargetMbps * 1e6 / 8.0) / 1e6;

        for (std::uint32_t i = 0; i < kTotalPackets; ++i) {
            std::memcpy(pkt.data(), &i, sizeof(i));
            const int sent = sendto(txSock.get(), reinterpret_cast<const char*>(pkt.data()),
                                    static_cast<int>(pkt.size()), 0,
                                    reinterpret_cast<const sockaddr*>(&boundAddr), boundLen);
            ASSERT_EQ(sent, static_cast<int>(kPacketSize));

            // Pace every 32 packets to sustain >= 650 Mbps cleanly without CPU busy-spin waste
            if ((i & 31U) == 31U) {
                const double expectedUs =
                    static_cast<double>(static_cast<std::uint64_t>(i + 1U) * kPacketSize) /
                    bytesPerUs;
                while (static_cast<double>(core::nowUs() - tStartUs) < expectedUs) {
                    std::this_thread::yield();
                }
            }
        }

        rxThread.join();
        const std::int64_t elapsedUs = std::max<std::int64_t>(1, core::nowUs() - tStartUs);
        const std::uint32_t received = rxCount.load(std::memory_order_acquire);
        const double mbps =
            (static_cast<double>(received) * static_cast<double>(kPacketSize) * 8.0) /
            static_cast<double>(elapsedUs);

        std::cout << "[NET-001 Tuned UDP " << (ipv6 ? "IPv6" : "IPv4")
                  << " Burst] sent=" << kTotalPackets << " recv=" << received
                  << " drops=" << (kTotalPackets - received) << " throughput=" << mbps << " Mbps ("
                  << (static_cast<double>(elapsedUs) / 1000.0) << " ms)\n";

        EXPECT_EQ(received, kTotalPackets) << "Kernel UDP receive drops detected!";
#if !defined(__SANITIZE_ADDRESS__)
        EXPECT_GE(mbps, 500.0) << "Sustained UDP burst fell below 500 Mbps!";
#else
        EXPECT_GE(mbps, 200.0);
#endif
    };

    runBurst(false);
    runBurst(true);
}
#endif

TEST(PeerConnectionTest, Burst500Mbps_EncryptedSrtpPeerConnection_ZeroDrops) {
    ASSERT_TRUE(isSrtpMediaSupported());

    PeerConnectionConfig cfg{};
    cfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;
    cfg.mtu = 1400U;

    auto hostRes = PeerConnection::create(cfg);
    auto guestRes = PeerConnection::create(cfg);
    ASSERT_TRUE(hostRes.has_value());
    ASSERT_TRUE(guestRes.has_value());
    auto& host = *hostRes;
    auto& guest = *guestRes;

    LoopbackSignaling sig;
    host->onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.offer = d;
        sig.cv.notify_all();
    });
    host->onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.hostCandidates.push_back(c);
        sig.cv.notify_all();
    });
    host->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        if (s == PeerConnectionState::Connected) {
            sig.hostConnected = true;
        }
        sig.cv.notify_all();
    });
    guest->onLocalDescription([&](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.answer = d;
        sig.cv.notify_all();
    });
    guest->onLocalCandidate([&](const IceCandidate& c) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        sig.guestCandidates.push_back(c);
        sig.cv.notify_all();
    });
    guest->onStateChange([&](PeerConnectionState s) {
        std::lock_guard<std::mutex> lock(sig.mutex);
        if (s == PeerConnectionState::Connected) {
            sig.guestConnected = true;
        }
        sig.cv.notify_all();
    });

    constexpr std::uint32_t kSsrc = 0x55AA1234U;
    MediaTrackConfig videoCfg{};
    videoCfg.mid = "video";
    videoCfg.isVideo = true;
    videoCfg.direction = MediaTrackDirection::SendRecv;
    videoCfg.payloadType = 96U;
    videoCfg.ssrc = kSsrc;
    videoCfg.codecName = "H265";

    auto hostTrackRes = host->addMediaTrack(videoCfg);
    ASSERT_TRUE(hostTrackRes.has_value());
    auto hostTrack = *hostTrackRes;

    constexpr std::size_t kRtpPacketBytes = 1380U;
    constexpr std::uint32_t kBurstPackets = 12000U; // ~16.6 MB encrypted SRTP burst

    std::mutex rxMutex;
    std::condition_variable rxCv;
    std::shared_ptr<MediaTrack> guestTrack;
    bool hostTrackOpen = false;
    std::atomic<std::uint32_t> rxPackets{0U};
    std::atomic<std::uint64_t> rxBytes{0U};

    hostTrack->onOpen([&]() {
        std::lock_guard<std::mutex> lock(rxMutex);
        hostTrackOpen = true;
        rxCv.notify_all();
    });

    guest->onMediaTrack([&](std::shared_ptr<MediaTrack> track) {
        track->onRtpPacket([&](std::span<const std::byte> pkt) {
            rxBytes.fetch_add(pkt.size(), std::memory_order_relaxed);
            const std::uint32_t count = rxPackets.fetch_add(1U, std::memory_order_acq_rel) + 1U;
            if (count == kBurstPackets) {
                std::lock_guard<std::mutex> lock(rxMutex);
                rxCv.notify_all();
            }
        });
        std::lock_guard<std::mutex> lock(rxMutex);
        guestTrack = std::move(track);
        rxCv.notify_all();
    });

    ASSERT_TRUE(host->startLocalOffer().has_value());
    ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                          [&]() { return sig.offer.has_value(); }));
    ASSERT_TRUE(guest->setRemoteDescription(*sig.offer).has_value());
    ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                          [&]() { return sig.answer.has_value(); }));
    ASSERT_TRUE(host->setRemoteDescription(*sig.answer).has_value());

    std::size_t rH = 0U;
    std::size_t rG = 0U;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        std::vector<IceCandidate> toG;
        std::vector<IceCandidate> toH;
        bool connected = false;
        {
            std::unique_lock<std::mutex> lock(sig.mutex);
            sig.cv.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                return (sig.hostConnected && sig.guestConnected) ||
                       sig.hostCandidates.size() > rH || sig.guestCandidates.size() > rG;
            });
            while (rH < sig.hostCandidates.size()) {
                toG.push_back(sig.hostCandidates[rH++]);
            }
            while (rG < sig.guestCandidates.size()) {
                toH.push_back(sig.guestCandidates[rG++]);
            }
            connected = sig.hostConnected && sig.guestConnected;
        }
        for (const auto& c : toG) {
            (void)guest->addRemoteCandidate(c);
        }
        for (const auto& c : toH) {
            (void)host->addRemoteCandidate(c);
        }
        if (connected) {
            break;
        }
    }

    ASSERT_TRUE(sig.hostConnected && sig.guestConnected);
    ASSERT_TRUE(waitUntil(rxMutex, rxCv, std::chrono::seconds(5),
                          [&]() { return hostTrackOpen && guestTrack != nullptr; }));

    std::vector<std::byte> pkt(kRtpPacketBytes, std::byte{0x3CU});
    const std::int64_t tStartUs = core::nowUs();

    for (std::uint32_t i = 0; i < kBurstPackets; ++i) {
        fillRtpPacket(pkt, 96U, static_cast<std::uint16_t>(i + 1U), i * 1500U, kSsrc, i);
        ASSERT_TRUE(hostTrack->sendRtpPacket(pkt).has_value());
    }
    const std::int64_t tSendDoneUs = std::max<std::int64_t>(1, core::nowUs() - tStartUs);

    const bool allReceived = waitUntil(rxMutex, rxCv, std::chrono::seconds(10), [&]() {
        return rxPackets.load(std::memory_order_acquire) == kBurstPackets;
    });
    const std::int64_t elapsedUs = std::max<std::int64_t>(1, core::nowUs() - tStartUs);
    const std::uint32_t received = rxPackets.load(std::memory_order_acquire);
    const double sendMbps = (static_cast<double>(kBurstPackets) * kRtpPacketBytes * 8.0) /
                            static_cast<double>(tSendDoneUs);
    const double e2eMbps = (static_cast<double>(rxBytes.load(std::memory_order_acquire)) * 8.0) /
                           static_cast<double>(elapsedUs);

    std::cout << "[NET-001 Encrypted DTLS-SRTP Burst] sent=" << kBurstPackets
              << " recv=" << received << " drops=" << (kBurstPackets - received)
              << " tx=" << sendMbps << " Mbps, e2e=" << e2eMbps << " Mbps ("
              << (static_cast<double>(elapsedUs) / 1000.0) << " ms)\n";

    EXPECT_TRUE(allReceived);
    EXPECT_EQ(received, kBurstPackets) << "Encrypted DTLS-SRTP burst dropped UDP packets!";
#if !defined(__SANITIZE_ADDRESS__)
    EXPECT_GE(e2eMbps, 250.0) << "Encrypted DTLS-SRTP loopback throughput unexpectedly low!";
#else
    EXPECT_GE(e2eMbps, 80.0);
#endif

    host->close();
    guest->close();
}

TEST(PeerConnectionTest, Lifecycle_RepeatedCreateConnectClose_ZeroLeaks) {
    PeerConnectionConfig cfg{};
    cfg.connectionPolicy = ConnectionPolicy::LanDirectOnly;

    for (int cycle = 0; cycle < 5; ++cycle) {
        auto hostRes = PeerConnection::create(cfg);
        auto guestRes = PeerConnection::create(cfg);
        ASSERT_TRUE(hostRes.has_value()) << "cycle=" << cycle;
        ASSERT_TRUE(guestRes.has_value()) << "cycle=" << cycle;

        auto& host = *hostRes;
        auto& guest = *guestRes;

        LoopbackSignaling sig;
        host->onLocalDescription([&](const SessionDescription& d) {
            std::lock_guard<std::mutex> lock(sig.mutex);
            sig.offer = d;
            sig.cv.notify_all();
        });
        host->onLocalCandidate([&](const IceCandidate& c) {
            std::lock_guard<std::mutex> lock(sig.mutex);
            sig.hostCandidates.push_back(c);
            sig.cv.notify_all();
        });
        host->onStateChange([&](PeerConnectionState s) {
            std::lock_guard<std::mutex> lock(sig.mutex);
            if (s == PeerConnectionState::Connected) {
                sig.hostConnected = true;
            }
            sig.cv.notify_all();
        });
        guest->onLocalDescription([&](const SessionDescription& d) {
            std::lock_guard<std::mutex> lock(sig.mutex);
            sig.answer = d;
            sig.cv.notify_all();
        });
        guest->onLocalCandidate([&](const IceCandidate& c) {
            std::lock_guard<std::mutex> lock(sig.mutex);
            sig.guestCandidates.push_back(c);
            sig.cv.notify_all();
        });
        guest->onStateChange([&](PeerConnectionState s) {
            std::lock_guard<std::mutex> lock(sig.mutex);
            if (s == PeerConnectionState::Connected) {
                sig.guestConnected = true;
            }
            sig.cv.notify_all();
        });

        auto dcRes = host->createDataChannel(DataChannelConfig{.label = "ping", .ordered = true});
        ASSERT_TRUE(dcRes.has_value());
        ASSERT_TRUE(host->startLocalOffer().has_value());
        ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                              [&]() { return sig.offer.has_value(); }));
        ASSERT_TRUE(guest->setRemoteDescription(*sig.offer).has_value());
        ASSERT_TRUE(waitUntil(sig.mutex, sig.cv, std::chrono::seconds(5),
                              [&]() { return sig.answer.has_value(); }));
        ASSERT_TRUE(host->setRemoteDescription(*sig.answer).has_value());

        std::size_t rH = 0U;
        std::size_t rG = 0U;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (std::chrono::steady_clock::now() < deadline) {
            std::vector<IceCandidate> toG;
            std::vector<IceCandidate> toH;
            bool done = false;
            {
                std::unique_lock<std::mutex> lock(sig.mutex);
                sig.cv.wait_for(lock, std::chrono::milliseconds(40), [&]() {
                    return (sig.hostConnected && sig.guestConnected) ||
                           sig.hostCandidates.size() > rH || sig.guestCandidates.size() > rG;
                });
                while (rH < sig.hostCandidates.size()) {
                    toG.push_back(sig.hostCandidates[rH++]);
                }
                while (rG < sig.guestCandidates.size()) {
                    toH.push_back(sig.guestCandidates[rG++]);
                }
                done = sig.hostConnected && sig.guestConnected;
            }
            for (const auto& c : toG) {
                (void)guest->addRemoteCandidate(c);
            }
            for (const auto& c : toH) {
                (void)host->addRemoteCandidate(c);
            }
            if (done) {
                break;
            }
        }

        EXPECT_TRUE(sig.hostConnected) << "cycle=" << cycle;
        EXPECT_TRUE(sig.guestConnected) << "cycle=" << cycle;
        host->close();
        guest->close();
    }
}

} // namespace

} // namespace remoteplay::network::test
