#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/FramePacer.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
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
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <SDL3/SDL.h>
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

struct RgbaPixel {
    std::uint8_t r{0};
    std::uint8_t g{0};
    std::uint8_t b{0};
    std::uint8_t a{0};
};

struct ReadbackImage {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::vector<RgbaPixel> pixels{};

    [[nodiscard]] RgbaPixel at(std::uint32_t x, std::uint32_t y) const noexcept {
        return pixels[static_cast<std::size_t>(y) * width + x];
    }
};

[[nodiscard]] ReadbackImage readbackRgba8Texture(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                                 ID3D11Texture2D* tex) {
    ReadbackImage out{};
    if (device == nullptr || ctx == nullptr || tex == nullptr) {
        return out;
    }

    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.MipLevels = 1U;
    stagingDesc.ArraySize = 1U;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0U;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0U;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
        return out;
    }

    ctx->CopySubresourceRegion(staging.Get(), 0U, 0U, 0U, 0U, tex, 0U, nullptr);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0U, D3D11_MAP_READ, 0U, &mapped))) {
        return out;
    }

    out.width = desc.Width;
    out.height = desc.Height;
    out.pixels.resize(static_cast<std::size_t>(desc.Width) * desc.Height);
    const auto* srcBytes = static_cast<const std::uint8_t*>(mapped.pData);
    for (std::uint32_t y = 0U; y < desc.Height; ++y) {
        const std::uint8_t* row = srcBytes + static_cast<std::size_t>(y) * mapped.RowPitch;
        std::memcpy(out.pixels.data() + static_cast<std::size_t>(y) * desc.Width, row,
                    static_cast<std::size_t>(desc.Width) * 4U);
    }
    ctx->Unmap(staging.Get(), 0U);
    return out;
}

[[nodiscard]] ComPtr<ID3D11Texture2D>
createBgra8Texture(ID3D11Device* device, std::uint32_t width, std::uint32_t height,
                   const std::vector<std::uint8_t>& bgraBytes) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = bgraBytes.data();
    initData.SysMemPitch = width * 4U;

    ComPtr<ID3D11Texture2D> tex;
    EXPECT_TRUE(SUCCEEDED(device->CreateTexture2D(&desc, &initData, &tex)));
    return tex;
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

[[nodiscard]] core::GpuVideoFrame makeFrame(ID3D11Texture2D* tex, std::uint32_t width,
                                            std::uint32_t height, core::PixelFormat fmt,
                                            const core::ColorSpaceInfo& cs,
                                            std::uint64_t frameIdx) noexcept {
    core::GpuVideoFrame f{};
    f.surface.backend = core::GpuBackend::D3D11;
    f.surface.texture = tex;
    f.surface.width = width;
    f.surface.height = height;
    f.surface.pixelFormat = fmt;
    f.colorSpace = cs;
    f.frameIndex = frameIdx;
    f.captureTimestampUs = core::nowUs();
    return f;
}

