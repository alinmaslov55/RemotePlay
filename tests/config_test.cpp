#include "remoteplay/core/Config.hpp"

#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>

namespace {

using namespace remoteplay::core;

class ConfigTest : public ::testing::Test {
protected:
    void SetUp() override {
        tempDir_ = std::filesystem::temp_directory_path() / "remoteplay_fnd002_config_test";
        std::error_code ec;
        std::filesystem::remove_all(tempDir_, ec);
        std::filesystem::create_directories(tempDir_, ec);
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(tempDir_, ec);
    }

    std::filesystem::path tempDir_;
};

TEST_F(ConfigTest, AtomicSaveAndRoundTripLoadPreservesAllFields) {
    AppConfig original{};
    original.deviceName = "GamingRig-4K";
    original.defaultMode = StartupMode::Host;
    original.logLevel = LogLevel::Debug;
    original.video.width = 3840;
    original.video.height = 2160;
    original.video.refreshRateNumerator = 120;
    original.video.refreshRateDenominator = 1;
    original.video.codec = VideoCodec::Av1;
    original.video.colorSpace = ColorSpaceInfo::hdr10Bt2020Full444();
    original.video.constQp = 0;
    original.video.fecPercent = 15;
    original.audio.codec = AudioCodec::RawPcm;
    original.audio.channels = 6;
    original.audio.frameDurationUs = 2500;
    original.quality.preferredTier = QualityTier::BitExactLossless;
    original.quality.minimumTier = QualityTier::VisuallyLossless;
    original.quality.degradationAction = DegradationAction::HoldQualityAndWarn;
    original.host.defaultPermissions = PermissionFlags::fullRemoteGaming();
    original.host.lanDiscoveryPort = 51234;
    original.host.gameFocusGuard = true;
    original.guest.startFullscreen = true;
    original.network.signalingUrl = "wss://signal.example.com";
    original.network.stunServers = {"stun:stun1.example.com:3478", "stun:stun2.example.com:3478"};

    const auto cfgPath = tempDir_ / "nested" / "config.json";
    ASSERT_TRUE(saveConfigAtomic(cfgPath, original).has_value());

    // Overwrite atomically a second time and verify no leftover .tmp files exist
    original.deviceName = "GamingRig-4K-v2";
    ASSERT_TRUE(saveConfigAtomic(cfgPath, original).has_value());

    int tmpFiles = 0;
    for (const auto& entry : std::filesystem::directory_iterator(cfgPath.parent_path())) {
        if (entry.path().extension() == ".tmp") {
            ++tmpFiles;
        }
    }
    EXPECT_EQ(tmpFiles, 0);

    const auto loaded = loadConfig(cfgPath);
    ASSERT_TRUE(loaded.has_value()) << loaded.error().message;
    EXPECT_EQ(*loaded, original);
}

TEST_F(ConfigTest, LoadOrDefaultReturnsDefaultsWhenMissing) {
    const auto missingPath = tempDir_ / "does_not_exist.json";
    const auto loaded = loadConfigOrDefault(missingPath);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->schemaVersion, kCurrentConfigSchemaVersion);
    EXPECT_EQ(loaded->quality.preferredTier, QualityTier::BitExactLossless);
}

TEST_F(ConfigTest, RejectsMalformedJsonAndUnsupportedFutureSchemaVersion) {
    const auto badJsonPath = tempDir_ / "corrupt.json";
    {
        std::ofstream ofs(badJsonPath);
        ofs << "{ not valid json !!!";
    }
    const auto corruptRes = loadConfig(badJsonPath);
    ASSERT_FALSE(corruptRes.has_value());
    EXPECT_EQ(corruptRes.error().code, ErrorCode::ConfigParseError);

    const auto futureVerPath = tempDir_ / "future.json";
    {
        std::ofstream ofs(futureVerPath);
        ofs << R"({"schemaVersion": 999, "deviceName": "FuturePC"})";
    }
    const auto futureRes = loadConfig(futureVerPath);
    ASSERT_FALSE(futureRes.has_value());
    EXPECT_EQ(futureRes.error().code, ErrorCode::ConfigVersionUnsupported);
}

} // namespace
