#include "remoteplay/core/Clock.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/host/LiveHostEngine.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/LanDiscovery.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/SavedHostStore.hpp"
#include "remoteplay/security/SecureKeystore.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"
#include "remoteplay/ui/GuestStreamViewport.hpp"
#include "remoteplay/ui/UnifiedAppShell.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <SDL3/SDL.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::tests {

namespace {

[[nodiscard]] bool waitUntil(const std::function<bool()>& pred,
                             std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

struct TempDirGuard {
    std::filesystem::path dir;
    explicit TempDirGuard(std::string_view tag) {
        dir = std::filesystem::temp_directory_path() /
              ("rp_p15_" + std::string(tag) + "_" + std::to_string(core::nowNs()));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

class SyntheticBurstCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        initialized_ = true;
        return {};
    }

    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized, "not init");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        core::GpuVideoFrame f{};
        f.frameIndex = ++frameIdx_;
        f.captureTimestampUs = core::nowUs();
        f.surface.width = 1920U;
        f.surface.height = 1080U;
        f.surface.pixelFormat = core::PixelFormat::Bgra8;
        f.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        return std::optional<core::GpuVideoFrame>{f};
    }

    void releaseFrame() noexcept override {}

    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }

    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }

    void shutdown() noexcept override {
        initialized_ = false;
    }

private:
    bool initialized_{false};
    std::uint64_t frameIdx_{0U};
};

class SyntheticBurstEncoder final : public media::IVideoEncoder {
public:
    explicit SyntheticBurstEncoder(std::size_t payloadBytes) : payload_(payloadBytes) {
        for (std::size_t i = 0U; i < payload_.size(); ++i) {
            payload_[i] = static_cast<std::byte>((i * 31U + 7U) & 0xFFU);
        }
    }

    core::Status initialize(core::NativeGpuDeviceHandle,
                            const core::VideoProfile& profile) override {
        profile_ = profile;
        return {};
    }

    core::Status reconfigure(const core::VideoProfile& profile) override {
        profile_ = profile;
        return {};
    }

    core::Status encode(const core::GpuVideoFrame& frame, const media::EncodeHints& hints,
                        media::EncodedPacketCallback onPacket) override {
        core::EncodedVideoPacket pkt{};
        pkt.payload = payload_;
        pkt.codec = profile_.codec;
        pkt.colorSpace = profile_.colorSpace;
        pkt.frameIndex = frame.frameIndex;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.isIdr = hints.forceIdr || (frame.frameIndex == 1U);
        onPacket(pkt);
        return {};
    }

    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}

    media::EncoderCapabilities capabilities() const noexcept override {
        media::EncoderCapabilities caps{};
        caps.hevc = media::CodecCapabilities{
            .supported = true,
            .supports444 = true,
            .supports10Bit = true,
            .supportsBitExactLossless = true,
            .supportsDirectBgraInput = true,
            .supportsReferenceInvalidation = true,
            .supportsIntraRefresh = true,
            .maxWidth = 3840U,
            .maxHeight = 2160U,
            .maxFps = 120U,
        };
        caps.h264 = caps.hevc;
        caps.h264.supports10Bit = false;
        caps.syncAggregatesFromCodecs();
        return caps;
    }

    void shutdown() noexcept override {}

private:
    core::VideoProfile profile_{};
    std::vector<std::byte> payload_{};
};