TEST(Dec004ScalingPacingCursorTest, Native1to1_CheckerboardAndSubpixelText_PixelExactZeroBlur) {
    constexpr std::uint32_t kW = 256U;
    constexpr std::uint32_t kH = 128U;

    ScopedSdlWindow win("RemotePlay-DEC004-Native1to1", static_cast<int>(kW), static_cast<int>(kH));
    ASSERT_NE(win.get(), nullptr);
    auto winHandle = ui::extractNativeWindowHandle(win.get());
    ASSERT_TRUE(winHandle.has_value()) << winHandle.error().message;

    auto gpu = createPlatformGpuContext();
    ASSERT_NE(gpu, nullptr);
    ASSERT_TRUE(gpu->initializeForMonitor(0U).has_value());
    auto* d3dDevice = static_cast<ID3D11Device*>(gpu->nativeDevice().device);
    ASSERT_NE(d3dDevice, nullptr);

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig cfg{};
    cfg.viewportWidth = kW;
    cfg.viewportHeight = kH;
    cfg.scalingMode = VideoScalingMode::Native1to1;
    cfg.framePacingMode = FramePacingMode::ImmediateVrr;
    cfg.enableGpuCursorOverlay = false;
    cfg.prefer10BitOutput = false;
    cfg.enableHdr10 = false;
    ASSERT_TRUE(renderer->initialize(*winHandle, gpu->nativeDevice(), cfg).has_value());

    ReadbackImage captured{};
    renderer->setOverlayCallback([&](const OverlayRenderTarget& target) {
        captured = readbackRgba8Texture(static_cast<ID3D11Device*>(target.nativeDevice),
                                        static_cast<ID3D11DeviceContext*>(target.nativeContext),
                                        static_cast<ID3D11Texture2D*>(target.backBufferTexture));
    });

    // Part A: BGRA8 1:1 checkerboard + 1px RGB subpixel vertical stripes — 0 differing pixels
    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(kW) * kH * 4U, 0U);
    for (std::uint32_t y = 0U; y < kH; ++y) {
        for (std::uint32_t x = 0U; x < kW; ++x) {
            std::uint8_t r = 0U;
            std::uint8_t g = 0U;
            std::uint8_t b = 0U;
            if (y < kH / 2U) {
                const bool white = ((x ^ y) & 1U) != 0U;
                r = g = b = white ? 255U : 0U;
            } else {
                switch (x % 4U) {
                case 0U:
                    r = 255U;
                    break;
                case 1U:
                    g = 255U;
                    break;
                case 2U:
                    b = 255U;
                    break;
                default:
                    r = g = b = 255U;
                    break;
                }
            }
            const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4U;
            bgra[idx + 0U] = b;
            bgra[idx + 1U] = g;
            bgra[idx + 2U] = r;
            bgra[idx + 3U] = 255U;
        }
    }

    auto bgraTex = createBgra8Texture(d3dDevice, kW, kH, bgra);
    ASSERT_NE(bgraTex, nullptr);

    const auto cs = core::ColorSpaceInfo::sdrBt709Full444();
    ASSERT_TRUE(
        renderer->present(makeFrame(bgraTex.Get(), kW, kH, core::PixelFormat::Bgra8, cs, 1U), {})
            .has_value());

    const auto stBgra = renderer->stats();
    EXPECT_TRUE(stBgra.exactPixelBypassActive);
    EXPECT_EQ(stBgra.activeScalingMode, VideoScalingMode::Native1to1);
    ASSERT_EQ(captured.width, kW);
    ASSERT_EQ(captured.height, kH);

    std::size_t bgraDiffs = 0U;
    for (std::uint32_t y = 0U; y < kH; ++y) {
        for (std::uint32_t x = 0U; x < kW; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4U;
            const auto px = captured.at(x, y);
            if (px.r != bgra[idx + 2U] || px.g != bgra[idx + 1U] || px.b != bgra[idx + 0U]) {
                ++bgraDiffs;
            }
        }
    }
    EXPECT_EQ(bgraDiffs, 0U) << "1:1 Native BGRA8 must reproduce every pixel bit-for-bit";

    // Part B: YUV 4:4:4 8-bit full-range BT.709 1px checkerboard + 1px red/blue subpixel bars
    std::vector<std::uint8_t> yPlane(static_cast<std::size_t>(kW) * kH, 0U);
    std::vector<std::uint8_t> uPlane(static_cast<std::size_t>(kW) * kH, 128U);
    std::vector<std::uint8_t> vPlane(static_cast<std::size_t>(kW) * kH, 128U);
    for (std::uint32_t y = 0U; y < kH; ++y) {
        for (std::uint32_t x = 0U; x < kW; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * kW + x;
            if (y < kH / 2U) {
                const bool white = ((x ^ y) & 1U) != 0U;
                yPlane[idx] = white ? 255U : 0U;
                uPlane[idx] = 128U;
                vPlane[idx] = 128U;
            } else {
                // Full-range BT.709 pure red (Y=54, U=99, V=255) vs pure blue (Y=18, U=255, V=116)
                if ((x & 1U) == 0U) {
                    yPlane[idx] = 54U;
                    uPlane[idx] = 99U;
                    vPlane[idx] = 255U;
                } else {
                    yPlane[idx] = 18U;
                    uPlane[idx] = 255U;
                    vPlane[idx] = 116U;
                }
            }
        }
    }

    auto yuvTex = createPlanar444Array8(d3dDevice, kW, kH, yPlane, uPlane, vPlane);
    ASSERT_NE(yuvTex, nullptr);
    ASSERT_TRUE(
        renderer->present(makeFrame(yuvTex.Get(), kW, kH, core::PixelFormat::Yuv444P8, cs, 2U), {})
            .has_value());

    const auto stYuv = renderer->stats();
    EXPECT_TRUE(stYuv.exactPixelBypassActive);
    ASSERT_EQ(captured.width, kW);
    ASSERT_EQ(captured.height, kH);

    for (std::uint32_t y = 0U; y < kH / 2U; ++y) {
        for (std::uint32_t x = 0U; x < kW; ++x) {
            const bool white = ((x ^ y) & 1U) != 0U;
            const auto px = captured.at(x, y);
            if (white) {
                ASSERT_GE(px.r, 254U);
                ASSERT_GE(px.g, 254U);
                ASSERT_GE(px.b, 254U);
            } else {
                ASSERT_LE(px.r, 1U);
                ASSERT_LE(px.g, 1U);
                ASSERT_LE(px.b, 1U);
            }
        }
    }
    for (std::uint32_t y = kH / 2U; y < kH; ++y) {
        for (std::uint32_t x = 0U; x < kW; ++x) {
            const auto px = captured.at(x, y);
            if ((x & 1U) == 0U) {
                ASSERT_GE(px.r, 245U);
                ASSERT_LE(px.g, 10U);
                ASSERT_LE(px.b, 10U);
            } else {
                ASSERT_LE(px.r, 10U);
                ASSERT_LE(px.g, 10U);
                ASSERT_GE(px.b, 245U);
            }
        }
    }

    renderer->shutdown();
}

