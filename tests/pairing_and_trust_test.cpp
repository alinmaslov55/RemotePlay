#include "remoteplay/core/Clock.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/PairingHandshake.hpp"
#include "remoteplay/security/SecureKeystore.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <thread>
#include <vector>

namespace remoteplay::security {
namespace {

using namespace std::chrono_literals;

class ScopedTempDir final {
public:
    explicit ScopedTempDir(std::string_view tag) {
        path_ = std::filesystem::temp_directory_path() /
                ("rp_sec002_" + std::string(tag) + "_" + std::to_string(core::nowNs()));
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

// Lightweight synthetic pipeline components for E2E pairing/trust/revocation session tests
[[nodiscard]] media::EncoderCapabilities makeHostCaps() noexcept {
    media::EncoderCapabilities caps{};
    caps.hevc = media::CodecCapabilities{
        .supported = true,
        .supports444 = true,
        .supports10Bit = true,
        .supportsBitExactLossless = true,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 4096U,
        .maxHeight = 2160U,
        .maxFps = 120U,
    };
    caps.syncAggregatesFromCodecs();
    return caps;
}

[[nodiscard]] media::DecoderCapabilities makeGuestCaps() noexcept {
    media::DecoderCapabilities caps{};
    caps.isHardwareAccelerated = true;
    caps.supportsHevc = true;
    caps.supports444 = true;
    caps.supportsHevc_444 = true;
    caps.supports10Bit = true;
    caps.supportsBitExactLossless = true;
    caps.maxWidth = 4096U;
    caps.maxHeight = 2160U;
    return caps;
}

class MockCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        return {};
    }
    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        std::this_thread::sleep_for(5ms);
        core::GpuVideoFrame f{};
        f.frameIndex = ++idx_;
        f.captureTimestampUs = core::nowUs();
        f.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        return std::optional<core::GpuVideoFrame>(f);
    }
    void releaseFrame() noexcept override {}
    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {}

private:
    std::atomic<std::uint64_t> idx_{0U};
};

class MockCsc final : public media::IGpuColorProcessor {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::ColorProcessConfig&) override {
        return {};
    }
    core::Result<media::ProcessedGpuFrame> process(const core::GpuVideoFrame& in) override {
        media::ProcessedGpuFrame out{};
        out.frame = in;
        out.bypassedShader = true;
        return out;
    }
    core::Status reconfigure(const media::ColorProcessConfig&) override {
        return {};
    }
    double lastGpuExecutionTimeUs() const noexcept override {
        return 0.0;
    }
    void shutdown() noexcept override {}
};

class MockEncoder final : public media::IVideoEncoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const core::VideoProfile& profile) override {
        profile_ = profile;
        buf_.assign(1024U, std::byte{0x42});
        return {};
    }
    media::EncoderCapabilities capabilities() const noexcept override {
        return makeHostCaps();
    }
    core::Status encode(const core::GpuVideoFrame& frame, const media::EncodeHints&,
                        media::EncodedPacketCallback onPacket) override {
        core::EncodedVideoPacket pkt{};
        pkt.payload = buf_;
        pkt.codec = profile_.codec;
        pkt.colorSpace = profile_.colorSpace;
        pkt.frameIndex = frame.frameIndex;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.isIdr = true;
        onPacket(pkt);
        return {};
    }
    core::Status reconfigure(const core::VideoProfile& p) override {
        profile_ = p;
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}

private:
    core::VideoProfile profile_{};
    std::vector<std::byte> buf_{};
};

class MockDecoder final : public media::IVideoDecoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo&) override {
        return {};
    }
    media::DecoderCapabilities capabilities() const noexcept override {
        return makeGuestCaps();
    }
    core::Status decode(const core::EncodedVideoPacket& pkt,
                        media::DecodedFrameCallback onDecoded) override {
        core::GpuVideoFrame f{};
        f.frameIndex = pkt.frameIndex;
        f.captureTimestampUs = pkt.captureTimestampUs;
        onDecoded(f);
        return {};
    }
    void reset() noexcept override {}
    void shutdown() noexcept override {}
};

class MockRenderer final : public media::IVideoRenderer {
public:
    explicit MockRenderer(std::shared_ptr<std::atomic<std::uint64_t>> counter)
        : counter_(std::move(counter)) {}
    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }
    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }
    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        if (counter_) {
            counter_->fetch_add(1U, std::memory_order_relaxed);
        }
        return {};
    }
    void updateCursor(const core::CursorMetadata&) noexcept override {}
    void shutdown() noexcept override {}

