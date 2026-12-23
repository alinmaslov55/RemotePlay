#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/media/CaptureTargets.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

#ifdef _WIN32
// clang-format off
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
// clang-format on
#endif

namespace remoteplay::tests {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] core::DeviceId makeId(std::uint8_t fill) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> bytes{};
    bytes.fill(fill);
    return core::DeviceId(bytes);
}

#ifdef _WIN32
// ---------------------------------------------------------------------------
// Test 1: WGC Zero-Copy Monitor Capture on Optimus Discrete GPU + Live NVENC
// ---------------------------------------------------------------------------
TEST(Cap004WgcCaptureTest, WgcMonitorCapture_OptimusDiscreteGpuZeroCopy_And_DirectNvencEncode) {
    if (!media::isWindowsGraphicsCaptureSupported()) {
        GTEST_SKIP() << "Windows.Graphics.Capture not supported in this environment.";
    }

    auto gpuCtx = media::createPlatformGpuContext();
    auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached monitors detected.";
    }

    const auto& mon0 = (*displaysRes)[0];

    // Probe all hardware encoders to locate discrete GPU (e.g. NVIDIA RTX on Optimus laptops)
    media::EncoderCapabilityRegistry reg;
    (void)reg.probeAllAdapters();
    const auto* bestEnc = reg.selectBestHardwareEncoder();

    const std::uint32_t targetAdapter =
        (bestEnc != nullptr) ? bestEnc->adapterIndex : mon0.adapterIndex;
    const bool isOptimusHybrid = (bestEnc != nullptr && bestEnc->adapterIndex != mon0.adapterIndex);

    ASSERT_TRUE(gpuCtx->initializeForAdapter(targetAdapter).has_value());
    auto* d3dDev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3dDev, nullptr);

    auto wgc = media::createWgcVideoCapture();
    ASSERT_NE(wgc, nullptr);

    media::VideoCaptureConfig cfg{};
    cfg.backend = media::VideoCaptureBackend::WindowsGraphicsCapture;
    cfg.monitorIndex = 0U;
    cfg.captureCursorMetadata = true;
    cfg.disableCaptureBorder = true;
    cfg.useInternalTextureRing = true;

    const auto initSt = wgc->initialize(gpuCtx->nativeDevice(), cfg);
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

    // Acquire warm-up frame and prove it lives natively in VRAM on the discrete GPU device
    core::GpuVideoFrame captured{};
    bool gotFrame = false;
    for (int attempt = 0; attempt < 25 && !gotFrame; ++attempt) {
        auto r = wgc->acquireFrame(50000U);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        if (r->has_value()) {
            captured = **r;
            gotFrame = true;
        }
    }
    ASSERT_TRUE(gotFrame);
    ASSERT_TRUE(captured.surface.valid());
    EXPECT_EQ(captured.surface.width, mon0.width);
    EXPECT_EQ(captured.surface.height, mon0.height);

    auto* tex = static_cast<ID3D11Texture2D*>(captured.surface.texture);
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    EXPECT_EQ(td.Usage, D3D11_USAGE_DEFAULT);
    EXPECT_EQ(td.CPUAccessFlags, 0U);

    // Prove captured texture belongs directly to the discrete GPU ID3D11Device (0 cross-adapter
    // shared-handle failures on Optimus laptops!)
    Microsoft::WRL::ComPtr<ID3D11Device> ownerDev;
    tex->GetDevice(&ownerDev);
    EXPECT_EQ(ownerDev.Get(), d3dDev);

    // Zero steady-state allocations during acquisition polls
    {
        test::ScopedAllocationCounter allocs;
        for (int i = 0; i < 10; ++i) {
            auto r = wgc->acquireFrame(1000U);
            ASSERT_TRUE(r.has_value()) << r.error().message;
        }
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    // Direct zero-copy NVENC encode on the exact same discrete ID3D11Device (when NVIDIA present)
    std::size_t nvencBytes = 0U;
    if (bestEnc != nullptr && bestEnc->vendor == media::EncoderVendor::NvidiaNvenc) {
        auto encoder = media::createPlatformVideoEncoder(media::EncoderVendor::NvidiaNvenc);
        ASSERT_NE(encoder, nullptr);
        core::VideoProfile vp{};
        vp.codec = core::VideoCodec::Hevc;
        vp.width = captured.surface.width;
        vp.height = captured.surface.height;
        vp.refreshRateNumerator = 60000U;
        vp.refreshRateDenominator = 1000U;
        vp.bitrateKbps = 40000U;
        vp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        vp.colorSpace.bitDepth = 8U;
        if (encoder->initialize(gpuCtx->nativeDevice(), vp).has_value()) {
            media::EncodeHints hints{};
            hints.forceIdr = true;
            auto encSt = encoder->encode(captured, hints, [&](const core::EncodedVideoPacket& pkt) {
                nvencBytes += pkt.payload.size();
            });
            EXPECT_TRUE(encSt.has_value()) << encSt.error().message;
            EXPECT_GT(nvencBytes, 0U);
            encoder->shutdown();
        }
    }

    std::cout << "[CAP-004 WGC Monitor] optimus_hybrid=" << (isOptimusHybrid ? "yes" : "no")
              << ", display_adapter='" << mon0.adapterName << "', wgc_device_adapter='"
              << gpuCtx->activeDisplay().adapterName << "', frame=" << captured.surface.width << "x"
              << captured.surface.height << ", direct_nvenc_bytes=" << nvencBytes << "\n";

    wgc->shutdown();
    gpuCtx->shutdown();
}

