#include "remoteplay/guest/GuestEngine.hpp"
#include "remoteplay/host/HostEngine.hpp"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <memory>

#include "mocks/MockPlatformInterfaces.hpp"

namespace {

using ::testing::InSequence;
using ::testing::StrictMock;
using namespace remoteplay;

TEST(MockPipelineTest, HostEngineEnforcesStrictReverseDependencyTeardownOrder) {
    host::DefaultHostEngine engine;

    auto pad = std::make_unique<StrictMock<test::MockVirtualGamepad>>();
    auto injector = std::make_unique<StrictMock<test::MockInputInjector>>();
    auto audio = std::make_unique<StrictMock<test::MockAudioCapture>>();
    auto encoder = std::make_unique<StrictMock<test::MockVideoEncoder>>();
    auto capture = std::make_unique<StrictMock<test::MockVideoCapture>>();

    {
        InSequence seq;
        EXPECT_CALL(*pad, disconnect()).Times(1);
        EXPECT_CALL(*injector, releaseAllRemoteInputs()).Times(1);
        EXPECT_CALL(*audio, stop()).Times(1);
        EXPECT_CALL(*encoder, shutdown()).Times(1);
        EXPECT_CALL(*capture, shutdown()).Times(1);
    }

    engine.attachVideoCapture(std::move(capture));
    engine.attachVideoEncoder(std::move(encoder));
    engine.attachAudioCapture(std::move(audio));
    engine.attachInputInjector(std::move(injector));
    engine.attachVirtualGamepad(std::move(pad));

    host::HostStartOptions opts{};
    ASSERT_TRUE(engine.start(opts).has_value());
    EXPECT_EQ(engine.activeResourceCount(), 6U); // 1 socket + 5 attached subsystems

    engine.stop();
    EXPECT_FALSE(engine.isRunning());
    EXPECT_EQ(engine.activeResourceCount(), 0U);
}

TEST(MockPipelineTest, GuestEngineEnforcesStrictReverseDependencyTeardownOrder) {
    guest::DefaultGuestEngine engine;

    auto audio = std::make_unique<StrictMock<test::MockAudioRenderer>>();
    auto renderer = std::make_unique<StrictMock<test::MockVideoRenderer>>();
    auto decoder = std::make_unique<StrictMock<test::MockVideoDecoder>>();

    {
        InSequence seq;
        EXPECT_CALL(*audio, shutdown()).Times(1);
        EXPECT_CALL(*renderer, shutdown()).Times(1);
        EXPECT_CALL(*decoder, shutdown()).Times(1);
    }

    engine.attachVideoDecoder(std::move(decoder));
    engine.attachVideoRenderer(std::move(renderer));
    engine.attachAudioRenderer(std::move(audio));

    guest::GuestStartOptions opts{};
    ASSERT_TRUE(engine.start(opts).has_value());
    EXPECT_EQ(engine.activeResourceCount(), 4U); // 1 input hook + 3 attached subsystems

    engine.stop();
    EXPECT_FALSE(engine.isRunning());
    EXPECT_EQ(engine.activeResourceCount(), 0U);
}

} // namespace
