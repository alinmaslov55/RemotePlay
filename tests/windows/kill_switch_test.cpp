#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"
#include "remoteplay/host/HostEngine.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/host/LiveHostEngine.hpp"
#include "remoteplay/input/GlobalHotkeyMonitor.hpp"
#include "remoteplay/input/GuardedInputInjector.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/security/PermissionManager.hpp"
#include "remoteplay/session/ApplicationController.hpp"

#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <memory>
#include <stop_token>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace remoteplay::input {
namespace {

class RecordingInputInjector final : public IInputInjector {
public:
    [[nodiscard]] core::Status keyDown(std::uint16_t /*scancode*/, bool /*extended*/) override {
        eventCount.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    [[nodiscard]] core::Status keyUp(std::uint16_t /*scancode*/, bool /*extended*/) override {
        eventCount.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    [[nodiscard]] core::Status mouseMoveRelative(std::int32_t /*dx*/,
                                                 std::int32_t /*dy*/) override {
        eventCount.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    [[nodiscard]] core::Status mouseMoveAbsolute(std::uint16_t /*normalizedX*/,
                                                 std::uint16_t /*normalizedY*/,
                                                 std::uint32_t /*monitorIndex*/) override {
        eventCount.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    [[nodiscard]] core::Status mouseButton(MouseButton /*button*/, bool /*pressed*/) override {
        eventCount.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    [[nodiscard]] core::Status mouseWheel(std::int16_t /*deltaX*/,
                                          std::int16_t /*deltaY*/) override {
        eventCount.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        releaseCount.fetch_add(1U, std::memory_order_acq_rel);
    }

    std::atomic<std::uint64_t> eventCount{0U};
    std::atomic<std::uint64_t> releaseCount{0U};
};

class RecordingVirtualGamepad final : public IVirtualGamepad {
public:
    explicit RecordingVirtualGamepad(std::atomic<bool>* disconnectedFlag = nullptr)
        : externalDisconnected_(disconnectedFlag) {}

    [[nodiscard]] core::Status connect(std::uint8_t playerSlotIndex) override {
        slot_ = playerSlotIndex;
        connected_.store(true, std::memory_order_release);
        if (externalDisconnected_) {
            externalDisconnected_->store(false, std::memory_order_release);
        }
        return {};
    }

    void disconnect() noexcept override {
        connected_.store(false, std::memory_order_release);
        if (externalDisconnected_) {
            externalDisconnected_->store(true, std::memory_order_release);
        }
    }

    [[nodiscard]] bool isConnected() const noexcept override {
        return connected_.load(std::memory_order_acquire);
    }

    [[nodiscard]] core::Status updateState(const GamepadStateInput& state) override {
        lastState = state;
        return {};
    }

    void setRumbleCallback(GamepadRumbleCallback /*callback*/) override {}

    GamepadStateInput lastState{};

private:
    std::uint8_t slot_{0U};
    std::atomic<bool> connected_{false};
    std::atomic<bool>* externalDisconnected_{nullptr};
};

class StubVideoCapture final : public media::IVideoCapture {
public:
    [[nodiscard]] core::Status initialize(core::NativeGpuDeviceHandle /*gpuDevice*/,
                                          const media::VideoCaptureConfig& /*config*/) override {
        initialized_.store(true, std::memory_order_release);
        return {};
    }
    [[nodiscard]] core::Result<std::optional<core::GpuVideoFrame>>
    acquireFrame(std::uint32_t /*timeoutUs*/) override {
        return std::optional<core::GpuVideoFrame>{};
    }
    void releaseFrame() noexcept override {}
    [[nodiscard]] core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    [[nodiscard]] core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {
        initialized_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> initialized_{false};
};

class StubVideoEncoder final : public media::IVideoEncoder {
public:
    [[nodiscard]] core::Status initialize(core::NativeGpuDeviceHandle /*gpuDevice*/,
                                          const core::VideoProfile& /*profile*/) override {
        initialized_.store(true, std::memory_order_release);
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
    [[nodiscard]] core::Status encode(const core::GpuVideoFrame& /*frame*/,
                                      const media::EncodeHints& /*hints*/,
                                      media::EncodedPacketCallback /*onPacket*/) override {
        return {};
    }
    [[nodiscard]] core::Status reconfigure(const core::VideoProfile& /*profile*/) override {
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t /*frameIndex*/) noexcept override {}
    void shutdown() noexcept override {
        initialized_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> initialized_{false};
};

struct KillSwitchGuard {
    KillSwitchGuard() {
        security::g_remoteInputKilled.store(false, std::memory_order_release);
    }
    ~KillSwitchGuard() {
        security::g_remoteInputKilled.store(false, std::memory_order_release);
    }
};

TEST(KillSwitchTest, ParsesSupportedHotkeyChordsCleanly) {
    const auto def = parseGlobalHotkeyChord("Ctrl+Alt+Shift+Pause");
    ASSERT_TRUE(def.has_value());
    EXPECT_EQ(def->winModifiers, kHotkeyModCtrl | kHotkeyModAlt | kHotkeyModShift);
#ifdef _WIN32
    EXPECT_EQ(def->virtualKey, static_cast<std::uint32_t>(VK_PAUSE));
#endif

    const auto f12 = parseGlobalHotkeyChord("  control + alt + f12 ");
    ASSERT_TRUE(f12.has_value());
    EXPECT_EQ(f12->winModifiers, kHotkeyModCtrl | kHotkeyModAlt);
#ifdef _WIN32
    EXPECT_EQ(f12->virtualKey, static_cast<std::uint32_t>(VK_F12));
#endif

    const auto winF1 = parseGlobalHotkeyChord("Win+Shift+F1");
    ASSERT_TRUE(winF1.has_value());
    EXPECT_EQ(winF1->winModifiers, kHotkeyModWin | kHotkeyModShift);

    EXPECT_FALSE(parseGlobalHotkeyChord("").has_value());
    EXPECT_FALSE(parseGlobalHotkeyChord("Ctrl+Alt+Shift").has_value());
    EXPECT_FALSE(parseGlobalHotkeyChord("Ctrl+UnknownKey99").has_value());
}

TEST(KillSwitchTest, HardwareHotkeyCutoffUnderFullCpuLoadCompletesUnder5Ms) {
    KillSwitchGuard resetGuard;

    auto perms =
        std::make_shared<security::PermissionManager>(core::PermissionFlags::fullRemoteGaming());
    auto inner = std::make_unique<RecordingInputInjector>();
    auto* rawInner = inner.get();
    GuardedInputInjector injector(std::move(inner), perms);

    // Pre-press remote input before activating kill switch.
    ASSERT_TRUE(injector.keyDown(0x1EU, false).has_value());
    ASSERT_TRUE(injector.mouseMoveRelative(12, -4).has_value());
    const std::uint64_t preKillEvents = rawInner->eventCount.load(std::memory_order_acquire);
    EXPECT_EQ(preKillEvents, 2U);

    // Saturate logical CPU cores with background contention to validate high-priority cutoff.
    const unsigned workersCount = (std::max)(2U, std::min(std::thread::hardware_concurrency(), 8U));
    std::vector<std::jthread> cpuBurners;
    cpuBurners.reserve(workersCount);
    std::atomic<std::uint64_t> sink{0U};
    for (unsigned i = 0U; i < workersCount; ++i) {
        cpuBurners.emplace_back([&sink](std::stop_token st) {
            std::uint64_t acc = 1U;
            while (!st.stop_requested()) {
                acc = acc * 6364136223846793005ULL + 1ULL;
            }
            sink.fetch_add(acc, std::memory_order_relaxed);
        });
    }

    std::atomic<std::int64_t> callbackDoneUs{0};
    GlobalHotkeyMonitor monitor;
    auto startSt = monitor.start("Ctrl+Alt+Shift+Pause", [&](std::int64_t /*triggerUs*/) {
        perms->setEmergencyInputKill(true);
        injector.releaseAllRemoteInputs();
        callbackDoneUs.store(core::nowUs(), std::memory_order_release);
    });
    ASSERT_TRUE(startSt.has_value()) << startSt.error().message;
    ASSERT_TRUE(monitor.isRunning());

    const std::int64_t triggerStartUs = core::nowUs();
#ifdef _WIN32
    monitor.simulateHardwareKeyForTesting(kHotkeyModCtrl | kHotkeyModAlt | kHotkeyModShift,
                                          VK_PAUSE);
#else
    monitor.simulateHardwareKeyForTesting(kHotkeyModCtrl | kHotkeyModAlt | kHotkeyModShift, 0x13U);
#endif
    const std::int64_t triggerEndUs = core::nowUs();

    const double cutoffMs = static_cast<double>(triggerEndUs - triggerStartUs) / 1000.0;
    EXPECT_LT(cutoffMs, 5.0);
    EXPECT_LT(monitor.lastDispatchLatencyUs(), 5000.0);
    EXPECT_EQ(monitor.triggerCount(), 1U);
    EXPECT_GT(callbackDoneUs.load(std::memory_order_acquire), 0);

    // Hot path must immediately reject all remote input types and release held inputs.
    EXPECT_TRUE(security::g_remoteInputKilled.load(std::memory_order_acquire));
    EXPECT_FALSE(perms->has(core::Permission::Keyboard));
    EXPECT_FALSE(perms->has(core::Permission::Mouse));
    EXPECT_FALSE(perms->has(core::Permission::Gamepad));
    EXPECT_GE(rawInner->releaseCount.load(std::memory_order_acquire), 1U);

    EXPECT_TRUE(injector.keyDown(0x1FU, false).has_value());
    EXPECT_TRUE(injector.mouseMoveRelative(5, 5).has_value());
    EXPECT_TRUE(injector.mouseButton(MouseButton::Left, true).has_value());
    EXPECT_EQ(rawInner->eventCount.load(std::memory_order_acquire), preKillEvents);
    EXPECT_EQ(injector.stats().blockedByPermission, 3U);

    // Explicit Host resume re-enables permitted remote inputs cleanly.
    security::g_remoteInputKilled.store(false, std::memory_order_release);
    (void)perms->setEmergencyInputKill(false);
    EXPECT_TRUE(perms->has(core::Permission::Keyboard));
    EXPECT_TRUE(injector.mouseMoveRelative(3, 1).has_value());
    EXPECT_EQ(rawInner->eventCount.load(std::memory_order_acquire), preKillEvents + 1U);

    monitor.stop();
    EXPECT_FALSE(monitor.isRunning());
}

TEST(KillSwitchTest, HostSessionKillSwitch_ReleasesInputs_And_UnplugsVirtualGamepads) {
    KillSwitchGuard resetGuard;

    auto injector = std::make_unique<RecordingInputInjector>();
    auto* rawInjector = injector.get();
    std::atomic<bool> padDisconnected{false};
    auto gamepad = std::make_unique<RecordingVirtualGamepad>(&padDisconnected);
    ASSERT_TRUE(gamepad->connect(0U).has_value());
    GamepadStateInput activePadState{};
    activePadState.buttonsMask = 0x1010U;
    activePadState.leftStickX = 18000;
    activePadState.rightTrigger = 45000U;
    ASSERT_TRUE(gamepad->updateState(activePadState).has_value());
    auto* rawPad = gamepad.get();
    ASSERT_TRUE(rawPad->isConnected());

    host::HostSession session;
    host::HostSessionConfig cfg{};
    cfg.hostDeviceName = "KillSwitchHost";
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
    deps.virtualGamepads.push_back(std::move(gamepad));

    auto st = session.start(cfg, std::move(deps));
    ASSERT_TRUE(st.has_value()) << st.error().message;
    EXPECT_EQ(session.state(), protocol::SessionState::DiscoveringOrSignaling);

    const std::int64_t t0 = core::nowUs();
    session.triggerEmergencyInputKillSwitch();
    const double elapsedMs = static_cast<double>(core::nowUs() - t0) / 1000.0;
    EXPECT_LT(elapsedMs, 5.0);

    EXPECT_TRUE(security::g_remoteInputKilled.load(std::memory_order_acquire));
    EXPECT_GE(rawInjector->releaseCount.load(std::memory_order_acquire), 1U);
    EXPECT_TRUE(padDisconnected.load(std::memory_order_acquire));
    EXPECT_EQ(rawPad->lastState, GamepadStateInput{});

    const auto stats = session.stats();
    EXPECT_TRUE(stats.emergencyInputKilled);
    const core::PermissionFlags activePerms(stats.activePermissionsMask);
    EXPECT_FALSE(activePerms.has(core::Permission::Keyboard));
    EXPECT_FALSE(activePerms.has(core::Permission::Mouse));
    EXPECT_FALSE(activePerms.has(core::Permission::Gamepad));

    // Resume restores configured permissions cleanly.
    session.clearEmergencyInputKillSwitch();
    EXPECT_FALSE(session.stats().emergencyInputKilled);
    const core::PermissionFlags restored(session.stats().activePermissionsMask);
    EXPECT_TRUE(restored.has(core::Permission::Keyboard));
    EXPECT_TRUE(restored.has(core::Permission::Mouse));
    EXPECT_TRUE(restored.has(core::Permission::Gamepad));

    session.stop();
    EXPECT_FALSE(security::g_remoteInputKilled.load(std::memory_order_acquire));
}

TEST(KillSwitchTest, TerminateAllSessions_TearsDownHostEngineAndVirtualGamepadsImmediately) {
    KillSwitchGuard resetGuard;

    std::atomic<bool> padDisconnected{false};

    session::ApplicationRuntimeConfig rtCfg{};
    rtCfg.appConfig.deviceName = "TerminateTestPC";
    rtCfg.hostFactory = [&padDisconnected]() {
        auto engine = std::make_unique<host::DefaultHostEngine>();
        engine->attachVideoCapture(std::make_unique<StubVideoCapture>());
        engine->attachVideoEncoder(std::make_unique<StubVideoEncoder>());
        engine->attachInputInjector(std::make_unique<RecordingInputInjector>());
        auto pad = std::make_unique<RecordingVirtualGamepad>(&padDisconnected);
        (void)pad->connect(0U);
        engine->attachVirtualGamepad(std::move(pad));
        return engine;
    };

    session::ApplicationController controller(std::move(rtCfg));
    ASSERT_TRUE(controller.switchMode(session::AppMode::Host).has_value());
    EXPECT_TRUE(controller.isHostEngineAlive());
    EXPECT_GT(controller.activeHostResources(), 0U);
    EXPECT_FALSE(padDisconnected.load(std::memory_order_acquire));

    controller.terminateAllSessions();
    EXPECT_EQ(controller.currentMode(), session::AppMode::Idle);
    EXPECT_FALSE(controller.isHostEngineAlive());
    EXPECT_EQ(controller.activeHostResources(), 0U);
    EXPECT_TRUE(padDisconnected.load(std::memory_order_acquire));
    EXPECT_FALSE(security::g_remoteInputKilled.load(std::memory_order_acquire));
}

} // namespace
} // namespace remoteplay::input
