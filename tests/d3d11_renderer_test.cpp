#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/VideoDecoderFactory.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"
#include "remoteplay/media/VideoRendererFactory.hpp"
#include "remoteplay/ui/SdlDxgiOverlayHost.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <optional>
#include <vector>

#include "test_alloc_tracker.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <SDL3/SDL.h>
#include <imgui.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::media::test {

namespace {

using Microsoft::WRL::ComPtr;

class ScopedSdlWindow final {
public:
    ScopedSdlWindow(const char* title, int width, int height) {
        if (SDL_InitSubSystem(SDL_INIT_VIDEO)) {
            sdlInit_ = true;
            window_ = SDL_CreateWindow(title, width, height, SDL_WINDOW_HIDDEN);
        }
    }

    ~ScopedSdlWindow() {
        if (window_ != nullptr) {
            SDL_DestroyWindow(window_);
            window_ = nullptr;
        }
        if (sdlInit_) {
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            sdlInit_ = false;
        }
    }

    ScopedSdlWindow(const ScopedSdlWindow&) = delete;
    ScopedSdlWindow& operator=(const ScopedSdlWindow&) = delete;

    [[nodiscard]] SDL_Window* get() const noexcept {
        return window_;
    }

private:
    bool sdlInit_{false};
    SDL_Window* window_{nullptr};
};

[[nodiscard]] std::optional<AdapterEncoderProfile> findNvidiaAdapter() {
    EncoderCapabilityRegistry registry;
    auto probed = registry.probeAllAdapters();
    if (!probed.has_value()) {
        return std::nullopt;
    }
    for (const auto& adapter : *probed) {
        if (adapter.vendor == EncoderVendor::NvidiaNvenc && adapter.isHardwareAccelerated) {
            return adapter;
        }
    }
    return std::nullopt;
}

[[nodiscard]] ComPtr<ID3D11Texture2D> createReadbackStaging(ID3D11Device* device,
                                                            ID3D11Texture2D* srcTex,
                                                            D3D11_TEXTURE2D_DESC& outDesc) {
    srcTex->GetDesc(&outDesc);
    D3D11_TEXTURE2D_DESC stagingDesc = outDesc;
    stagingDesc.MipLevels = 1U;
    stagingDesc.ArraySize = 1U;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0U;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0U;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
        return nullptr;
    }
    return staging;
}

[[nodiscard]] ComPtr<ID3D11Texture2D>
createPlanar444Array8(ID3D11Device* device, std::uint32_t width, std::uint32_t height,
                      const std::vector<std::uint8_t>& yPlane,
                      const std::vector<std::uint8_t>& uPlane,
                      const std::vector<std::uint8_t>& vPlane) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 3U;
    desc.Format = DXGI_FORMAT_R8_UNORM;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::array<D3D11_SUBRESOURCE_DATA, 3> initData{};
    initData[0] = {yPlane.data(), width, 0U};
    initData[1] = {uPlane.data(), width, 0U};
    initData[2] = {vPlane.data(), width, 0U};

    ComPtr<ID3D11Texture2D> tex;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, initData.data(), &tex)));
    return tex;
}

[[nodiscard]] ComPtr<ID3D11Texture2D>
createPlanar444Array10Msb(ID3D11Device* device, std::uint32_t width, std::uint32_t height,
                          const std::vector<std::uint16_t>& yPlane,
                          const std::vector<std::uint16_t>& uPlane,
                          const std::vector<std::uint16_t>& vPlane) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 3U;
    desc.Format = DXGI_FORMAT_R16_UNORM;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    const UINT pitch = width * sizeof(std::uint16_t);
    std::array<D3D11_SUBRESOURCE_DATA, 3> initData{};
    initData[0] = {yPlane.data(), pitch, 0U};
    initData[1] = {uPlane.data(), pitch, 0U};
    initData[2] = {vPlane.data(), pitch, 0U};

    ComPtr<ID3D11Texture2D> tex;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, initData.data(), &tex)));
    return tex;
}

[[nodiscard]] ComPtr<ID3D11Texture2D> createSinglePlaneTex(ID3D11Device* device,
                                                           std::uint32_t width,
                                                           std::uint32_t height, DXGI_FORMAT fmt,
                                                           const void* data, UINT rowPitch) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{data, rowPitch, 0U};
    ComPtr<ID3D11Texture2D> tex;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, &initData, &tex)));
    return tex;
}

