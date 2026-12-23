#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/MouseCoalescer.hpp"
#include "remoteplay/media/AudioSampleConverter.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"

#ifdef _WIN32
#include "remoteplay/input/PipeSecurity.hpp"
#include "remoteplay/input/WindowsInputInjector.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace remoteplay::test {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] core::DeviceId makeId(std::uint8_t fill) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> bytes{};
    bytes.fill(fill);
    return core::DeviceId(bytes);
}

class DummyCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        return {};
    }
    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        return std::optional<core::GpuVideoFrame>{};
    }
    void releaseFrame() noexcept override {}
    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {}
};

class DummyEncoder final : public media::IVideoEncoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, const core::VideoProfile&) override {
        return {};
    }
    media::EncoderCapabilities capabilities() const noexcept override {
        media::EncoderCapabilities caps{};
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        return caps;
    }
    core::Status encode(const core::GpuVideoFrame&, const media::EncodeHints&,
                        media::EncodedPacketCallback) override {
        return {};
    }
    core::Status reconfigure(const core::VideoProfile&) override {
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}
};

TEST(Phase2_5HardeningTest, AbortableLanSignalingClient_CancelsFastWhileHostWaitsForApproval) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    std::mutex approvalMtx;
    std::condition_variable approvalCv;
    bool releaseHost = false;
    bool hostEnteredApproval = false;

    host::HostSession session;
    host::HostSessionConfig cfg{};
    cfg.hostDeviceId = makeId(0xAAU);
    cfg.hostDeviceName = "CancelTestHost";
    cfg.enableLanDiscovery = false;
    cfg.enableAudioCapture = false;
    cfg.allowLoopback = true;
    cfg.allowUnattendedTrusted = false;
    cfg.incomingApprovalTimeoutMs = 15000U;

    host::HostSessionDependencies deps{};
    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    deps.displayOverride = disp;
    deps.videoCapture = std::make_unique<DummyCapture>();
    deps.videoEncoder = std::make_unique<DummyEncoder>();
    deps.encoderCapabilitiesOverride = deps.videoEncoder->capabilities();
    deps.incomingApprovalHandler =
        [&](const host::IncomingConnectionRequest&) -> host::IncomingApprovalDecision {
        {
            std::lock_guard<std::mutex> lk(approvalMtx);
            hostEnteredApproval = true;
        }
        approvalCv.notify_all();
        std::unique_lock<std::mutex> lk(approvalMtx);
        (void)approvalCv.wait_for(lk, 5s, [&]() { return releaseHost; });
        host::IncomingApprovalDecision dec{};
        dec.approved = false;
        return dec;
    };

    ASSERT_TRUE(session.start(cfg, std::move(deps)).has_value());
    const std::uint16_t port = session.signalingPort();

    network::PeerConnectionConfig pcCfg{};
    pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
    auto pcRes = network::PeerConnection::create(pcCfg);
    ASSERT_TRUE(pcRes.has_value());
    ASSERT_TRUE((*pcRes)->createDataChannel({"control"}).has_value());
    auto offerRes = network::gatherLanDirectOffer(**pcRes, 400U);
    ASSERT_TRUE(offerRes.has_value());

    network::LanSignalingOffer offer{};
    offer.guestDeviceId = makeId(0x11U);
    offer.guestDeviceName = "CancelGuest";
    offer.offerSdp = offerRes->description;
    offer.hostCandidates = offerRes->hostCandidates;

    std::atomic<bool> cancelFlag{false};
    std::jthread canceller([&]() {
        {
            std::unique_lock<std::mutex> lk(approvalMtx);
            (void)approvalCv.wait_for(lk, 2s, [&]() { return hostEnteredApproval; });
        }
        std::this_thread::sleep_for(40ms);
        cancelFlag.store(true, std::memory_order_release);
    });

    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = "127.0.0.1";
    cliCfg.hostPort = port;
    cliCfg.ioTimeoutMs = 35000U;
    cliCfg.cancelFlag = &cancelFlag;

    const std::int64_t t0 = core::nowUs();
    auto ans = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offer);
    const double elapsedMs = static_cast<double>(core::nowUs() - t0) / 1000.0;

    EXPECT_FALSE(ans.has_value());
    EXPECT_LT(elapsedMs, 1000.0); // Aborts well under 1s instead of stalling 35s!

    {
        std::lock_guard<std::mutex> lk(approvalMtx);
        releaseHost = true;
    }
    approvalCv.notify_all();
    (*pcRes)->close();
    session.stop();
}

