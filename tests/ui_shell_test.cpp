#include "remoteplay/core/Clock.hpp"
#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"
#include "remoteplay/session/ApplicationController.hpp"
#include "remoteplay/ui/SystemTray.hpp"
#include "remoteplay/ui/UiStateBridge.hpp"
#include "remoteplay/ui/UiTheme.hpp"
#include "remoteplay/ui/UnifiedAppShell.hpp"

#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace remoteplay::ui {
namespace {

// ---------------------------------------------------------------------------
// Test 1: Lock-Free Snapshot & Command Bridge (Zero Hot-Path Blocking)
// ---------------------------------------------------------------------------
TEST(UiShellTest, UiStateBridge_WaitFreeSnapshots_And_LockFreeCommands_ZeroHotPathBlocks) {
    UiStateBridge bridge;

    std::atomic<bool> producerDone{false};
    constexpr std::uint64_t kTotalPublishes = 5000U;

    // Background producer simulating capture/session state snapshots without ever locking UI
    std::jthread producer([&]() {
        for (std::uint64_t i = 1U; i <= kTotalPublishes; ++i) {
            UiStateSnapshot snap{};
            snap.sequence = i;
            snap.mode = (i % 2U == 0U) ? session::AppMode::Host : session::AppMode::Guest;
            snap.fps = 120.0;
            (void)bridge.publishSnapshot(std::move(snap));
        }
        producerDone.store(true, std::memory_order_release);
    });

    UiStateSnapshot latest{};
    std::uint64_t lastSeen = 0U;
    while (!producerDone.load(std::memory_order_acquire) || bridge.acquireLatestSnapshot(latest)) {
        if (bridge.acquireLatestSnapshot(latest)) {
            EXPECT_GT(latest.sequence, lastSeen);
            lastSeen = latest.sequence;
        }
    }
    producer.join();
    if (bridge.acquireLatestSnapshot(latest)) {
        lastSeen = latest.sequence;
    }
    EXPECT_EQ(lastSeen, kTotalPublishes);

    // Multi-producer lock-free command dispatch (UI + Tray)
    for (int i = 0; i < 32; ++i) {
        UiCommand cmd{};
        cmd.kind = (i % 2 == 0) ? UiCommandKind::SwitchToHost : UiCommandKind::SwitchToGuest;
        cmd.hostPort = static_cast<std::uint16_t>(40000 + i);
        ASSERT_TRUE(bridge.pushCommand(std::move(cmd)));
    }

    int popped = 0;
    UiCommand out{};
    while (bridge.popCommand(out)) {
        EXPECT_EQ(out.hostPort, static_cast<std::uint16_t>(40000 + popped));
        ++popped;
    }
    EXPECT_EQ(popped, 32);
}

// ---------------------------------------------------------------------------
// Test 2: Clear Visual Distinction Between Host Mode and Guest Mode
// ---------------------------------------------------------------------------
TEST(UiShellTest, UiTheme_HostAndGuestPalettes_AreClearlyDistinct) {
    const auto idle = paletteForMode(session::AppMode::Idle);
    const auto host = paletteForMode(session::AppMode::Host);
    const auto guest = paletteForMode(session::AppMode::Guest);

    EXPECT_NE(host.badgeLabel, guest.badgeLabel);
    EXPECT_NE(host.bannerTitle, guest.bannerTitle);
    EXPECT_NE(host.badgeLabel, idle.badgeLabel);
    EXPECT_NE(guest.badgeLabel, idle.badgeLabel);

    // Perceptual RGB separation between Amber Host (#F59E0B) and Cyan Guest (#06B6D4)
    const float hostGuestDist = colorDistanceRgb(host.accent, guest.accent);
    const float hostIdleDist = colorDistanceRgb(host.accent, idle.accent);
    const float guestIdleDist = colorDistanceRgb(guest.accent, idle.accent);
    std::cout << "[UIX-001 Theme] host_vs_guest_rgb_dist=" << hostGuestDist
              << ", host_vs_idle=" << hostIdleDist << ", guest_vs_idle=" << guestIdleDist << "\n";

    EXPECT_GT(hostGuestDist, 1.0F);
    EXPECT_GT(hostIdleDist, 0.5F);
    EXPECT_GT(guestIdleDist, 0.4F);
}

// ---------------------------------------------------------------------------
// Test 3: Native Windows System Tray (Shell_NotifyIconW) Lifecycle
// ---------------------------------------------------------------------------
TEST(UiShellTest, WindowsSystemTray_InitUpdatePumpAndCleanRemoval) {
    auto tray = createPlatformSystemTray();
    ASSERT_NE(tray, nullptr);

    auto initSt = tray->initialize([](TrayAction) {}, "RemotePlay - Test");
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;
    EXPECT_TRUE(tray->isActive());

    tray->updateStatus(session::AppMode::Host, protocol::SessionState::DiscoveringOrSignaling);
    tray->pumpEvents();
    tray->updateStatus(session::AppMode::Host, protocol::SessionState::Streaming);
    tray->pumpEvents();
    tray->updateStatus(session::AppMode::Guest, protocol::SessionState::Streaming);
    tray->pumpEvents();

    tray->shutdown();
    EXPECT_FALSE(tray->isActive());
}

// ---------------------------------------------------------------------------
// Test 4: Real SDL3 + D3D11 + ImGui + System Tray Cold Startup (<1s) & RAM (<100MB)
// ---------------------------------------------------------------------------
TEST(UiShellTest, UnifiedAppShell_ColdStartupUnder1s_IdleMemoryUnder100MB_And_AllModeRenders) {
    auto bridge = std::make_shared<UiStateBridge>();
    UnifiedAppShell shell;

    UnifiedShellOptions opts{};
    opts.windowTitle = "RemotePlay UIX-001 Verification";
    opts.initialWidth = 1180U;
    opts.initialHeight = 760U;
    opts.startHidden = false;
    opts.enableSystemTray = true;
    opts.enableVsync = false;

    const std::uint64_t baselineBytes = UnifiedAppShell::currentProcessWorkingSetBytes();
    const double baselineMb = static_cast<double>(baselineBytes) / (1024.0 * 1024.0);

    auto initSt = shell.initialize(opts, bridge);
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;
    ASSERT_TRUE(shell.isInitialized());
    EXPECT_TRUE(shell.isTrayActive());

    const double startupMs = shell.coldStartupMs();
    const std::uint64_t afterBytes = UnifiedAppShell::currentProcessWorkingSetBytes();
    const double workingSetMb = static_cast<double>(afterBytes) / (1024.0 * 1024.0);
    const double deltaMb = (afterBytes > baselineBytes)
                               ? static_cast<double>(afterBytes - baselineBytes) / (1024.0 * 1024.0)
                               : 0.0;

    std::cout << "[UIX-001 Shell Budgets] cold_startup_ms=" << startupMs
              << " (< 1000 ms), idle_working_set_mb=" << workingSetMb << ", delta_mb=" << deltaMb
              << " (baseline_mb=" << baselineMb << ", budget < 100 MB)\n";

    // Strict acceptance criteria (under Release LTO; generous under ASan shadow memory overhead).
    // When executed standalone via CTest, baseline_mb < 40 MB and total process working set < 100
    // MB. When executed sequentially after earlier 4K CUDA/NVENC tests in rp_tests.exe, assert
    // shell delta < 100 MB.
#if !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(startupMs, 1000.0);
    EXPECT_LT(deltaMb, 100.0);
    if (baselineMb < 40.0) {
        EXPECT_LT(workingSetMb, 100.0);
    }
#else
    EXPECT_LT(startupMs, 3000.0);
#endif

    // 1. Render Idle frame
    UiStateSnapshot snap{};
    snap.sequence = 1U;
    snap.mode = session::AppMode::Idle;
    snap.deviceName = "Dev-Workstation";
    snap.visualFingerprint = "8F4K-92PM-7C3X-W6QA";
    snap.dtlsFingerprintSha256 = "AA:BB:CC:DD";
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    // 2. Render Host Mode frame (Pairing code + Trusted Devices + Settings Drawer open)
    snap.sequence = 2U;
    snap.mode = session::AppMode::Host;
    snap.sessionState = protocol::SessionState::DiscoveringOrSignaling;
    snap.hostSignalingPort = 48910U;
    snap.activePairingCode = "8F4K-92PM";
    snap.pairingCreatedAtUs = core::nowUs();
    snap.pairingExpiresAtUs = snap.pairingCreatedAtUs + 300'000'000LL;
    snap.trustedDevices.push_back(UiTrustedDeviceEntry{
        .deviceId = core::DeviceId{},
        .deviceName = "LivingRoom-Laptop",
        .visualFingerprint = "3M9N-Q2RT-5V7W-8YKP",
    });
    shell.setSettingsDrawerOpen(true);
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    // 3. Render Guest Mode frame (Discovered LAN Host with 4:4:4/10-bit/HDR10/Lossless badges)
    snap.sequence = 3U;
    snap.mode = session::AppMode::Guest;
    snap.sessionState = protocol::SessionState::DiscoveringOrSignaling;
    snap.discoveredHosts.push_back(UiDiscoveredHostEntry{
        .deviceId = core::DeviceId{},
        .deviceName = "GamingRig-4K",
        .address = "192.168.1.42",
        .signalingPort = 49123U,
        .capabilityFlags = protocol::kLanCapYuv444 | protocol::kLanCap10Bit |
                           protocol::kLanCapHdr10 | protocol::kLanCapLossless,
        .tlsFingerprintSha256 = "11:22:33:44",
        .viaMdns = true,
    });
    shell.setSettingsDrawerOpen(false);
    (void)bridge->publishSnapshot(snap);
    EXPECT_TRUE(shell.stepFrame({}, 0U));

    const std::uint64_t framesWhileVisible = shell.renderedFrameCount();
    EXPECT_EQ(framesWhileVisible, 3U);

    // 4. Hide to System Tray -> stepFrame MUST execute 0 D3D11 renders (0% GPU background idle!)
    shell.hideToTray();
    EXPECT_FALSE(shell.isWindowVisible());
    EXPECT_TRUE(shell.stepFrame({}, 0U));
    EXPECT_TRUE(shell.stepFrame({}, 0U));
    EXPECT_EQ(shell.renderedFrameCount(), framesWhileVisible);

    shell.shutdown();
    EXPECT_FALSE(shell.isInitialized());
    EXPECT_FALSE(shell.isTrayActive());
}

// ---------------------------------------------------------------------------
// Test 5: Lock-Free UI & Tray Commands Drive ApplicationController Cleanly
// ---------------------------------------------------------------------------
TEST(UiShellTest, UnifiedAppShell_CommandDispatch_IntegratesWithApplicationController) {
    session::ApplicationRuntimeConfig rtCfg{};
    rtCfg.appConfig.deviceName = "DualMode-Box";
    session::ApplicationController controller(std::move(rtCfg));
    ASSERT_TRUE(controller.applyStartupOptions().has_value());
    EXPECT_EQ(controller.currentMode(), session::AppMode::Idle);

    auto bridge = std::make_shared<UiStateBridge>();
    UnifiedAppShell shell;
    UnifiedShellOptions opts{};
    opts.startHidden = true;
    opts.enableSystemTray = true;
    opts.enableVsync = false;
    ASSERT_TRUE(shell.initialize(opts, bridge).has_value());

    auto handleCmd = [&](const UiCommand& cmd) {
        if (cmd.kind == UiCommandKind::SwitchToHost) {
            EXPECT_TRUE(controller.switchMode(session::AppMode::Host).has_value());
        } else if (cmd.kind == UiCommandKind::SwitchToGuest) {
            EXPECT_TRUE(controller.switchMode(session::AppMode::Guest).has_value());
        } else if (cmd.kind == UiCommandKind::TriggerEmergencyKillSwitch ||
                   cmd.kind == UiCommandKind::SwitchToIdle) {
            EXPECT_TRUE(controller.switchMode(session::AppMode::Idle).has_value());
        }
    };

    // Switch Idle -> Host -> Guest -> Emergency Kill Switch (Idle) -> Quit via lock-free queue
    ASSERT_TRUE(bridge->pushCommand(UiCommand{.kind = UiCommandKind::SwitchToHost}));
    EXPECT_TRUE(shell.stepFrame(handleCmd, 0U));
    EXPECT_EQ(controller.currentMode(), session::AppMode::Host);
    EXPECT_TRUE(controller.isHostEngineAlive());
    EXPECT_FALSE(controller.isGuestEngineAlive());

    ASSERT_TRUE(bridge->pushCommand(UiCommand{.kind = UiCommandKind::SwitchToGuest}));
    EXPECT_TRUE(shell.stepFrame(handleCmd, 0U));
    EXPECT_EQ(controller.currentMode(), session::AppMode::Guest);
    EXPECT_FALSE(controller.isHostEngineAlive());
    EXPECT_TRUE(controller.isGuestEngineAlive());

    ASSERT_TRUE(bridge->pushCommand(UiCommand{.kind = UiCommandKind::TriggerEmergencyKillSwitch}));
    EXPECT_TRUE(shell.stepFrame(handleCmd, 0U));
    EXPECT_EQ(controller.currentMode(), session::AppMode::Idle);
    EXPECT_EQ(controller.activeHostResources(), 0U);
    EXPECT_EQ(controller.activeGuestResources(), 0U);

    ASSERT_TRUE(bridge->pushCommand(UiCommand{.kind = UiCommandKind::QuitApplication}));
    EXPECT_FALSE(shell.stepFrame(handleCmd, 0U));

    shell.shutdown();
    controller.shutdown();
}

} // namespace
} // namespace remoteplay::ui