[[nodiscard]] core::NativeGpuTextureHandle makeSurfaceHandle(ID3D11Texture2D* tex,
                                                             std::uint32_t width,
                                                             std::uint32_t height,
                                                             core::PixelFormat fmt) noexcept {
    core::NativeGpuTextureHandle h{};
    h.texture = tex;
    h.subresourceIndex = 0U;
    h.backend = core::GpuBackend::D3D11;
    h.pixelFormat = fmt;
    h.width = width;
    h.height = height;
    return h;
}

[[nodiscard]] core::ColorSpaceInfo makeBt709Full8() noexcept {
    core::ColorSpaceInfo cs{};
    cs.primaries = core::ColorPrimaries::Bt709;
    cs.transfer = core::TransferFunction::Srgb;
    cs.range = core::ColorRange::Full;
    cs.chroma = core::ChromaSubsampling::Yuv444;
    cs.bitDepth = 8U;
    return cs;
}

[[nodiscard]] core::ColorSpaceInfo makeBt709Full10() noexcept {
    core::ColorSpaceInfo cs = makeBt709Full8();
    cs.bitDepth = 10U;
    return cs;
}

[[nodiscard]] core::ColorSpaceInfo makeHdr10Bt2020Pq() noexcept {
    core::ColorSpaceInfo cs{};
    cs.primaries = core::ColorPrimaries::Bt2020;
    cs.transfer = core::TransferFunction::PqSt2084;
    cs.range = core::ColorRange::Full;
    cs.chroma = core::ChromaSubsampling::Yuv444;
    cs.bitDepth = 10U;
    cs.hdr.maxLuminanceNits = 1000.0F;
    cs.hdr.minLuminanceNits = 0.005F;
    cs.hdr.maxContentLightLevel = 1000U;
    cs.hdr.maxFrameAverageLightLevel = 400U;
    return cs;
}

/// Captures the rendered backbuffer RGBA8 or R10G10B10A2 bytes via a same-pass overlay hook.
struct BackbufferReadback {
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::vector<std::uint32_t> pixels{};

    void capture(const OverlayRenderTarget& target) {
        auto* dev = static_cast<ID3D11Device*>(target.nativeDevice);
        auto* ctx = static_cast<ID3D11DeviceContext*>(target.nativeContext);
        auto* bb = static_cast<ID3D11Texture2D*>(target.backBufferTexture);
        ASSERT_NE(dev, nullptr);
        ASSERT_NE(ctx, nullptr);
        ASSERT_NE(bb, nullptr);

        D3D11_TEXTURE2D_DESC desc{};
        ComPtr<ID3D11Texture2D> staging = createReadbackStaging(dev, bb, desc);
        ASSERT_NE(staging, nullptr);

        ctx->CopyResource(staging.Get(), bb);

        D3D11_MAPPED_SUBRESOURCE mapped{};
        ASSERT_TRUE(SUCCEEDED(ctx->Map(staging.Get(), 0U, D3D11_MAP_READ, 0U, &mapped)));
        format = desc.Format;
        width = desc.Width;
        height = desc.Height;
        pixels.resize(static_cast<std::size_t>(width) * height);
        const auto* srcBytes = static_cast<const std::uint8_t*>(mapped.pData);
        for (std::uint32_t y = 0; y < height; ++y) {
            std::memcpy(pixels.data() + static_cast<std::size_t>(y) * width,
                        srcBytes + static_cast<std::size_t>(y) * mapped.RowPitch,
                        static_cast<std::size_t>(width) * sizeof(std::uint32_t));
        }
        ctx->Unmap(staging.Get(), 0U);
    }
};

