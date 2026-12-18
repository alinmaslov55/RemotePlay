#include "remoteplay/core/Clock.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"

#include <gtest/gtest.h>
#include <iostream>
#include <vector>

#include "test_alloc_tracker.hpp"

// clang-format off
#include <windows.h>
#include <d3d11.h>
// clang-format on

namespace {

using namespace remoteplay;

TEST(DxgiCaptureTest, EnumerateDisplaysDetectsActiveAdaptersAndMetadata) {
    auto gpuCtx = media::createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);

    const auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value()) << displaysRes.error().message;

    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached desktop monitors detected (headless environment).";
    }

    for (const auto& d : *displaysRes) {
        std::cout << "[CAP-001] Monitor " << d.monitorIndex << ": " << d.monitorName << " ("
                  << d.width << "x" << d.height << ") adapter='" << d.adapterName
                  << "' hdr=" << (d.colorSpace.hdr.enabled ? "yes" : "no") << "\n";
        EXPECT_GT(d.width, 0U);
        EXPECT_GT(d.height, 0U);
        EXPECT_FALSE(d.adapterName.empty());
        EXPECT_FALSE(d.monitorName.empty());
    }
}

TEST(DxgiCaptureTest, ZeroCopyCaptureVerifiesVramOnlySurfaceAndLatency) {
    auto gpuCtx = media::createPlatformGpuContext();
    const auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached desktop monitors detected.";
    }

    const auto initCtx = gpuCtx->initializeForMonitor(0);
    ASSERT_TRUE(initCtx.has_value()) << initCtx.error().message;
    ASSERT_TRUE(gpuCtx->isInitialized());
    ASSERT_TRUE(gpuCtx->nativeDevice().valid());

    auto capture = media::createPlatformVideoCapture();
    ASSERT_NE(capture, nullptr);

    media::VideoCaptureConfig cfg{};
    cfg.monitorIndex = 0;
    cfg.captureCursorMetadata = true;
    cfg.useInternalTextureRing = true;

    const auto initCap = capture->initialize(gpuCtx->nativeDevice(), cfg);
    if (!initCap.has_value() && initCap.error().code == core::ErrorCode::CaptureAccessLost) {
        GTEST_SKIP() << "DXGI Desktop Duplication unavailable in current session: "
                     << initCap.error().message;
    }
    ASSERT_TRUE(initCap.has_value()) << initCap.error().message;

    // Warm-up acquisition (allocates 3-slot VRAM ring once on first desktop frame)
    bool gotFrame = false;
    for (int attempt = 0; attempt < 20 && !gotFrame; ++attempt) {
        auto frameRes = capture->acquireFrame(16000);
        ASSERT_TRUE(frameRes.has_value()) << frameRes.error().message;
        if (frameRes->has_value()) {
            const auto& f = **frameRes;
            ASSERT_TRUE(f.surface.valid());
            EXPECT_EQ(f.surface.backend, core::GpuBackend::D3D11);
            EXPECT_NE(f.surface.pixelFormat, core::PixelFormat::Unknown);
            EXPECT_EQ(f.surface.width, gpuCtx->activeDisplay().width);
            EXPECT_EQ(f.surface.height, gpuCtx->activeDisplay().height);
            EXPECT_GT(f.captureTimestampUs, 0);

            // Prove captured texture is strictly VRAM-only (0 bytes copied to system RAM).
            auto* d3dTex = static_cast<ID3D11Texture2D*>(f.surface.texture);
            D3D11_TEXTURE2D_DESC desc{};
            d3dTex->GetDesc(&desc);
            EXPECT_EQ(desc.Usage, D3D11_USAGE_DEFAULT);
            EXPECT_EQ(desc.CPUAccessFlags, 0U);
            gotFrame = true;
        }
    }
    EXPECT_TRUE(gotFrame);

    // Measure steady-state zero-allocation & low-latency behavior (non-blocking polls + captures)
    std::int64_t totalCallUs = 0;
    constexpr int kSamples = 30;
    {
        test::ScopedAllocationCounter allocs;
        for (int i = 0; i < kSamples; ++i) {
            const auto t0 = core::nowUs();
            auto res = capture->acquireFrame(0); // non-blocking poll measures pure capture overhead
            const auto dtUs = core::nowUs() - t0;
            ASSERT_TRUE(res.has_value()) << res.error().message;
            totalCallUs += dtUs;
        }
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    const double avgUs = static_cast<double>(totalCallUs) / static_cast<double>(kSamples);
    std::cout << "[CAP-001] Steady-state zero-copy capture overhead avg=" << avgUs << " us\n";
    EXPECT_LE(avgUs, 1500.0);

    capture->shutdown();
    gpuCtx->shutdown();
    EXPECT_FALSE(gpuCtx->isInitialized());
}

