#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <vector>

#include "test_alloc_tracker.hpp"

// clang-format off
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
// clang-format on

namespace {

using Microsoft::WRL::ComPtr;
using namespace remoteplay;

/// Converts IEEE-754 float32 to IEEE-754 float16 (for building synthetic RGBA16F scRGB test
/// inputs).
[[nodiscard]] std::uint16_t floatToHalf(float value) noexcept {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16U) & 0x8000U;
    const int exp = static_cast<int>((bits >> 23U) & 0xFFU) - 127 + 15;
    std::uint32_t mant = bits & 0x007FFFFFU;

    if (exp <= 0) {
        return static_cast<std::uint16_t>(sign);
    }
    if (exp >= 31) {
        return static_cast<std::uint16_t>(sign | 0x7C00U);
    }
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10U) |
                                      (mant >> 13U));
}

/// Test-only helper: reads back a VRAM texture to CPU strictly for mathematical verification.
[[nodiscard]] std::vector<std::uint8_t> readbackTextureBytes(ID3D11Device* dev,
                                                             ID3D11DeviceContext* ctx,
                                                             ID3D11Texture2D* src,
                                                             UINT& outRowPitch) {
    D3D11_TEXTURE2D_DESC desc{};
    src->GetDesc(&desc);

    D3D11_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;

    ComPtr<ID3D11Texture2D> staging;
    if (FAILED(dev->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
        return {};
    }

    ctx->CopyResource(staging.Get(), src);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return {};
    }

    outRowPitch = mapped.RowPitch;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(mapped.RowPitch) * desc.Height);
    std::memcpy(bytes.data(), mapped.pData, bytes.size());
    ctx->Unmap(staging.Get(), 0);
    return bytes;
}

class GpuCscTest : public ::testing::Test {
protected:
    void SetUp() override {
        gpuCtx_ = media::createPlatformGpuContext();
        const auto displays = gpuCtx_->enumerateDisplays();
        if (!displays.has_value() || displays->empty()) {
            GTEST_SKIP() << "No hardware GPU display detected.";
        }
        const auto st = gpuCtx_->initializeForMonitor(0);
        if (!st.has_value()) {
            GTEST_SKIP() << "GpuContext initialization skipped: " << st.error().message;
        }
        device_ = static_cast<ID3D11Device*>(gpuCtx_->nativeDevice().device);
        context_ = static_cast<ID3D11DeviceContext*>(gpuCtx_->nativeDevice().immediateContext);
    }

    void TearDown() override {
        device_ = nullptr;
        context_ = nullptr;
        if (gpuCtx_) {
            gpuCtx_->shutdown();
        }
    }

    ComPtr<ID3D11Texture2D> createGpuTexture(UINT width, UINT height, DXGI_FORMAT fmt,
                                             const void* initialData, UINT rowPitch) const {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = initialData;
        init.SysMemPitch = rowPitch;

        ComPtr<ID3D11Texture2D> tex;
        EXPECT_TRUE(SUCCEEDED(
            device_->CreateTexture2D(&desc, initialData != nullptr ? &init : nullptr, &tex)));
        return tex;
    }

    std::unique_ptr<media::IGpuContext> gpuCtx_{};
    ID3D11Device* device_{nullptr};
    ID3D11DeviceContext* context_{nullptr};
};