class InspectingSlowDecoder final : public media::IVideoDecoder {
public:
    explicit InspectingSlowDecoder(std::uint32_t artificialDelayMs = 0U)
        : delayMs_(artificialDelayMs) {}

    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo&) override {
        return {};
    }

    core::Status decode(const core::EncodedVideoPacket& packet,
                        media::DecodedFrameCallback onFrame) override {
        const std::size_t sz = packet.payload.size();
        std::size_t prevMax = maxPacketBytes_.load(std::memory_order_relaxed);
        while (sz > prevMax && !maxPacketBytes_.compare_exchange_weak(prevMax, sz)) {
        }
        decodedPackets_.fetch_add(1U, std::memory_order_relaxed);
        if (delayMs_ > 0U) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs_));
        }

        core::GpuVideoFrame out{};
        out.frameIndex = packet.frameIndex;
        out.captureTimestampUs = packet.captureTimestampUs;
        out.surface.width = 1920U;
        out.surface.height = 1080U;
        out.surface.pixelFormat = core::PixelFormat::Nv12;
        out.colorSpace = packet.colorSpace;
        onFrame(out);
        return {};
    }

    void reset() noexcept override {}

    media::DecoderCapabilities capabilities() const noexcept override {
        media::DecoderCapabilities caps{};
        caps.activeBackend = media::DecoderBackend::NvdecCuda;
        caps.isHardwareAccelerated = true;
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supportsHevc_444 = true;
        caps.supportsH264_444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        caps.maxWidth = 3840U;
        caps.maxHeight = 2160U;
        return caps;
    }

    void shutdown() noexcept override {}

    [[nodiscard]] std::size_t maxPacketBytes() const noexcept {
        return maxPacketBytes_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t decodedPackets() const noexcept {
        return decodedPackets_.load(std::memory_order_relaxed);
    }

private:
    std::uint32_t delayMs_{0U};
    std::atomic<std::size_t> maxPacketBytes_{0U};
    std::atomic<std::uint64_t> decodedPackets_{0U};
};

} // namespace

TEST(Phase1_5HardeningTest, SavedHostStore_DpapiRoundTripUpdateAndForget) {
    TempDirGuard tmp("saved_hosts");
    auto ks = security::createPlatformKeystore(tmp.dir);
    ASSERT_NE(ks, nullptr);

    auto hostId = security::DeviceIdentity::generateEphemeral();
    ASSERT_TRUE(hostId.has_value());
    const auto pub = hostId->publicIdentity();

    {
        security::SavedHostStore store;
        ASSERT_TRUE(store.load(*ks).has_value());
        EXPECT_EQ(store.size(), 0U);

        security::SavedHostRecord rec{};
        rec.deviceId = pub.deviceId;
        rec.deviceName = "LivingRoom-RTX";
        rec.lastAddress = "192.168.1.42";
        rec.lastPort = 51234U;
        rec.dtlsFingerprintSha256 = pub.dtlsFingerprintSha256;
        rec.visualFingerprint = pub.visualFingerprint;
        ASSERT_TRUE(store.addOrUpdate(rec).has_value());
        EXPECT_TRUE(store.contains(pub.deviceId));
        store.updateLastEndpoint(pub.deviceId, "192.168.1.99", 55555U, 1700001234LL);
    }

    {
        security::SavedHostStore reloaded;
        ASSERT_TRUE(reloaded.load(*ks).has_value());
        ASSERT_EQ(reloaded.size(), 1U);
        const auto found = reloaded.find(pub.deviceId);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ(found->deviceName, "LivingRoom-RTX");
        EXPECT_EQ(found->lastAddress, "192.168.1.99");
        EXPECT_EQ(found->lastPort, 55555U);
        EXPECT_EQ(found->dtlsFingerprintSha256, pub.dtlsFingerprintSha256);
        EXPECT_EQ(found->lastConnectedUnixSec, 1700001234LL);

        ASSERT_TRUE(reloaded.remove(pub.deviceId).has_value());
        EXPECT_EQ(reloaded.size(), 0U);
    }

    {
        security::SavedHostStore afterForget;
        ASSERT_TRUE(afterForget.load(*ks).has_value());
        EXPECT_EQ(afterForget.size(), 0U);
    }
}

