#include "remoteplay/core/SingleInstance.hpp"

#include <chrono>
#include <future>
#include <gtest/gtest.h>

namespace {

using namespace remoteplay::core;

TEST(SingleInstanceTest, SameProfileBlockedWhileDifferentProfilesCoexist) {
    const std::string profileA = "rp_test_profile_a";
    const std::string profileB = "rp_test_profile_b";

    SingleInstanceGuard primaryA;
    const auto acqA1 = primaryA.acquire(profileA);
    ASSERT_TRUE(acqA1.has_value());
    EXPECT_TRUE(*acqA1);
    EXPECT_TRUE(primaryA.isPrimary());

    // Second instance with the exact same profile must detect primaryA.
    SingleInstanceGuard secondaryA;
    const auto acqA2 = secondaryA.acquire(profileA);
    ASSERT_TRUE(acqA2.has_value());
    EXPECT_FALSE(*acqA2);
    EXPECT_FALSE(secondaryA.isPrimary());

    // Distinct --profile value must succeed simultaneously for loopback testing.
    SingleInstanceGuard primaryB;
    const auto acqB = primaryB.acquire(profileB);
    ASSERT_TRUE(acqB.has_value());
    EXPECT_TRUE(*acqB);
    EXPECT_TRUE(primaryB.isPrimary());

    primaryA.release();
    primaryB.release();

    // After primaryA releases, a new acquisition of profileA succeeds.
    const auto reacquired = secondaryA.acquire(profileA);
    ASSERT_TRUE(reacquired.has_value());
    EXPECT_TRUE(*reacquired);
    secondaryA.release();
}

TEST(SingleInstanceTest, SecondaryForwardsActivationCommandOverIpc) {
    const std::string profile = "rp_test_ipc_pipe";

    SingleInstanceGuard primary;
    const auto acq = primary.acquire(profile);
    ASSERT_TRUE(acq.has_value());
    ASSERT_TRUE(*acq);

    std::promise<IpcActivationCommand> receivedPromise;
    auto receivedFuture = receivedPromise.get_future();

    const auto startSt = primary.startIpcServer(
        [&](const IpcActivationCommand& cmd) { receivedPromise.set_value(cmd); });
    ASSERT_TRUE(startSt.has_value()) << startSt.error().message;

    IpcActivationCommand sent{};
    sent.requestedMode = StartupMode::Guest;
    sent.connectCode = "8F4K-92LM";
    sent.bringToFront = true;

    const auto sendSt = SingleInstanceGuard::sendActivationToPrimary(profile, sent);
    ASSERT_TRUE(sendSt.has_value()) << sendSt.error().message;

    ASSERT_EQ(receivedFuture.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto received = receivedFuture.get();
    EXPECT_EQ(received, sent);

    primary.release();
}

} // namespace
