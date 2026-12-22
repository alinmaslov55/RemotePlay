#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/host/HostEngine.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PermissionManager.hpp"
#include "remoteplay/session/ApplicationController.hpp"
#include "remoteplay/ui/UiStateBridge.hpp"
#include "remoteplay/ui/UnifiedAppShell.hpp"

#include <array>
#include <atomic>
#include <gtest/gtest.h>
#include <memory>
#include <string>

namespace remoteplay::ui {
namespace {

[[nodiscard]] core::DeviceId makeDeviceId(std::uint8_t fill) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> b{};
    b.fill(fill);
    return core::DeviceId(b);
}

class StubInputInjector final : public input::IInputInjector {
public:
    [[nodiscard]] core::Status keyDown(std::uint16_t, bool) override {
        return {};
    }
    [[nodiscard]] core::Status keyUp(std::uint16_t, bool) override {
        return {};
    }
    [[nodiscard]] core::Status mouseMoveRelative(std::int32_t, std::int32_t) override {
        return {};
    }
    [[nodiscard]] core::Status mouseMoveAbsolute(std::uint16_t, std::uint16_t,
                                                 std::uint32_t) override {
        return {};
    }
    [[nodiscard]] core::Status mouseButton(input::MouseButton, bool) override {
        return {};
    }
    [[nodiscard]] core::Status mouseWheel(std::int16_t, std::int16_t) override {
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        releaseCount.fetch_add(1U, std::memory_order_acq_rel);
    }

    std::atomic<std::uint64_t> releaseCount{0U};
};

class StubVirtualGamepad final : public input::IVirtualGamepad {
public:
    explicit StubVirtualGamepad(std::atomic<bool>* disconnectedOut = nullptr)
        : disconnectedOut_(disconnectedOut) {}

    [[nodiscard]] core::Status connect(std::uint8_t) override {
        connected_.store(true, std::memory_order_release);
        if (disconnectedOut_) {
            disconnectedOut_->store(false, std::memory_order_release);
        }
        return {};
    }
    void disconnect() noexcept override {
        connected_.store(false, std::memory_order_release);
        if (disconnectedOut_) {
            disconnectedOut_->store(true, std::memory_order_release);
        }
    }
    [[nodiscard]] bool isConnected() const noexcept override {
        return connected_.load(std::memory_order_acquire);
    }
    [[nodiscard]] core::Status updateState(const input::GamepadStateInput& state) override {
        lastState = state;
        return {};
    }
    void setRumbleCallback(input::GamepadRumbleCallback) override {}