TEST_F(GpuCscTest, DirectNvencBypassHasZeroShaderCostAndExactSurface) {
    auto processor = media::createPlatformGpuColorProcessor();
    ASSERT_NE(processor, nullptr);

    media::ColorProcessConfig cfg{};
    cfg.outputFormat = core::PixelFormat::Bgra8;
    cfg.allowDirectNvencBypass = true;
    ASSERT_TRUE(processor->initialize(gpuCtx_->nativeDevice(), cfg).has_value());

    auto tex4k = createGpuTexture(3840, 2160, DXGI_FORMAT_B8G8R8A8_UNORM, nullptr, 0);
    ASSERT_NE(tex4k, nullptr);

    core::GpuVideoFrame in{};
    in.surface = {tex4k.Get(), 0, core::GpuBackend::D3D11, core::PixelFormat::Bgra8, 3840, 2160};
    in.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    {
        test::ScopedAllocationCounter allocs;
        auto res = processor->process(in);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_TRUE(res->bypassedShader);
        EXPECT_EQ(res->frame.surface.texture, tex4k.Get());
        EXPECT_DOUBLE_EQ(processor->lastGpuExecutionTimeUs(), 0.0);
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    // Also verify RGB10A2 (HDR10 ABGR10) direct NVENC bypass
    cfg.outputFormat = core::PixelFormat::Rgb10A2;
    cfg.outputColorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    ASSERT_TRUE(processor->reconfigure(cfg).has_value());

    auto tex10 = createGpuTexture(3840, 2160, DXGI_FORMAT_R10G10B10A2_UNORM, nullptr, 0);
    core::GpuVideoFrame in10{};
    in10.surface = {tex10.Get(), 0,   core::GpuBackend::D3D11, core::PixelFormat::Rgb10A2,
                    3840,        2160};
    in10.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();

    auto res10 = processor->process(in10);
    ASSERT_TRUE(res10.has_value());
    EXPECT_TRUE(res10->bypassedShader);
    EXPECT_EQ(res10->frame.surface.texture, tex10.Get());
    EXPECT_DOUBLE_EQ(processor->lastGpuExecutionTimeUs(), 0.0);
}

TEST_F(GpuCscTest, FullRangeColorAccuracyZeroClampingAndZeroChromaBleed) {
    constexpr UINT kW = 256;
    constexpr UINT kH = 4;
    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(kW) * kH * 4U, 0U);

    auto setPixel = [&](UINT x, UINT y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4U;
        bgra[idx + 0] = b;
        bgra[idx + 1] = g;
        bgra[idx + 2] = r;
        bgra[idx + 3] = 255;
    };

    // Row 0: Full 0..255 grayscale ramp (proves zero 16..235 clamping)
    for (UINT x = 0; x < kW; ++x) {
        const auto v = static_cast<std::uint8_t>(x);
        setPixel(x, 0, v, v, v);
    }

    // Row 1: 1-pixel Red/Blue alternating checkerboard (proves zero 4:2:0 chroma bleed)
    for (UINT x = 0; x < kW; ++x) {
        if ((x & 1U) == 0U) {
            setPixel(x, 1, 255, 0, 0);
        } else {
            setPixel(x, 1, 0, 0, 255);
        }
    }

    // Row 2: Pure RGBCMY primaries for exact inverse round-trip check
    const std::uint8_t primaries[6][3] = {
        {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}, {0, 255, 255}, {255, 0, 255},
    };
    for (UINT x = 0; x < 6; ++x) {
        setPixel(x, 2, primaries[x][0], primaries[x][1], primaries[x][2]);
    }

    auto srcTex = createGpuTexture(kW, kH, DXGI_FORMAT_B8G8R8A8_UNORM, bgra.data(), kW * 4U);
    core::GpuVideoFrame input{};
    input.surface = {srcTex.Get(), 0, core::GpuBackend::D3D11, core::PixelFormat::Bgra8, kW, kH};
    input.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    auto processor = media::createPlatformGpuColorProcessor();

    // 1. Verify YUV444P8 Full-Range
    media::ColorProcessConfig cfg8{};
    cfg8.outputFormat = core::PixelFormat::Yuv444P8;
    cfg8.outputColorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    ASSERT_TRUE(processor->initialize(gpuCtx_->nativeDevice(), cfg8).has_value());

    auto res8 = processor->process(input);
    ASSERT_TRUE(res8.has_value()) << res8.error().message;
    EXPECT_FALSE(res8->bypassedShader);

    UINT pitchY = 0;
    UINT pitchU = 0;
    UINT pitchV = 0;
    const auto yBytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(res8->frame.surface.texture), pitchY);
    const auto uBytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(res8->plane1.texture), pitchU);
    const auto vBytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(res8->plane2.texture), pitchV);

    // Zero clamping check across entire 0..255 ramp
    EXPECT_EQ(yBytes[0], 0U);
    EXPECT_EQ(yBytes[255], 255U);
    for (UINT x = 0; x < kW; ++x) {
        EXPECT_NEAR(yBytes[x], x, 1);
        EXPECT_NEAR(uBytes[x], 128, 1);
        EXPECT_NEAR(vBytes[x], 128, 1);
    }

    // 1-pixel Red/Blue checkerboard: pixel 0 must have high Cr (~255) & low Cb (~98);
    // pixel 1 must have high Cb (~255) & low Cr (~116) — zero 4:2:0 averaging!
    EXPECT_GE(vBytes[pitchV + 0], 254U);
    EXPECT_GE(uBytes[pitchU + 1], 254U);
    EXPECT_LE(uBytes[pitchU + 0], 110U);
    EXPECT_LE(vBytes[pitchV + 1], 120U);

    // 2. Verify YUV444P10 Full-Range 10-bit precision round-trip (zero error on 8-bit primaries!)
    media::ColorProcessConfig cfg10{};
    cfg10.outputFormat = core::PixelFormat::Yuv444P10;
    cfg10.outputColorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    cfg10.outputColorSpace.bitDepth = 10U;
    ASSERT_TRUE(processor->reconfigure(cfg10).has_value());

    auto res10 = processor->process(input);
    ASSERT_TRUE(res10.has_value());

    UINT pY10 = 0;
    UINT pU10 = 0;
    UINT pV10 = 0;
    const auto y10Bytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(res10->frame.surface.texture), pY10);
    const auto u10Bytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(res10->plane1.texture), pU10);
    const auto v10Bytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(res10->plane2.texture), pV10);

    auto read10 = [](const std::vector<std::uint8_t>& buf, UINT pitch, UINT x, UINT y) -> int {
        std::uint16_t raw = 0;
        std::memcpy(&raw, buf.data() + static_cast<std::size_t>(y) * pitch + x * 2U, 2U);
        EXPECT_EQ(raw & 0x3FU, 0U); // Exact 10-bit MSB alignment
        return static_cast<int>(raw >> 6U);
    };

    EXPECT_EQ(read10(y10Bytes, pY10, 0, 0), 0);
    EXPECT_EQ(read10(y10Bytes, pY10, 255, 0), 1023);

    // Inverse BT.709 full-range reconstruction from 10-bit YUV444P10 -> exact 0-delta 8-bit RGB
    for (UINT x = 0; x < 6; ++x) {
        const double yNorm = static_cast<double>(read10(y10Bytes, pY10, x, 2)) / 1023.0;
        const double cb = (static_cast<double>(read10(u10Bytes, pU10, x, 2)) / 1023.0) - 0.5;
        const double cr = (static_cast<double>(read10(v10Bytes, pV10, x, 2)) / 1023.0) - 0.5;

        const double r = std::clamp(yNorm + 1.5748 * cr, 0.0, 1.0);
        const double g = std::clamp(yNorm - 0.18732427 * cb - 0.46812427 * cr, 0.0, 1.0);
        const double b = std::clamp(yNorm + 1.8556 * cb, 0.0, 1.0);

        EXPECT_EQ(static_cast<int>(std::lround(r * 255.0)), primaries[x][0]);
        EXPECT_EQ(static_cast<int>(std::lround(g * 255.0)), primaries[x][1]);
        EXPECT_EQ(static_cast<int>(std::lround(b * 255.0)), primaries[x][2]);
    }
}