TEST(Dec004ScalingPacingCursorTest, IntegerScaling_And_Lanczos2_SharpEdgesAndExactViewportRect) {
    constexpr std::uint32_t kSrcW = 320U;
    constexpr std::uint32_t kSrcH = 180U;
    constexpr std::uint32_t kVpW = 700U;
    constexpr std::uint32_t kVpH = 400U;

    ScopedSdlWindow win("RemotePlay-DEC004-Scale", static_cast<int>(kVpW), static_cast<int>(kVpH));
    ASSERT_NE(win.get(), nullptr);
    auto winHandle = ui::extractNativeWindowHandle(win.get());
    ASSERT_TRUE(winHandle.has_value()) << winHandle.error().message;

    auto gpu = createPlatformGpuContext();
    ASSERT_NE(gpu, nullptr);
    ASSERT_TRUE(gpu->initializeForMonitor(0U).has_value());
    auto* d3dDevice = static_cast<ID3D11Device*>(gpu->nativeDevice().device);
    ASSERT_NE(d3dDevice, nullptr);

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig cfg{};
    cfg.viewportWidth = kVpW;
    cfg.viewportHeight = kVpH;
    cfg.scalingMode = VideoScalingMode::IntegerScale;
    cfg.framePacingMode = FramePacingMode::ImmediateVrr;
    cfg.enableGpuCursorOverlay = false;
    cfg.prefer10BitOutput = false;
    cfg.enableHdr10 = false;
    ASSERT_TRUE(renderer->initialize(*winHandle, gpu->nativeDevice(), cfg).has_value());

    ReadbackImage captured{};
    renderer->setOverlayCallback([&](const OverlayRenderTarget& target) {
        captured = readbackRgba8Texture(static_cast<ID3D11Device*>(target.nativeDevice),
                                        static_cast<ID3D11DeviceContext*>(target.nativeContext),
                                        static_cast<ID3D11Texture2D*>(target.backBufferTexture));
    });

    // Source pattern: top half = 1px alternating black/white columns, bottom half = sharp step edge
    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(kSrcW) * kSrcH * 4U, 0U);
    for (std::uint32_t y = 0U; y < kSrcH; ++y) {
        for (std::uint32_t x = 0U; x < kSrcW; ++x) {
            const bool white = (y < kSrcH / 2U) ? ((x & 1U) != 0U) : (x >= kSrcW / 2U);
            const std::uint8_t v = white ? 255U : 0U;
            const std::size_t idx = (static_cast<std::size_t>(y) * kSrcW + x) * 4U;
            bgra[idx + 0U] = v;
            bgra[idx + 1U] = v;
            bgra[idx + 2U] = v;
            bgra[idx + 3U] = 255U;
        }
    }

    auto srcTex = createBgra8Texture(d3dDevice, kSrcW, kSrcH, bgra);
    ASSERT_NE(srcTex, nullptr);
    const auto cs = core::ColorSpaceInfo::sdrBt709Full444();

    // 1) Integer scaling: 320x180 into 700x400 -> exact 2x centered (640x360 at origin 30, 20)
    ASSERT_TRUE(
        renderer
            ->present(makeFrame(srcTex.Get(), kSrcW, kSrcH, core::PixelFormat::Bgra8, cs, 1U), {})
            .has_value());

    const auto stInt = renderer->stats();
    EXPECT_TRUE(stInt.exactPixelBypassActive);
    EXPECT_EQ(stInt.activeScalingMode, VideoScalingMode::IntegerScale);
    EXPECT_FLOAT_EQ(stInt.contentX, 30.0F);
    EXPECT_FLOAT_EQ(stInt.contentY, 20.0F);
    EXPECT_FLOAT_EQ(stInt.contentWidth, 640.0F);
    EXPECT_FLOAT_EQ(stInt.contentHeight, 360.0F);

    ASSERT_EQ(captured.width, kVpW);
    ASSERT_EQ(captured.height, kVpH);

    // Letterbox / pillarbox borders must be pure black
    EXPECT_EQ(captured.at(10U, 200U).r, 0U);
    EXPECT_EQ(captured.at(350U, 5U).r, 0U);

    // Every source pixel in top half must map cleanly to a 2x2 block with zero cross-column blur
    for (std::uint32_t sx = 0U; sx < kSrcW; ++sx) {
        const std::uint8_t expected = ((sx & 1U) != 0U) ? 255U : 0U;
        const std::uint32_t dx = 30U + sx * 2U;
        ASSERT_EQ(captured.at(dx, 24U).r, expected);
        ASSERT_EQ(captured.at(dx + 1U, 24U).r, expected);
        ASSERT_EQ(captured.at(dx, 25U).r, expected);
        ASSERT_EQ(captured.at(dx + 1U, 25U).r, expected);
    }

    // 2) Fractional upscale 320x180 -> 500x281: compare Lanczos-2 vs BilinearFit on step edge
    constexpr std::uint32_t kFracW = 500U;
    constexpr std::uint32_t kFracH = 281U;
    ASSERT_TRUE(renderer->resize(kFracW, kFracH).has_value());

    renderer->setScalingMode(VideoScalingMode::Lanczos);
    ASSERT_TRUE(
        renderer
            ->present(makeFrame(srcTex.Get(), kSrcW, kSrcH, core::PixelFormat::Bgra8, cs, 2U), {})
            .has_value());
    const auto stLanczos = renderer->stats();
    EXPECT_FALSE(stLanczos.exactPixelBypassActive);
    EXPECT_EQ(stLanczos.activeScalingMode, VideoScalingMode::Lanczos);
    const ReadbackImage lanczosImg = captured;

    renderer->setScalingMode(VideoScalingMode::BilinearFit);
    ASSERT_TRUE(
        renderer
            ->present(makeFrame(srcTex.Get(), kSrcW, kSrcH, core::PixelFormat::Bgra8, cs, 3U), {})
            .has_value());
    const auto stBilinear = renderer->stats();
    EXPECT_FALSE(stBilinear.exactPixelBypassActive);
    EXPECT_EQ(stBilinear.activeScalingMode, VideoScalingMode::BilinearFit);
    const ReadbackImage bilinearImg = captured;

    ASSERT_EQ(lanczosImg.width, kFracW);
    ASSERT_EQ(bilinearImg.width, kFracW);

    // Inspect horizontal scanline through the bottom-half step edge (x = 250 in 500px width)
    const std::uint32_t scanY = kFracH * 3U / 4U;
    EXPECT_EQ(lanczosImg.at(40U, scanY).r, 0U);
    EXPECT_EQ(lanczosImg.at(kFracW - 40U, scanY).r, 255U);

    int maxLanczosGrad = 0;
    int maxBilinearGrad = 0;
    for (std::uint32_t x = 235U; x < 265U; ++x) {
        const int lg = std::abs(static_cast<int>(lanczosImg.at(x + 1U, scanY).r) -
                                static_cast<int>(lanczosImg.at(x, scanY).r));
        const int bg = std::abs(static_cast<int>(bilinearImg.at(x + 1U, scanY).r) -
                                static_cast<int>(bilinearImg.at(x, scanY).r));
        maxLanczosGrad = std::max(maxLanczosGrad, lg);
        maxBilinearGrad = std::max(maxBilinearGrad, bg);
    }
    std::cout << "[DEC-004 Scale] 320x180->500x281 max_step_gradient: lanczos=" << maxLanczosGrad
              << ", bilinear=" << maxBilinearGrad << "\n";
    EXPECT_GE(maxLanczosGrad, maxBilinearGrad)
        << "Lanczos-2 must preserve equal or sharper step contrast than BilinearFit";
    EXPECT_GT(maxLanczosGrad, 100);

    renderer->shutdown();
}