// ---------------------------------------------------------------------------
// Test 2: WGC Single-Window Capture, IsBorderRequired(false), Resize & Close
// ---------------------------------------------------------------------------
TEST(Cap004WgcCaptureTest, WgcWindowCapture_SingleWindowBorderless_ResizeAndClose) {
    if (!media::isWindowsGraphicsCaptureSupported()) {
        GTEST_SKIP() << "Windows.Graphics.Capture not supported in this environment.";
    }

    auto gpuCtx = media::createPlatformGpuContext();
    auto displaysRes = gpuCtx->enumerateDisplays();
    if (!displaysRes.has_value() || displaysRes->empty()) {
        GTEST_SKIP() << "No attached monitors detected.";
    }
    ASSERT_TRUE(gpuCtx->initializeForMonitor(0U).has_value());

    // Create a visible top-level Win32 window on a helper thread pumping WM_PAINT
    std::atomic<HWND> createdHwnd{nullptr};
    std::atomic<bool> resizeTo480{false};
    std::atomic<bool> closeWnd{false};
    std::atomic<bool> stopThread{false};

    std::jthread wndThread([&]() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_ACTIVECAPTION + 1);
        wc.lpszClassName = L"RemotePlayCap004WinCapTest";
        (void)::RegisterClassExW(&wc);

        HWND hwnd = ::CreateWindowExW(0U, wc.lpszClassName, L"RemotePlay CAP-004 Single Window",
                                      WS_POPUP | WS_VISIBLE, 80, 80, 320, 240, nullptr, nullptr,
                                      wc.hInstance, nullptr);
        createdHwnd.store(hwnd, std::memory_order_release);
        if (hwnd == nullptr) {
            return;
        }

        bool resized = false;
        while (!stopThread.load(std::memory_order_acquire)) {
            if (!resized && resizeTo480.load(std::memory_order_acquire)) {
                ::SetWindowPos(hwnd, nullptr, 80, 80, 480, 360,
                               SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                resized = true;
            }
            if (closeWnd.load(std::memory_order_acquire) && ::IsWindow(hwnd)) {
                ::DestroyWindow(hwnd);
                hwnd = nullptr;
            }
            if (hwnd != nullptr) {
                ::InvalidateRect(hwnd, nullptr, TRUE);
                ::UpdateWindow(hwnd);
            }
            MSG msg{};
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
            std::this_thread::sleep_for(8ms);
        }

        if (hwnd != nullptr && ::IsWindow(hwnd)) {
            ::DestroyWindow(hwnd);
        }
        ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
    });

    const auto waitCreate = std::chrono::steady_clock::now() + 2s;
    while (createdHwnd.load(std::memory_order_acquire) == nullptr &&
           std::chrono::steady_clock::now() < waitCreate) {
        std::this_thread::sleep_for(5ms);
    }
    HWND hwnd = createdHwnd.load(std::memory_order_acquire);
    ASSERT_NE(hwnd, nullptr);

    // 1. Verify window enumeration finds our test window
    const auto allWindows = media::enumerateCapturableWindows(false);
    const bool foundInEnum = std::any_of(allWindows.begin(), allWindows.end(),
                                         [&](const auto& w) { return w.handle.ptr == hwnd; });
    EXPECT_TRUE(foundInEnum);

    // 2. Capture single window via WGC with IsBorderRequired(false)
    auto wgc = media::createWgcVideoCapture();
    media::VideoCaptureConfig cfg{};
    cfg.backend = media::VideoCaptureBackend::WindowsGraphicsCapture;
    cfg.targetWindow.ptr = hwnd;
    cfg.targetWindow.backend = core::WindowBackend::Win32Hwnd;
    cfg.disableCaptureBorder = true;
    cfg.captureCursorMetadata = true;

    const auto initSt = wgc->initialize(gpuCtx->nativeDevice(), cfg);
    if (!initSt.has_value()) {
        stopThread.store(true, std::memory_order_release);
        wndThread.join();
    }
    ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

    bool got320 = false;
    for (int i = 0; i < 40 && !got320; ++i) {
        auto r = wgc->acquireFrame(40000U);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        if (r->has_value() && (*r)->surface.width == 320U && (*r)->surface.height == 240U) {
            got320 = true;
        }
    }
    EXPECT_TRUE(got320);

    // 3. Resize window dynamically -> WGC recreates frame pool & delivers 480x360
    resizeTo480.store(true, std::memory_order_release);
    bool got480 = false;
    for (int i = 0; i < 60 && !got480; ++i) {
        auto r = wgc->acquireFrame(40000U);
        ASSERT_TRUE(r.has_value()) << r.error().message;
        if (r->has_value() && (*r)->surface.width == 480U && (*r)->surface.height == 360U) {
            got480 = true;
        }
    }
    EXPECT_TRUE(got480);

    // 4. Close target window -> WGC surfaces CaptureAccessLost cleanly
    closeWnd.store(true, std::memory_order_release);
    bool sawClosed = false;
    for (int i = 0; i < 40 && !sawClosed; ++i) {
        auto r = wgc->acquireFrame(30000U);
        if (!r.has_value() && r.error().code == core::ErrorCode::CaptureAccessLost) {
            sawClosed = true;
        }
    }
    EXPECT_TRUE(sawClosed);

    wgc->shutdown();
    gpuCtx->shutdown();
    stopThread.store(true, std::memory_order_release);
    wndThread.join();
}

