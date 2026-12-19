#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/security/CertificatePinning.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/SecureKeystore.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iostream>
#include <mutex>
#include <regex>
#include <string>
#include <vector>

namespace remoteplay::security {
namespace {

using namespace std::chrono_literals;

class ScopedTempDir final {
public:
    explicit ScopedTempDir(std::string_view tag) {
        const auto unique = std::to_string(core::nowNs());
        path_ = std::filesystem::temp_directory_path() /
                ("rp_sec001_" + std::string(tag) + "_" + unique);
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_{};
};

[[nodiscard]] std::string readAllBytesAsString(const std::filesystem::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

[[nodiscard]] std::string mutateHexNibbleInFingerprint(std::string fp, std::size_t index) {
    if (index < fp.size()) {
        char& c = fp[index];
        if (c == ':') {
            index = (index + 1U < fp.size()) ? index + 1U : 0U;
        }
        char& target = fp[index];
        target = (target == '0') ? 'F' : '0';
    }
    return fp;
}

// ---------------------------------------------------------------------------
// Test 1: First-Launch Persistent Ed25519 + X.509 Generation & Identical Reload
// ---------------------------------------------------------------------------
TEST(DeviceIdentitySecurityTest,
     FirstLaunch_GeneratesPersistentEd25519AndX509_And_ReloadsIdentically) {
    ScopedTempDir tmp("persist");
    auto keystore = createPlatformKeystore(tmp.path());
    ASSERT_NE(keystore, nullptr);
    EXPECT_FALSE(keystore->exists(kDefaultIdentityKeySlot));

    auto firstRes = DeviceIdentity::loadOrCreate(*keystore);
    ASSERT_TRUE(firstRes.has_value()) << firstRes.error().message;
    ASSERT_TRUE(firstRes->isValid());
    EXPECT_TRUE(keystore->exists(kDefaultIdentityKeySlot));

    // Visual fingerprint matches deterministic XXXX-XXXX-XXXX-XXXX Crockford Base32 format
    const std::regex visualRe("^[0-9A-HJKMNP-TV-Z]{4}-[0-9A-HJKMNP-TV-Z]{4}-[0-9A-HJKMNP-TV-Z]{4}-"
                              "[0-9A-HJKMNP-TV-Z]{4}$");
    EXPECT_TRUE(std::regex_match(firstRes->visualFingerprint(), visualRe))
        << "visualFingerprint=" << firstRes->visualFingerprint();
    EXPECT_EQ(firstRes->dtlsFingerprintSha256().size(), 95U); // 32 bytes * 2 hex + 31 colons
    EXPECT_TRUE(DeviceIdentity::verifyDtlsCertificateBinding(firstRes->publicIdentity()));

    // Reload from encrypted DPAPI keystore -> MUST produce bit-identical identity & certs
    auto reloadedRes = DeviceIdentity::loadOrCreate(*keystore);
    ASSERT_TRUE(reloadedRes.has_value()) << reloadedRes.error().message;
    EXPECT_EQ(reloadedRes->publicIdentity(), firstRes->publicIdentity());
    EXPECT_EQ(reloadedRes->deviceId(), firstRes->deviceId());
    EXPECT_EQ(reloadedRes->dtlsFingerprintSha256(), firstRes->dtlsFingerprintSha256());
    EXPECT_EQ(reloadedRes->visualFingerprint(), firstRes->visualFingerprint());
    EXPECT_EQ(reloadedRes->dtlsCertificatePem(), firstRes->dtlsCertificatePem());

    // Ed25519 sign on reloaded identity verifies cleanly against first DeviceId
    const std::string payloadStr = "RemotePlay-SEC001-Challenge-Payload";
    const auto payloadSpan = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(payloadStr.data()), payloadStr.size());
    auto sig = reloadedRes->sign(payloadSpan);
    ASSERT_TRUE(sig.has_value()) << sig.error().message;
    EXPECT_TRUE(DeviceIdentity::verifySignature(firstRes->deviceId(), payloadSpan, *sig));

    std::cout << "[SEC-001 Identity] visual_fp=" << firstRes->visualFingerprint()
              << ", dtls_fp=" << firstRes->dtlsFingerprintSha256().substr(0U, 23U) << "...\n";
}

// ---------------------------------------------------------------------------
// Test 2: Zero Plaintext Private Keys on Disk AND Zero Private Keys in Logs
// ---------------------------------------------------------------------------
TEST(DeviceIdentitySecurityTest, ZeroPlaintextPrivateKeys_OnDisk_And_InLogs) {
    ScopedTempDir tmp("zero_plaintext");
    const auto logPath = tmp.path() / "sec001_audit.log";

    core::LogConfig logCfg{};
    logCfg.level = core::LogLevel::Trace;
    logCfg.enableConsole = false;
    logCfg.filePath = logPath;
    ASSERT_TRUE(core::initializeLogging(logCfg).has_value());

    const auto keyDir = tmp.path() / "vault";
    auto keystore = createPlatformKeystore(keyDir);
    ASSERT_NE(keystore, nullptr);

    auto idRes = DeviceIdentity::loadOrCreate(*keystore);
    ASSERT_TRUE(idRes.has_value()) << idRes.error().message;
    const std::string privKeyCopy(idRes->dtlsPrivateKeyPemForInMemoryUse());
    ASSERT_FALSE(privKeyCopy.empty());
    // Extract an inner Base64 slice from the private key PEM body (unique secret bytes)
    const std::size_t bodyStart = privKeyCopy.find('\n');
    ASSERT_NE(bodyStart, std::string::npos);
    const std::string privBodySlice = privKeyCopy.substr(bodyStart + 1U, 32U);
    ASSERT_EQ(privBodySlice.size(), 32U);

    // Reload identity and wire into live TLS 1.3 signaling + PeerConnection
    auto reloaded = DeviceIdentity::loadOrCreate(*keystore);
    ASSERT_TRUE(reloaded.has_value()) << reloaded.error().message;

    network::LanDirectSignalingServer server;
    network::LanSignalingServerConfig srvCfg{};
    network::applyDeviceIdentity(srvCfg, *reloaded);
    srvCfg.bindAddress = "127.0.0.1";
    srvCfg.listenPort = 0U;
    ASSERT_TRUE(
        server
            .start(srvCfg,
                   [](const network::LanSignalingOffer&) { return network::LanSignalingAnswer{}; })
            .has_value());
    server.stop();

    core::flushLogging();
    core::shutdownLogging();

    // 1. Scan EVERY file in the vault directory: zero plaintext PEM or secret slices!
    std::size_t vaultFileCount = 0U;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(keyDir)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        ++vaultFileCount;
        const std::string bytes = readAllBytesAsString(entry.path());
        EXPECT_EQ(bytes.find("PRIVATE KEY"), std::string::npos) << entry.path();
        EXPECT_EQ(bytes.find("BEGIN CERTIFICATE"), std::string::npos) << entry.path();
        EXPECT_EQ(bytes.find("RPID"), std::string::npos) << entry.path();
        EXPECT_EQ(bytes.find(privBodySlice), std::string::npos) << entry.path();
    }
    EXPECT_EQ(vaultFileCount, 1U);