TEST(Dec004ScalingPacingCursorTest, GpuCursorOverlay_RendersAtExactHotspot_And_HidesCleanly) {
    constexpr std::uint32_t kW = 256U;
    constexpr std::uint32_t kH = 128U;

    ScopedSdlWindow win("RemotePlay-DEC004-Cursor", static_cast<int>(kW), static_cast<int>(kH));
    ASSERT_NE(win.get(), nullptr);
    auto winHandle = ui::extractNativeWindowHandle(win.get());
    ASSERT_TRUE(winHandle.has_value()) << winHandle.error().message;

    auto gpu = createPlatformGpuContext();
    ASSERT_NE(gpu, nullptr);
    ASSERT_TRUE(gpu->initializeForMonitor(0U).has_value());
    auto* d3dDevice = static_cast<ID3D11Device*>(gpu->nativeDevice().device);
    ASSERT_NE(d3dDevice, nullptr);

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig cfg{};
    cfg.viewportWidth = kW;
    cfg.viewportHeight = kH;
    cfg.scalingMode = VideoScalingMode::Native1to1;
    cfg.enableGpuCursorOverlay = true;
    cfg.prefer10BitOutput = false;
    cfg.enableHdr10 = false;
    ASSERT_TRUE(renderer->initialize(*winHandle, gpu->nativeDevice(), cfg).has_value());

    ReadbackImage captured{};
    renderer->setOverlayCallback([&](const OverlayRenderTarget& target) {
        captured = readbackRgba8Texture(static_cast<ID3D11Device*>(target.nativeDevice),
                                        static_cast<ID3D11DeviceContext*>(target.nativeContext),
                                        static_cast<ID3D11Texture2D*>(target.backBufferTexture));
    });

    // Pure black background video texture
    std::vector<std::uint8_t> blackBgra(static_cast<std::size_t>(kW) * kH * 4U, 0U);
    for (std::size_t i = 3U; i < blackBgra.size(); i += 4U) {
        blackBgra[i] = 255U;
    }
    auto bgTex = createBgra8Texture(d3dDevice, kW, kH, blackBgra);
    ASSERT_NE(bgTex, nullptr);

    // Upload 16x16 bright cyan BGRA32 cursor sprite (BGRA = 255, 255, 0, 255 -> RGBA = 0, 255, 255)
    constexpr std::uint32_t kCurW = 16U;
    constexpr std::uint32_t kCurH = 16U;
    constexpr std::uint64_t kHash = 0xDEADBEEF12345678ULL;
    core::CursorShapeData shape{};
    shape.width = kCurW;
    shape.height = kCurH;
    shape.hotspotX = 4;
    shape.hotspotY = 4;
    shape.type = core::CursorShapeType::ColorBgra;
    shape.shapeHash = kHash;
    shape.bgraPixels.resize(static_cast<std::size_t>(kCurW) * kCurH * 4U);
    for (std::size_t i = 0U; i < kCurW * kCurH; ++i) {
        shape.bgraPixels[i * 4U + 0U] = std::byte{255}; // B
        shape.bgraPixels[i * 4U + 1U] = std::byte{255}; // G
        shape.bgraPixels[i * 4U + 2U] = std::byte{0};   // R
        shape.bgraPixels[i * 4U + 3U] = std::byte{255}; // A
    }
    renderer->updateCursorShape(shape);
    // Deduplication check: identical shapeHash should be a clean no-op
    renderer->updateCursorShape(shape);

    core::CursorMetadata meta{};
    meta.visible = true;
    meta.positionUpdated = true;
    meta.x = 80;
    meta.y = 60;
    meta.width = kCurW;
    meta.height = kCurH;
    meta.hotspotX = 4;
    meta.hotspotY = 4;
    meta.shapeType = core::CursorShapeType::ColorBgra;
    meta.shapeHash = kHash;
    renderer->updateCursor(meta);

    const auto cs = core::ColorSpaceInfo::sdrBt709Full444();
    ASSERT_TRUE(
        renderer->present(makeFrame(bgTex.Get(), kW, kH, core::PixelFormat::Bgra8, cs, 1U), {})
            .has_value());

    const auto stVisible = renderer->stats();
    EXPECT_TRUE(stVisible.gpuCursorRendered);
    ASSERT_EQ(captured.width, kW);
    ASSERT_EQ(captured.height, kH);

    // Hotspot (4, 4) at (80, 60) places sprite at [76..91] x [56..71]
    for (std::uint32_t y = 56U; y < 72U; ++y) {
        for (std::uint32_t x = 76U; x < 92U; ++x) {
            const auto px = captured.at(x, y);
            ASSERT_EQ(px.r, 0U) << "at (" << x << "," << y << ")";
            ASSERT_EQ(px.g, 255U) << "at (" << x << "," << y << ")";
            ASSERT_EQ(px.b, 255U) << "at (" << x << "," << y << ")";
        }
    }
    // Immediate exterior pixels must remain pure black
    EXPECT_EQ(captured.at(75U, 56U).g, 0U);
    EXPECT_EQ(captured.at(92U, 56U).g, 0U);
    EXPECT_EQ(captured.at(76U, 55U).g, 0U);
    EXPECT_EQ(captured.at(76U, 72U).g, 0U);

    // Hide cursor -> must vanish completely
    meta.visible = false;
    renderer->updateCursor(meta);
    ASSERT_TRUE(
        renderer->present(makeFrame(bgTex.Get(), kW, kH, core::PixelFormat::Bgra8, cs, 2U), {})
            .has_value());

    const auto stHidden = renderer->stats();
    EXPECT_FALSE(stHidden.gpuCursorRendered);
    EXPECT_EQ(captured.at(80U, 60U).r, 0U);
    EXPECT_EQ(captured.at(80U, 60U).g, 0U);
    EXPECT_EQ(captured.at(80U, 60U).b, 0U);

    renderer->shutdown();
}