// ---------------------------------------------------------------------------
// Test 3: SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) Toggle
// ---------------------------------------------------------------------------
TEST(Cap004WgcCaptureTest, WindowExclusion_SetWindowDisplayAffinity_AppliesAndClears) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RemotePlayCap004AffinityTest";
    (void)::RegisterClassExW(&wc);

    HWND hwnd = ::CreateWindowExW(0U, wc.lpszClassName, L"AffinityTest", WS_POPUP, 0, 0, 128, 128,
                                  nullptr, nullptr, wc.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);

    core::NativeWindowHandle h{};
    h.ptr = hwnd;
    h.backend = core::WindowBackend::Win32Hwnd;

    EXPECT_FALSE(media::isWindowExcludedFromCapture(h));
    auto stOn = media::setWindowExcludedFromCapture(h, true);
    ASSERT_TRUE(stOn.has_value()) << stOn.error().message;
    EXPECT_TRUE(media::isWindowExcludedFromCapture(h));

    auto stOff = media::setWindowExcludedFromCapture(h, false);
    ASSERT_TRUE(stOff.has_value()) << stOff.error().message;
    EXPECT_FALSE(media::isWindowExcludedFromCapture(h));

    ::DestroyWindow(hwnd);
    ::UnregisterClassW(wc.lpszClassName, wc.hInstance);
}
#endif