    input::GamepadStateInput lastState{};

private:
    std::atomic<bool> connected_{false};
    std::atomic<bool>* disconnectedOut_{nullptr};
};

class StubVideoCapture final : public media::IVideoCapture {
public:
    [[nodiscard]] core::Status initialize(core::NativeGpuDeviceHandle,
                                          const media::VideoCaptureConfig&) override {
        return {};
    }
    [[nodiscard]] core::Result<std::optional<core::GpuVideoFrame>>
    acquireFrame(std::uint32_t) override {
        return std::optional<core::GpuVideoFrame>{};
    }
    void releaseFrame() noexcept override {}
    [[nodiscard]] core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    [[nodiscard]] core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {}
};

class StubVideoEncoder final : public media::IVideoEncoder {
public:
    [[nodiscard]] core::Status initialize(core::NativeGpuDeviceHandle,
                                          const core::VideoProfile&) override {
        return {};
    }
    [[nodiscard]] media::EncoderCapabilities capabilities() const noexcept override {
        media::EncoderCapabilities caps{};
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        caps.maxWidth = 3840U;
        caps.maxHeight = 2160U;
        caps.maxFps = 120U;
        return caps;
    }
    [[nodiscard]] core::Status encode(const core::GpuVideoFrame&, const media::EncodeHints&,
                                      media::EncodedPacketCallback) override {
        return {};
    }
    [[nodiscard]] core::Status reconfigure(const core::VideoProfile&) override {
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}
};

TEST(HostControlCenterTest, PermissionToggleAndTerminateConnectionReflectWithin10Ms) {
    auto bridge = std::make_shared<UiStateBridge>();
    UnifiedAppShell shell;
    UnifiedShellOptions shellOpts{};
    shellOpts.windowTitle = "UIX-002 Permission Timing";
    shellOpts.startHidden = true;
    shellOpts.enableSystemTray = false;
    shellOpts.enableVsync = false;
    ASSERT_TRUE(shell.initialize(shellOpts, bridge).has_value());

    auto injector = std::make_unique<StubInputInjector>();
    auto* rawInjector = injector.get();
    std::atomic<bool> padDisconnected{false};
    auto pad = std::make_unique<StubVirtualGamepad>(&padDisconnected);
    ASSERT_TRUE(pad->connect(0U).has_value());
    input::GamepadStateInput padState{};
    padState.buttonsMask = 0x0101U;
    padState.leftStickY = 12000;
    ASSERT_TRUE(pad->updateState(padState).has_value());
    auto* rawPad = pad.get();

    host::HostSession session;
    host::HostSessionConfig cfg{};
    cfg.hostDeviceName = "UIX002-Host";
    cfg.enableLanDiscovery = false;
    cfg.enableAudioCapture = false;
    cfg.initialPermissions = core::PermissionFlags::fullRemoteGaming();

    host::HostSessionDependencies deps{};
    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    disp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    deps.displayOverride = disp;
    deps.videoCapture = std::make_unique<StubVideoCapture>();
    deps.videoEncoder = std::make_unique<StubVideoEncoder>();
    deps.encoderCapabilitiesOverride = deps.videoEncoder->capabilities();
    deps.inputInjector = std::move(injector);
    deps.virtualGamepads.push_back(std::move(pad));

    ASSERT_TRUE(session.start(cfg, std::move(deps)).has_value());
    auto perms = session.permissionManager();
    ASSERT_NE(perms, nullptr);
    EXPECT_TRUE(perms->has(core::Permission::Keyboard));
    EXPECT_TRUE(perms->has(core::Permission::Mouse));

    // Measure UI permission toggle -> Host enforcement -> UI snapshot reflection (< 10 ms)
    const std::int64_t tPermStart = core::nowUs();
    UiCommand permCmd{};
    permCmd.kind = UiCommandKind::SetGuestPermissions;
    permCmd.permissionMask = core::PermissionFlags::spectatorOnly().raw();
    EXPECT_TRUE(bridge->pushCommand(std::move(permCmd)));

    EXPECT_TRUE(shell.stepFrame(
        [&](const UiCommand& drained) {
            if (drained.kind == UiCommandKind::SetGuestPermissions) {
                session.setActiveGuestPermissions(core::PermissionFlags(drained.permissionMask));
                UiStateSnapshot nextSnap{};
                nextSnap.mode = session::AppMode::Host;
                nextSnap.hostOnline = true;
                nextSnap.hostActivePermissionsMask = session.stats().activePermissionsMask;
                (void)bridge->publishSnapshot(std::move(nextSnap));
            }
        },
        0U));

    UiStateSnapshot reflected{};
    EXPECT_TRUE(bridge->acquireLatestSnapshot(reflected));
    const double permElapsedMs = static_cast<double>(core::nowUs() - tPermStart) / 1000.0;

    EXPECT_LT(permElapsedMs, 10.0);
    EXPECT_FALSE(perms->has(core::Permission::Keyboard));
    EXPECT_FALSE(perms->has(core::Permission::Mouse));
    EXPECT_FALSE(perms->has(core::Permission::Gamepad));
    EXPECT_TRUE(perms->has(core::Permission::ViewScreen));
    EXPECT_TRUE(perms->has(core::Permission::Audio));
    EXPECT_EQ(reflected.hostActivePermissionsMask, core::PermissionFlags::spectatorOnly().raw());
    EXPECT_GE(rawInjector->releaseCount.load(std::memory_order_acquire), 1U);

    // Measure DisconnectActiveGuest -> input/gamepad release + UI update while Host remains online
    const std::uint64_t releasesBeforeDisconnect =
        rawInjector->releaseCount.load(std::memory_order_acquire);
    const std::int64_t tDiscStart = core::nowUs();
    UiCommand discCmd{};
    discCmd.kind = UiCommandKind::DisconnectActiveGuest;
    EXPECT_TRUE(bridge->pushCommand(std::move(discCmd)));

    EXPECT_TRUE(shell.stepFrame(
        [&](const UiCommand& drained) {
            if (drained.kind == UiCommandKind::DisconnectActiveGuest) {
                session.disconnectActiveGuest("Terminated from UIX-002 Test");
                UiStateSnapshot nextSnap{};
                nextSnap.mode = session::AppMode::Host;
                nextSnap.hostOnline = true;
                nextSnap.sessionState = session.state();
                (void)bridge->publishSnapshot(std::move(nextSnap));
            }
        },
        0U));

    UiStateSnapshot afterDisconnect{};
    EXPECT_TRUE(bridge->acquireLatestSnapshot(afterDisconnect));
    const double discElapsedMs = static_cast<double>(core::nowUs() - tDiscStart) / 1000.0;

    EXPECT_LT(discElapsedMs, 10.0);
    EXPECT_GT(rawInjector->releaseCount.load(std::memory_order_acquire), releasesBeforeDisconnect);
    EXPECT_TRUE(padDisconnected.load(std::memory_order_acquire));
    EXPECT_EQ(rawPad->lastState, input::GamepadStateInput{});
    EXPECT_EQ(session.state(), protocol::SessionState::DiscoveringOrSignaling);
    EXPECT_EQ(afterDisconnect.sessionState, protocol::SessionState::DiscoveringOrSignaling);

    session.stop();
    shell.shutdown();
}

TEST(HostControlCenterTest, HostOnlineOfflineToggleReleasesSocketsAndKeepsHostMode) {
    std::atomic<bool> padDisconnected{false};

    session::ApplicationRuntimeConfig rtCfg{};
    rtCfg.appConfig.deviceName = "OnlineToggle-Host";
    rtCfg.hostFactory = [&padDisconnected]() {
        auto engine = std::make_unique<host::DefaultHostEngine>();
        engine->attachVideoCapture(std::make_unique<StubVideoCapture>());
        engine->attachVideoEncoder(std::make_unique<StubVideoEncoder>());
        engine->attachInputInjector(std::make_unique<StubInputInjector>());
        auto pad = std::make_unique<StubVirtualGamepad>(&padDisconnected);
        (void)pad->connect(0U);
        engine->attachVirtualGamepad(std::move(pad));
        return engine;
    };

    session::ApplicationController controller(std::move(rtCfg));
    ASSERT_TRUE(controller.switchMode(session::AppMode::Host).has_value());
    EXPECT_EQ(controller.currentMode(), session::AppMode::Host);
    EXPECT_TRUE(controller.isHostOnline());
    EXPECT_TRUE(controller.isHostEngineAlive());
    EXPECT_GT(controller.activeHostResources(), 0U);
    EXPECT_FALSE(padDisconnected.load(std::memory_order_acquire));

    // Toggle Host Offline: Host Control Center stays active in AppMode::Host, 0 Host resources!
    ASSERT_TRUE(controller.setHostOnline(false).has_value());
    EXPECT_EQ(controller.currentMode(), session::AppMode::Host);
    EXPECT_FALSE(controller.isHostOnline());
    EXPECT_FALSE(controller.isHostEngineAlive());
    EXPECT_EQ(controller.activeHostResources(), 0U);
    EXPECT_TRUE(padDisconnected.load(std::memory_order_acquire));

    // Toggle Host back Online: re-initializes cleanly
    ASSERT_TRUE(controller.setHostOnline(true).has_value());
    EXPECT_EQ(controller.currentMode(), session::AppMode::Host);
    EXPECT_TRUE(controller.isHostOnline());
    EXPECT_TRUE(controller.isHostEngineAlive());
    EXPECT_GT(controller.activeHostResources(), 0U);

    controller.shutdown();
    EXPECT_EQ(controller.currentMode(), session::AppMode::Idle);
    EXPECT_FALSE(controller.isHostOnline());
    EXPECT_EQ(controller.activeHostResources(), 0U);
}

TEST(HostControlCenterTest, HostControlCenterRendersActiveGuestCardAndApprovalModal) {
    auto bridge = std::make_shared<UiStateBridge>();
    UnifiedAppShell shell;
    UnifiedShellOptions opts{};
    opts.windowTitle = "UIX-002 Control Center Render";
    opts.initialWidth = 1180U;
    opts.initialHeight = 760U;
    opts.startHidden = false;
    opts.enableSystemTray = false;
    opts.enableVsync = false;
    ASSERT_TRUE(shell.initialize(opts, bridge).has_value());

    const std::int64_t nowUs = core::nowUs();

    // 1. Online + Active Guest Card (P2P LAN, timer, slot P1, live stats, trusted match)
    const core::DeviceId guestId = makeDeviceId(0x42U);

    UiStateSnapshot snap{};
    snap.sequence = 1U;
    snap.mode = session::AppMode::Host;
    snap.hostOnline = true;
    snap.sessionState = protocol::SessionState::Streaming;
    snap.hostSignalingPort = 51444U;
    snap.activePairingCode = "8F4K-92PM";
    snap.pairingCreatedAtUs = nowUs - 30'000'000LL;
    snap.pairingExpiresAtUs = nowUs + 270'000'000LL;
    snap.pairingRemainingAttempts = 5U;
    snap.activeGuestDeviceId = guestId;
    snap.activeGuestName = "LivingRoom-Laptop";
    snap.hostActiveGuestVisualFingerprint = "3M9N-Q2RT-5V7W-8YKP";
    snap.hostActiveGuestTrusted = true;
    snap.hostActiveGuestSlot = 1U;
    snap.hostTransportRoute = host::TransportRouteKind::DirectLanP2P;
    snap.hostSessionStartedAtUs = nowUs - 65'000'000LL;
    snap.hostRttMs = 2U;
    snap.bitrateKbps = 85400U;
    snap.fps = 120.0;
    snap.hostFramesEncoded = 7800U;
    snap.hostAudioFramesSent = 15600U;
    snap.droppedFrames = 0U;
    snap.activeCodecSummary = "HEVC 2560x1600 8-bit 4:4:4";
    snap.hostActivePermissionsMask = core::PermissionFlags::coOpGaming().raw();
    snap.trustedDevices.push_back(UiTrustedDeviceEntry{
        .deviceId = guestId,
        .deviceName = "LivingRoom-Laptop",
        .visualFingerprint = "3M9N-Q2RT-5V7W-8YKP",
    });
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    // 2. TURN Relay route + Emergency Kill active state
    snap.sequence = 2U;
    snap.hostTransportRoute = host::TransportRouteKind::TurnRelay;
    snap.emergencyInputKilled = true;
    snap.hostActivePermissionsMask = core::PermissionFlags::spectatorOnly().raw();
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    // 3. Offline Host Control Center view
    snap.sequence = 3U;
    snap.hostOnline = false;
    snap.sessionState = protocol::SessionState::Idle;
    snap.activeGuestName.clear();
    snap.hostSessionStartedAtUs = 0;
    snap.emergencyInputKilled = false;
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    // 4. Incoming Connection Approval Modal popup
    snap.sequence = 4U;
    snap.hostOnline = true;
    snap.sessionState = protocol::SessionState::DiscoveringOrSignaling;
    snap.pendingApproval = UiPendingApprovalEntry{
        .requestId = 101U,
        .guestDeviceId = guestId,
        .guestName = "Guest-Handheld",
        .visualFingerprint = "9MYC-T061-ABCN-W9MY",
        .isTrustedDevice = true,
        .requestedAtUs = nowUs,
        .expiresAtUs = nowUs + 30'000'000LL,
    };
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    EXPECT_EQ(shell.renderedFrameCount(), 4U);
    shell.shutdown();
}

TEST(HostControlCenterTest, IncomingApprovalHandlerRejectsAndApprovesWithPreset) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    std::atomic<std::uint64_t> seenRequests{0U};
    std::atomic<bool> shouldApprove{false};