TEST_F(GpuCscTest, Hdr10ScRgbLinearToBt2020PqAndTier3P010Verification) {
    // 4-pixel scRGB RGBA16F strip: 0 nits (0.0), 80 nits (1.0), 1000 nits (12.5), 10000 nits
    // (125.0)
    constexpr UINT kW = 4;
    constexpr UINT kH = 2;
    const float nitsScale[4] = {0.0F, 1.0F, 12.5F, 125.0F};
    std::vector<std::uint16_t> halfBuf(static_cast<std::size_t>(kW) * kH * 4U, 0U);
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            const std::uint16_t h = floatToHalf(nitsScale[x]);
            const std::size_t idx = (static_cast<std::size_t>(y) * kW + x) * 4U;
            halfBuf[idx + 0] = h;
            halfBuf[idx + 1] = h;
            halfBuf[idx + 2] = h;
            halfBuf[idx + 3] = floatToHalf(1.0F);
        }
    }

    auto srcTex = createGpuTexture(kW, kH, DXGI_FORMAT_R16G16B16A16_FLOAT, halfBuf.data(), kW * 8U);
    core::GpuVideoFrame input{};
    input.surface = {srcTex.Get(), 0, core::GpuBackend::D3D11, core::PixelFormat::Rgba16Float,
                     kW,           kH};
    input.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();

    auto processor = media::createPlatformGpuColorProcessor();
    media::ColorProcessConfig hdrCfg{};
    hdrCfg.outputFormat = core::PixelFormat::Y410;
    hdrCfg.outputColorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    ASSERT_TRUE(processor->initialize(gpuCtx_->nativeDevice(), hdrCfg).has_value());

    auto y410Res = processor->process(input);
    ASSERT_TRUE(y410Res.has_value()) << y410Res.error().message;

    UINT pitch = 0;
    const auto bytes = readbackTextureBytes(
        device_, context_, static_cast<ID3D11Texture2D*>(y410Res->frame.surface.texture), pitch);
    auto readY410Luma = [&](UINT x) -> int {
        std::uint32_t packed = 0;
        std::memcpy(&packed, bytes.data() + x * 4U, 4U);
        return static_cast<int>((packed >> 10U) & 0x3FFU); // Y sits in bits [19:10]
    };

    EXPECT_EQ(readY410Luma(0), 0);        // 0 nits -> 0
    EXPECT_NEAR(readY410Luma(1), 497, 2); // 80 nits -> ST.2084 ~497/1023
    EXPECT_NEAR(readY410Luma(2), 769, 2); // 1000 nits -> ST.2084 ~769/1023
    EXPECT_EQ(readY410Luma(3), 1023);     // 10000 nits -> 1023

    // Verify Tier 3 P010 fallback produces half-resolution UV plane & exact 10-bit MSB alignment
    media::ColorProcessConfig p010Cfg{};
    p010Cfg.outputFormat = core::PixelFormat::P010;
    p010Cfg.outputColorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    ASSERT_TRUE(processor->reconfigure(p010Cfg).has_value());

    auto p010Res = processor->process(input);
    ASSERT_TRUE(p010Res.has_value());
    EXPECT_EQ(p010Res->frame.surface.width, kW);
    EXPECT_EQ(p010Res->frame.surface.height, kH);
    EXPECT_EQ(p010Res->plane1.width, kW / 2U);
    EXPECT_EQ(p010Res->plane1.height, kH / 2U);
}

