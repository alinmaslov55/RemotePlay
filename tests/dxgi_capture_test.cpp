#include "remoteplay/core/Clock.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <iostream>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

// clang-format off
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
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

TEST(DxgiCaptureTest, ActiveDesktopAnimation_HighRefresh_DirtyRects_ZeroAlloc_And_LowCpu) {
    auto gpuCtx = media::createPlatformGpuContext();
    const auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached desktop monitors detected.";
    }

    ASSERT_TRUE(gpuCtx->initializeForMonitor(0).has_value());
    const auto disp = gpuCtx->activeDisplay();
    const double monitorHz = static_cast<double>(disp.refreshRateNum) /
                             static_cast<double>(std::max<std::uint32_t>(1U, disp.refreshRateDen));

    auto capture = media::createPlatformVideoCapture();
    media::VideoCaptureConfig cfg{};
    cfg.monitorIndex = 0;
    cfg.captureCursorMetadata = true;
    cfg.useInternalTextureRing = true;
    cfg.skipStaticFrames = true;

    const auto initCap = capture->initialize(gpuCtx->nativeDevice(), cfg);
    if (!initCap.has_value() && initCap.error().code == core::ErrorCode::CaptureAccessLost) {
        GTEST_SKIP() << "DXGI Desktop Duplication unavailable: " << initCap.error().message;
    }
    ASSERT_TRUE(initCap.has_value()) << initCap.error().message;

    // Spawn a tiny temporary animated D3D11 Flip-Model window on a helper thread so DWM produces
    // genuine present notifications & dirty rectangles at native refresh rate (up to 240 Hz).
    std::atomic<bool> stopAnim{false};
    std::atomic<bool> animReady{false};
    std::jthread animThread([&]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = L"RemotePlayCap002AnimTestWnd";
        (void)::RegisterClassExW(&wc);

        HWND hwnd = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                      wc.lpszClassName, L"CAP002Anim", WS_POPUP | WS_VISIBLE,
                                      disp.desktopLeft + 16, disp.desktopTop + 16, 128, 128,
                                      nullptr, nullptr, wc.hInstance, nullptr);
        if (hwnd == nullptr) {
            animReady.store(true, std::memory_order_release);
            return;
        }

        Microsoft::WRL::ComPtr<ID3D11Device> animDev;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> animCtx;
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0U, nullptr, 0U,
                                       D3D11_SDK_VERSION, &animDev, &fl, &animCtx))) {
            ::DestroyWindow(hwnd);
            animReady.store(true, std::memory_order_release);
            return;
        }

        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory2> factory2;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> sc;
        if (FAILED(animDev.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2)))) {
            ::DestroyWindow(hwnd);
            animReady.store(true, std::memory_order_release);
            return;
        }

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = 128;
        scDesc.Height = 128;
        scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.SampleDesc.Count = 1;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

        if (FAILED(factory2->CreateSwapChainForHwnd(animDev.Get(), hwnd, &scDesc, nullptr, nullptr,
                                                    &sc))) {
            ::DestroyWindow(hwnd);
            animReady.store(true, std::memory_order_release);
            return;
        }

        animReady.store(true, std::memory_order_release);
        std::uint32_t frame = 0U;
        while (!stopAnim.load(std::memory_order_acquire)) {
            MSG msg{};
            while (::PeekMessageW(&msg, hwnd, 0, 0, PM_REMOVE)) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
            Microsoft::WRL::ComPtr<ID3D11Texture2D> bb;
            if (SUCCEEDED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) {
                Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
                if (SUCCEEDED(animDev->CreateRenderTargetView(bb.Get(), nullptr, &rtv))) {
                    const float c = static_cast<float>((frame++ * 17U) & 0xFFU) / 255.0F;
                    const float rgba[4] = {c, 1.0F - c, 0.5F, 1.0F};
                    animCtx->ClearRenderTargetView(rtv.Get(), rgba);
                    (void)sc->Present(1, 0); // Present at exact monitor VSync refresh rate!
                }
            }
        }
        sc.Reset();
        animCtx.Reset();
        animDev.Reset();
        ::DestroyWindow(hwnd);
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    });

    while (!animReady.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    // Warm up 5 frames so VRAM ring & metadata buffers are fully primed
    for (int warm = 0; warm < 20; ++warm) {
        auto r = capture->acquireFrame(20000);
        if (r.has_value() && r->has_value() && warm >= 5) {
            break;
        }
    }

    // Measure sustained active capture: FPS, active capture overhead, dirty rects, 0 allocs, <1%
    // CPU
    auto filetimeToUs = [](const FILETIME& ft) noexcept -> std::int64_t {
        ULARGE_INTEGER u{};
        u.LowPart = ft.dwLowDateTime;
        u.HighPart = ft.dwHighDateTime;
        return static_cast<std::int64_t>(u.QuadPart / 10ULL);
    };

    FILETIME ct0{}, et0{}, kt0{}, ut0{};
    ::GetThreadTimes(::GetCurrentThread(), &ct0, &et0, &kt0, &ut0);
    const std::int64_t tStartUs = core::nowUs();

    std::uint32_t capturedCount = 0U;
    std::uint32_t withDirtyRects = 0U;
    std::int64_t activeCopyUsTotal = 0;

    {
        test::ScopedAllocationCounter allocs;
        while (capturedCount < 60U && (core::nowUs() - tStartUs) < 1'500'000LL) {
            auto r = capture->acquireFrame(25000U);
            ASSERT_TRUE(r.has_value()) << r.error().message;
            if (r->has_value()) {
                const auto& f = **r;
                if (f.dirtyRectCount > 0U) {
                    ++withDirtyRects;
                }
                const std::int64_t dt = core::nowUs() - f.captureTimestampUs;
                if (dt >= 0 && dt < 50'000LL) {
                    activeCopyUsTotal += dt;
                }
                ++capturedCount;
            }
        }
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    const std::int64_t wallUs = std::max<std::int64_t>(1LL, core::nowUs() - tStartUs);
    FILETIME ct1{}, et1{}, kt1{}, ut1{};
    ::GetThreadTimes(::GetCurrentThread(), &ct1, &et1, &kt1, &ut1);

    stopAnim.store(true, std::memory_order_release);
    animThread.join();

    const std::int64_t threadCpuUs =
        (filetimeToUs(kt1) - filetimeToUs(kt0)) + (filetimeToUs(ut1) - filetimeToUs(ut0));
    const unsigned int logicalCores = std::max(1U, std::thread::hardware_concurrency());
    const double systemCpuPct =
        (static_cast<double>(threadCpuUs) /
         (static_cast<double>(wallUs) * static_cast<double>(logicalCores))) *
        100.0;
    const double measuredFps =
        static_cast<double>(capturedCount) / (static_cast<double>(wallUs) / 1'000'000.0);

    const double avgPresentToCaptureMs =
        (capturedCount > 0U)
            ? (static_cast<double>(activeCopyUsTotal) / static_cast<double>(capturedCount) / 1000.0)
            : 0.0;

    std::cout << "[CAP-002 Live Active Capture] monitor=" << disp.width << "x" << disp.height << "@"
              << monitorHz << "Hz, captured=" << capturedCount << ", fps=" << measuredFps
              << ", avg_present_to_cap_ms=" << avgPresentToCaptureMs
              << ", dirty_frames=" << withDirtyRects << ", capture_cpu_pct=" << systemCpuPct
              << "%\n";

    EXPECT_GE(capturedCount, 30U);
    EXPECT_GT(withDirtyRects, 0U);
    if (monitorHz >= 120.0) {
        EXPECT_GE(measuredFps, 120.0);
    }
    EXPECT_LT(systemCpuPct, 1.0);

    capture->shutdown();
    gpuCtx->shutdown();
}

TEST(DxgiCaptureTest, LiveDxgiRecover_CompletesUnder200MsRepeatedly) {
    auto gpuCtx = media::createPlatformGpuContext();
    const auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached desktop monitors detected.";
    }

    ASSERT_TRUE(gpuCtx->initializeForMonitor(0).has_value());
    auto capture = media::createPlatformVideoCapture();
    media::VideoCaptureConfig cfg{};
    cfg.monitorIndex = 0;

    const auto initCap = capture->initialize(gpuCtx->nativeDevice(), cfg);
    if (!initCap.has_value() && initCap.error().code == core::ErrorCode::CaptureAccessLost) {
        GTEST_SKIP() << "DXGI Desktop Duplication unavailable: " << initCap.error().message;
    }
    ASSERT_TRUE(initCap.has_value()) << initCap.error().message;

    double maxRecoveryMs = 0.0;
    for (int i = 0; i < 5; ++i) {
        auto rec = capture->recover(180U);
        ASSERT_TRUE(rec.has_value()) << rec.error().message;
        EXPECT_TRUE(rec->recovered);
        EXPECT_FALSE(rec->deviceRemoved);
        EXPECT_LT(rec->recoveryMs, 200.0);
        maxRecoveryMs = std::max(maxRecoveryMs, rec->recoveryMs);
    }

    std::cout << "[CAP-002 Live DXGI Recover x5] max_recovery_ms=" << maxRecoveryMs
              << " (< 200 ms)\n";

    capture->shutdown();
    gpuCtx->shutdown();
}

} // namespace