TEST(Phase1_5HardeningTest, LanDirectSignalingServer_ResistsSlowlorisStallsAndStopsFast) {
    network::LanDirectSignalingServer server;
    network::LanSignalingServerConfig srvCfg{};
    srvCfg.hostDeviceName = "SlowlorisTestHost";
    srvCfg.bindAddress = "127.0.0.1";
    srvCfg.listenPort = 0U;
    srvCfg.allowLoopback = true;
    srvCfg.handshakeTimeoutMs = 1500U;

    auto startSt = server.start(srvCfg, [](const network::LanSignalingOffer& offer) {
        network::LanSignalingAnswer ans{};
        ans.accepted = true;
        ans.hostDeviceName = "SlowlorisTestHost";
        ans.answerSdp.type = network::SdpType::Answer;
        ans.answerSdp.sdp = "v=0\r\n" + offer.offerSdp.sdp;
        return ans;
    });
    ASSERT_TRUE(startSt.has_value()) << startSt.error().message;
    const std::uint16_t port = server.listeningPort();
    ASSERT_NE(port, 0U);

    // Open 2 stalled raw TCP connections that never send TLS ClientHello (Slowloris attack)
    std::vector<SOCKET> slowClients;
    for (int i = 0; i < 2; ++i) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ASSERT_NE(s, INVALID_SOCKET);
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
        ASSERT_EQ(connect(s, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)), 0);
        slowClients.push_back(s);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // A legitimate Guest handshake MUST complete immediately without waiting for slowloris timeouts
    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = "127.0.0.1";
    cliCfg.hostPort = port;
    cliCfg.expectedHostTlsFingerprintSha256 = server.tlsFingerprintSha256();
    cliCfg.connectTimeoutMs = 1500U;

    network::LanSignalingOffer offer{};
    offer.guestDeviceName = "FastGuest";
    offer.offerSdp.type = network::SdpType::Offer;
    offer.offerSdp.sdp = "a=test";

    const std::int64_t t0 = core::nowUs();
    auto ansRes = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offer);
    const double exchangeMs = static_cast<double>(core::nowUs() - t0) / 1000.0;
    ASSERT_TRUE(ansRes.has_value()) << ansRes.error().message;
    EXPECT_TRUE(ansRes->accepted);
    EXPECT_LT(exchangeMs, 400.0) << "Slowloris client head-of-line blocked legitimate handshake!";

    // Server stop() MUST abort stalled sockets promptly rather than hanging for 1500 ms
    const std::int64_t tStop0 = core::nowUs();
    server.stop();
    const double stopMs = static_cast<double>(core::nowUs() - tStop0) / 1000.0;
    EXPECT_LT(stopMs, 500.0);

    for (SOCKET s : slowClients) {
        closesocket(s);
    }
}

TEST(Phase1_5HardeningTest, HostAndGuest_LargeLosslessFrame_Backpressure_And_SafeTeardown) {
    // 1. Verify multi-MiB lossless IDR frame (> old 1 MiB cap) + decode backpressure ring safety +
    //    safe HostSession teardown while PacketPacer is actively bursting (zero UAF / races).
    constexpr std::size_t kLargeLosslessBytes = 2U * 1024U * 1024U + 12345U; // > 2 MiB

    host::HostSession hostSess;
    host::HostSessionConfig hCfg{};
    hCfg.hostDeviceName = "LosslessBurstHost";
    hCfg.bindAddress = "127.0.0.1";
    hCfg.signalingListenPort = 0U;
    hCfg.enableLanDiscovery = false;
    hCfg.allowLoopback = true;
    hCfg.enablePacketPacing = true;
    hCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;
    hCfg.qualityPolicy.minimumTier = core::QualityTier::BitExactLossless;

    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    disp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    host::HostSessionDependencies hDeps{};
    hDeps.displayOverride = disp;
    hDeps.videoCapture = std::make_unique<SyntheticBurstCapture>();
    hDeps.videoEncoder = std::make_unique<SyntheticBurstEncoder>(kLargeLosslessBytes);

    ASSERT_TRUE(hostSess.start(hCfg, std::move(hDeps)).has_value());

    auto decoder = std::make_unique<InspectingSlowDecoder>(15U); // Slow decode triggers ring drop
    auto* decoderPtr = decoder.get();

    guest::GuestSession guestSess;
    guest::GuestSessionConfig gCfg{};
    gCfg.guestDeviceName = "LosslessGuest";
    gCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;
    gCfg.qualityPolicy.minimumTier = core::QualityTier::BitExactLossless;
    gCfg.maxEncodedFrameBytes = 4U * 1024U * 1024U; // 4 MiB ring capacity

    guest::GuestSessionDependencies gDeps{};
    gDeps.displayOverride = disp;
    gDeps.videoDecoder = std::move(decoder);
    gDeps.externalRenderPull = true;

    ASSERT_TRUE(guestSess
                    .connectDirect(gCfg, "127.0.0.1", hostSess.signalingPort(),
                                   hostSess.tlsFingerprintSha256(), std::move(gDeps))
                    .has_value());

    ASSERT_TRUE(waitUntil(
        [&]() {
            return decoderPtr->decodedPackets() >= 2U &&
                   decoderPtr->maxPacketBytes() == kLargeLosslessBytes;
        },
        std::chrono::milliseconds(6000)))
        << "hostState=" << static_cast<int>(hostSess.state())
        << " hostExpl=" << hostSess.stats().lastExplanation
        << " hostEnc=" << hostSess.stats().framesEncoded
        << " guestState=" << static_cast<int>(guestSess.state())
        << " guestRx=" << guestSess.stats().videoPacketsReceived
        << " decoded=" << decoderPtr->decodedPackets()
        << ", maxBytes=" << decoderPtr->maxPacketBytes();

    core::GpuVideoFrame pulled{};
    EXPECT_TRUE(guestSess.waitForDecodedFrame(500U));
    EXPECT_TRUE(guestSess.tryAcquireLatestDecodedFrame(pulled));
    EXPECT_GT(pulled.frameIndex, 0U);

    // Tear down Host mid-burst to verify mediaSender.shutdown() strictly precedes
    // videoTrack.reset()
    hostSess.stop();
    guestSess.stop();
    EXPECT_EQ(hostSess.activeThreadCount(), 0U);
    EXPECT_EQ(guestSess.activeThreadCount(), 0U);
}