// ---------------------------------------------------------------------------
// Test 4: Live Mid-Session Monitor / Window Switch Under 250 ms (Zero Drops)
// ---------------------------------------------------------------------------
class SwitchableMockCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig& cfg) override {
        std::lock_guard<std::mutex> lock(mtx_);
        lastConfig_ = cfg;
        ++initCount_;
        if (cfg.targetWindow.valid()) {
            width_ = 1280U;
            height_ = 720U;
            hdr_ = false;
        } else if (cfg.monitorIndex == 1U) {
            width_ = 2560U;
            height_ = 1440U;
            hdr_ = false;
        } else if (cfg.monitorIndex == 2U) {
            width_ = 3840U;
            height_ = 2160U;
            hdr_ = true;
        } else {
            width_ = 1920U;
            height_ = 1080U;
            hdr_ = false;
        }
        return {};
    }

    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        std::this_thread::sleep_for(2ms);
        std::lock_guard<std::mutex> lock(mtx_);
        ++frameIdx_;
        core::GpuVideoFrame f{};
        f.surface.texture =
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x2000U + frameIdx_));
        f.surface.backend = core::GpuBackend::D3D11;
        f.surface.pixelFormat = hdr_ ? core::PixelFormat::Rgb10A2 : core::PixelFormat::Bgra8;
        f.surface.width = width_;
        f.surface.height = height_;
        f.colorSpace = hdr_ ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                            : core::ColorSpaceInfo::sdrBt709Full444();
        f.frameIndex = frameIdx_;
        f.captureTimestampUs = core::nowUs();
        f.dirtyRectCount = 1U;
        return std::optional<core::GpuVideoFrame>{f};
    }

    void releaseFrame() noexcept override {}
    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        std::lock_guard<std::mutex> lock(mtx_);
        return hdr_ ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                    : core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {}

    std::uint32_t initCount() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return initCount_;
    }

private:
    mutable std::mutex mtx_{};
    media::VideoCaptureConfig lastConfig_{};
    std::uint32_t width_{1920U};
    std::uint32_t height_{1080U};
    bool hdr_{false};
    std::uint64_t frameIdx_{0U};
    std::uint32_t initCount_{0U};
};

class SwitchMockEncoder final : public media::IVideoEncoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, const core::VideoProfile& p) override {
        profile_ = p;
        return {};
    }
    media::EncoderCapabilities capabilities() const noexcept override {
        media::EncoderCapabilities caps{};
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        caps.maxWidth = 3840U;
        caps.maxHeight = 2160U;
        caps.maxFps = 240U;
        caps.hevc.supported = true;
        caps.hevc.supports444 = true;
        caps.hevc.supports10Bit = true;
        caps.hevc.supportsBitExactLossless = true;
        caps.hevc.maxWidth = 3840U;
        caps.hevc.maxHeight = 2160U;
        caps.hevc.maxFps = 240U;
        caps.syncAggregatesFromCodecs();
        return caps;
    }
    core::Status encode(const core::GpuVideoFrame& frame, const media::EncodeHints& hints,
                        media::EncodedPacketCallback cb) override {
        static constexpr std::array<std::byte, 12> kIdr = {
            std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
            std::byte{0x26}, std::byte{0x01}, std::byte{0x11}, std::byte{0x22},
            std::byte{0x33}, std::byte{0x44}, std::byte{0x55}, std::byte{0x66},
        };
        core::EncodedVideoPacket pkt{};
        pkt.payload = kIdr;
        pkt.codec = profile_.codec;
        pkt.colorSpace = frame.colorSpace;
        pkt.frameIndex = frame.frameIndex;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.isIdr = hints.forceIdr || (frame.frameIndex == 1U);
        if (cb) {
            cb(pkt);
        }
        return {};
    }
    core::Status reconfigure(const core::VideoProfile& p) override {
        profile_ = p;
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}

private:
    core::VideoProfile profile_{};
};