TEST(D3D11RendererTest, TenBitSdrRamp_ZeroBanding_All1024LevelsExact) {
    constexpr std::uint32_t kWidth = 1024U;
    constexpr std::uint32_t kHeight = 64U;

    ScopedSdlWindow sdlWin("RemotePlay DEC-003 10-bit Ramp", static_cast<int>(kWidth),
                           static_cast<int>(kHeight));
    ASSERT_NE(sdlWin.get(), nullptr);

    auto winHandleRes = ui::extractNativeWindowHandle(sdlWin.get());
    ASSERT_TRUE(winHandleRes.has_value()) << winHandleRes.error().message;

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    auto gpuInit = gpuCtx->initializeForMonitor(0U);
    ASSERT_TRUE(gpuInit.has_value()) << gpuInit.error().message;

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig cfg{};
    cfg.viewportWidth = kWidth;
    cfg.viewportHeight = kHeight;
    cfg.allowTearingVrr = true;
    cfg.requireNative1to1 = true;
    cfg.enableHdr10 = false;
    cfg.prefer10BitOutput = true;

    auto initRes = renderer->initialize(*winHandleRes, gpuCtx->nativeDevice(), cfg);
    ASSERT_TRUE(initRes.has_value()) << initRes.error().message;

    // Build exact 1024-step MSB-aligned 10-bit YUV 4:4:4 luma ramp (Y=0..1023, U=V=512).
    std::vector<std::uint16_t> yPlane(static_cast<std::size_t>(kWidth) * kHeight);
    std::vector<std::uint16_t> uPlane(static_cast<std::size_t>(kWidth) * kHeight,
                                      static_cast<std::uint16_t>(512U << 6U));
    std::vector<std::uint16_t> vPlane(static_cast<std::size_t>(kWidth) * kHeight,
                                      static_cast<std::uint16_t>(512U << 6U));
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            yPlane[static_cast<std::size_t>(y) * kWidth + x] = static_cast<std::uint16_t>(x << 6U);
        }
    }

    auto* d3dDevice = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ComPtr<ID3D11Texture2D> rampTex =
        createPlanar444Array10Msb(d3dDevice, kWidth, kHeight, yPlane, uPlane, vPlane);
    ASSERT_NE(rampTex, nullptr);

    BackbufferReadback readback;
    renderer->setOverlayCallback(
        [&](const OverlayRenderTarget& target) { readback.capture(target); });

    core::GpuVideoFrame frame{};
    frame.frameIndex = 1U;
    frame.colorSpace = makeBt709Full10();
    frame.surface = makeSurfaceHandle(rampTex.Get(), kWidth, kHeight, core::PixelFormat::Yuv444P10);

    auto presRes =
        renderer->present(frame, PresentHints{.allowTearing = true, .renderOverlayHud = true});
    ASSERT_TRUE(presRes.has_value()) << presRes.error().message;

    ASSERT_EQ(readback.format, DXGI_FORMAT_R10G10B10A2_UNORM);
    ASSERT_EQ(readback.width, kWidth);
    ASSERT_EQ(readback.height, kHeight);

    // Inspect center scanline: verify all 1024 distinct monotonic 10-bit RGB steps (0..1023).
    std::uint32_t mismatchCount = 0U;
    const std::size_t rowOffset = static_cast<std::size_t>(kHeight / 2U) * kWidth;
    for (std::uint32_t x = 0; x < kWidth; ++x) {
        const std::uint32_t packed = readback.pixels[rowOffset + x];
        const std::uint32_t r10 = packed & 0x3FFU;
        const std::uint32_t g10 = (packed >> 10U) & 0x3FFU;
        const std::uint32_t b10 = (packed >> 20U) & 0x3FFU;
        if (r10 != x || g10 != x || b10 != x) {
            ++mismatchCount;
        }
    }
    EXPECT_EQ(mismatchCount, 0U) << "10-bit SDR ramp had banding or rounding drift";

    renderer->shutdown();
    gpuCtx->shutdown();
}

