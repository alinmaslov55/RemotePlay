#include "remoteplay/core/Version.hpp"
#include "remoteplay/guest/GuestStub.hpp"
#include "remoteplay/host/HostStub.hpp"
#include "remoteplay/input/InputStub.hpp"
#include "remoteplay/media/MediaStub.hpp"
#include "remoteplay/network/NetworkStub.hpp"
#include "remoteplay/protocol/ProtocolStub.hpp"
#include "remoteplay/security/SecurityStub.hpp"
#include "remoteplay/session/SessionStub.hpp"
#include "remoteplay/ui/UiStub.hpp"

#include <gtest/gtest.h>

namespace {

TEST(SmokeTest, CoreVersionIsNonEmpty) {
    EXPECT_EQ(remoteplay::core::versionString(), "0.1.0");
    EXPECT_EQ(remoteplay::protocol::wireProtocolVersion(), 1U);
}

TEST(SmokeTest, AllSubsystemsInitializeCleanly) {
    EXPECT_TRUE(remoteplay::security::initializeSecurity());
    EXPECT_FALSE(remoteplay::security::cryptoVersionString().empty());
    EXPECT_FALSE(remoteplay::media::opusVersionString().empty());
    EXPECT_FALSE(remoteplay::media::ffmpegVersionString().empty());
    EXPECT_TRUE(remoteplay::network::isNetworkSubsystemReady());
    EXPECT_TRUE(remoteplay::input::isInputSubsystemReady());
    EXPECT_GT(remoteplay::input::sdlVersion(), 0);
    EXPECT_TRUE(remoteplay::host::isHostEngineReady());
    EXPECT_TRUE(remoteplay::guest::isGuestEngineReady());
    EXPECT_FALSE(remoteplay::ui::imguiVersionString().empty());
    EXPECT_EQ(remoteplay::session::defaultMode(), remoteplay::session::AppMode::Idle);
}

} // namespace