private:
    std::shared_ptr<std::atomic<std::uint64_t>> counter_;
};

class CountingInputInjector final : public input::IInputInjector {
public:
    explicit CountingInputInjector(std::shared_ptr<std::atomic<std::uint32_t>> releases)
        : releases_(std::move(releases)) {}
    core::Status keyDown(std::uint16_t, bool) override {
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
    core::Status mouseButton(input::MouseButton, bool) override {
        return {};
    }
    core::Status mouseWheel(std::int16_t, std::int16_t) override {
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        if (releases_) {
            releases_->fetch_add(1U, std::memory_order_relaxed);
        }
    }

private:
    std::shared_ptr<std::atomic<std::uint32_t>> releases_;
};

// ---------------------------------------------------------------------------
// Test 1: Unambiguous Alphabet, Expiry, Single-Use & Brute-Force Lockout
// ---------------------------------------------------------------------------
TEST(PairingAndTrustTest, PairingCode_UnambiguousAlphabet_Expiry_SingleUse_And_BruteForceLockout) {
    PairingCodeManager mgr;
    const std::regex codeRe("^[2-9A-HJKMNP-Z]{4}-[2-9A-HJKMNP-Z]{4}$");

    // 1. Verify 200 generated codes never contain 0, O, 1, I, L
    for (int i = 0; i < 200; ++i) {
        auto info = mgr.generateCode(300U, 5U, 1'000'000LL);
        ASSERT_TRUE(info.has_value());
        EXPECT_TRUE(std::regex_match(info->code, codeRe)) << "bad code=" << info->code;
        EXPECT_EQ(info->code.find_first_of("0O1IL"), std::string::npos);
    }

    // 2. Expiry enforcement (5-minute TTL)
    auto expCode = mgr.generateCode(300U, 5U, 10'000'000LL);
    ASSERT_TRUE(expCode.has_value());
    EXPECT_TRUE(mgr.activeCodeInfo(10'000'000LL + 299'000'000LL).has_value());
    EXPECT_FALSE(mgr.activeCodeInfo(10'000'000LL + 300'000'000LL).has_value());
    auto expiredStatus =
        mgr.verifyAndConsume([&](std::string_view active) { return active == expCode->code; },
                             10'000'000LL + 300'000'000LL);
    ASSERT_FALSE(expiredStatus.has_value());
    EXPECT_EQ(expiredStatus.error().code, core::ErrorCode::PairingExpired);

    // 3. Strict single-use consumption (second attempt MUST fail unconditionally)
    auto singleCode = mgr.generateCode(300U, 5U, 20'000'000LL);
    ASSERT_TRUE(singleCode.has_value());
    ASSERT_TRUE(
        mgr.verifyAndConsume([&](std::string_view active) { return active == singleCode->code; },
                             21'000'000LL)
            .has_value());
    auto replayStatus = mgr.verifyAndConsume(
        [&](std::string_view active) { return active == singleCode->code; }, 22'000'000LL);
    ASSERT_FALSE(replayStatus.has_value());
    EXPECT_EQ(replayStatus.error().code, core::ErrorCode::PairingExpired);

    // 4. Brute-force lockout (5 failures wipe the code immediately)
    auto lockCode = mgr.generateCode(300U, 5U, 30'000'000LL);
    ASSERT_TRUE(lockCode.has_value());
    for (int attempt = 0; attempt < 5; ++attempt) {
        auto bad = mgr.verifyAndConsume([](std::string_view) { return false; }, 31'000'000LL);
        ASSERT_FALSE(bad.has_value());
        EXPECT_EQ(bad.error().code, core::ErrorCode::AuthFailed);
    }
    // 6th attempt even with the real code MUST fail because code was wiped!
    auto postLock = mgr.verifyAndConsume(
        [&](std::string_view active) { return active == lockCode->code; }, 32'000'000LL);
    ASSERT_FALSE(postLock.has_value());
    EXPECT_EQ(postLock.error().code, core::ErrorCode::PairingExpired);

    // 5. Manual regeneration invalidates old code immediately
    auto oldCode = mgr.generateCode(300U, 5U, 40'000'000LL);
    auto newCode = mgr.generateCode(300U, 5U, 41'000'000LL);
    ASSERT_TRUE(oldCode.has_value());
    ASSERT_TRUE(newCode.has_value());
    EXPECT_FALSE(
        mgr.verifyAndConsume([&](std::string_view active) { return active == oldCode->code; },
                             42'000'000LL)
            .has_value());
    EXPECT_TRUE(
        mgr.verifyAndConsume([&](std::string_view active) { return active == newCode->code; },
                             43'000'000LL)
            .has_value());
}

// ---------------------------------------------------------------------------
// Test 2: Authenticated Key Exchange & Compromised Signaling MitM Rejection
// ---------------------------------------------------------------------------
TEST(PairingAndTrustTest,
     PairingHandshake_AuthenticatedKeyExchange_And_MitmSignalingTamperRejection) {
    auto hostId = DeviceIdentity::generateEphemeral();
    auto guestId = DeviceIdentity::generateEphemeral();
    auto mitmId = DeviceIdentity::generateEphemeral();
    ASSERT_TRUE(hostId.has_value());
    ASSERT_TRUE(guestId.has_value());
    ASSERT_TRUE(mitmId.has_value());

    PairingCodeManager codeMgr;
    auto codeInfo = codeMgr.generateCode(300U, 5U, 100'000'000LL);
    ASSERT_TRUE(codeInfo.has_value());

    // 1. Happy path (even with lowercase / whitespace user input normalization!)
    std::string messyInput = codeInfo->code;
    for (char& c : messyInput) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    auto guestState = PairingHandshake::beginGuestPairing(*guestId, "Guest-PC", " " + messyInput);
    ASSERT_TRUE(guestState.has_value()) << guestState.error().message;

    // Compromised signaling server tampering with Guest DTLS fingerprint in transit -> rejected!
    {
        PairInitMessage tampered = guestState->initMessage;
        tampered.guestIdentity.dtlsFingerprintSha256[0] =
            (tampered.guestIdentity.dtlsFingerprintSha256[0] == '0') ? 'F' : '0';
        auto out = PairingHandshake::processHostPairing(*hostId, "Host-PC", codeMgr, tampered,
                                                        101'000'000LL);
        EXPECT_FALSE(out.response.accepted);
        EXPECT_EQ(out.response.errorCode, core::ErrorCode::AuthFailed);
        // Active code must still remain valid because signature/binding failed before code consume
        EXPECT_TRUE(codeMgr.activeCodeInfo(101'000'000LL).has_value());
    }

    // Legitimate PairInit succeeds and atomically consumes single-use code
    auto hostOutcome = PairingHandshake::processHostPairing(*hostId, "Host-PC", codeMgr,
                                                            guestState->initMessage, 102'000'000LL);
    ASSERT_TRUE(hostOutcome.response.accepted) << hostOutcome.response.rejectReason;
    ASSERT_TRUE(hostOutcome.pairedGuest.has_value());
    EXPECT_EQ(hostOutcome.pairedGuest->deviceId, guestId->deviceId());

    // Replaying exact same PairInit after consumption MUST fail with PairingExpired!
    auto replayOutcome = PairingHandshake::processHostPairing(
        *hostId, "Host-PC", codeMgr, guestState->initMessage, 103'000'000LL);
    EXPECT_FALSE(replayOutcome.response.accepted);
    EXPECT_EQ(replayOutcome.response.errorCode, core::ErrorCode::PairingExpired);

    // Compromised signaling server tampering with Host's X25519 key or MAC -> Guest rejects!
    {
        auto guestStateCopy =
            PairingHandshake::beginGuestPairing(*guestId, "Guest-PC", codeInfo->code);
        ASSERT_TRUE(guestStateCopy.has_value());
        PairResponseMessage tamperedResp = hostOutcome.response;
        tamperedResp.hostConfirmationMac[0] ^= 0xFFU;
        auto badComplete = PairingHandshake::completeGuestPairing(*guestStateCopy, tamperedResp);
        EXPECT_FALSE(badComplete.has_value());
        EXPECT_EQ(badComplete.error().code, core::ErrorCode::AuthFailed);
    }

    // Legitimate Guest completion verifies Host Ed25519 identity + X25519+code MAC cleanly
    auto verifiedHost = PairingHandshake::completeGuestPairing(*guestState, hostOutcome.response);
    ASSERT_TRUE(verifiedHost.has_value()) << verifiedHost.error().message;
    EXPECT_EQ(verifiedHost->deviceId, hostId->deviceId());
    EXPECT_EQ(verifiedHost->dtlsFingerprintSha256, hostId->dtlsFingerprintSha256());
}

// ---------------------------------------------------------------------------
// Test 3: DPAPI-Persisted TrustedDeviceStore & Reconnect Proof Replay Defense
// ---------------------------------------------------------------------------
TEST(PairingAndTrustTest,
     TrustedDeviceStore_DpapiPersistence_ReconnectProofVerification_And_ReplayGuard) {
    ScopedTempDir tmp("trust_store");
    auto ks = createPlatformKeystore(tmp.path());
    ASSERT_NE(ks, nullptr);

    auto hostId = DeviceIdentity::generateEphemeral();
    auto guestId = DeviceIdentity::generateEphemeral();
    ASSERT_TRUE(hostId.has_value());
    ASSERT_TRUE(guestId.has_value());

    {
        TrustedDeviceStore store;
        ASSERT_TRUE(store.load(*ks).has_value());
        TrustedDeviceRecord rec{};
        rec.deviceId = guestId->deviceId();
        rec.deviceName = "Laptop-Guest";
        rec.dtlsFingerprintSha256 = guestId->dtlsFingerprintSha256();
        rec.visualFingerprint = guestId->visualFingerprint();
        ASSERT_TRUE(store.addOrUpdate(rec).has_value());
        EXPECT_TRUE(store.isTrusted(guestId->deviceId()));
    }

    // Reload from encrypted DPAPI vault
    TrustedDeviceStore reloaded;
    ASSERT_TRUE(reloaded.load(*ks).has_value());
    ASSERT_TRUE(reloaded.isTrusted(guestId->deviceId()));
    auto found = reloaded.find(guestId->deviceId());
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->deviceName, "Laptop-Guest");