TEST(D3D11RendererTest, AllDecodedFormats_ColorAccuracy_And_OnePixelRedBlueZeroBleed) {
    constexpr std::uint32_t kWidth = 256U;
    constexpr std::uint32_t kHeight = 128U;

    ScopedSdlWindow sdlWin("RemotePlay DEC-003 Formats", static_cast<int>(kWidth),
                           static_cast<int>(kHeight));
    ASSERT_NE(sdlWin.get(), nullptr);

    auto winHandleRes = ui::extractNativeWindowHandle(sdlWin.get());
    ASSERT_TRUE(winHandleRes.has_value());

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    ASSERT_TRUE(gpuCtx->initializeForMonitor(0U).has_value());

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig cfg{};
    cfg.viewportWidth = kWidth;
    cfg.viewportHeight = kHeight;
    cfg.allowTearingVrr = true;
    cfg.requireNative1to1 = true;
    cfg.enableHdr10 = false;
    cfg.prefer10BitOutput = false; // Exact 8-bit R8G8B8A8_UNORM verification

    ASSERT_TRUE(renderer->initialize(*winHandleRes, gpuCtx->nativeDevice(), cfg).has_value());

    BackbufferReadback readback;
    renderer->setOverlayCallback(
        [&](const OverlayRenderTarget& target) { readback.capture(target); });

    auto* d3dDevice = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    auto unpackRgba8 = [&](std::uint32_t x, std::uint32_t y) {
        const std::uint32_t p = readback.pixels[static_cast<std::size_t>(y) * readback.width + x];
        return std::array<std::uint8_t, 3>{
            static_cast<std::uint8_t>(p & 0xFFU),
            static_cast<std::uint8_t>((p >> 8U) & 0xFFU),
            static_cast<std::uint8_t>((p >> 16U) & 0xFFU),
        };
    };

    // 1) Yuv444P8: 1-pixel alternating pure Red / pure Blue columns (zero chroma bleed test).
    // BT.709 Full-Range:
    //   Red  (255,0,0) -> Y = 0.2126*255 = 54, U = 128 - 0.1146*255 = 99, V = 128 + 0.5*255 = 255
    //   Blue (0,0,255) -> Y = 0.0722*255 = 18, U = 128 + 0.5*255 = 255,   V = 128 - 0.0459*255 =
    //   116
    {
        std::vector<std::uint8_t> yP(static_cast<std::size_t>(kWidth) * kHeight);
        std::vector<std::uint8_t> uP(static_cast<std::size_t>(kWidth) * kHeight);
        std::vector<std::uint8_t> vP(static_cast<std::size_t>(kWidth) * kHeight);
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * kWidth + x;
                if ((x & 1U) == 0U) {
                    yP[idx] = 54U;
                    uP[idx] = 99U;
                    vP[idx] = 255U;
                } else {
                    yP[idx] = 18U;
                    uP[idx] = 255U;
                    vP[idx] = 116U;
                }
            }
        }
        ComPtr<ID3D11Texture2D> tex = createPlanar444Array8(d3dDevice, kWidth, kHeight, yP, uP, vP);
        core::GpuVideoFrame frame{};
        frame.frameIndex = 1U;
        frame.colorSpace = makeBt709Full8();
        frame.surface = makeSurfaceHandle(tex.Get(), kWidth, kHeight, core::PixelFormat::Yuv444P8);
        ASSERT_TRUE(renderer->present(frame, PresentHints{true, true}).has_value());
        ASSERT_EQ(readback.format, DXGI_FORMAT_R8G8B8A8_UNORM);

        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const auto rgb = unpackRgba8(x, kHeight / 2U);
            if ((x & 1U) == 0U) {
                EXPECT_GE(rgb[0], 252U) << "x=" << x;
                EXPECT_LE(rgb[1], 3U) << "x=" << x;
                EXPECT_LE(rgb[2], 3U) << "x=" << x;
            } else {
                EXPECT_LE(rgb[0], 3U) << "x=" << x;
                EXPECT_LE(rgb[1], 3U) << "x=" << x;
                EXPECT_GE(rgb[2], 252U) << "x=" << x;
            }
        }
    }

    // 2) NV12: Pure BT.709 Full-Range Green (Y=182, U=29, V=13)
    {
        std::vector<std::uint8_t> nv12Data(static_cast<std::size_t>(kWidth) * kHeight * 3U / 2U);
        std::fill_n(nv12Data.begin(), static_cast<std::size_t>(kWidth) * kHeight,
                    static_cast<std::uint8_t>(182U));
        std::uint8_t* uv = nv12Data.data() + static_cast<std::size_t>(kWidth) * kHeight;
        for (std::size_t i = 0; i < static_cast<std::size_t>(kWidth) * (kHeight / 2U); i += 2U) {
            uv[i] = 29U;
            uv[i + 1U] = 13U;
        }
        ComPtr<ID3D11Texture2D> tex = createSinglePlaneTex(
            d3dDevice, kWidth, kHeight, DXGI_FORMAT_NV12, nv12Data.data(), kWidth);
        core::GpuVideoFrame frame{};
        frame.frameIndex = 2U;
        frame.colorSpace = makeBt709Full8();
        frame.colorSpace.chroma = core::ChromaSubsampling::Yuv420;
        frame.surface = makeSurfaceHandle(tex.Get(), kWidth, kHeight, core::PixelFormat::Nv12);
        ASSERT_TRUE(renderer->present(frame, PresentHints{true, true}).has_value());
        const auto rgb = unpackRgba8(kWidth / 2U, kHeight / 2U);
        EXPECT_LE(rgb[0], 4U);
        EXPECT_GE(rgb[1], 251U);
        EXPECT_LE(rgb[2], 4U);
    }

    // 3) P010: Pure BT.709 Full-Range Blue (Y=74<<6, U=1023<<6, V=465<<6)
    {
        std::vector<std::uint16_t> p010Data(static_cast<std::size_t>(kWidth) * kHeight * 3U / 2U);
        std::fill_n(p010Data.begin(), static_cast<std::size_t>(kWidth) * kHeight,
                    static_cast<std::uint16_t>(74U << 6U));
        std::uint16_t* uv = p010Data.data() + static_cast<std::size_t>(kWidth) * kHeight;
        for (std::size_t i = 0; i < static_cast<std::size_t>(kWidth) * (kHeight / 2U); i += 2U) {
            uv[i] = static_cast<std::uint16_t>(1023U << 6U);
            uv[i + 1U] = static_cast<std::uint16_t>(465U << 6U);
        }
        ComPtr<ID3D11Texture2D> tex =
            createSinglePlaneTex(d3dDevice, kWidth, kHeight, DXGI_FORMAT_P010, p010Data.data(),
                                 kWidth * sizeof(std::uint16_t));
        core::GpuVideoFrame frame{};
        frame.frameIndex = 3U;
        frame.colorSpace = makeBt709Full10();
        frame.colorSpace.chroma = core::ChromaSubsampling::Yuv420;
        frame.surface = makeSurfaceHandle(tex.Get(), kWidth, kHeight, core::PixelFormat::P010);
        ASSERT_TRUE(renderer->present(frame, PresentHints{true, true}).has_value());
        const auto rgb = unpackRgba8(kWidth / 2U, kHeight / 2U);
        EXPECT_LE(rgb[0], 4U);
        EXPECT_LE(rgb[1], 4U);
        EXPECT_GE(rgb[2], 251U);
    }

    // 4) AYUV: Pure BT.709 Full-Range Red ([V=255, U=99, Y=54, A=255])
    {
        const std::uint32_t redAyuv = 255U | (99U << 8U) | (54U << 16U) | (255U << 24U);
        std::vector<std::uint32_t> ayuvData(static_cast<std::size_t>(kWidth) * kHeight, redAyuv);
        ComPtr<ID3D11Texture2D> tex = createSinglePlaneTex(
            d3dDevice, kWidth, kHeight, DXGI_FORMAT_R8G8B8A8_UNORM, ayuvData.data(), kWidth * 4U);
        core::GpuVideoFrame frame{};
        frame.frameIndex = 4U;
        frame.colorSpace = makeBt709Full8();
        frame.surface = makeSurfaceHandle(tex.Get(), kWidth, kHeight, core::PixelFormat::Ayuv);
        ASSERT_TRUE(renderer->present(frame, PresentHints{true, true}).has_value());
        const auto rgb = unpackRgba8(kWidth / 2U, kHeight / 2U);
        EXPECT_GE(rgb[0], 251U);
        EXPECT_LE(rgb[1], 4U);
        EXPECT_LE(rgb[2], 4U);
    }

    // 5) Y410: Pure BT.709 Full-Range Cyan (R=0,G=1,B=1 -> Y=806, U=629, V=0; R=U,G=Y,B=V,A=3)
    {
        const std::uint32_t cyanY410 = 629U | (806U << 10U) | (0U << 20U) | (3U << 30U);
        std::vector<std::uint32_t> y410Data(static_cast<std::size_t>(kWidth) * kHeight, cyanY410);
        ComPtr<ID3D11Texture2D> tex =
            createSinglePlaneTex(d3dDevice, kWidth, kHeight, DXGI_FORMAT_R10G10B10A2_UNORM,
                                 y410Data.data(), kWidth * 4U);
        core::GpuVideoFrame frame{};
        frame.frameIndex = 5U;
        frame.colorSpace = makeBt709Full10();
        frame.surface = makeSurfaceHandle(tex.Get(), kWidth, kHeight, core::PixelFormat::Y410);
        ASSERT_TRUE(renderer->present(frame, PresentHints{true, true}).has_value());
        const auto rgb = unpackRgba8(kWidth / 2U, kHeight / 2U);
        EXPECT_LE(rgb[0], 4U);
        EXPECT_GE(rgb[1], 251U);
        EXPECT_GE(rgb[2], 251U);
    }

    // 6) BGRA8 Direct Pass-Through: exact (123, 45, 201) with zero error
    {
        const std::uint32_t bgraPixel = 201U | (45U << 8U) | (123U << 16U) | (255U << 24U);
        std::vector<std::uint32_t> bgraData(static_cast<std::size_t>(kWidth) * kHeight, bgraPixel);
        ComPtr<ID3D11Texture2D> tex = createSinglePlaneTex(
            d3dDevice, kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_UNORM, bgraData.data(), kWidth * 4U);
        core::GpuVideoFrame frame{};
        frame.frameIndex = 6U;
        frame.colorSpace = makeBt709Full8();
        frame.surface = makeSurfaceHandle(tex.Get(), kWidth, kHeight, core::PixelFormat::Bgra8);
        ASSERT_TRUE(renderer->present(frame, PresentHints{true, true}).has_value());
        const auto rgb = unpackRgba8(kWidth / 2U, kHeight / 2U);
        EXPECT_EQ(rgb[0], 123U);
        EXPECT_EQ(rgb[1], 45U);
        EXPECT_EQ(rgb[2], 201U);
    }

    renderer->shutdown();
    gpuCtx->shutdown();
}