    // 2. Scan the entire Trace-level log file: zero private key material ever logged!
    if (std::filesystem::exists(logPath)) {
        const std::string logContents = readAllBytesAsString(logPath);
        EXPECT_EQ(logContents.find("PRIVATE KEY"), std::string::npos);
        EXPECT_EQ(logContents.find(privBodySlice), std::string::npos);
    }

    // Re-initialize default quiet logging for subsequent tests
    core::LogConfig restoreCfg{};
    restoreCfg.level = core::LogLevel::Info;
    restoreCfg.enableConsole = true;
    (void)core::initializeLogging(restoreCfg);
}

// ---------------------------------------------------------------------------
// Test 3: Windows DPAPI Tamper Detection & Key-Name Path Traversal Guard
// ---------------------------------------------------------------------------
TEST(DeviceIdentitySecurityTest, WindowsDpapiKeystore_TamperDetection_And_PathTraversalGuard) {
    ScopedTempDir tmp("dpapi_tamper");
    auto keystore = createPlatformKeystore(tmp.path());
    ASSERT_NE(keystore, nullptr);

    // Reject illegal path traversal key names
    const std::array<std::byte, 4> dummy{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    EXPECT_EQ(keystore->storeSecret("../escape", dummy).error().code,
              core::ErrorCode::InvalidArgument);
    EXPECT_EQ(keystore->storeSecret("sub/dir", dummy).error().code,
              core::ErrorCode::InvalidArgument);
    EXPECT_EQ(keystore->storeSecret("", dummy).error().code, core::ErrorCode::InvalidArgument);

    ASSERT_TRUE(keystore->storeSecret("slot_a", dummy).has_value());
    auto loaded = keystore->loadSecret("slot_a");
    ASSERT_TRUE(loaded.has_value());
    ASSERT_EQ(loaded->size(), dummy.size());

    // Tamper with ciphertext on disk -> DPAPI CryptUnprotectData MUST reject with AuthFailed
    const auto vaultFile = tmp.path() / "slot_a.rpkey";
    std::string raw = readAllBytesAsString(vaultFile);
    ASSERT_GT(raw.size(), 16U);
    raw[raw.size() / 2U] ^= static_cast<char>(0x5AU);
    {
        std::ofstream ofs(vaultFile, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.is_open());
        ofs.write(raw.data(), static_cast<std::streamsize>(raw.size()));
        ASSERT_TRUE(ofs.good());
    }

    auto tamperedRes = keystore->loadSecret("slot_a");
    ASSERT_FALSE(tamperedRes.has_value());
    EXPECT_EQ(tamperedRes.error().code, core::ErrorCode::AuthFailed);
}

// ---------------------------------------------------------------------------
// Test 4: Ed25519 Signature, DTLS Binding Proof & CertificatePinStore
// ---------------------------------------------------------------------------
TEST(DeviceIdentitySecurityTest, Ed25519Signature_And_DtlsBindingProof_RejectsTampering) {
    auto idRes = DeviceIdentity::generateEphemeral();
    ASSERT_TRUE(idRes.has_value());
    const auto pub = idRes->publicIdentity();
    EXPECT_TRUE(DeviceIdentity::verifyDtlsCertificateBinding(pub));

    // Tamper with signature bit
    auto badSig = pub;
    badSig.dtlsBindingSignature[0] ^= 0x01U;
    EXPECT_FALSE(DeviceIdentity::verifyDtlsCertificateBinding(badSig));

    // Tamper with fingerprint
    auto badFp = pub;
    badFp.dtlsFingerprintSha256 = mutateHexNibbleInFingerprint(badFp.dtlsFingerprintSha256, 0U);
    EXPECT_FALSE(DeviceIdentity::verifyDtlsCertificateBinding(badFp));

    // Tamper with DeviceId (wrong signer public key)
    auto otherId = DeviceIdentity::generateEphemeral();
    ASSERT_TRUE(otherId.has_value());
    auto wrongKey = pub;
    wrongKey.deviceId = otherId->deviceId();
    EXPECT_FALSE(DeviceIdentity::verifyDtlsCertificateBinding(wrongKey));

    // CertificatePinStore enforces verified pinning and rejects tampered fingerprints
    CertificatePinStore pinStore;
    EXPECT_FALSE(pinStore.pinVerifiedIdentity(badSig).has_value());
    ASSERT_TRUE(pinStore.pinVerifiedIdentity(pub).has_value());
    EXPECT_TRUE(pinStore.verifyPinned(pub.deviceId, pub.dtlsFingerprintSha256).has_value());
    EXPECT_EQ(pinStore.verifyPinned(pub.deviceId, badFp.dtlsFingerprintSha256).error().code,
              core::ErrorCode::AuthFailed);
}

// ---------------------------------------------------------------------------
// Test 5: Live DTLS PeerConnection & TLS 1.3 Signaling with In-Memory DPAPI Identity
// ---------------------------------------------------------------------------
TEST(DeviceIdentitySecurityTest,
     PersistentIdentity_LiveDtlsPeerConnection_And_TlsSignaling_InMemoryPem) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    ScopedTempDir tmp("live_dtls");
    auto hostKs = createPlatformKeystore(tmp.path() / "host");
    auto guestKs = createPlatformKeystore(tmp.path() / "guest");
    auto hostIdRes = DeviceIdentity::loadOrCreate(*hostKs);
    auto guestIdRes = DeviceIdentity::loadOrCreate(*guestKs);
    ASSERT_TRUE(hostIdRes.has_value()) << hostIdRes.error().message;
    ASSERT_TRUE(guestIdRes.has_value()) << guestIdRes.error().message;

    // 1. Host TLS 1.3 Direct LAN Signaling Server using in-memory persistent cert
    network::LanDirectSignalingServer server;
    network::LanSignalingServerConfig srvCfg{};
    network::applyDeviceIdentity(srvCfg, *hostIdRes);
    srvCfg.bindAddress = "127.0.0.1";
    srvCfg.listenPort = 0U;

    std::unique_ptr<network::PeerConnection> hostPc;
    std::shared_ptr<network::DataChannel> hostDc;
    std::mutex m;
    std::condition_variable cv;
    bool hostConnected = false;
    bool guestConnected = false;
    std::string receivedMsg;

    ASSERT_TRUE(server
                    .start(srvCfg,
                           [&](const network::LanSignalingOffer& offer) {
                               network::LanSignalingAnswer ans{};
                               ans.hostDeviceId = hostIdRes->deviceId();

                               network::PeerConnectionConfig pcCfg{};
                               pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
                               network::applyDeviceIdentity(pcCfg, *hostIdRes);
                               EXPECT_TRUE(network::pinRemoteDtlsFingerprint(
                                   pcCfg, guestIdRes->dtlsFingerprintSha256()));

                               auto pcRes = network::PeerConnection::create(pcCfg);
                               if (!pcRes.has_value()) {
                                   ans.accepted = false;
                                   ans.rejectReason = pcRes.error().message;
                                   return ans;
                               }
                               auto pc = std::move(*pcRes);
                               pc->onStateChange([&](network::PeerConnectionState s) {
                                   if (s == network::PeerConnectionState::Connected) {
                                       std::lock_guard<std::mutex> lock(m);
                                       hostConnected = true;
                                       cv.notify_all();
                                   }
                               });
                               pc->onDataChannel([&](std::shared_ptr<network::DataChannel> dc) {
                                   dc->onTextMessage([&](std::string_view txt) {
                                       std::lock_guard<std::mutex> lock(m);
                                       receivedMsg = std::string(txt);
                                       cv.notify_all();
                                   });
                                   std::lock_guard<std::mutex> lock(m);
                                   hostDc = std::move(dc);
                               });

                               auto gathered = network::createLanDirectAnswer(*pc, offer, 400U);
                               if (!gathered.has_value()) {
                                   ans.accepted = false;
                                   ans.rejectReason = gathered.error().message;
                                   return ans;
                               }
                               hostPc = std::move(pc);
                               ans.accepted = true;
                               ans.answerSdp = std::move(gathered->description);
                               ans.hostCandidates = std::move(gathered->hostCandidates);
                               return ans;
                           })
                    .has_value());

    // Host TLS server fingerprint MUST match the persistent DPAPI-stored X.509 certificate!
    EXPECT_TRUE(constantTimeFingerprintEquals(hostIdRes->dtlsFingerprintSha256(),
                                              server.tlsFingerprintSha256()));

    // 2. Guest PeerConnection using its persistent in-memory cert + pinned Host DTLS fingerprint
    network::PeerConnectionConfig guestPcCfg{};
    guestPcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
    network::applyDeviceIdentity(guestPcCfg, *guestIdRes);
    ASSERT_TRUE(network::pinRemoteDtlsFingerprint(guestPcCfg, hostIdRes->dtlsFingerprintSha256()));

    auto guestPcRes = network::PeerConnection::create(guestPcCfg);
    ASSERT_TRUE(guestPcRes.has_value()) << guestPcRes.error().message;
    auto& guestPc = *guestPcRes;

    guestPc->onStateChange([&](network::PeerConnectionState s) {
        if (s == network::PeerConnectionState::Connected) {
            std::lock_guard<std::mutex> lock(m);
            guestConnected = true;
            cv.notify_all();
        }
    });

    network::DataChannelConfig dcCfg{};
    dcCfg.label = "control";
    dcCfg.ordered = true;
    auto guestDcRes = guestPc->createDataChannel(dcCfg);
    ASSERT_TRUE(guestDcRes.has_value());
    auto guestDc = *guestDcRes;

    auto offerRes = network::gatherLanDirectOffer(*guestPc, 400U);
    ASSERT_TRUE(offerRes.has_value()) << offerRes.error().message;
    ASSERT_TRUE(offerRes->description.fingerprint.has_value());
    EXPECT_TRUE(constantTimeFingerprintEquals(guestIdRes->dtlsFingerprintSha256(),
                                              offerRes->description.fingerprint->value));

    network::LanSignalingOffer lanOffer{};
    lanOffer.guestDeviceId = guestIdRes->deviceId();
    lanOffer.offerSdp = std::move(offerRes->description);
    lanOffer.hostCandidates = std::move(offerRes->hostCandidates);

    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = "127.0.0.1";
    cliCfg.hostPort = server.listeningPort();
    cliCfg.expectedHostTlsFingerprintSha256 = hostIdRes->dtlsFingerprintSha256();

    auto ansRes = network::LanDirectSignalingClient::exchangeOffer(cliCfg, lanOffer);
    ASSERT_TRUE(ansRes.has_value()) << ansRes.error().message;
    ASSERT_TRUE(ansRes->accepted);

    ASSERT_TRUE(guestPc->setRemoteDescription(ansRes->answerSdp).has_value());
    for (const auto& c : ansRes->hostCandidates) {
        (void)guestPc->addRemoteCandidate(c);
    }

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, 2000ms, [&]() { return hostConnected && guestConnected; }));
    }

    // Verify mutual pinned fingerprints on live DTLS connection
    ASSERT_TRUE(guestPc->remoteFingerprint().has_value());
    EXPECT_TRUE(constantTimeFingerprintEquals(hostIdRes->dtlsFingerprintSha256(),
                                              guestPc->remoteFingerprint()->value));
    ASSERT_TRUE(hostPc->remoteFingerprint().has_value());
    EXPECT_TRUE(constantTimeFingerprintEquals(guestIdRes->dtlsFingerprintSha256(),
                                              hostPc->remoteFingerprint()->value));

    // Exchange encrypted SCTP payload over the mutually pinned DTLS session
    const auto openDeadline = std::chrono::steady_clock::now() + 1000ms;
    while (!guestDc->isOpen() && std::chrono::steady_clock::now() < openDeadline) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(guestDc->isOpen());
    ASSERT_TRUE(guestDc->sendText("SEC001-Pinned-Verified").has_value());

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(
            cv.wait_for(lock, 1000ms, [&]() { return receivedMsg == "SEC001-Pinned-Verified"; }));
    }

    guestPc->close();
    if (hostPc) {
        hostPc->close();
    }
    server.stop();
}