    // Valid timestamped TrustedReconnectProof succeeds once
    constexpr std::int64_t kNow = 1'750'000'000LL;
    auto proof = PairingHandshake::createTrustedReconnectProof(*guestId, hostId->deviceId(), kNow);
    ASSERT_TRUE(proof.has_value());
    ASSERT_TRUE(reloaded.verifyReconnectRequest(*proof, hostId->deviceId(), kNow).has_value());

    // Exact replay of same nonce MUST be rejected!
    auto replay = reloaded.verifyReconnectRequest(*proof, hostId->deviceId(), kNow);
    ASSERT_FALSE(replay.has_value());
    EXPECT_EQ(replay.error().code, core::ErrorCode::AuthFailed);

    // Stale timestamp (> 60 s skew) MUST be rejected!
    auto staleProof =
        PairingHandshake::createTrustedReconnectProof(*guestId, hostId->deviceId(), kNow - 120LL);
    ASSERT_TRUE(staleProof.has_value());
    auto staleRes = reloaded.verifyReconnectRequest(*staleProof, hostId->deviceId(), kNow);
    ASSERT_FALSE(staleRes.has_value());
    EXPECT_EQ(staleRes.error().code, core::ErrorCode::AuthFailed);
}

// ---------------------------------------------------------------------------
// Test 4: E2E LAN Pairing Code Flow -> Single-Use Enforcement -> One-Click Reconnect
// ---------------------------------------------------------------------------
TEST(PairingAndTrustTest, EndToEnd_LanPairingCodeFlow_Then_OneClickTrustedReconnect) {
    ScopedTempDir tmp("e2e_pair");
    auto hostKs = createPlatformKeystore(tmp.path() / "host");
    auto guestKs = createPlatformKeystore(tmp.path() / "guest");

    auto hostIdRes = DeviceIdentity::loadOrCreate(*hostKs);
    auto guestIdRes = DeviceIdentity::loadOrCreate(*guestKs);
    ASSERT_TRUE(hostIdRes.has_value());
    ASSERT_TRUE(guestIdRes.has_value());

    auto hostId = std::make_shared<DeviceIdentity>(std::move(*hostIdRes));
    auto guestId = std::make_shared<DeviceIdentity>(std::move(*guestIdRes));
    auto codeMgr = std::make_shared<PairingCodeManager>();
    auto trustStore = std::make_shared<TrustedDeviceStore>();
    ASSERT_TRUE(trustStore->load(*hostKs).has_value());

    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    disp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    host::HostSession hostSession;
    host::HostSessionConfig hostCfg{};
    hostCfg.hostDeviceName = "Paired-Host";
    hostCfg.bindAddress = "127.0.0.1";
    hostCfg.enableLanDiscovery = false;
    hostCfg.requireTrustedOrPairing = true;
    hostCfg.enablePacketPacing = false;
    hostCfg.enableHeartbeatMonitor = false;

    host::HostSessionDependencies hostDeps{};
    hostDeps.displayOverride = disp;
    hostDeps.encoderCapabilitiesOverride = makeHostCaps();
    hostDeps.videoCapture = std::make_unique<MockCapture>();
    hostDeps.colorProcessor = std::make_unique<MockCsc>();
    hostDeps.videoEncoder = std::make_unique<MockEncoder>();
    hostDeps.hostIdentity = hostId;
    hostDeps.pairingCodeManager = codeMgr;
    hostDeps.trustedDeviceStore = trustStore;

    ASSERT_TRUE(hostSession.start(hostCfg, std::move(hostDeps)).has_value());

    // 1. Unpaired Guest attempting direct connect MUST be blocked (PermissionDenied)
    {
        guest::GuestSession unpairedGuest;
        guest::GuestSessionConfig gCfg{};
        gCfg.enableHeartbeatMonitor = false;
        guest::GuestSessionDependencies gDeps{};
        gDeps.displayOverride = disp;
        gDeps.decoderCapabilitiesOverride = makeGuestCaps();
        gDeps.videoDecoder = std::make_unique<MockDecoder>();
        gDeps.guestIdentity = guestId;

        auto st = unpairedGuest.connectDirect(gCfg, "127.0.0.1", hostSession.signalingPort(),
                                              hostId->dtlsFingerprintSha256(), std::move(gDeps),
                                              hostId->deviceId());
        ASSERT_FALSE(st.has_value());
        EXPECT_EQ(st.error().code, core::ErrorCode::PermissionDenied);
        unpairedGuest.stop();
    }

    // 2. Host generates single-use pairing code -> Guest pairs over TLS 1.3 LAN!
    auto codeInfo = codeMgr->generateCode();
    ASSERT_TRUE(codeInfo.has_value());

    auto pairedHost = guest::GuestSession::pairDirect("127.0.0.1", hostSession.signalingPort(),
                                                      hostId->dtlsFingerprintSha256(),
                                                      codeInfo->code, *guestId, "Guest-Laptop");
    ASSERT_TRUE(pairedHost.has_value()) << pairedHost.error().message;
    EXPECT_EQ(pairedHost->deviceId, hostId->deviceId());
    EXPECT_TRUE(trustStore->isTrusted(guestId->deviceId()));

    // 3. Reusing the exact same single-use pairing code MUST fail unconditionally!
    auto secondPair = guest::GuestSession::pairDirect("127.0.0.1", hostSession.signalingPort(),
                                                      hostId->dtlsFingerprintSha256(),
                                                      codeInfo->code, *guestId, "Guest-Laptop");
    ASSERT_FALSE(secondPair.has_value());
    EXPECT_EQ(secondPair.error().code, core::ErrorCode::PairingExpired);

    // 4. One-click trusted reconnect (no pairing code!) streams live frames cleanly
    auto presented = std::make_shared<std::atomic<std::uint64_t>>(0U);
    guest::GuestSession trustedGuest;
    guest::GuestSessionConfig gCfg{};
    gCfg.enableHeartbeatMonitor = false;
    guest::GuestSessionDependencies gDeps{};
    gDeps.displayOverride = disp;
    gDeps.decoderCapabilitiesOverride = makeGuestCaps();
    gDeps.videoDecoder = std::make_unique<MockDecoder>();
    gDeps.videoRenderer = std::make_unique<MockRenderer>(presented);
    gDeps.guestIdentity = guestId;

    ASSERT_TRUE(trustedGuest
                    .connectDirect(gCfg, "127.0.0.1", hostSession.signalingPort(),
                                   pairedHost->dtlsFingerprintSha256, std::move(gDeps),
                                   pairedHost->deviceId)
                    .has_value());

    const auto deadline = std::chrono::steady_clock::now() + 2000ms;
    while (std::chrono::steady_clock::now() < deadline &&
           presented->load(std::memory_order_relaxed) < 5U) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_GE(presented->load(std::memory_order_relaxed), 5U);
    EXPECT_EQ(hostSession.state(), protocol::SessionState::Streaming);
    EXPECT_EQ(trustedGuest.state(), protocol::SessionState::Streaming);

    trustedGuest.stop();
    hostSession.stop();
}