TEST(Dec004ScalingPacingCursorTest, Sustained_120To240Fps_VrrAndSmoothPacing_JitterUnder0_5ms) {
    // 1) Standalone high-resolution FramePacer accuracy @ 240 Hz (4.167 ms slot)
    FramePacer pacer;
    pacer.setTargetRefreshHz(240.0);
    constexpr int kPacerFrames = 100;
    const std::int64_t pacerStartUs = core::nowUs();
    for (int i = 0; i < kPacerFrames; ++i) {
        const std::int64_t wakeUs = pacer.waitForNextSlot();
        pacer.recordPresentTimestamp(wakeUs);
    }
    const std::int64_t pacerElapsedUs = core::nowUs() - pacerStartUs;
    const double pacerFps = (pacerElapsedUs > 0)
                                ? (static_cast<double>(kPacerFrames - 1) * 1'000'000.0 /
                                   static_cast<double>(pacerElapsedUs))
                                : 0.0;
    std::cout << "[DEC-004 FramePacer 240Hz] fps=" << pacerFps
              << ", last_interval_ms=" << pacer.lastFrameIntervalMs()
              << ", jitter_mad_ms=" << pacer.frameTimeJitterMs() << "\n";
    EXPECT_GE(pacer.pacedSamples(), static_cast<std::uint64_t>(kPacerFrames - 1));
    EXPECT_GT(pacer.lastFrameIntervalMs(), 0.0);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(pacer.frameTimeJitterMs(), 0.5)
        << "High-resolution FramePacer must hold < 0.5 ms MAD jitter at 240 Hz";
    EXPECT_GE(pacerFps, 200.0);
#endif

    // 2) Live D3D11VideoRenderer ImmediateVrr + SmoothFixedRefresh @ 120 Hz
    constexpr std::uint32_t kW = 256U;
    constexpr std::uint32_t kH = 128U;

    ScopedSdlWindow win("RemotePlay-DEC004-Pacing", static_cast<int>(kW), static_cast<int>(kH));
    ASSERT_NE(win.get(), nullptr);
    auto winHandle = ui::extractNativeWindowHandle(win.get());
    ASSERT_TRUE(winHandle.has_value()) << winHandle.error().message;

    auto gpu = createPlatformGpuContext();
    ASSERT_NE(gpu, nullptr);
    ASSERT_TRUE(gpu->initializeForMonitor(0U).has_value());
    auto* d3dDevice = static_cast<ID3D11Device*>(gpu->nativeDevice().device);
    ASSERT_NE(d3dDevice, nullptr);

    auto renderer = createPlatformVideoRenderer();
    ASSERT_NE(renderer, nullptr);

    VideoRendererConfig cfg{};
    cfg.viewportWidth = kW;
    cfg.viewportHeight = kH;
    cfg.allowTearingVrr = true;
    cfg.scalingMode = VideoScalingMode::Native1to1;
    cfg.framePacingMode = FramePacingMode::ImmediateVrr;
    cfg.enableGpuCursorOverlay = false;
    cfg.prefer10BitOutput = false;
    ASSERT_TRUE(renderer->initialize(*winHandle, gpu->nativeDevice(), cfg).has_value());

    std::vector<std::uint8_t> solidBgra(static_cast<std::size_t>(kW) * kH * 4U, 96U);
    auto tex = createBgra8Texture(d3dDevice, kW, kH, solidBgra);
    ASSERT_NE(tex, nullptr);
    const auto cs = core::ColorSpaceInfo::sdrBt709Full444();

    // Immediate VRR tearing burst (120 frames)
    constexpr std::uint64_t kVrrFrames = 120U;
    const std::int64_t vrrStartUs = core::nowUs();
    for (std::uint64_t i = 1U; i <= kVrrFrames; ++i) {
        ASSERT_TRUE(renderer
                        ->present(makeFrame(tex.Get(), kW, kH, core::PixelFormat::Bgra8, cs, i),
                                  PresentHints{.allowTearing = true, .renderOverlayHud = false})
                        .has_value());
    }
    const std::int64_t vrrElapsedUs = core::nowUs() - vrrStartUs;
    const double vrrFps =
        (vrrElapsedUs > 0)
            ? (static_cast<double>(kVrrFrames) * 1'000'000.0 / static_cast<double>(vrrElapsedUs))
            : 0.0;
    const auto stVrr = renderer->stats();
    std::cout << "[DEC-004 Renderer ImmediateVrr] fps=" << vrrFps
              << ", tearing=" << (stVrr.tearingActive ? "true" : "false")
              << ", jitter_mad_ms=" << stVrr.frameTimeJitterMs << "\n";
    EXPECT_EQ(stVrr.presentedFrames, kVrrFrames);
    EXPECT_EQ(stVrr.activeFramePacingMode, FramePacingMode::ImmediateVrr);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_GE(vrrFps, 120.0) << "Immediate VRR path must sustain >= 120 FPS";
#endif

    // Live-switch to SmoothFixedRefresh @ 120 Hz (80 frames)
    renderer->setFramePacingMode(FramePacingMode::SmoothFixedRefresh, 120.0);
    constexpr std::uint64_t kSmoothFrames = 80U;
    const std::int64_t smoothStartUs = core::nowUs();
    for (std::uint64_t i = 1U; i <= kSmoothFrames; ++i) {
        ASSERT_TRUE(renderer
                        ->present(makeFrame(tex.Get(), kW, kH, core::PixelFormat::Bgra8, cs,
                                            kVrrFrames + i),
                                  PresentHints{.allowTearing = true, .renderOverlayHud = false})
                        .has_value());
    }
    const std::int64_t smoothElapsedUs = core::nowUs() - smoothStartUs;
    const double smoothFps = (smoothElapsedUs > 0)
                                 ? (static_cast<double>(kSmoothFrames - 1U) * 1'000'000.0 /
                                    static_cast<double>(smoothElapsedUs))
                                 : 0.0;
    const auto stSmooth = renderer->stats();
    std::cout << "[DEC-004 Renderer Smooth120Hz] fps=" << smoothFps
              << ", last_interval_ms=" << stSmooth.lastFrameIntervalMs
              << ", jitter_mad_ms=" << stSmooth.frameTimeJitterMs << "\n";
    EXPECT_EQ(stSmooth.presentedFrames, kVrrFrames + kSmoothFrames);
    EXPECT_EQ(stSmooth.activeFramePacingMode, FramePacingMode::SmoothFixedRefresh);
    EXPECT_GT(stSmooth.lastFrameIntervalMs, 0.0);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(stSmooth.frameTimeJitterMs, 0.5)
        << "Smooth 120 Hz fixed-refresh pacing must sustain < 0.5 ms frame-time jitter";
    EXPECT_GE(smoothFps, 105.0);
#endif

    renderer->shutdown();
}

} // namespace

} // namespace remoteplay::media::test
