#include "remoteplay/session/ApplicationController.hpp"

#include <atomic>
#include <chrono>
#include <gtest/gtest.h>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

using namespace remoteplay;

struct EngineLifecycleStats {
    std::atomic<int> liveHostInstances{0};
    std::atomic<int> liveGuestInstances{0};
    std::atomic<int> liveHostResources{0};
    std::atomic<int> liveGuestResources{0};
    bool failNextHostStart{false};
    bool failNextGuestStart{false};
};

class InstrumentedHostEngine final : public host::IHostEngine {
public:
    explicit InstrumentedHostEngine(EngineLifecycleStats& stats) : stats_(stats) {
        ++stats_.liveHostInstances;
    }

    ~InstrumentedHostEngine() override {
        stop();
        --stats_.liveHostInstances;
    }

    core::Status start(const host::HostStartOptions& options) override {
        if (stats_.failNextHostStart) {
            stats_.failNextHostStart = false;
            return core::makeError(core::ErrorCode::CaptureFailed, "simulated capture failure");
        }
        running_ = true;
        port_ = options.config.host.lanDiscoveryPort;
        resources_ = 4; // capture + encoder + virtual gamepad + listening socket
        stats_.liveHostResources += 4;
        return {};
    }

    void stop() noexcept override {
        if (resources_ > 0) {
            stats_.liveHostResources -= static_cast<int>(resources_);
            resources_ = 0;
        }
        running_ = false;
        port_ = 0;
    }

    bool isRunning() const noexcept override {
        return running_;
    }

    std::size_t activeResourceCount() const noexcept override {
        return resources_;
    }

    std::string_view activePairingCode() const noexcept override {
        return "HOST-9999";
    }

    std::uint16_t listeningPort() const noexcept override {
        return port_;
    }

private:
    EngineLifecycleStats& stats_;
    bool running_{false};
    std::uint16_t port_{0};
    std::size_t resources_{0};
};

class InstrumentedGuestEngine final : public guest::IGuestEngine {
public:
    explicit InstrumentedGuestEngine(EngineLifecycleStats& stats) : stats_(stats) {
        ++stats_.liveGuestInstances;
    }

    ~InstrumentedGuestEngine() override {
        stop();
        --stats_.liveGuestInstances;
    }

    core::Status start(const guest::GuestStartOptions&) override {
        if (stats_.failNextGuestStart) {
            stats_.failNextGuestStart = false;
            return core::makeError(core::ErrorCode::DecoderError, "simulated decoder failure");
        }
        running_ = true;
        resources_ = 3; // decoder + swapchain + input hook
        stats_.liveGuestResources += 3;
        return {};
    }

    void stop() noexcept override {
        disconnect();
        if (resources_ > 0) {
            stats_.liveGuestResources -= static_cast<int>(resources_);
            resources_ = 0;
        }
        running_ = false;
    }

    core::Status connect(const guest::ConnectTarget&) override {
        if (!running_) {
            return core::makeError(core::ErrorCode::NotInitialized, "not running");
        }
        connected_ = true;
        return {};
    }

    void disconnect() noexcept override {
        connected_ = false;
    }

    bool isRunning() const noexcept override {
        return running_;
    }

    bool isConnected() const noexcept override {
        return connected_;
    }

    std::size_t activeResourceCount() const noexcept override {
        return resources_;
    }

private:
    EngineLifecycleStats& stats_;
    bool running_{false};
    bool connected_{false};
    std::size_t resources_{0};
};

TEST(ApplicationControllerTest, FiftyConsecutiveModeSwitchesCompleteFastWithZeroLeaks) {
    EngineLifecycleStats stats{};
    session::ApplicationRuntimeConfig cfg{};
    cfg.hostFactory = [&stats]() { return std::make_unique<InstrumentedHostEngine>(stats); };
    cfg.guestFactory = [&stats]() { return std::make_unique<InstrumentedGuestEngine>(stats); };

    session::ApplicationController controller(std::move(cfg));

#ifdef _WIN32
    DWORD handlesBefore = 0;
    ASSERT_NE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesBefore), FALSE);