TEST(Phase2_5HardeningTest, HostBusyReturnsClearMessage_AndSameGuestReconnectSucceeds) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    host::HostSession session;
    host::HostSessionConfig cfg{};
    cfg.hostDeviceId = makeId(0xBBU);
    cfg.hostDeviceName = "BusyCheckHost";
    cfg.enableLanDiscovery = false;
    cfg.enableAudioCapture = false;
    cfg.allowLoopback = true;
    cfg.allowUnattendedTrusted = true;

    host::HostSessionDependencies deps{};
    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    deps.displayOverride = disp;
    deps.videoCapture = std::make_unique<DummyCapture>();
    deps.videoEncoder = std::make_unique<DummyEncoder>();
    deps.encoderCapabilitiesOverride = deps.videoEncoder->capabilities();

    ASSERT_TRUE(session.start(cfg, std::move(deps)).has_value());
    const std::uint16_t port = session.signalingPort();

    auto makeOffer = [&](core::DeviceId id, std::string name) {
        network::PeerConnectionConfig pcCfg{};
        pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        auto pcRes = network::PeerConnection::create(pcCfg);
        EXPECT_TRUE(pcRes.has_value());
        EXPECT_TRUE((*pcRes)->createDataChannel({"control"}).has_value());
        auto gathered = network::gatherLanDirectOffer(**pcRes, 400U);
        EXPECT_TRUE(gathered.has_value());
        network::LanSignalingOffer off{};
        off.guestDeviceId = id;
        off.guestDeviceName = std::move(name);
        off.offerSdp = gathered->description;
        off.hostCandidates = gathered->hostCandidates;
        (*pcRes)->close();
        return off;
    };

    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = "127.0.0.1";
    cliCfg.hostPort = port;
    cliCfg.ioTimeoutMs = 4000U;

    const auto guestA = makeId(0x11U);
    const auto guestB = makeId(0x22U);

    // 1. Guest A connects cleanly
    auto ansA1 = network::LanDirectSignalingClient::exchangeOffer(cliCfg, makeOffer(guestA, "G-A"));
    ASSERT_TRUE(ansA1.has_value());
    EXPECT_TRUE(ansA1->accepted);

    // 2. Guest B gets clear busy message (not raw illegal state transition)
    auto ansB = network::LanDirectSignalingClient::exchangeOffer(cliCfg, makeOffer(guestB, "G-B"));
    ASSERT_TRUE(ansB.has_value());
    EXPECT_FALSE(ansB->accepted);
    EXPECT_NE(ansB->rejectReason.find("busy"), std::string::npos);

    // 3. Same Guest A fast reconnect replaces stale session cleanly
    auto ansA2 = network::LanDirectSignalingClient::exchangeOffer(cliCfg, makeOffer(guestA, "G-A"));
    ASSERT_TRUE(ansA2.has_value());
    EXPECT_TRUE(ansA2->accepted);

    session.stop();
}

#ifdef _WIN32
TEST(Phase2_5HardeningTest, WindowsInputInjector_ConcurrentDispatchAndReleaseAll_NoRace) {
    input::InputInjectorConfig cfg{};
    cfg.forceDirectSendInputOnly = true;
    cfg.tryElevationServicePipe = false;
    input::WindowsInputInjector injector(cfg);

    std::atomic<bool> stop{false};
    std::jthread releaser([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            injector.releaseAllRemoteInputs();
            std::this_thread::yield();
        }
    });

    for (int i = 0; i < 300; ++i) {
        ASSERT_TRUE(injector.mouseMoveRelative(0, 0).has_value());
    }
    stop.store(true, std::memory_order_release);
    releaser.join();
}
#endif

TEST(Phase2_5HardeningTest, LetterboxedContentRect_NormalizesAbsoluteCursorWithoutPillarboxDrift) {
    // 16:10 content (1152x720) centered inside 16:9 (1280x720) -> 64 px pillarbox bars left/right
    const input::VideoContentRect rect{64.0F, 0.0F, 1152.0F, 720.0F, 0U};

    const auto leftEdge =
        input::normalizeAbsoluteCursor(64.0F, 360.0F, 1280.0F, 720.0F, rect, 1U, 0U);
    EXPECT_EQ(leftEdge.normalizedX, 0U);
    EXPECT_NEAR(leftEdge.normalizedY, 32768, 1);

    const auto center =
        input::normalizeAbsoluteCursor(640.0F, 360.0F, 1280.0F, 720.0F, rect, 2U, 0U);
    EXPECT_NEAR(center.normalizedX, 32768, 1);
    EXPECT_NEAR(center.normalizedY, 32768, 1);

    const auto rightEdge =
        input::normalizeAbsoluteCursor(1216.0F, 720.0F, 1280.0F, 720.0F, rect, 3U, 0U);
    EXPECT_EQ(rightEdge.normalizedX, 65535U);
    EXPECT_EQ(rightEdge.normalizedY, 65535U);
}

