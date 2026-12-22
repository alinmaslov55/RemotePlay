#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/input/GuardedInputInjector.hpp"
#include "remoteplay/input/InputInjectorFactory.hpp"
#include "remoteplay/input/PipeSecurity.hpp"
#include "remoteplay/input/WindowsInputInjector.hpp"
#include "remoteplay/protocol/ElevationPipeProtocol.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/security/PermissionManager.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

#include "test_alloc_tracker.hpp"

namespace remoteplay::input {
namespace {

class SpyInjector final : public IInputInjector {
public:
    core::Status keyDown(std::uint16_t scancode, bool extended) override {
        ++keyCount;
        lastKey = scancode;
        lastExt = extended;
        return {};
    }
    core::Status keyUp(std::uint16_t scancode, bool extended) override {
        ++keyCount;
        lastKey = scancode;
        lastExt = extended;
        return {};
    }
    core::Status mouseMoveRelative(std::int32_t dx, std::int32_t dy) override {
        ++relCount;
        sumRelDx += dx;
        sumRelDy += dy;
        return {};
    }
    core::Status mouseMoveAbsolute(std::uint16_t x, std::uint16_t y, std::uint32_t mon) override {
        ++absCount;
        lastAbsX = x;
        lastAbsY = y;
        lastMonitor = mon;
        return {};
    }
    core::Status mouseButton(MouseButton btn, bool pressed) override {
        ++btnCount;
        lastButton = btn;
        lastPressed = pressed;
        return {};
    }
    core::Status mouseWheel(std::int16_t dx, std::int16_t dy) override {
        ++wheelCount;
        sumWheelDx += dx;
        sumWheelDy += dy;
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        ++releaseAllCount;
    }

    std::size_t keyCount{0};
    std::uint16_t lastKey{0};
    bool lastExt{false};
    std::size_t relCount{0};
    std::int64_t sumRelDx{0};
    std::int64_t sumRelDy{0};
    std::size_t absCount{0};
    std::uint16_t lastAbsX{0};
    std::uint16_t lastAbsY{0};
    std::uint32_t lastMonitor{0};
    std::size_t btnCount{0};
    MouseButton lastButton{MouseButton::Left};
    bool lastPressed{false};
    std::size_t wheelCount{0};
    std::int64_t sumWheelDx{0};
    std::int64_t sumWheelDy{0};
    std::size_t releaseAllCount{0};
};

class MockForegroundProvider final : public IForegroundWindowProvider {
public:
    void setState(std::uint32_t pid, std::string_view exe, std::string_view cls) {
        ForegroundWindowInfo next{};
        next.valid = (pid != 0U);
        next.hwndValue = 0x123456ULL;
        next.processId = pid;
        next.setProcessImageName(exe);
        next.setWindowClass(cls);
        std::lock_guard<std::mutex> lock(mutex_);
        current_ = next;
    }

    ForegroundWindowInfo queryForegroundWindow() const noexcept override {
        std::lock_guard<std::mutex> lock(mutex_);
        return current_;
    }

private:
    mutable std::mutex mutex_{};
    ForegroundWindowInfo current_{};
};

TEST(InputInjectorTest, PermissionManager_And_GuardedInjector_ZeroTrustEnforcement) {
    auto permMgr =
        std::make_shared<security::PermissionManager>(core::PermissionFlags::coOpGaming());
    auto spy = std::make_unique<SpyInjector>();
    auto* spyPtr = spy.get();

    GuardedInputInjector guarded(std::move(spy), permMgr);

    // Co-Op Gaming preset excludes Keyboard & Mouse -> all KBM events must be blocked cleanly
    ASSERT_TRUE(guarded.keyDown(0x11U, false).has_value());
    ASSERT_TRUE(guarded.mouseMoveRelative(25, -10).has_value());
    ASSERT_TRUE(guarded.mouseButton(MouseButton::Left, true).has_value());
    EXPECT_EQ(spyPtr->keyCount, 0U);
    EXPECT_EQ(spyPtr->relCount, 0U);
    EXPECT_EQ(spyPtr->btnCount, 0U);
    EXPECT_EQ(guarded.stats().blockedByPermission, 3U);

    // Grant FullRemoteGaming -> steady-state injection passes with zero heap allocations
    (void)permMgr->applyPreset(core::PermissionFlags::fullRemoteGaming());
    {
        remoteplay::test::ScopedAllocationCounter allocCounter;
        ASSERT_TRUE(guarded.keyDown(0x11U, false).has_value());
        ASSERT_TRUE(guarded.mouseMoveRelative(15, 20).has_value());
        ASSERT_TRUE(guarded.mouseButton(MouseButton::XButton2, true).has_value());
        ASSERT_TRUE(guarded.mouseWheel(0, 120).has_value());
        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(allocCounter.allocations(), 0U);
        }
    }
    EXPECT_EQ(spyPtr->keyCount, 1U);
    EXPECT_EQ(spyPtr->relCount, 1U);
    EXPECT_EQ(spyPtr->btnCount, 1U);
    EXPECT_EQ(spyPtr->wheelCount, 1U);
    EXPECT_EQ(spyPtr->lastButton, MouseButton::XButton2);