// ---------------------------------------------------------------------------
// Test 5: Revoking Trusted Guest Immediately Drops Active Session & Blocks Reconnect
// ---------------------------------------------------------------------------
TEST(PairingAndTrustTest,
     RevokingTrustedGuest_ImmediatelyDropsActiveSession_And_BlocksReconnectUntilRePaired) {
    ScopedTempDir tmp("e2e_revoke");
    auto hostKs = createPlatformKeystore(tmp.path() / "host");
    auto guestKs = createPlatformKeystore(tmp.path() / "guest");

    auto hostId =
        std::make_shared<DeviceIdentity>(std::move(*DeviceIdentity::loadOrCreate(*hostKs)));
    auto guestId =
        std::make_shared<DeviceIdentity>(std::move(*DeviceIdentity::loadOrCreate(*guestKs)));
    auto codeMgr = std::make_shared<PairingCodeManager>();
    auto trustStore = std::make_shared<TrustedDeviceStore>();
    ASSERT_TRUE(trustStore->load(*hostKs).has_value());

    auto inputReleases = std::make_shared<std::atomic<std::uint32_t>>(0U);
    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    disp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    host::HostSession hostSession;
    host::HostSessionConfig hostCfg{};
    hostCfg.hostDeviceName = "RevokeTest-Host";
    hostCfg.bindAddress = "127.0.0.1";
    hostCfg.enableLanDiscovery = false;
    hostCfg.requireTrustedOrPairing = true;
    hostCfg.enablePacketPacing = false;
    hostCfg.enableHeartbeatMonitor = false;

    host::HostSessionDependencies hostDeps{};
    hostDeps.displayOverride = disp;
    hostDeps.encoderCapabilitiesOverride = makeHostCaps();
    hostDeps.videoCapture = std::make_unique<MockCapture>();
    hostDeps.colorProcessor = std::make_unique<MockCsc>();
    hostDeps.videoEncoder = std::make_unique<MockEncoder>();
    hostDeps.inputInjector = std::make_unique<CountingInputInjector>(inputReleases);
    hostDeps.hostIdentity = hostId;
    hostDeps.pairingCodeManager = codeMgr;
    hostDeps.trustedDeviceStore = trustStore;

    ASSERT_TRUE(hostSession.start(hostCfg, std::move(hostDeps)).has_value());

    // 1. Pair and enter live Streaming
    auto code1 = codeMgr->generateCode();
    ASSERT_TRUE(code1.has_value());
    auto paired1 = guest::GuestSession::pairDirect("127.0.0.1", hostSession.signalingPort(),
                                                   hostId->dtlsFingerprintSha256(), code1->code,
                                                   *guestId, "Revocable-Guest");
    ASSERT_TRUE(paired1.has_value());

    auto presented1 = std::make_shared<std::atomic<std::uint64_t>>(0U);
    guest::GuestSession activeGuest;
    guest::GuestSessionConfig gCfg{};
    gCfg.enableHeartbeatMonitor = false;
    guest::GuestSessionDependencies gDeps1{};
    gDeps1.displayOverride = disp;
    gDeps1.decoderCapabilitiesOverride = makeGuestCaps();
    gDeps1.videoDecoder = std::make_unique<MockDecoder>();
    gDeps1.videoRenderer = std::make_unique<MockRenderer>(presented1);
    gDeps1.guestIdentity = guestId;

    ASSERT_TRUE(activeGuest
                    .connectDirect(gCfg, "127.0.0.1", hostSession.signalingPort(),
                                   paired1->dtlsFingerprintSha256, std::move(gDeps1),
                                   paired1->deviceId)
                    .has_value());

    const auto streamDeadline = std::chrono::steady_clock::now() + 2000ms;
    while (std::chrono::steady_clock::now() < streamDeadline &&
           presented1->load(std::memory_order_relaxed) < 5U) {
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_EQ(hostSession.state(), protocol::SessionState::Streaming);
    ASSERT_EQ(activeGuest.state(), protocol::SessionState::Streaming);

    // 2. REVOKE trusted Guest while actively streaming!
    const std::int64_t tRevokeUs = core::nowUs();
    ASSERT_TRUE(trustStore->revoke(guestId->deviceId()).has_value());
    EXPECT_FALSE(trustStore->isTrusted(guestId->deviceId()));

    // Host must immediately release remote inputs, drop active session & return to listening;
    // Guest must immediately receive disconnect and leave Streaming!
    const auto dropDeadline = std::chrono::steady_clock::now() + 1000ms;
    while (std::chrono::steady_clock::now() < dropDeadline &&
           (hostSession.state() != protocol::SessionState::DiscoveringOrSignaling ||
            activeGuest.state() == protocol::SessionState::Streaming)) {
        std::this_thread::sleep_for(5ms);
    }
    const double dropMs = static_cast<double>(core::nowUs() - tRevokeUs) / 1000.0;
    std::cout << "[SEC-002 Instant Revocation] drop_active_session_ms=" << dropMs
              << ", input_releases=" << inputReleases->load(std::memory_order_relaxed) << "\n";

    EXPECT_EQ(hostSession.state(), protocol::SessionState::DiscoveringOrSignaling);
    EXPECT_NE(activeGuest.state(), protocol::SessionState::Streaming);
    EXPECT_GE(inputReleases->load(std::memory_order_relaxed), 1U);
    EXPECT_LT(dropMs, 500.0);
    activeGuest.stop();

    // 3. Revoked Guest attempting to reconnect MUST be blocked unconditionally!
    {
        guest::GuestSession blockedGuest;
        guest::GuestSessionDependencies gDepsBlocked{};
        gDepsBlocked.displayOverride = disp;
        gDepsBlocked.decoderCapabilitiesOverride = makeGuestCaps();
        gDepsBlocked.videoDecoder = std::make_unique<MockDecoder>();
        gDepsBlocked.guestIdentity = guestId;

        auto st = blockedGuest.connectDirect(gCfg, "127.0.0.1", hostSession.signalingPort(),
                                             paired1->dtlsFingerprintSha256,
                                             std::move(gDepsBlocked), paired1->deviceId);
        ASSERT_FALSE(st.has_value());
        EXPECT_EQ(st.error().code, core::ErrorCode::PermissionDenied);
        blockedGuest.stop();
    }

    // 4. Re-pairing with a fresh code restores full trusted reconnect & live streaming!
    auto code2 = codeMgr->generateCode();
    ASSERT_TRUE(code2.has_value());
    auto paired2 = guest::GuestSession::pairDirect("127.0.0.1", hostSession.signalingPort(),
                                                   hostId->dtlsFingerprintSha256(), code2->code,
                                                   *guestId, "Revocable-Guest");
    ASSERT_TRUE(paired2.has_value()) << paired2.error().message;

    auto presented2 = std::make_shared<std::atomic<std::uint64_t>>(0U);
    guest::GuestSession rePairedGuest;
    guest::GuestSessionDependencies gDeps2{};
    gDeps2.displayOverride = disp;
    gDeps2.decoderCapabilitiesOverride = makeGuestCaps();
    gDeps2.videoDecoder = std::make_unique<MockDecoder>();
    gDeps2.videoRenderer = std::make_unique<MockRenderer>(presented2);
    gDeps2.guestIdentity = guestId;

    ASSERT_TRUE(rePairedGuest
                    .connectDirect(gCfg, "127.0.0.1", hostSession.signalingPort(),
                                   paired2->dtlsFingerprintSha256, std::move(gDeps2),
                                   paired2->deviceId)
                    .has_value());

    const auto reconnectDeadline = std::chrono::steady_clock::now() + 2000ms;
    while (std::chrono::steady_clock::now() < reconnectDeadline &&
           presented2->load(std::memory_order_relaxed) < 4U) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_GE(presented2->load(std::memory_order_relaxed), 4U);

    rePairedGuest.stop();
    hostSession.stop();
    EXPECT_EQ(hostSession.activeThreadCount(), 0U);
    EXPECT_EQ(hostSession.activeResourceCount(), 0U);
}

} // namespace
} // namespace remoteplay::security