#ifdef _WIN32
TEST(Phase2_5HardeningTest, LanSignalingClient_NonBlockingTlsHandshake_HonorsTimeoutAndCancelFlag) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    // Local TCP listener that accepts connections and stays silent (stalled TLS ServerHello).
    SOCKET listenSock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_NE(listenSock, INVALID_SOCKET);

    sockaddr_in bindAddr{};
    bindAddr.sin_family = AF_INET;
    bindAddr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
    bindAddr.sin_port = 0;
    ASSERT_EQ(::bind(listenSock, reinterpret_cast<const sockaddr*>(&bindAddr), sizeof(bindAddr)),
              0);
    ASSERT_EQ(::listen(listenSock, 4), 0);

    sockaddr_in bound{};
    int boundLen = sizeof(bound);
    ASSERT_EQ(::getsockname(listenSock, reinterpret_cast<sockaddr*>(&bound), &boundLen), 0);
    const std::uint16_t port = ::ntohs(bound.sin_port);

    std::atomic<bool> stopListener{false};
    std::jthread silentServer([&]() {
        std::vector<SOCKET> accepted;
        while (!stopListener.load(std::memory_order_acquire)) {
            WSAPOLLFD pfd{};
            pfd.fd = listenSock;
            pfd.events = POLLRDNORM;
            if (::WSAPoll(&pfd, 1U, 25) > 0) {
                SOCKET cli = ::accept(listenSock, nullptr, nullptr);
                if (cli != INVALID_SOCKET) {
                    accepted.push_back(cli);
                }
            }
        }
        for (SOCKET s : accepted) {
            ::closesocket(s);
        }
    });

    network::LanSignalingOffer dummyOffer{};
    dummyOffer.guestDeviceId = makeId(0x55U);
    dummyOffer.guestDeviceName = "StallGuest";
    dummyOffer.offerSdp.type = network::SdpType::Offer;
    dummyOffer.offerSdp.sdp = "v=0\r\n";

    // A) connectTimeoutMs bounds stalled TLS_connect instead of waiting ioTimeoutMs (35s)
    {
        network::LanSignalingClientConfig cliCfg{};
        cliCfg.hostAddress = "127.0.0.1";
        cliCfg.hostPort = port;
        cliCfg.connectTimeoutMs = 200U;
        cliCfg.ioTimeoutMs = 35000U;

        const std::int64_t t0 = core::nowUs();
        auto res = network::LanDirectSignalingClient::exchangeOffer(cliCfg, dummyOffer);
        const double elapsedMs = static_cast<double>(core::nowUs() - t0) / 1000.0;
        EXPECT_FALSE(res.has_value());
        EXPECT_LT(elapsedMs, 1000.0);
    }

    // B) cancelFlag aborts stalled SSL_connect immediately even with long connectTimeoutMs
    {
        std::atomic<bool> cancelFlag{false};
        std::jthread canceller([&]() {
            std::this_thread::sleep_for(50ms);
            cancelFlag.store(true, std::memory_order_release);
        });

        network::LanSignalingClientConfig cliCfg{};
        cliCfg.hostAddress = "127.0.0.1";
        cliCfg.hostPort = port;
        cliCfg.connectTimeoutMs = 10000U;
        cliCfg.ioTimeoutMs = 35000U;
        cliCfg.cancelFlag = &cancelFlag;

        const std::int64_t t0 = core::nowUs();
        auto res = network::LanDirectSignalingClient::exchangeOffer(cliCfg, dummyOffer);
        const double elapsedMs = static_cast<double>(core::nowUs() - t0) / 1000.0;
        EXPECT_FALSE(res.has_value());
        EXPECT_LT(elapsedMs, 1000.0);
    }

    stopListener.store(true, std::memory_order_release);
    silentServer.join();
    ::closesocket(listenSock);
}