class SwitchMockDecoder final : public media::IVideoDecoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo&) override {
        return {};
    }
    media::DecoderCapabilities capabilities() const noexcept override {
        media::DecoderCapabilities caps{};
        caps.isHardwareAccelerated = true;
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supportsH264_444 = true;
        caps.supportsHevc_444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        caps.maxWidth = 3840U;
        caps.maxHeight = 2160U;
        return caps;
    }
    core::Status decode(const core::EncodedVideoPacket& pkt,
                        media::DecodedFrameCallback cb) override {
        core::GpuVideoFrame f{};
        f.surface.texture = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xCAFE0000U));
        f.surface.backend = core::GpuBackend::D3D11;
        f.surface.pixelFormat = core::PixelFormat::Y410;
        f.surface.width = 1920U;
        f.surface.height = 1080U;
        f.colorSpace = pkt.colorSpace;
        f.frameIndex = pkt.frameIndex;
        f.captureTimestampUs = pkt.captureTimestampUs;
        if (cb) {
            cb(f);
        }
        return {};
    }
    void reset() noexcept override {}
    void shutdown() noexcept override {}
};

class SwitchMockRenderer final : public media::IVideoRenderer {
public:
    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }
    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        ++presented;
        return {};
    }
    core::Status presentBlank(const media::PresentHints&) override {
        return {};
    }
    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }
    core::Status setExclusiveFullscreen(bool) override {
        return {};
    }
    void setOverlayCallback(media::OverlayRenderCallback) override {}
    void updateCursor(const core::CursorMetadata&) noexcept override {}
    media::RendererStats stats() const noexcept override {
        media::RendererStats s{};
        s.presentedFrames = presented.load(std::memory_order_relaxed);
        return s;
    }
    void shutdown() noexcept override {}

    std::atomic<std::uint64_t> presented{0U};
};