#endif

    constexpr int kSwitchCount = 50;
    for (int i = 0; i < kSwitchCount; ++i) {
        const auto target = (i % 2 == 0) ? session::AppMode::Host : session::AppMode::Guest;

        const auto t0 = std::chrono::steady_clock::now();
        const auto st = controller.switchMode(target);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();

        ASSERT_TRUE(st.has_value()) << st.error().message;
        EXPECT_LT(elapsedMs, 500);
        EXPECT_EQ(controller.currentMode(), target);

        if (target == session::AppMode::Host) {
            EXPECT_TRUE(controller.isHostEngineAlive());
            EXPECT_FALSE(controller.isGuestEngineAlive());
            EXPECT_EQ(stats.liveHostInstances.load(), 1);
            EXPECT_EQ(stats.liveGuestInstances.load(), 0);
            EXPECT_EQ(stats.liveGuestResources.load(), 0);
            EXPECT_GT(controller.activeHostResources(), 0U);
            EXPECT_EQ(controller.activeGuestResources(), 0U);
        } else {
            // Acceptance criterion: zero Host sockets/capture handles exist in Guest mode.
            EXPECT_TRUE(controller.isGuestEngineAlive());
            EXPECT_FALSE(controller.isHostEngineAlive());
            EXPECT_EQ(stats.liveHostInstances.load(), 0);
            EXPECT_EQ(stats.liveHostResources.load(), 0);
            EXPECT_EQ(controller.activeHostResources(), 0U);
            EXPECT_EQ(stats.liveGuestInstances.load(), 1);
            EXPECT_GT(controller.activeGuestResources(), 0U);
        }
    }

    controller.shutdown();
    EXPECT_EQ(controller.currentMode(), session::AppMode::Idle);
    EXPECT_EQ(stats.liveHostInstances.load(), 0);
    EXPECT_EQ(stats.liveGuestInstances.load(), 0);
    EXPECT_EQ(stats.liveHostResources.load(), 0);
    EXPECT_EQ(stats.liveGuestResources.load(), 0);

#ifdef _WIN32
    DWORD handlesAfter = 0;
    ASSERT_NE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesAfter), FALSE);
    EXPECT_LE(handlesAfter, handlesBefore + 4U);
#endif
}

TEST(ApplicationControllerTest, FailedModeStartRollsBackCleanlyToIdle) {
    EngineLifecycleStats stats{};
    stats.failNextHostStart = true;

    session::ApplicationRuntimeConfig cfg{};
    cfg.hostFactory = [&stats]() { return std::make_unique<InstrumentedHostEngine>(stats); };
    cfg.guestFactory = [&stats]() { return std::make_unique<InstrumentedGuestEngine>(stats); };

    session::ApplicationController controller(std::move(cfg));
    const auto st = controller.switchMode(session::AppMode::Host);
    ASSERT_FALSE(st.has_value());
    EXPECT_EQ(st.error().code, core::ErrorCode::CaptureFailed);
    EXPECT_EQ(controller.currentMode(), session::AppMode::Idle);
    EXPECT_EQ(stats.liveHostInstances.load(), 0);
    EXPECT_EQ(stats.liveHostResources.load(), 0);
}

TEST(ApplicationControllerTest, SelfLoopProtectionBlocksUnlessDeveloperFlagSet) {
    const auto localId =
        core::DeviceId::fromHex("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    ASSERT_TRUE(localId.has_value());

    // 1. Default mode (allowLoopback = false) blocks all 3 self-loop vectors.
    {
        session::ApplicationRuntimeConfig cfg{};
        cfg.localDeviceId = *localId;
        cfg.cliOptions.allowLoopback = false;
        session::ApplicationController controller(std::move(cfg));
        controller.registerLocalAdvertisedPairingCode("8F4K-92LM");

        guest::ConnectTarget sameDevice{};
        sameDevice.hostAddress = "192.168.1.50";
        sameDevice.targetDeviceId = *localId;
        const auto r1 = controller.connectToHost(sameDevice);
        ASSERT_FALSE(r1.has_value());
        EXPECT_EQ(r1.error().code, core::ErrorCode::SelfLoopBlocked);

        guest::ConnectTarget loopbackAddr{};
        loopbackAddr.hostAddress = "127.0.0.1";
        const auto r2 = controller.connectToHost(loopbackAddr);
        ASSERT_FALSE(r2.has_value());
        EXPECT_EQ(r2.error().code, core::ErrorCode::SelfLoopBlocked);

        guest::ConnectTarget sameCode{};
        sameCode.pairingCode = "8F4K-92LM";
        const auto r3 = controller.connectToHost(sameCode);
        ASSERT_FALSE(r3.has_value());
        EXPECT_EQ(r3.error().code, core::ErrorCode::SelfLoopBlocked);
    }

    // 2. Developer opt-in (allowLoopback = true) permits loopback connection.
    {
        session::ApplicationRuntimeConfig cfg{};
        cfg.localDeviceId = *localId;
        cfg.cliOptions.allowLoopback = true;
        session::ApplicationController controller(std::move(cfg));

        guest::ConnectTarget loopbackAddr{};
        loopbackAddr.hostAddress = "127.0.0.1";
        const auto res = controller.connectToHost(loopbackAddr);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(controller.currentMode(), session::AppMode::Guest);
        EXPECT_FALSE(controller.isHostEngineAlive());
    }
}

TEST(ApplicationControllerTest, HandlesSecondaryIpcActivationCommand) {
    session::ApplicationRuntimeConfig cfg{};
    session::ApplicationController controller(std::move(cfg));

    core::IpcActivationCommand cmd{};
    cmd.requestedMode = core::StartupMode::Guest;
    cmd.connectCode = "ABCD-1234";

    const auto st = controller.handleIpcActivation(cmd);
    ASSERT_TRUE(st.has_value()) << st.error().message;
    EXPECT_EQ(controller.currentMode(), session::AppMode::Guest);
    EXPECT_TRUE(controller.isGuestEngineAlive());
    EXPECT_FALSE(controller.isHostEngineAlive());
}

} // namespace