TEST(D3D11RendererTest, EndToEnd_Nvenc_Nvdec_FlipRenderer_With_ImGuiOverlay_And_LatencyGate) {
    constexpr std::uint32_t kWidth = 1920U;
    constexpr std::uint32_t kHeight = 1080U;

    ScopedSdlWindow sdlWin("RemotePlay DEC-003 Live E2E", static_cast<int>(kWidth),
                           static_cast<int>(kHeight));
    ASSERT_NE(sdlWin.get(), nullptr);

    auto winHandleRes = ui::extractNativeWindowHandle(sdlWin.get());
    ASSERT_TRUE(winHandleRes.has_value());

    const auto nvAdapter = findNvidiaAdapter();
    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    if (nvAdapter.has_value()) {
        ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    } else {
        ASSERT_TRUE(gpuCtx->initializeForMonitor(0U).has_value());
    }

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig rCfg{};
    rCfg.viewportWidth = kWidth;
    rCfg.viewportHeight = kHeight;
    rCfg.allowTearingVrr = true;
    rCfg.requireNative1to1 = true;
    rCfg.enableHdr10 = false;
    rCfg.prefer10BitOutput = true;

    ASSERT_TRUE(renderer->initialize(*winHandleRes, gpuCtx->nativeDevice(), rCfg).has_value());

    ui::ImGuiD3D11Overlay overlay;
    ASSERT_TRUE(overlay.initialize(sdlWin.get(), gpuCtx->nativeDevice()).has_value());
    ASSERT_TRUE(overlay.isInitialized());

    // Build a 1080p source texture; run full NVENC -> NVDEC zero-copy pipeline on RTX GPUs.
    auto* d3dDevice = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    std::vector<std::uint32_t> bgraSrc(static_cast<std::size_t>(kWidth) * kHeight, 0xFF204080U);
    ComPtr<ID3D11Texture2D> srcBgraTex = createSinglePlaneTex(
        d3dDevice, kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_UNORM, bgraSrc.data(), kWidth * 4U);
    ASSERT_NE(srcBgraTex, nullptr);

    std::unique_ptr<IVideoEncoder> encoder;
    std::unique_ptr<IVideoDecoder> decoder;
    core::GpuVideoFrame decodedFrame{};
    bool gotDecodedFrame = false;

    if (nvAdapter.has_value()) {
        encoder = createNvencVideoEncoder();
        ASSERT_NE(encoder, nullptr);

        core::VideoProfile encProfile{};
        encProfile.codec = core::VideoCodec::Hevc;
        encProfile.width = kWidth;
        encProfile.height = kHeight;
        encProfile.refreshRateNumerator = 60U;
        encProfile.refreshRateDenominator = 1U;
        encProfile.bitrateKbps = 50000U;
        encProfile.constQp = 14U;
        encProfile.colorSpace = makeBt709Full8();
        encProfile.intraRefreshEnabled = false;

        auto encInit = encoder->initialize(gpuCtx->nativeDevice(), encProfile);
        ASSERT_TRUE(encInit.has_value()) << encInit.error().message;

        decoder = createPlatformVideoDecoder(DecoderBackend::NvdecCuda);
        ASSERT_NE(decoder, nullptr);

        auto decInit =
            decoder->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Hevc, makeBt709Full8());
        ASSERT_TRUE(decInit.has_value()) << decInit.error().message;

        core::GpuVideoFrame srcFrame{};
        srcFrame.frameIndex = 1U;
        srcFrame.colorSpace = makeBt709Full8();
        srcFrame.surface =
            makeSurfaceHandle(srcBgraTex.Get(), kWidth, kHeight, core::PixelFormat::Bgra8);

        std::vector<std::byte> encodedBytes;
        core::EncodedVideoPacket encodedPacket{};
        auto encRes = encoder->encode(
            srcFrame, EncodeHints{.forceIdr = true}, [&](const core::EncodedVideoPacket& pkt) {
                encodedBytes.assign(pkt.payload.begin(), pkt.payload.end());
                encodedPacket = pkt;
                encodedPacket.payload = encodedBytes;
            });
        ASSERT_TRUE(encRes.has_value()) << encRes.error().message;
        ASSERT_FALSE(encodedBytes.empty());

        auto decRes = decoder->decode(encodedPacket, [&](const core::GpuVideoFrame& outFrame) {
            decodedFrame = outFrame;
            gotDecodedFrame = true;
        });
        ASSERT_TRUE(decRes.has_value()) << decRes.error().message;
        ASSERT_TRUE(gotDecodedFrame);
        ASSERT_EQ(decodedFrame.surface.pixelFormat, core::PixelFormat::Yuv444P8);
    } else {
        decodedFrame.frameIndex = 1U;
        decodedFrame.colorSpace = makeBt709Full8();
        decodedFrame.surface =
            makeSurfaceHandle(srcBgraTex.Get(), kWidth, kHeight, core::PixelFormat::Bgra8);
    }

    // Phase A: Verify live Dear ImGui overlay renders into the exact same D3D11 pass before flip!
    BackbufferReadback beforeOverlay;
    BackbufferReadback afterOverlay;
    renderer->setOverlayCallback([&](const OverlayRenderTarget& target) {
        beforeOverlay.capture(target);
        overlay.renderInActivePass(target);
        afterOverlay.capture(target);
    });

    overlay.beginFrame();
    ImGui::SetNextWindowPos(ImVec2(32.0F, 32.0F), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(360.0F, 140.0F), ImGuiCond_Always);
    ImGui::Begin("RemotePlay Telemetry HUD");
    ImGui::Text("Flip-Model Zero-Copy Present Active");
    ImGui::End();

    ASSERT_TRUE(renderer->present(decodedFrame, PresentHints{true, true}).has_value());
    EXPECT_EQ(overlay.renderedOverlayFrames(), 1U);

    // Count pixels modified by the same-pass Dear ImGui HUD window inside [32..392, 32..172].
    std::size_t overlayModifiedPixels = 0U;
    ASSERT_EQ(beforeOverlay.pixels.size(), afterOverlay.pixels.size());
    for (std::uint32_t y = 32U; y < 172U; ++y) {
        for (std::uint32_t x = 32U; x < 392U; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * kWidth + x;
            if (beforeOverlay.pixels[idx] != afterOverlay.pixels[idx]) {
                ++overlayModifiedPixels;
            }
        }
    }
    EXPECT_GT(overlayModifiedPixels, 10000U)
        << "Dear ImGui overlay did not draw visible pixels into the active backbuffer pass";

    // Phase B: Steady-state 1080p presentation latency (<= 2.0 ms) and 0 heap allocations gate.
    renderer->setOverlayCallback(nullptr);

    for (std::uint32_t w = 0; w < 10U; ++w) {
        ASSERT_TRUE(renderer->present(decodedFrame, PresentHints{true, false}).has_value());
    }

    constexpr std::size_t kMeasuredFrames = 60U;
    std::vector<double> submitTimesMs;
    submitTimesMs.reserve(kMeasuredFrames);

    std::size_t steadyStateHeapAllocs = 0U;
    {
        remoteplay::test::ScopedAllocationCounter allocCounter;
        for (std::size_t i = 0; i < kMeasuredFrames; ++i) {
            const auto res = renderer->present(decodedFrame, PresentHints{true, false});
            ASSERT_TRUE(res.has_value()) << res.error().message;
            submitTimesMs.push_back(renderer->stats().lastPresentSubmitMs);
        }
        steadyStateHeapAllocs = allocCounter.allocations();
    }

    double sumMs = 0.0;
    for (double ms : submitTimesMs) {
        sumMs += ms;
    }
    const double avgMs = sumMs / static_cast<double>(submitTimesMs.size());
    std::sort(submitTimesMs.begin(), submitTimesMs.end());
    const double p95Ms = submitTimesMs[(submitTimesMs.size() * 95U) / 100U];
    const RendererStats finalStats = renderer->stats();

    std::cout << "[DEC-003 1080p Flip-Model] adapter="
              << (nvAdapter.has_value() ? nvAdapter->adapterName : "Primary")
              << " avgPresent=" << avgMs << " ms, p95Present=" << p95Ms
              << " ms, gpuShader=" << finalStats.lastGpuShaderMs
              << " ms, tearing=" << (finalStats.tearingActive ? "on" : "off")
              << ", heapAllocs=" << steadyStateHeapAllocs << "\n";

    EXPECT_LE(avgMs, 2.0) << "DEC-003 acceptance gate violated: presentation latency > 2.0 ms";
    if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
        EXPECT_EQ(steadyStateHeapAllocs, 0U)
            << "Steady-state D3D11VideoRenderer::present() performed dynamic heap allocations";
    }

    overlay.shutdown();
    renderer->shutdown();
    if (decoder) {
        decoder->shutdown();
    }
    if (encoder) {
        encoder->shutdown();
    }
    gpuCtx->shutdown();
}

