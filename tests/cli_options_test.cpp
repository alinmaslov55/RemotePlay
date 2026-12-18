#include "remoteplay/core/CliOptions.hpp"

#include <gtest/gtest.h>
#include <vector>

namespace {

using namespace remoteplay::core;

TEST(CliOptionsTest, DefaultsWhenNoArgumentsPassed) {
    const char* argv[] = {"remoteplay"};
    const auto res = parseCliOptions(1, argv);
    ASSERT_TRUE(res.has_value());
    EXPECT_FALSE(res->mode.has_value());
    EXPECT_FALSE(res->headlessHost);
    EXPECT_EQ(res->profile, "default");
    EXPECT_TRUE(res->connectCode.empty());
    EXPECT_FALSE(res->allowLoopback);
}

TEST(CliOptionsTest, ParsesHostGuestHeadlessProfileConnectAndLoopbackFlags) {
    {
        const char* argv[] = {"remoteplay", "--headless-host", "--profile=host_dev",
                              "--allow-loopback"};
        const auto res = parseCliOptions(4, argv);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_TRUE(res->headlessHost);
        EXPECT_EQ(res->mode, StartupMode::Host);
        EXPECT_EQ(res->profile, "host_dev");
        EXPECT_TRUE(res->allowLoopback);
    }

    {
        const char* argv[] = {"remoteplay", "--connect", "8F4K-92LM", "--profile", "guest-1"};
        const auto res = parseCliOptions(5, argv);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(res->mode, StartupMode::Guest);
        EXPECT_EQ(res->connectCode, "8F4K-92LM");
        EXPECT_EQ(res->profile, "guest-1");
    }

    {
        const char* argv[] = {"remoteplay", "--mode=host", "--config=C:\\temp\\custom.json"};
        const auto res = parseCliOptions(3, argv);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(res->mode, StartupMode::Host);
        EXPECT_EQ(res->configPath, std::filesystem::path("C:\\temp\\custom.json"));
    }
}

TEST(CliOptionsTest, RejectsConflictingAndInvalidArguments) {
    {
        const char* argv[] = {"remoteplay", "--headless-host", "--mode=guest"};
        const auto res = parseCliOptions(3, argv);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument);
    }

    {
        const char* argv[] = {"remoteplay", "--mode=host", "--connect=8F4K-92LM"};
        const auto res = parseCliOptions(3, argv);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument);
    }

    {
        const char* argv[] = {"remoteplay", "--profile=../escape"};
        const auto res = parseCliOptions(2, argv);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument);
    }

    {
        const char* argv[] = {"remoteplay", "--unknown-flag"};
        const auto res = parseCliOptions(2, argv);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, ErrorCode::InvalidArgument);
    }
}

} // namespace
