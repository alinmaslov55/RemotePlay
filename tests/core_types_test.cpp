#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"
#include "remoteplay/core/Permissions.hpp"

// Verify zero Windows / OS headers leak through public core headers.
#if defined(_WINDOWS_) || defined(WINAPI) || defined(ID3D11Texture2D)
#error "OS-specific headers leaked into public remoteplay/core headers!"
#endif

#include <gtest/gtest.h>
#include <unordered_set>

namespace {

using namespace remoteplay::core;

TEST(CoreTypesTest, ErrorCodeNamesAndResultPropagation) {
    EXPECT_EQ(errorCodeName(ErrorCode::Ok), "Ok");
    EXPECT_EQ(errorCodeName(ErrorCode::CaptureAccessLost), "CaptureAccessLost");
    EXPECT_EQ(errorCodeName(ErrorCode::PermissionDenied), "PermissionDenied");

    const Result<int> okVal = 42;
    ASSERT_TRUE(okVal.has_value());
    EXPECT_EQ(*okVal, 42);

    const Result<int> errVal = makeError(ErrorCode::Timeout, "frame timed out");
    ASSERT_FALSE(errVal.has_value());
    EXPECT_EQ(errVal.error().code, ErrorCode::Timeout);
    EXPECT_EQ(errVal.error().message, "frame timed out");
}

TEST(CoreTypesTest, DeviceIdAndSessionIdHexRoundTripAndHashing) {
    DeviceId emptyDev;
    EXPECT_TRUE(emptyDev.isZero());

    const std::string devHex = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const auto parsedDev = DeviceId::fromHex(devHex);
    ASSERT_TRUE(parsedDev.has_value());
    EXPECT_FALSE(parsedDev->isZero());
    EXPECT_EQ(parsedDev->toHex(), devHex);

    std::unordered_set<DeviceId> devSet;
    devSet.insert(*parsedDev);
    EXPECT_TRUE(devSet.contains(*parsedDev));

    EXPECT_FALSE(DeviceId::fromHex("short").has_value());
    EXPECT_FALSE(DeviceId::fromHex(std::string(64, 'z')).has_value());

    const std::string sessHex = "fedcba98765432100123456789abcdef";
    const auto parsedSess = SessionId::fromHex(sessHex);
    ASSERT_TRUE(parsedSess.has_value());
    EXPECT_EQ(parsedSess->toHex(), sessHex);
    EXPECT_FALSE(SessionId::fromHex("1234").has_value());
}

TEST(CoreTypesTest, PermissionFlagsPresetsAndRevocation) {
    auto perms = PermissionFlags::coOpGaming();
    EXPECT_TRUE(perms.has(Permission::ViewScreen));
    EXPECT_TRUE(perms.has(Permission::Audio));
    EXPECT_TRUE(perms.has(Permission::Gamepad));
    EXPECT_FALSE(perms.has(Permission::Keyboard));
    EXPECT_FALSE(perms.has(Permission::Mouse));

    perms.grant(Permission::Keyboard);
    EXPECT_TRUE(perms.has(Permission::Keyboard));

    perms.revokeAllInput();
    EXPECT_FALSE(perms.has(Permission::Keyboard));
    EXPECT_FALSE(perms.has(Permission::Mouse));
    EXPECT_FALSE(perms.has(Permission::Gamepad));
    EXPECT_TRUE(perms.has(Permission::ViewScreen));
    EXPECT_TRUE(perms.has(Permission::Audio));

    const auto full = PermissionFlags::fullRemoteGaming();
    EXPECT_TRUE(full.has(Permission::Keyboard));
    EXPECT_TRUE(full.has(Permission::Mouse));
    EXPECT_TRUE(full.has(Permission::Gamepad));
}

TEST(CoreTypesTest, ColorSpaceAndQualityPolicyDefaults) {
    const auto sdr = ColorSpaceInfo::sdrBt709Full444();
    EXPECT_EQ(sdr.primaries, ColorPrimaries::Bt709);
    EXPECT_EQ(sdr.range, ColorRange::Full);
    EXPECT_EQ(sdr.chroma, ChromaSubsampling::Yuv444);
    EXPECT_EQ(sdr.bitDepth, 8U);
    EXPECT_FALSE(sdr.hdr.enabled);

    const auto hdr = ColorSpaceInfo::hdr10Bt2020Full444();
    EXPECT_EQ(hdr.primaries, ColorPrimaries::Bt2020);
    EXPECT_EQ(hdr.transfer, TransferFunction::PqSt2084);
    EXPECT_EQ(hdr.bitDepth, 10U);
    EXPECT_TRUE(hdr.hdr.enabled);

    const QualityPolicy policy{};
    EXPECT_EQ(policy.preferredTier, QualityTier::BitExactLossless);
    EXPECT_EQ(policy.degradationAction, DegradationAction::HoldQualityAndWarn);
    EXPECT_TRUE(policy.requireNative1to1);
    EXPECT_TRUE(policy.preferLosslessAudio);
    EXPECT_FALSE(policy.allowSoftwareFallback);

    VideoProfile vp{};
    vp.refreshRateNumerator = 120000;
    vp.refreshRateDenominator = 1001;
    EXPECT_NEAR(vp.refreshRateHz(), 119.88, 0.01);
}

TEST(CoreTypesTest, NativeHandlesValidity) {
    NativeWindowHandle win{};
    EXPECT_FALSE(win.valid());

    int dummy = 0;
    win.ptr = &dummy;
    win.backend = WindowBackend::Win32Hwnd;
    EXPECT_TRUE(win.valid());

    NativeGpuTextureHandle tex{};
    tex.texture = &dummy;
    tex.backend = GpuBackend::D3D11;
    tex.pixelFormat = PixelFormat::Bgra8;
    tex.width = 1920;
    tex.height = 1080;
    EXPECT_TRUE(tex.valid());
}

} // namespace