// ---------------------------------------------------------------------------
// Test 6: MitM Attack Altering DTLS/TLS Fingerprints Fails 100% of the Time
// ---------------------------------------------------------------------------
TEST(DeviceIdentitySecurityTest, MitmAttack_AlteredDtlsFingerprint_FailsHandshake100Percent) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    auto hostId = DeviceIdentity::generateEphemeral();
    auto guestId = DeviceIdentity::generateEphemeral();
    ASSERT_TRUE(hostId.has_value());
    ASSERT_TRUE(guestId.has_value());

    // Trials 1 & 2: MitM modifies 1 hex nibble in SDP a=fingerprint:sha-256 while victim pins Host
    for (int trial = 0; trial < 2; ++trial) {
        network::PeerConnectionConfig hostCfg{};
        hostCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        network::applyDeviceIdentity(hostCfg, *hostId);
        auto hostPcRes = network::PeerConnection::create(hostCfg);
        ASSERT_TRUE(hostPcRes.has_value());
        auto& hostPc = *hostPcRes;

        network::DataChannelConfig dcCfg{};
        dcCfg.label = "control";
        ASSERT_TRUE(hostPc->createDataChannel(dcCfg).has_value());

        auto offer = network::gatherLanDirectOffer(*hostPc, 400U);
        ASSERT_TRUE(offer.has_value());

        // MitM mutates SDP fingerprint in transit
        network::SessionDescription mitmOffer = offer->description;
        const std::string realFp = hostId->dtlsFingerprintSha256();
        const std::string fakeFp =
            mutateHexNibbleInFingerprint(realFp, static_cast<std::size_t>(trial * 6U));
        const std::size_t pos = mitmOffer.sdp.find(realFp);
        ASSERT_NE(pos, std::string::npos);
        mitmOffer.sdp.replace(pos, realFp.size(), fakeFp);

        network::PeerConnectionConfig guestCfg{};
        guestCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        network::applyDeviceIdentity(guestCfg, *guestId);
        ASSERT_TRUE(network::pinRemoteDtlsFingerprint(guestCfg, realFp));

        auto guestPcRes = network::PeerConnection::create(guestCfg);
        ASSERT_TRUE(guestPcRes.has_value());
        auto& guestPc = *guestPcRes;

        auto st = guestPc->setRemoteDescription(mitmOffer);
        ASSERT_FALSE(st.has_value()) << "Trial " << trial << " MUST fail closed on SDP MitM";
        EXPECT_EQ(st.error().code, core::ErrorCode::AuthFailed);
        EXPECT_FALSE(guestPc->stats().fingerprintVerified);

        guestPc->close();
        hostPc->close();
    }

    // Trials 3 & 4: Rogue MitM attacker generates its own valid PeerConnection + cert while
    // victim Guest pins the legitimate Host's persistent DTLS fingerprint
    for (int trial = 0; trial < 2; ++trial) {
        auto rogueAttackerId = DeviceIdentity::generateEphemeral();
        ASSERT_TRUE(rogueAttackerId.has_value());

        network::PeerConnectionConfig attackerCfg{};
        attackerCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        network::applyDeviceIdentity(attackerCfg, *rogueAttackerId);
        auto attackerPcRes = network::PeerConnection::create(attackerCfg);
        ASSERT_TRUE(attackerPcRes.has_value());
        auto& attackerPc = *attackerPcRes;

        network::DataChannelConfig dcCfg{};
        dcCfg.label = "control";
        ASSERT_TRUE(attackerPc->createDataChannel(dcCfg).has_value());
        auto rogueOffer = network::gatherLanDirectOffer(*attackerPc, 400U);
        ASSERT_TRUE(rogueOffer.has_value());

        network::PeerConnectionConfig guestCfg{};
        guestCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        network::applyDeviceIdentity(guestCfg, *guestId);
        // Victim pins legitimate Host fingerprint (NOT attacker!)
        ASSERT_TRUE(network::pinRemoteDtlsFingerprint(guestCfg, hostId->dtlsFingerprintSha256()));

        auto guestPcRes = network::PeerConnection::create(guestCfg);
        ASSERT_TRUE(guestPcRes.has_value());
        auto& guestPc = *guestPcRes;

        auto st = guestPc->setRemoteDescription(rogueOffer->description);
        ASSERT_FALSE(st.has_value())
            << "Rogue MitM trial " << trial << " MUST fail closed with AuthFailed";
        EXPECT_EQ(st.error().code, core::ErrorCode::AuthFailed);
        EXPECT_FALSE(guestPc->stats().dtlsEncrypted);

        guestPc->close();
        attackerPc->close();
    }

    // Trial 5: MitM substitutes rogue TLS 1.3 cert on LAN signaling server while Guest pins Host
    {
        auto rogueId = DeviceIdentity::generateEphemeral();
        ASSERT_TRUE(rogueId.has_value());

        network::LanDirectSignalingServer rogueServer;
        network::LanSignalingServerConfig srvCfg{};
        network::applyDeviceIdentity(srvCfg, *rogueId);
        srvCfg.bindAddress = "127.0.0.1";
        srvCfg.listenPort = 0U;

        std::atomic<std::uint32_t> leakedOffers{0U};
        ASSERT_TRUE(rogueServer
                        .start(srvCfg,
                               [&](const network::LanSignalingOffer&) {
                                   leakedOffers.fetch_add(1U, std::memory_order_relaxed);
                                   return network::LanSignalingAnswer{};
                               })
                        .has_value());

        network::LanSignalingClientConfig cliCfg{};
        cliCfg.hostAddress = "127.0.0.1";
        cliCfg.hostPort = rogueServer.listeningPort();
        cliCfg.expectedHostTlsFingerprintSha256 = hostId->dtlsFingerprintSha256();

        network::LanSignalingOffer offer{};
        offer.guestDeviceId = guestId->deviceId();
        auto res = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offer);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, core::ErrorCode::AuthFailed);
        EXPECT_EQ(leakedOffers.load(std::memory_order_relaxed), 0U);

        rogueServer.stop();
    }
}

} // namespace
} // namespace remoteplay::security