TEST(DxgiCaptureTest, DualAdapterMismatchRejectedCleanlyWhenMultiAdapterPresent) {
    auto gpuCtx = media::createPlatformGpuContext();
    const auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());

    std::optional<std::uint32_t> otherAdapterMonitor;
    if (displaysRes->size() >= 2U) {
        const auto firstAdapter = (*displaysRes)[0].adapterIndex;
        for (const auto& d : *displaysRes) {
            if (d.adapterIndex != firstAdapter) {
                otherAdapterMonitor = d.monitorIndex;
                break;
            }
        }
    }

    if (!otherAdapterMonitor.has_value()) {
        GTEST_SKIP() << "Single-adapter display topology; skipping cross-adapter mismatch test.";
    }

    ASSERT_TRUE(gpuCtx->initializeForMonitor(0).has_value());

    auto capture = media::createPlatformVideoCapture();
    media::VideoCaptureConfig badCfg{};
    badCfg.monitorIndex = *otherAdapterMonitor;

    const auto mismatchRes = capture->initialize(gpuCtx->nativeDevice(), badCfg);
    ASSERT_FALSE(mismatchRes.has_value());
    EXPECT_EQ(mismatchRes.error().code, core::ErrorCode::InvalidArgument);

    // Now initialize GpuContext for the second adapter's monitor and verify it succeeds!
    ASSERT_TRUE(gpuCtx->initializeForMonitor(*otherAdapterMonitor).has_value());
    const auto okRes = capture->initialize(gpuCtx->nativeDevice(), badCfg);
    if (!okRes.has_value() && okRes.error().code == core::ErrorCode::CaptureAccessLost) {
        GTEST_SKIP() << "DXGI duplication unavailable on secondary monitor.";
    }
    ASSERT_TRUE(okRes.has_value()) << okRes.error().message;
    capture->shutdown();
    gpuCtx->shutdown();
}

TEST(DxgiCaptureTest, RepeatedInitShutdownCyclesReleaseAllResources) {
    auto gpuCtx = media::createPlatformGpuContext();
    const auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached desktop monitors detected.";
    }

    DWORD handlesBefore = 0;
    ASSERT_NE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesBefore), FALSE);

    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(gpuCtx->initializeForMonitor(0).has_value());
        auto capture = media::createPlatformVideoCapture();
        media::VideoCaptureConfig cfg{};
        cfg.monitorIndex = 0;
        const auto st = capture->initialize(gpuCtx->nativeDevice(), cfg);
        if (!st.has_value() && st.error().code == core::ErrorCode::CaptureAccessLost) {
            GTEST_SKIP() << "DXGI Desktop Duplication unavailable.";
        }
        ASSERT_TRUE(st.has_value()) << st.error().message;
        (void)capture->acquireFrame(1000);
        capture->shutdown();
        gpuCtx->shutdown();
    }

    DWORD handlesAfter = 0;
    ASSERT_NE(::GetProcessHandleCount(::GetCurrentProcess(), &handlesAfter), FALSE);
    EXPECT_LE(handlesAfter, handlesBefore + 32U);
}

} // namespace