    // Revoking Mouse live must fire releaseAllRemoteInputs immediately and drop subsequent moves
    const std::size_t beforeReleases = spyPtr->releaseAllCount;
    (void)permMgr->revoke(core::Permission::Mouse);
    EXPECT_GT(spyPtr->releaseAllCount, beforeReleases);
    ASSERT_TRUE(guarded.mouseMoveRelative(100, 100).has_value());
    EXPECT_EQ(spyPtr->relCount, 1U);

    // SEC-005 emergency kill override halts remaining Keyboard input immediately too
    (void)permMgr->setEmergencyInputKill(true);
    ASSERT_TRUE(guarded.keyDown(0x1EU, false).has_value());
    EXPECT_EQ(spyPtr->keyCount, 1U);
}

TEST(InputInjectorTest, ForegroundWindowGuard_RestrictsToGameWindow_AndReleasesOnFocusSwitch) {
    auto permMgr =
        std::make_shared<security::PermissionManager>(core::PermissionFlags::fullRemoteGaming());
    auto mockFg = std::make_unique<MockForegroundProvider>();
    auto* fgPtr = mockFg.get();

    ForegroundGuardConfig fgCfg{};
    fgCfg.enabled = true;
    fgCfg.targetProcessId = 4242U;
    fgCfg.blockDesktopShellWindows = true;
    fgCfg.blockOwnProcessWindows = true;

    auto guard = std::make_shared<ForegroundWindowGuard>(fgCfg, std::move(mockFg));
    auto spy = std::make_unique<SpyInjector>();
    auto* spyPtr = spy.get();
    GuardedInputInjector guarded(std::move(spy), permMgr, guard);

    // 1. Target game foreground -> allowed
    fgPtr->setState(4242U, "ShooterGame.exe", "UnrealWindow");
    ASSERT_TRUE(guarded.keyDown(0x11U, false).has_value());
    ASSERT_TRUE(guarded.mouseMoveRelative(10, -5).has_value());
    EXPECT_EQ(spyPtr->keyCount, 1U);
    EXPECT_EQ(spyPtr->relCount, 1U);

    // 2. Host Alt-Tabs to desktop shell / Notepad -> blocked + immediate releaseAllRemoteInputs
    fgPtr->setState(1000U, "explorer.exe", "Progman");
    const std::size_t prevReleases = spyPtr->releaseAllCount;
    ASSERT_TRUE(guarded.keyDown(0x1EU, false).has_value());
    ASSERT_TRUE(guarded.mouseButton(MouseButton::Left, true).has_value());
    EXPECT_EQ(spyPtr->keyCount, 1U);
    EXPECT_EQ(spyPtr->btnCount, 0U);
    EXPECT_EQ(spyPtr->releaseAllCount, prevReleases + 1U);
    EXPECT_EQ(guarded.stats().guardAutoReleases, 1U);

    // 3. Name-based matching ("ShooterGame.exe") when targetProcessId == 0
    fgCfg.targetProcessId = 0U;
    fgCfg.targetProcessName = "shootergame.exe";
    guard->setConfig(fgCfg);
    fgPtr->setState(9999U, "ShooterGame.exe", "UnrealWindow");
    ASSERT_TRUE(guarded.keyUp(0x11U, false).has_value());
    EXPECT_EQ(spyPtr->keyCount, 2U);

    // 4. Switching to RemotePlay's own window must be blocked
    fgPtr->setState(::GetCurrentProcessId(), "remoteplay.exe", "SDL_app");
    ASSERT_TRUE(guarded.mouseWheel(0, 120).has_value());
    EXPECT_EQ(spyPtr->wheelCount, 0U);
}

TEST(InputInjectorTest, WindowsInputInjector_DirectSendInput_SubHalfMsLatency_And_ZeroAllocs) {
    InputInjectorConfig cfg{};
    cfg.forceDirectSendInputOnly = true;
    cfg.tryElevationServicePipe = false;
    WindowsInputInjector injector(cfg);

    // Warmup SendInput call (ensures kernel path loaded)
    ASSERT_TRUE(injector.mouseMoveRelative(0, 0).has_value());

    constexpr std::size_t kIterations = 200U;
    std::int64_t totalUs = 0;

    {
        remoteplay::test::ScopedAllocationCounter allocCounter;
        for (std::size_t i = 0; i < kIterations; ++i) {
            const std::int64_t t0 = core::nowUs();
            // Zero-delta relative move executes real Win32 SendInput(INPUT_MOUSE) without moving
            // cursor
            const auto st = injector.mouseMoveRelative(0, 0);
            const std::int64_t t1 = core::nowUs();
            ASSERT_TRUE(st.has_value()) << st.error().message;
            totalUs += (t1 - t0);
        }
        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(allocCounter.allocations(), 0U);
        }
    }