    host::HostSession session;
    host::HostSessionConfig cfg{};
    cfg.hostDeviceName = "ApprovalHost";
    cfg.hostDeviceId = makeDeviceId(0xAAU);
    cfg.enableLanDiscovery = false;
    cfg.enableAudioCapture = false;
    cfg.allowLoopback = true;
    cfg.allowUnattendedTrusted = false;
    cfg.incomingApprovalTimeoutMs = 5000U;
    cfg.initialPermissions = core::PermissionFlags::fullRemoteGaming();

    host::HostSessionDependencies deps{};
    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    disp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    deps.displayOverride = disp;
    deps.videoCapture = std::make_unique<StubVideoCapture>();
    deps.videoEncoder = std::make_unique<StubVideoEncoder>();
    deps.encoderCapabilitiesOverride = deps.videoEncoder->capabilities();
    deps.inputInjector = std::make_unique<StubInputInjector>();
    deps.incomingApprovalHandler =
        [&](const host::IncomingConnectionRequest& req) -> host::IncomingApprovalDecision {
        seenRequests.fetch_add(1U, std::memory_order_acq_rel);
        host::IncomingApprovalDecision dec{};
        dec.approved = shouldApprove.load(std::memory_order_acquire);
        dec.initialPermissions = core::PermissionFlags::spectatorOnly();
        dec.rejectReason = "Host rejected test guest";
        EXPECT_EQ(req.guestName, "ApprovalTestGuest");
        return dec;
    };