TEST(Phase2_5HardeningTest, PipeSecurity_DirectoryPinningBlocksSpoofedRemotePlayCopy) {
    const std::wstring serviceExe = L"C:\\Program Files\\RemotePlay\\remoteplay_service.exe";

    // Production mode (allowUnsignedDev = false): exact same directory + remoteplay.exe required
    EXPECT_TRUE(input::isAuthorizedElevationClientPath(
        L"C:\\Program Files\\RemotePlay\\remoteplay.exe", serviceExe, false));
    EXPECT_TRUE(input::isAuthorizedElevationClientPath(
        L"c:/program files/remoteplay/RemotePlay.EXE", serviceExe, false));
    EXPECT_FALSE(input::isAuthorizedElevationClientPath(
        L"C:\\Users\\Alice\\AppData\\Local\\Temp\\remoteplay.exe", serviceExe, false));
    EXPECT_FALSE(input::isAuthorizedElevationClientPath(
        L"C:\\Program Files\\RemotePlay\\powershell.exe", serviceExe, false));
    EXPECT_FALSE(input::isAuthorizedElevationClientPath(
        L"C:\\Program Files\\RemotePlay\\rp_tests.exe", serviceExe, false));

    // Dev mode (allowUnsignedDev = true): permits remoteplay.exe / rp_tests.exe across build tree
    EXPECT_TRUE(input::isAuthorizedElevationClientPath(
        L"C:\\DEV\\RemotePlay\\build\\apps\\remoteplay\\remoteplay.exe", serviceExe, true));
    EXPECT_TRUE(input::isAuthorizedElevationClientPath(
        L"C:\\DEV\\RemotePlay\\build\\tests\\rp_tests.exe", serviceExe, true));
    EXPECT_FALSE(input::isAuthorizedElevationClientPath(
        L"C:\\Windows\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", serviceExe, true));
}
#endif

TEST(Phase2_5HardeningTest, HostBusyRejectsBeforeApprovalModal_AndSerializesConcurrentOffers) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    std::atomic<int> approvalCalls{0};
    std::mutex gateMtx;
    std::condition_variable gateCv;
    bool enteredFirstApproval = false;
    bool releaseFirstApproval = false;

    host::HostSession session;
    host::HostSessionConfig cfg{};
    cfg.hostDeviceId = makeId(0xCCU);
    cfg.hostDeviceName = "ApprovalOrderHost";
    cfg.enableLanDiscovery = false;
    cfg.enableAudioCapture = false;
    cfg.allowLoopback = true;
    cfg.allowUnattendedTrusted = false;
    cfg.incomingApprovalTimeoutMs = 5000U;

    host::HostSessionDependencies deps{};
    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    deps.displayOverride = disp;
    deps.videoCapture = std::make_unique<DummyCapture>();
    deps.videoEncoder = std::make_unique<DummyEncoder>();
    deps.encoderCapabilitiesOverride = deps.videoEncoder->capabilities();
    deps.incomingApprovalHandler =
        [&](const host::IncomingConnectionRequest& req) -> host::IncomingApprovalDecision {
        EXPECT_NE(req.stopFlag, nullptr);
        const int callIdx = approvalCalls.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (callIdx == 1) {
            {
                std::lock_guard<std::mutex> lk(gateMtx);
                enteredFirstApproval = true;
            }
            gateCv.notify_all();
            std::unique_lock<std::mutex> lk(gateMtx);
            (void)gateCv.wait_for(lk, 3s, [&]() { return releaseFirstApproval; });
        }
        host::IncomingApprovalDecision dec{};
        dec.approved = true;
        return dec;
    };

    ASSERT_TRUE(session.start(cfg, std::move(deps)).has_value());
    const std::uint16_t port = session.signalingPort();

    auto makeOffer = [&](core::DeviceId id, std::string name) {
        network::PeerConnectionConfig pcCfg{};
        pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        auto pcRes = network::PeerConnection::create(pcCfg);
        EXPECT_TRUE(pcRes.has_value());
        EXPECT_TRUE((*pcRes)->createDataChannel({"control"}).has_value());
        auto gathered = network::gatherLanDirectOffer(**pcRes, 400U);
        EXPECT_TRUE(gathered.has_value());
        network::LanSignalingOffer off{};
        off.guestDeviceId = id;
        off.guestDeviceName = std::move(name);
        off.offerSdp = gathered->description;
        off.hostCandidates = gathered->hostCandidates;
        (*pcRes)->close();
        return off;
    };

    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = "127.0.0.1";
    cliCfg.hostPort = port;
    cliCfg.ioTimeoutMs = 5000U;

    const auto offerA = makeOffer(makeId(0xA1U), "Guest-A");
    const auto offerB = makeOffer(makeId(0xB2U), "Guest-B");
    const auto offerC = makeOffer(makeId(0xC3U), "Guest-C");

    // 1. Launch Guest A so Host enters approval prompt
    core::Result<network::LanSignalingAnswer> ansA =
        core::makeError(core::ErrorCode::InternalError, "not run");
    std::jthread guestAThread(
        [&]() { ansA = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offerA); });

    {
        std::unique_lock<std::mutex> lk(gateMtx);
        ASSERT_TRUE(gateCv.wait_for(lk, 2s, [&]() { return enteredFirstApproval; }));
    }

    // 2. Concurrent Guest B arrives while Host is awaiting approval for Guest A -> rejected
    //    immediately without calling incomingApprovalHandler a second time!
    auto ansB = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offerB);
    ASSERT_TRUE(ansB.has_value());
    EXPECT_FALSE(ansB->accepted);
    EXPECT_NE(ansB->rejectReason.find("another incoming connection"), std::string::npos);
    EXPECT_EQ(approvalCalls.load(std::memory_order_acquire), 1);

    // 3. Approve Guest A -> Host transitions into active session
    {
        std::lock_guard<std::mutex> lk(gateMtx);
        releaseFirstApproval = true;
    }
    gateCv.notify_all();
    guestAThread.join();
    ASSERT_TRUE(ansA.has_value());
    EXPECT_TRUE(ansA->accepted);

    // 4. Guest C arrives while Guest A is active -> rejected "busy" BEFORE approval handler runs!
    auto ansC = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offerC);
    ASSERT_TRUE(ansC.has_value());
    EXPECT_FALSE(ansC->accepted);
    EXPECT_NE(ansC->rejectReason.find("busy"), std::string::npos);
    EXPECT_EQ(approvalCalls.load(std::memory_order_acquire), 1);

    session.stop();
}