    const double avgMs = static_cast<double>(totalUs) / (static_cast<double>(kIterations) * 1000.0);
    RecordProperty("avg_sendinput_ms", std::to_string(avgMs));
    EXPECT_EQ(injector.stats().directInjects, kIterations + 1U);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(avgMs, 0.5); // Acceptance criterion: < 0.5 ms receive-to-OS-injection latency
#else
    EXPECT_LT(avgMs, 2.0);
#endif
}

TEST(InputInjectorTest, ElevationPipe_DaclLocked_ClientVerification_And_BinaryRoundTrip) {
    // Validate negative framing guards
    std::array<std::byte, protocol::kMaxElevationPipeFrameBytes> badBuf{};
    protocol::ElevationPipeFrameHeader badHdr{};
    std::span<const std::byte> badPayload{};
    EXPECT_FALSE(protocol::parseElevationPipeFrame(badBuf, badHdr, badPayload));

    const std::wstring pipeName =
        L"\\\\.\\pipe\\RemotePlayInputTest_" + std::to_wstring(::GetCurrentProcessId());

    LockedPipeSecurityAttributes attrs{};
    ASSERT_TRUE(createLockedPipeSecurityAttributes(attrs).has_value());
    auto pipeRes = createDaclLockedServerPipe(pipeName, attrs);
    ASSERT_TRUE(pipeRes.has_value()) << pipeRes.error().message;
    HANDLE serverPipe = static_cast<HANDLE>(*pipeRes);

    std::vector<protocol::InputWirePacket> receivedPackets;
    std::atomic<std::size_t> releaseAllMsgs{0U};
    PipeClientVerificationResult verification{};
    std::mutex srvMutex;

    std::jthread serverThread([&]() {
        OVERLAPPED ov{};
        ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        bool ok = (::ConnectNamedPipe(serverPipe, &ov) != FALSE);
        if (!ok && ::GetLastError() == ERROR_IO_PENDING && ov.hEvent != nullptr) {
            if (::WaitForSingleObject(ov.hEvent, 3000) == WAIT_OBJECT_0) {
                DWORD dummy = 0;
                ok = (::GetOverlappedResult(serverPipe, &ov, &dummy, FALSE) != FALSE);
            }
        }
        if (ov.hEvent != nullptr) {
            ::CloseHandle(ov.hEvent);
        }
        if (!ok) {
            return;
        }

        verification = verifyConnectedPipeClient(serverPipe, attrs, /*allowUnsignedDev=*/true);
        if (!verification.verified) {
            return;
        }

        std::array<std::byte, protocol::kMaxElevationPipeFrameBytes> rxBuf{};
        for (;;) {
            DWORD bytesRead = 0;
            if (::ReadFile(serverPipe, rxBuf.data(), static_cast<DWORD>(rxBuf.size()), &bytesRead,
                           nullptr) == FALSE ||
                bytesRead == 0) {
                break;
            }
            protocol::ElevationPipeFrameHeader hdr{};
            std::span<const std::byte> payload{};
            if (!protocol::parseElevationPipeFrame(
                    std::span<const std::byte>(rxBuf.data(), bytesRead), hdr, payload)) {
                continue;
            }
            if (hdr.op == protocol::ElevatedPipeOp::ReleaseAll) {
                releaseAllMsgs.fetch_add(1U, std::memory_order_relaxed);
            } else if (hdr.op == protocol::ElevatedPipeOp::InjectInput) {
                protocol::InputWirePacket pkt{};
                if (protocol::parseInputPacket(payload, pkt)) {
                    std::lock_guard<std::mutex> lock(srvMutex);
                    receivedPackets.push_back(pkt);
                }
            }
        }
        (void)::DisconnectNamedPipe(serverPipe);
    });

    // Give server a brief moment to arm ConnectNamedPipe
    ::Sleep(20);

    InputInjectorConfig clientCfg{};
    clientCfg.tryElevationServicePipe = true;
    clientCfg.forceDirectSendInputOnly = false;
    clientCfg.customPipeName = pipeName;

    {
        WindowsInputInjector client(clientCfg);
        ASSERT_TRUE(client.keyDown(0x11U, false).has_value());
        ASSERT_TRUE(client.mouseMoveRelative(12, -8).has_value());
        ASSERT_TRUE(client.mouseMoveAbsolute(32768U, 16384U, 0U).has_value());
        ASSERT_TRUE(client.mouseButton(MouseButton::XButton1, true).has_value());
        ASSERT_TRUE(client.mouseWheel(0, 120).has_value());
        client.releaseAllRemoteInputs();

        EXPECT_TRUE(client.stats().pipeConnected);
        EXPECT_EQ(client.stats().pipeInjects, 5U);
    }

    serverThread.join();
    ::CloseHandle(serverPipe);

    EXPECT_TRUE(verification.verified) << verification.rejectReason;
    EXPECT_EQ(verification.clientPid, static_cast<std::uint32_t>(::GetCurrentProcessId()));
    EXPECT_FALSE(verification.imagePathUtf8.empty());
    EXPECT_GE(releaseAllMsgs.load(std::memory_order_relaxed), 1U);

    ASSERT_EQ(receivedPackets.size(), 5U);
    ASSERT_TRUE(std::holds_alternative<protocol::KeyEventMessage>(receivedPackets[0]));
    EXPECT_EQ(std::get<protocol::KeyEventMessage>(receivedPackets[0]).scancode, 0x11U);
    ASSERT_TRUE(std::holds_alternative<protocol::MouseMoveRelMessage>(receivedPackets[1]));
    EXPECT_EQ(std::get<protocol::MouseMoveRelMessage>(receivedPackets[1]).dx, 12);
    ASSERT_TRUE(std::holds_alternative<protocol::MouseMoveAbsMessage>(receivedPackets[2]));
    EXPECT_EQ(std::get<protocol::MouseMoveAbsMessage>(receivedPackets[2]).normalizedX, 32768U);
    ASSERT_TRUE(std::holds_alternative<protocol::MouseButtonMessage>(receivedPackets[3]));
    EXPECT_EQ(std::get<protocol::MouseButtonMessage>(receivedPackets[3]).button,
              protocol::MouseButtonWire::XButton1);
    ASSERT_TRUE(std::holds_alternative<protocol::MouseWheelMessage>(receivedPackets[4]));
    EXPECT_EQ(std::get<protocol::MouseWheelMessage>(receivedPackets[4]).deltaY, 120);
}

} // namespace
} // namespace remoteplay::input