    ASSERT_TRUE(session.start(cfg, std::move(deps)).has_value());
    const std::uint16_t port = session.signalingPort();
    ASSERT_GT(port, 0U);

    network::PeerConnectionConfig pcCfg{};
    pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
    auto pcRes = network::PeerConnection::create(pcCfg);
    ASSERT_TRUE(pcRes.has_value());
    auto dcRes = (*pcRes)->createDataChannel({"control"});
    ASSERT_TRUE(dcRes.has_value());
    auto offerRes = network::gatherLanDirectOffer(**pcRes, 400U);
    ASSERT_TRUE(offerRes.has_value());

    network::LanSignalingOffer offer{};
    offer.guestDeviceId = makeDeviceId(0x55U);
    offer.guestDeviceName = "ApprovalTestGuest";
    offer.offerSdp = offerRes->description;
    offer.hostCandidates = offerRes->hostCandidates;

    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = "127.0.0.1";
    cliCfg.hostPort = port;
    cliCfg.ioTimeoutMs = 5000U;

    // 1. Declined by Host -> rejected cleanly without touching PeerConnection
    shouldApprove.store(false, std::memory_order_release);
    auto rejAns = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offer);
    ASSERT_TRUE(rejAns.has_value()) << rejAns.error().message;
    EXPECT_FALSE(rejAns->accepted);
    EXPECT_EQ(rejAns->rejectReason, "Host rejected test guest");
    EXPECT_EQ(seenRequests.load(std::memory_order_acquire), 1U);

    // 2. Approved by Host with Spectator preset -> accepted & binds Spectator permissions!
    shouldApprove.store(true, std::memory_order_release);
    auto okAns = network::LanDirectSignalingClient::exchangeOffer(cliCfg, offer);
    ASSERT_TRUE(okAns.has_value()) << okAns.error().message;
    EXPECT_TRUE(okAns->accepted);
    EXPECT_EQ(seenRequests.load(std::memory_order_acquire), 2U);

    const auto st = session.stats();
    EXPECT_EQ(st.activeGuestName, "ApprovalTestGuest");
    const core::PermissionFlags boundPerms(st.activePermissionsMask);
    EXPECT_TRUE(boundPerms.has(core::Permission::ViewScreen));
    EXPECT_TRUE(boundPerms.has(core::Permission::Audio));
    EXPECT_FALSE(boundPerms.has(core::Permission::Keyboard));
    EXPECT_FALSE(boundPerms.has(core::Permission::Mouse));
    EXPECT_FALSE(boundPerms.has(core::Permission::Gamepad));

    (*pcRes)->close();
    session.stop();
}

} // namespace
} // namespace remoteplay::ui