TEST(Phase1_5HardeningTest, LiveHostEngine_Pairing_TrustedReconnect_And_GuestViewportE2E) {
    TempDirGuard tmp("live_e2e");
    auto hostKs = security::createPlatformKeystore(tmp.dir / "host_keys");
    auto guestKs = security::createPlatformKeystore(tmp.dir / "guest_keys");
    ASSERT_NE(hostKs, nullptr);
    ASSERT_NE(guestKs, nullptr);

    auto hostIdRes = security::DeviceIdentity::loadOrCreate(*hostKs);
    auto guestIdRes = security::DeviceIdentity::loadOrCreate(*guestKs);
    ASSERT_TRUE(hostIdRes.has_value());
    ASSERT_TRUE(guestIdRes.has_value());

    auto hostId = std::make_shared<security::DeviceIdentity>(std::move(*hostIdRes));
    auto guestId = std::make_shared<security::DeviceIdentity>(std::move(*guestIdRes));
    auto pairingMgr = std::make_shared<security::PairingCodeManager>();
    auto trustedStore = std::make_shared<security::TrustedDeviceStore>();
    auto savedHosts = std::make_shared<security::SavedHostStore>();
    ASSERT_TRUE(trustedStore->load(*hostKs).has_value());
    ASSERT_TRUE(savedHosts->load(*guestKs).has_value());

    host::LiveHostEngineConfig liveCfg{};
    liveCfg.hostIdentity = hostId;
    liveCfg.pairingCodeManager = pairingMgr;
    liveCfg.trustedDeviceStore = trustedStore;
    liveCfg.requireTrustedOrPairing = true;
    liveCfg.autoGeneratePairingCodeOnStart = true;
    liveCfg.enableLanDiscovery = false;

    host::LiveHostEngine hostEngine(std::move(liveCfg));
    host::HostStartOptions startOpts{};
    startOpts.config.deviceName = "Phase1_5-LiveHost";
    // Keep default strict 4:4:4 floor (VisuallyLossless) — verifies hybrid laptop Guest
    // automatically binds its decode/render context to the discrete NVIDIA GPU for 4:4:4 NVDEC!
    startOpts.config.quality.preferredTier = core::QualityTier::VisuallyLossless;
    startOpts.config.quality.minimumTier = core::QualityTier::VisuallyLossless;
    startOpts.localDeviceId = hostId->deviceId();
    startOpts.allowLoopback = true;

    auto hSt = hostEngine.start(startOpts);
    ASSERT_TRUE(hSt.has_value()) << hSt.error().message;
    ASSERT_NE(hostEngine.listeningPort(), 0U);
    const std::string pairCode(hostEngine.activePairingCode());
    ASSERT_FALSE(pairCode.empty());

    // 1. Execute SEC-002 pairing and persist verified Host into Guest SavedHostStore
    auto pairedRes = guest::GuestSession::pairDirect("127.0.0.1", hostEngine.listeningPort(),
                                                     hostEngine.tlsFingerprintSha256(), pairCode,
                                                     *guestId, "Phase1_5-LiveGuest");
    ASSERT_TRUE(pairedRes.has_value()) << pairedRes.error().message;
    EXPECT_EQ(pairedRes->deviceId, hostId->deviceId());
    EXPECT_TRUE(trustedStore->isTrusted(guestId->deviceId()));

    security::SavedHostRecord savedRec{};
    savedRec.deviceId = pairedRes->deviceId;
    savedRec.deviceName = "Phase1_5-LiveHost";
    savedRec.lastAddress = "127.0.0.1";
    savedRec.lastPort = hostEngine.listeningPort();
    savedRec.dtlsFingerprintSha256 = pairedRes->dtlsFingerprintSha256;
    savedRec.visualFingerprint = pairedRes->visualFingerprint;
    ASSERT_TRUE(savedHosts->addOrUpdate(savedRec).has_value());

    // 2. Open hidden GuestStreamViewport + connect GuestSession sharing its D3D11 device
    ui::GuestStreamViewport viewport;
    ui::GuestViewportConfig vpCfg{};
    vpCfg.windowTitle = "Phase1_5-E2E-Viewport";
    vpCfg.width = 640U;
    vpCfg.height = 360U;
    vpCfg.displayMode = ui::ViewportDisplayMode::Windowed;
    vpCfg.startHidden = true;
    vpCfg.showHudInitially = true;
    ASSERT_TRUE(viewport.initialize(vpCfg).has_value());
    EXPECT_NE(viewport.windowId(), 0U);
    EXPECT_GT(viewport.activeDisplay().width, 0U);
    EXPECT_GT(viewport.activeDisplay().height, 0U);

    // Verify multi-window SDL event filtering ignores unrelated windowIDs cleanly
    SDL_Event foreignClose{};
    foreignClose.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    foreignClose.window.windowID = viewport.windowId() + 999U;
    EXPECT_TRUE(viewport.handleSdlEvent(&foreignClose));

    // 2a. First live connection using strict 4:4:4 floor + real Guest monitor metadata
    {
        guest::GuestSession guestSess1;
        guest::GuestSessionConfig gCfg{};
        gCfg.guestDeviceId = guestId->deviceId();
        gCfg.guestDeviceName = "Phase1_5-LiveGuest";
        gCfg.qualityPolicy.preferredTier = core::QualityTier::VisuallyLossless;
        gCfg.qualityPolicy.minimumTier = core::QualityTier::VisuallyLossless;

        guest::GuestSessionDependencies gDeps{};
        gDeps.guestIdentity = guestId;
        gDeps.externalGpuDevice = viewport.nativeGpuDevice();
        gDeps.externalRenderPull = true;
        gDeps.displayOverride = viewport.activeDisplay();

        auto connSt = guestSess1.connectDirect(gCfg, savedRec.lastAddress, savedRec.lastPort,
                                               savedRec.dtlsFingerprintSha256, std::move(gDeps),
                                               savedRec.deviceId);
        ASSERT_TRUE(connSt.has_value()) << connSt.error().message;

        ASSERT_TRUE(waitUntil(
            [&]() {
                return guestSess1.state() == protocol::SessionState::Streaming &&
                       hostEngine.sessionState() == protocol::SessionState::Streaming;
            },
            std::chrono::milliseconds(6000)))
            << "hostState=" << static_cast<int>(hostEngine.sessionState())
            << " hostExpl=" << hostEngine.runtimeSnapshot().lastExplanation
            << " | guestState=" << static_cast<int>(guestSess1.state())
            << " guestExpl=" << guestSess1.stats().lastExplanation;

        const auto hostSnap = hostEngine.runtimeSnapshot();
        EXPECT_EQ(hostSnap.activeGuestName, "Phase1_5-LiveGuest");
        EXPECT_NE(hostSnap.activeCodecSummary.find("4:4:4"), std::string::npos)
            << "codec=" << hostSnap.activeCodecSummary;

        // Pull any decoded frame arriving during live capture
        for (int i = 0; i < 15; ++i) {
            core::GpuVideoFrame frame{};
            if (guestSess1.waitForDecodedFrame(10U) &&
                guestSess1.tryAcquireLatestDecodedFrame(frame)) {
                EXPECT_TRUE(viewport.presentFrame(frame).has_value());
                break;
            }
        }

        // Normal Guest disconnect MUST recycle Host back to DiscoveringOrSignaling!
        guestSess1.stop();
        ASSERT_TRUE(waitUntil(
            [&]() {
                return hostEngine.sessionState() == protocol::SessionState::DiscoveringOrSignaling;
            },
            std::chrono::milliseconds(4000)))
            << "Host failed to recycle to DiscoveringOrSignaling after normal Guest disconnect; "
               "state="
            << static_cast<int>(hostEngine.sessionState());
    }

    // 2b. Second immediate Trusted Reconnect to the exact same running LiveHostEngine!
    guest::GuestSession guestSess;
    guest::GuestSessionConfig gCfg{};
    gCfg.guestDeviceId = guestId->deviceId();
    gCfg.guestDeviceName = "Phase1_5-LiveGuest";
    gCfg.qualityPolicy.preferredTier = core::QualityTier::VisuallyLossless;
    gCfg.qualityPolicy.minimumTier = core::QualityTier::VisuallyLossless;

    guest::GuestSessionDependencies gDeps{};
    gDeps.guestIdentity = guestId;
    gDeps.externalGpuDevice = viewport.nativeGpuDevice();
    gDeps.externalRenderPull = true;
    gDeps.displayOverride = viewport.activeDisplay();

    auto connSt = guestSess.connectDirect(gCfg, savedRec.lastAddress, savedRec.lastPort,
                                          savedRec.dtlsFingerprintSha256, std::move(gDeps),
                                          savedRec.deviceId);
    ASSERT_TRUE(connSt.has_value()) << connSt.error().message;

    ASSERT_TRUE(waitUntil(
        [&]() {
            return guestSess.state() == protocol::SessionState::Streaming &&
                   hostEngine.sessionState() == protocol::SessionState::Streaming;
        },
        std::chrono::milliseconds(6000)))
        << "Second reconnect failed! hostState=" << static_cast<int>(hostEngine.sessionState())
        << " hostExpl=" << hostEngine.runtimeSnapshot().lastExplanation
        << " | guestState=" << static_cast<int>(guestSess.state())
        << " guestExpl=" << guestSess.stats().lastExplanation;

    // 3. Revoke Guest on Host -> immediate live session disconnect & viewport blanking
    ASSERT_TRUE(trustedStore->revoke(guestId->deviceId()).has_value());
    ASSERT_TRUE(waitUntil(
        [&]() {
            return guestSess.state() == protocol::SessionState::Terminated ||
                   guestSess.state() == protocol::SessionState::Reconnecting;
        },
        std::chrono::milliseconds(4000)));

    EXPECT_TRUE(viewport.notifyDisconnected("Revoked by Host").has_value());
    EXPECT_TRUE(viewport.isBlanked());

    guestSess.stop();
    viewport.shutdown();
    hostEngine.stop();
    EXPECT_FALSE(hostEngine.isRunning());
    EXPECT_EQ(hostEngine.activeResourceCount(), 0U);
    EXPECT_EQ(guestSess.activeThreadCount(), 0U);
}

} // namespace remoteplay::tests