TEST(Phase2_5HardeningTest, StreamingLinearResampler_PacketChunkingMatchesContiguousExact) {
    auto verifyRate = [](std::uint32_t srcRateHz, std::uint32_t dstRateHz,
                         std::size_t totalSrcFrames) {
        constexpr std::uint8_t kChannels = 2U;
        std::vector<float> src(totalSrcFrames * kChannels);
        constexpr double kTwoPi = 6.283185307179586;
        for (std::size_t i = 0U; i < totalSrcFrames; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(srcRateHz);
            src[i * 2U + 0U] = static_cast<float>(0.8 * std::sin(kTwoPi * 440.0 * t));
            src[i * 2U + 1U] = static_cast<float>(0.6 * std::cos(kTwoPi * 1000.0 * t));
        }

        auto runChunks = [&](const std::vector<std::size_t>& chunkPattern) {
            media::StreamingLinearResampler resampler;
            std::vector<float> out;
            out.reserve((totalSrcFrames * dstRateHz / srcRateHz + 16U) * kChannels);

            std::size_t offset = 0U;
            std::size_t patIdx = 0U;
            while (offset < totalSrcFrames) {
                const std::size_t take =
                    std::min(chunkPattern[patIdx % chunkPattern.size()], totalSrcFrames - offset);
                ++patIdx;
                resampler.process(
                    take, srcRateHz, dstRateHz, kChannels, false,
                    [&](std::size_t frameIdx, std::uint8_t ch) noexcept {
                        return src[(offset + frameIdx) * kChannels + ch];
                    },
                    [&](std::span<const float> frame) {
                        for (float v : frame) {
                            out.push_back(v);
                        }
                    });
                offset += take;
            }
            return out;
        };

        const auto contiguous = runChunks({totalSrcFrames});
        const auto fragmented = runChunks({1U, 2U, 7U, 13U, 31U, 64U, 199U, 441U});

        ASSERT_EQ(fragmented.size(), contiguous.size());
        EXPECT_GT(contiguous.size(), 0U);
        for (std::size_t i = 0U; i < contiguous.size(); ++i) {
            EXPECT_NEAR(fragmented[i], contiguous[i], 1e-6F) << "mismatch at sample " << i;
        }
    };

    verifyRate(44100U, 48000U, 4410U); // Upsampling (44.1 kHz -> 48 kHz)
    verifyRate(96000U, 48000U, 9600U); // Downsampling (96 kHz -> 48 kHz)
}

} // namespace
} // namespace remoteplay::test