TEST(Cap004WgcCaptureTest, HostSession_LiveMonitorAndWindowSwitch_Under250Ms_ZeroSessionDrops) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    auto makeDisp = [](std::uint32_t idx, std::uint32_t w, std::uint32_t h, bool hdr) {
        media::DisplayOutputInfo d{};
        d.monitorIndex = idx;
        d.width = w;
        d.height = h;
        d.refreshRateNum = 144000U;
        d.refreshRateDen = 1000U;
        d.colorSpace = hdr ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                           : core::ColorSpaceInfo::sdrBt709Full444();
        return d;
    };

    host::HostSession hostSess;
    std::atomic<bool> sessionDropped{false};
    hostSess.setStateChangedCallback(
        [&](protocol::SessionState, protocol::SessionState to, std::string_view) {
            if (to == protocol::SessionState::Reconnecting) {
                sessionDropped.store(true, std::memory_order_release);
            }
        });

    auto cap = std::make_unique<SwitchableMockCapture>();
    SwitchableMockCapture* capRaw = cap.get();

    host::HostSessionConfig hCfg{};
    hCfg.hostDeviceId = makeId(0xE1U);
    hCfg.hostDeviceName = "CAP004-Switch-Host";
    hCfg.enableLanDiscovery = false;
    hCfg.enableAudioCapture = false;
    hCfg.enableInputInjection = false;
    hCfg.allowLoopback = true;
    hCfg.allowUnattendedTrusted = true;

    host::HostSessionDependencies hDeps{};
    hDeps.videoCapture = std::move(cap);
    hDeps.videoEncoder = std::make_unique<SwitchMockEncoder>();
    hDeps.encoderCapabilitiesOverride = hDeps.videoEncoder->capabilities();
    hDeps.displayOverride = makeDisp(0U, 1920U, 1080U, false);
    ASSERT_TRUE(hostSess.start(hCfg, std::move(hDeps)).has_value());

    guest::GuestSession guestSess;
    guest::GuestSessionConfig gCfg{};
    gCfg.guestDeviceId = makeId(0xE2U);
    gCfg.guestDeviceName = "CAP004-Switch-Guest";
    gCfg.enableAudioPlayback = false;

    guest::GuestSessionDependencies gDeps{};
    gDeps.videoDecoder = std::make_unique<SwitchMockDecoder>();
    auto rend = std::make_unique<SwitchMockRenderer>();
    SwitchMockRenderer* rendRaw = rend.get();
    gDeps.videoRenderer = std::move(rend);
    gDeps.decoderCapabilitiesOverride = gDeps.videoDecoder->capabilities();
    gDeps.displayOverride = makeDisp(0U, 3840U, 2160U, true);

    ASSERT_TRUE(guestSess
                    .connectDirect(gCfg, "127.0.0.1", hostSess.signalingPort(),
                                   hostSess.tlsFingerprintSha256(), std::move(gDeps))
                    .has_value());

    const auto waitEpochAndStreaming = [&](std::uint32_t expectedEpoch) {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (hostSess.state() == protocol::SessionState::Streaming &&
                guestSess.state() == protocol::SessionState::Streaming &&
                hostSess.stats().reconfigureEpoch >= expectedEpoch) {
                return true;
            }
            std::this_thread::sleep_for(2ms);
        }
        return false;
    };
    ASSERT_TRUE(waitEpochAndStreaming(1U));

    // Execute 4 consecutive live mid-session switches (Monitor 1 -> Window -> 4K HDR Monitor 2 ->
    // Monitor 0) and assert every single switch completes end-to-end in < 250 ms!
    const std::array<host::CaptureTargetSelection, 4> targets = {
        host::CaptureTargetSelection{
            .backend = media::VideoCaptureBackend::DxgiDesktopDuplication,
            .monitorIndex = 1U,
            .targetWindow = {},
            .displayOverride = makeDisp(1U, 2560U, 1440U, false),
        },
        host::CaptureTargetSelection{
            .backend = media::VideoCaptureBackend::WindowsGraphicsCapture,
            .monitorIndex = 0U,
            .targetWindow = core::NativeWindowHandle{reinterpret_cast<void*>(0x1234U),
                                                     core::WindowBackend::Win32Hwnd},
            .displayOverride = makeDisp(0U, 1280U, 720U, false),
        },
        host::CaptureTargetSelection{
            .backend = media::VideoCaptureBackend::WindowsGraphicsCapture,
            .monitorIndex = 2U,
            .targetWindow = {},
            .displayOverride = makeDisp(2U, 3840U, 2160U, true),
        },
        host::CaptureTargetSelection{
            .backend = media::VideoCaptureBackend::Auto,
            .monitorIndex = 0U,
            .targetWindow = {},
            .displayOverride = makeDisp(0U, 1920U, 1080U, false),
        },
    };

    double maxSwitchMs = 0.0;
    for (std::size_t i = 0U; i < targets.size(); ++i) {
        const std::uint32_t expectedEpoch = static_cast<std::uint32_t>(i + 2U);
        const std::int64_t t0 = core::nowUs();
        ASSERT_TRUE(hostSess.switchCaptureTarget(targets[i]).has_value());
        ASSERT_TRUE(waitEpochAndStreaming(expectedEpoch));
        const double wallMs = static_cast<double>(core::nowUs() - t0) / 1000.0;
        EXPECT_LT(wallMs, 250.0);
        maxSwitchMs = std::max(maxSwitchMs, wallMs);
    }

    EXPECT_FALSE(sessionDropped.load(std::memory_order_acquire));
    EXPECT_EQ(hostSess.stats().captureTargetSwitchCount, 4U);
    EXPECT_GE(capRaw->initCount(), 5U);

    // Confirm Guest receives fresh frames after all 4 switches
    const std::uint64_t beforeFrames = rendRaw->presented.load(std::memory_order_relaxed);
    const auto postDeadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < postDeadline &&
           rendRaw->presented.load(std::memory_order_relaxed) < beforeFrames + 3U) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_GE(rendRaw->presented.load(std::memory_order_relaxed), beforeFrames + 3U);

    std::cout << "[CAP-004 Live Monitor/Window Switch x4] max_switch_ms=" << maxSwitchMs
              << " (< 250 ms), final_epoch=" << hostSess.stats().reconfigureEpoch
              << ", session_drops=0\n";

    guestSess.stop();
    hostSess.stop();
}

} // namespace
} // namespace remoteplay::tests