TEST(D3D11RendererTest, Resize_Hdr10Transition_Float16_And_Lifecycle) {
    ScopedSdlWindow sdlWin("RemotePlay DEC-003 Lifecycle", 1280, 720);
    ASSERT_NE(sdlWin.get(), nullptr);

    auto winHandleRes = ui::extractNativeWindowHandle(sdlWin.get());
    ASSERT_TRUE(winHandleRes.has_value());

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    ASSERT_TRUE(gpuCtx->initializeForMonitor(0U).has_value());

    auto* d3dDevice = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    std::vector<std::uint16_t> y10(static_cast<std::size_t>(256U) * 144U,
                                   static_cast<std::uint16_t>(512U << 6U));
    std::vector<std::uint16_t> uv10(static_cast<std::size_t>(256U) * 144U,
                                    static_cast<std::uint16_t>(512U << 6U));
    ComPtr<ID3D11Texture2D> hdrTex =
        createPlanar444Array10Msb(d3dDevice, 256U, 144U, y10, uv10, uv10);
    ASSERT_NE(hdrTex, nullptr);

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    // 1) Start with 8-bit SDR swapchain, resize 720p -> 1080p, then transition to HDR10 10-bit.
    VideoRendererConfig cfg{};
    cfg.viewportWidth = 1280U;
    cfg.viewportHeight = 720U;
    cfg.allowTearingVrr = true;
    cfg.requireNative1to1 = false;
    cfg.prefer10BitOutput = false;
    cfg.enableHdr10 = false;

    ASSERT_TRUE(renderer->initialize(*winHandleRes, gpuCtx->nativeDevice(), cfg).has_value());

    core::GpuVideoFrame sdrFrame{};
    sdrFrame.frameIndex = 1U;
    sdrFrame.colorSpace = makeBt709Full10();
    sdrFrame.surface = makeSurfaceHandle(hdrTex.Get(), 256U, 144U, core::PixelFormat::Yuv444P10);
    ASSERT_TRUE(renderer->present(sdrFrame, PresentHints{true, false}).has_value());

    ASSERT_TRUE(renderer->resize(1920U, 1080U).has_value());
    ASSERT_TRUE(renderer->present(sdrFrame, PresentHints{true, false}).has_value());

    // Transition to HDR10: should automatically upgrade backbuffer to R10G10B10A2_UNORM.
    DXGI_FORMAT upgradedFormat = DXGI_FORMAT_UNKNOWN;
    renderer->setOverlayCallback([&](const OverlayRenderTarget& target) {
        auto* bb = static_cast<ID3D11Texture2D*>(target.backBufferTexture);
        D3D11_TEXTURE2D_DESC desc{};
        bb->GetDesc(&desc);
        upgradedFormat = desc.Format;
    });

    core::GpuVideoFrame hdrFrame = sdrFrame;
    hdrFrame.frameIndex = 2U;
    hdrFrame.colorSpace = makeHdr10Bt2020Pq();
    ASSERT_TRUE(renderer->present(hdrFrame, PresentHints{true, true}).has_value());
    EXPECT_EQ(upgradedFormat, DXGI_FORMAT_R10G10B10A2_UNORM);
    renderer->shutdown();

    // 2) Verify Float16 backbuffer mode (DXGI_FORMAT_R16G16B16A16_FLOAT)
    VideoRendererConfig f16Cfg{};
    f16Cfg.viewportWidth = 640U;
    f16Cfg.viewportHeight = 360U;
    f16Cfg.useFloat16Backbuffer = true;
    ASSERT_TRUE(renderer->initialize(*winHandleRes, gpuCtx->nativeDevice(), f16Cfg).has_value());
    DXGI_FORMAT f16Format = DXGI_FORMAT_UNKNOWN;
    renderer->setOverlayCallback([&](const OverlayRenderTarget& target) {
        auto* bb = static_cast<ID3D11Texture2D*>(target.backBufferTexture);
        D3D11_TEXTURE2D_DESC desc{};
        bb->GetDesc(&desc);
        f16Format = desc.Format;
    });
    ASSERT_TRUE(renderer->present(sdrFrame, PresentHints{true, true}).has_value());
    EXPECT_EQ(f16Format, DXGI_FORMAT_R16G16B16A16_FLOAT);
    renderer->shutdown();

    // 3) Repeated initialize / present / shutdown lifecycle stability (5 cycles)
    for (int cycle = 0; cycle < 5; ++cycle) {
        ASSERT_TRUE(renderer->initialize(*winHandleRes, gpuCtx->nativeDevice(), cfg).has_value())
            << "cycle=" << cycle;
        ASSERT_TRUE(renderer->present(sdrFrame, PresentHints{true, false}).has_value())
            << "cycle=" << cycle;
        renderer->shutdown();
    }

    gpuCtx->shutdown();
}

} // namespace

} // namespace remoteplay::media::test