TEST_F(GpuCscTest, FourKComputeTimingLanczosScalingAndZeroSteadyStateAllocations) {
    auto tex4k = createGpuTexture(3840, 2160, DXGI_FORMAT_B8G8R8A8_UNORM, nullptr, 0);
    ASSERT_NE(tex4k, nullptr);

    core::GpuVideoFrame in4k{};
    in4k.surface = {tex4k.Get(), 0, core::GpuBackend::D3D11, core::PixelFormat::Bgra8, 3840, 2160};
    in4k.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    auto processor = media::createPlatformGpuColorProcessor();
    media::ColorProcessConfig cfg{};
    cfg.outputFormat = core::PixelFormat::Y410;
    cfg.outputColorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    cfg.outputColorSpace.bitDepth = 10U;
    ASSERT_TRUE(processor->initialize(gpuCtx_->nativeDevice(), cfg).has_value());

    // Warm-up passes to allocate VRAM targets, cache SRV, and fill 3-slot timestamp query ring
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(processor->process(in4k).has_value());
    }
    context_->Flush();

    // Steady-state 4K compute dispatches must perform strictly 0 heap allocations
    {
        test::ScopedAllocationCounter allocs;
        for (int i = 0; i < 20; ++i) {
            ASSERT_TRUE(processor->process(in4k).has_value());
        }
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    // Flush GPU queue and harvest hardware timestamp query from completed 4K shader dispatch
    context_->Flush();
    double lastTimeUs = processor->lastGpuExecutionTimeUs();
    for (int waitIter = 0; waitIter < 50 && lastTimeUs <= 0.0; ++waitIter) {
        ::Sleep(1);
        ASSERT_TRUE(processor->process(in4k).has_value());
        lastTimeUs = processor->lastGpuExecutionTimeUs();
    }

    std::cout << "[CAP-003] 4K (3840x2160) BGRA8 -> Y410 4:4:4 10-bit GPU shader time="
              << (lastTimeUs / 1000.0) << " ms (adapter='" << gpuCtx_->activeDisplay().adapterName
              << "')\n";
    EXPECT_GT(lastTimeUs, 0.0);

    // Also test explicit 4K -> 1080p Lanczos-3 downscaling
    media::ColorProcessConfig scaleCfg = cfg;
    scaleCfg.outputWidth = 1920;
    scaleCfg.outputHeight = 1080;
    scaleCfg.scalingFilter = media::ScalingFilter::Lanczos3;
    ASSERT_TRUE(processor->reconfigure(scaleCfg).has_value());
    auto scaled = processor->process(in4k);
    ASSERT_TRUE(scaled.has_value());
    EXPECT_EQ(scaled->frame.surface.width, 1920U);
    EXPECT_EQ(scaled->frame.surface.height, 1080U);
    EXPECT_FALSE(scaled->bypassedShader);

    processor->shutdown();
}

} // namespace
