#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/HdrSwapchainConfig.hpp"
#include "remoteplay/media/VideoDecoderFactory.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <iostream>
#include <optional>
#include <vector>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media::test {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] std::optional<AdapterEncoderProfile> findNvidiaAdapter() {
    EncoderCapabilityRegistry registry;
    auto probed = registry.probeAllAdapters();
    if (!probed.has_value()) {
        return std::nullopt;
    }
    for (const auto& a : *probed) {
        if (a.vendor == EncoderVendor::NvidiaNvenc && a.isHardwareAccelerated) {
            return a;
        }
    }
    return std::nullopt;
}

[[nodiscard]] ComPtr<ID3D11Texture2D> createD3D11Texture(ID3D11Device* device, std::uint32_t width,
                                                         std::uint32_t height, DXGI_FORMAT format,
                                                         const void* initialData,
                                                         std::uint32_t rowPitch) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = format;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initialData;
    init.SysMemPitch = rowPitch;

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, initialData != nullptr ? &init : nullptr, &tex))) {
        return nullptr;
    }
    return tex;
}

/// Converts 8-bit RGB to Full-Range BT.709 YUV (exact 0..255).
void rgbToBt709FullYuv(std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t& outY,
                       std::uint8_t& outU, std::uint8_t& outV) noexcept {
    const double rf = static_cast<double>(r) / 255.0;
    const double gf = static_cast<double>(g) / 255.0;
    const double bf = static_cast<double>(b) / 255.0;

    const double y = 0.2126 * rf + 0.7152 * gf + 0.0722 * bf;
    const double u = (bf - y) / 1.8556 + 0.5;
    const double v = (rf - y) / 1.5748 + 0.5;

    outY = static_cast<std::uint8_t>(std::clamp(std::lround(y * 255.0), 0L, 255L));
    outU = static_cast<std::uint8_t>(std::clamp(std::lround(u * 255.0), 0L, 255L));
    outV = static_cast<std::uint8_t>(std::clamp(std::lround(v * 255.0), 0L, 255L));
}

/// Builds a 1-pixel alternating pure Red (255,0,0) / pure Blue (0,0,255) micro-text glyph test
/// pattern in Full-Range BT.709 AYUV — the strictest possible test for 4:4:4 chroma bleed.
void buildOnePixelRedBlueTextAyuv(std::uint32_t width, std::uint32_t height, std::uint32_t seed,
                                  std::vector<std::uint8_t>& outAyuv,
                                  std::vector<std::uint8_t>& outY, std::vector<std::uint8_t>& outU,
                                  std::vector<std::uint8_t>& outV) {
    std::uint8_t redY = 0;
    std::uint8_t redU = 0;
    std::uint8_t redV = 0;
    std::uint8_t blueY = 0;
    std::uint8_t blueU = 0;
    std::uint8_t blueV = 0;
    std::uint8_t blackY = 0;
    std::uint8_t blackU = 128;
    std::uint8_t blackV = 128;
    rgbToBt709FullYuv(255U, 0U, 0U, redY, redU, redV);
    rgbToBt709FullYuv(0U, 0U, 255U, blueY, blueU, blueV);

    const std::size_t n = static_cast<std::size_t>(width) * height;
    outAyuv.resize(n * 4U);
    outY.resize(n);
    outU.resize(n);
    outV.resize(n);

    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint8_t yv = blackY;
            std::uint8_t uv = blackU;
            std::uint8_t vv = blackV;

            if (y < height / 3U) {
                // 1-pixel vertical alternating pure Red / pure Blue strokes
                const bool isRed = (((x + seed) & 1U) == 0U);
                yv = isRed ? redY : blueY;
                uv = isRed ? redU : blueU;
                vv = isRed ? redV : blueV;
            } else if (y < (2U * height) / 3U) {
                // 1-pixel horizontal alternating pure Red / pure Blue lines
                const bool isRed = (((y + seed) & 1U) == 0U);
                yv = isRed ? redY : blueY;
                uv = isRed ? redU : blueU;
                vv = isRed ? redV : blueV;
            } else {
                // 1-pixel Red/Blue checkerboard micro-glyph matrix on pure black background
                const std::uint32_t cellX = (x + seed) % 8U;
                const std::uint32_t cellY = y % 8U;
                if (cellX == 1U || cellX == 5U || cellY == 2U) {
                    const bool isRed = (((x + y + seed) & 1U) == 0U);
                    yv = isRed ? redY : blueY;
                    uv = isRed ? redU : blueU;
                    vv = isRed ? redV : blueV;
                }
            }

            const std::size_t idx = static_cast<std::size_t>(y) * width + x;
            outY[idx] = yv;
            outU[idx] = uv;
            outV[idx] = vv;
            outAyuv[idx * 4U + 0U] = vv;
            outAyuv[idx * 4U + 1U] = uv;
            outAyuv[idx * 4U + 2U] = yv;
            outAyuv[idx * 4U + 3U] = 255U;
        }
    }
}

struct OwnedPacket {
    std::vector<std::byte> bytes{};
    core::VideoCodec codec{core::VideoCodec::Hevc};
    core::ColorSpaceInfo colorSpace{};
    std::uint64_t frameIndex{0};
    bool isIdr{false};
};

void verifyExactYuv444P8Texture(ID3D11Device* device, ID3D11DeviceContext* ctx,
                                ID3D11Texture2D* decodedTex, std::uint32_t width,
                                std::uint32_t height, const std::vector<std::uint8_t>& refY,
                                const std::vector<std::uint8_t>& refU,
                                const std::vector<std::uint8_t>& refV) {
    D3D11_TEXTURE2D_DESC desc{};
    decodedTex->GetDesc(&desc);
    ASSERT_EQ(desc.Usage, D3D11_USAGE_DEFAULT);
    ASSERT_EQ(desc.CPUAccessFlags, 0U);
    ASSERT_NE(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE, 0U);
    ASSERT_EQ(desc.ArraySize, 3U);
    ASSERT_EQ(desc.Format, DXGI_FORMAT_R8_UNORM);

    D3D11_TEXTURE2D_DESC stageDesc = desc;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.BindFlags = 0U;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    ComPtr<ID3D11Texture2D> staging;
    ASSERT_TRUE(SUCCEEDED(device->CreateTexture2D(&stageDesc, nullptr, &staging)));
    ctx->CopyResource(staging.Get(), decodedTex);

    const std::array<const std::vector<std::uint8_t>*, 3> refs = {&refY, &refU, &refV};
    std::size_t diffPixels = 0;
    for (UINT slice = 0; slice < 3U; ++slice) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        ASSERT_TRUE(SUCCEEDED(ctx->Map(staging.Get(), slice, D3D11_MAP_READ, 0, &mapped)));
        const auto* base = static_cast<const std::uint8_t*>(mapped.pData);
        const auto& expected = *refs[slice];
        for (std::uint32_t y = 0; y < height; ++y) {
            const std::uint8_t* row = base + static_cast<std::size_t>(y) * mapped.RowPitch;
            for (std::uint32_t x = 0; x < width; ++x) {
                if (row[x] != expected[static_cast<std::size_t>(y) * width + x]) {
                    ++diffPixels;
                }
            }
        }
        ctx->Unmap(staging.Get(), slice);
    }
    EXPECT_EQ(diffPixels, 0U) << "1-pixel Red/Blue 4:4:4 lossless mismatch: " << diffPixels
                              << " differing samples";
}

} // namespace

TEST(Dec002ColorHdrTest, BitstreamParser_ExtractsExactSpsVuiAndHdr10Sei) {
    const auto nv = findNvidiaAdapter();
    if (!nv.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter available";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nv->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    constexpr std::uint32_t kW = 640;
    constexpr std::uint32_t kH = 360;

    // 1. Live HEVC 10-bit 4:4:4 HDR10 bitstream with custom mastering display luminance + MaxCLL
    core::VideoProfile hevcHdrProfile{};
    hevcHdrProfile.width = kW;
    hevcHdrProfile.height = kH;
    hevcHdrProfile.refreshRateNumerator = 60;
    hevcHdrProfile.refreshRateDenominator = 1;
    hevcHdrProfile.codec = core::VideoCodec::Hevc;
    hevcHdrProfile.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    hevcHdrProfile.colorSpace.hdr.minLuminanceNits = 0.005F;
    hevcHdrProfile.colorSpace.hdr.maxLuminanceNits = 1500.0F;
    hevcHdrProfile.colorSpace.hdr.maxContentLightLevel = 1200U;
    hevcHdrProfile.colorSpace.hdr.maxFrameAverageLightLevel = 450U;
    hevcHdrProfile.bitrateKbps = 0;
    hevcHdrProfile.constQp = 14;
    hevcHdrProfile.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), hevcHdrProfile).has_value());

    std::vector<std::uint32_t> rgb10(static_cast<std::size_t>(kW) * kH, 0xC0000000U);
    auto tex10 =
        createD3D11Texture(d3d11Dev, kW, kH, DXGI_FORMAT_R10G10B10A2_UNORM, rgb10.data(), kW * 4U);
    ASSERT_NE(tex10, nullptr);

    core::GpuVideoFrame frame10{};
    frame10.surface = {
        .texture = tex10.Get(),
        .subresourceIndex = 0,
        .backend = core::GpuBackend::D3D11,
        .pixelFormat = core::PixelFormat::Rgb10A2,
        .width = kW,
        .height = kH,
    };
    frame10.colorSpace = hevcHdrProfile.colorSpace;
    frame10.frameIndex = 0;

    std::vector<std::byte> hevcIdr;
    ASSERT_TRUE(encoder
                    ->encode(frame10, EncodeHints{},
                             [&](const core::EncodedVideoPacket& pkt) {
                                 hevcIdr.assign(pkt.payload.begin(), pkt.payload.end());
                             })
                    .has_value());
    encoder->shutdown();

    const auto parsedHevc = parseBitstreamColorMetadata(core::VideoCodec::Hevc, hevcIdr);
    EXPECT_TRUE(parsedHevc.hasVuiColor);
    EXPECT_TRUE(parsedHevc.hasFullRangeFlag);
    EXPECT_TRUE(parsedHevc.vui.fullRange);
    EXPECT_EQ(parsedHevc.vui.colourPrimaries, 9U);          // BT.2020
    EXPECT_EQ(parsedHevc.vui.transferCharacteristics, 16U); // PQ ST.2084
    EXPECT_EQ(parsedHevc.vui.matrixCoefficients, 9U);       // BT.2020-NCL
    ASSERT_TRUE(parsedHevc.chroma.has_value());
    EXPECT_EQ(*parsedHevc.chroma, core::ChromaSubsampling::Yuv444);
    ASSERT_TRUE(parsedHevc.bitDepth.has_value());
    EXPECT_EQ(*parsedHevc.bitDepth, 10U);
    EXPECT_TRUE(parsedHevc.hasMasteringDisplay);
    EXPECT_TRUE(parsedHevc.hasContentLightLevel);
    EXPECT_NEAR(parsedHevc.hdr.maxLuminanceNits, 1500.0F, 0.5F);
    EXPECT_NEAR(parsedHevc.hdr.minLuminanceNits, 0.005F, 0.0005F);
    EXPECT_EQ(parsedHevc.hdr.maxContentLightLevel, 1200U);
    EXPECT_EQ(parsedHevc.hdr.maxFrameAverageLightLevel, 450U);

    // 2. Live H.264 4:4:4 SDR Full-Range SPS VUI parsing
    core::VideoProfile h264Profile{};
    h264Profile.width = kW;
    h264Profile.height = kH;
    h264Profile.refreshRateNumerator = 60;
    h264Profile.refreshRateDenominator = 1;
    h264Profile.codec = core::VideoCodec::H264;
    h264Profile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    h264Profile.bitrateKbps = 0;
    h264Profile.constQp = 0;
    h264Profile.intraRefreshEnabled = false;

    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), h264Profile).has_value());
    std::vector<std::uint8_t> ayuv(static_cast<std::size_t>(kW) * kH * 4U, 128U);
    auto texAyuv = createD3D11Texture(d3d11Dev, kW, kH, DXGI_FORMAT_AYUV, ayuv.data(), kW * 4U);
    ASSERT_NE(texAyuv, nullptr);

    core::GpuVideoFrame frame8{};
    frame8.surface = {
        .texture = texAyuv.Get(),
        .subresourceIndex = 0,
        .backend = core::GpuBackend::D3D11,
        .pixelFormat = core::PixelFormat::Ayuv,
        .width = kW,
        .height = kH,
    };
    frame8.colorSpace = h264Profile.colorSpace;

    std::vector<std::byte> h264Idr;
    ASSERT_TRUE(encoder
                    ->encode(frame8, EncodeHints{},
                             [&](const core::EncodedVideoPacket& pkt) {
                                 h264Idr.assign(pkt.payload.begin(), pkt.payload.end());
                             })
                    .has_value());
    encoder->shutdown();

    const auto parsedH264 = parseBitstreamColorMetadata(core::VideoCodec::H264, h264Idr);
    EXPECT_TRUE(parsedH264.hasVuiColor);
    EXPECT_TRUE(parsedH264.hasFullRangeFlag);
    EXPECT_TRUE(parsedH264.vui.fullRange);
    EXPECT_EQ(parsedH264.vui.colourPrimaries, 1U); // BT.709
    EXPECT_EQ(parsedH264.vui.matrixCoefficients, 1U);
    ASSERT_TRUE(parsedH264.chroma.has_value());
    EXPECT_EQ(*parsedH264.chroma, core::ChromaSubsampling::Yuv444);
    ASSERT_TRUE(parsedH264.bitDepth.has_value());
    EXPECT_EQ(*parsedH264.bitDepth, 8U);

    gpuCtx->shutdown();
}

TEST(Dec002ColorHdrTest, OnePixelRedBlueText_ZeroChromaBleed_HardwareHevc444Lossless) {
    const auto nv = findNvidiaAdapter();
    if (!nv.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }
    if (!nv->capabilities.hevc.supports444 || !nv->capabilities.hevc.supportsBitExactLossless) {
        GTEST_SKIP() << "Adapter lacks HEVC 4:4:4 lossless encode";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nv->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    auto* d3d11Ctx = static_cast<ID3D11DeviceContext*>(gpuCtx->nativeDevice().immediateContext);

    constexpr std::uint32_t kW = 640;
    constexpr std::uint32_t kH = 360;

    core::VideoProfile profile{};
    profile.width = kW;
    profile.height = kH;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    profile.bitrateKbps = 0;
    profile.constQp = 0;
    profile.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), profile).has_value());

    // Default options (allowSoftwareFallback = false): must use hardware NVDEC!
    auto decoder = createPlatformVideoDecoder(DecoderOptions{});
    ASSERT_TRUE(
        decoder->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Hevc, profile.colorSpace)
            .has_value());
    EXPECT_TRUE(decoder->capabilities().isHardwareAccelerated);
    EXPECT_FALSE(decoder->capabilities().softwareFallbackActive);
    EXPECT_EQ(decoder->capabilities().activeBackend, DecoderBackend::NvdecCuda);

    std::vector<std::uint8_t> ayuv;
    std::vector<std::uint8_t> refY;
    std::vector<std::uint8_t> refU;
    std::vector<std::uint8_t> refV;

    for (std::uint32_t f = 0; f < 3U; ++f) {
        buildOnePixelRedBlueTextAyuv(kW, kH, f, ayuv, refY, refU, refV);
        auto tex = createD3D11Texture(d3d11Dev, kW, kH, DXGI_FORMAT_AYUV, ayuv.data(), kW * 4U);
        ASSERT_NE(tex, nullptr);

        core::GpuVideoFrame inFrame{};
        inFrame.surface = {
            .texture = tex.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Ayuv,
            .width = kW,
            .height = kH,
        };
        inFrame.colorSpace = profile.colorSpace;
        inFrame.frameIndex = f;

        std::vector<std::byte> encoded;
        bool isIdr = false;
        ASSERT_TRUE(encoder
                        ->encode(inFrame, EncodeHints{},
                                 [&](const core::EncodedVideoPacket& pkt) {
                                     encoded.assign(pkt.payload.begin(), pkt.payload.end());
                                     isIdr = pkt.isIdr;
                                 })
                        .has_value());

        core::EncodedVideoPacket decPkt{
            .payload = encoded,
            .codec = core::VideoCodec::Hevc,
            .colorSpace = profile.colorSpace,
            .frameIndex = f,
            .isIdr = isIdr,
        };

        std::uint32_t emitted = 0;
        ASSERT_TRUE(decoder
                        ->decode(decPkt,
                                 [&](const core::GpuVideoFrame& out) {
                                     ++emitted;
                                     EXPECT_EQ(out.surface.pixelFormat,
                                               core::PixelFormat::Yuv444P8);
                                     verifyExactYuv444P8Texture(
                                         d3d11Dev, d3d11Ctx,
                                         static_cast<ID3D11Texture2D*>(out.surface.texture), kW, kH,
                                         refY, refU, refV);
                                 })
                        .has_value());
        EXPECT_EQ(emitted, 1U);
    }

    decoder->shutdown();
    encoder->shutdown();
    gpuCtx->shutdown();
}

TEST(Dec002ColorHdrTest,
     OnePixelRedBlueText_ZeroChromaBleed_OptInSoftwareSimd_H264Hi444PP_And_AmdIgpu) {
    const auto nv = findNvidiaAdapter();
    if (!nv.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter available to generate lossless test stream";
    }

    auto nvCtx = createPlatformGpuContext();
    ASSERT_TRUE(nvCtx->initializeForAdapter(nv->adapterIndex).has_value());
    auto* nvDev = static_cast<ID3D11Device*>(nvCtx->nativeDevice().device);
    auto* nvImmCtx = static_cast<ID3D11DeviceContext*>(nvCtx->nativeDevice().immediateContext);

    constexpr std::uint32_t kW = 640;
    constexpr std::uint32_t kH = 360;

    std::vector<std::uint8_t> ayuv;
    std::vector<std::uint8_t> refY;
    std::vector<std::uint8_t> refU;
    std::vector<std::uint8_t> refV;
    buildOnePixelRedBlueTextAyuv(kW, kH, 0U, ayuv, refY, refU, refV);

    // Encode H.264 Hi444PP Bit-Exact Lossless packet on RTX 5060
    core::VideoProfile h264Lossless{};
    h264Lossless.width = kW;
    h264Lossless.height = kH;
    h264Lossless.codec = core::VideoCodec::H264;
    h264Lossless.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    h264Lossless.bitrateKbps = 0;
    h264Lossless.constQp = 0;
    h264Lossless.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_TRUE(encoder->initialize(nvCtx->nativeDevice(), h264Lossless).has_value());
    auto tex = createD3D11Texture(nvDev, kW, kH, DXGI_FORMAT_AYUV, ayuv.data(), kW * 4U);
    ASSERT_NE(tex, nullptr);

    core::GpuVideoFrame inFrame{};
    inFrame.surface = {
        .texture = tex.Get(),
        .subresourceIndex = 0,
        .backend = core::GpuBackend::D3D11,
        .pixelFormat = core::PixelFormat::Ayuv,
        .width = kW,
        .height = kH,
    };
    inFrame.colorSpace = h264Lossless.colorSpace;

    std::vector<std::byte> h264Bytes;
    ASSERT_TRUE(encoder
                    ->encode(inFrame, EncodeHints{},
                             [&](const core::EncodedVideoPacket& pkt) {
                                 h264Bytes.assign(pkt.payload.begin(), pkt.payload.end());
                             })
                    .has_value());
    encoder->shutdown();

    // 1. Verify default allowSoftwareFallback = false rejects H.264 Hi444PP cleanly on NVIDIA
    {
        auto strictDecoder = createPlatformVideoDecoder(DecoderOptions{
            .preferredBackend = DecoderBackend::Auto,
            .allowSoftwareFallback = false,
        });
        const auto strictStatus = strictDecoder->initialize(
            nvCtx->nativeDevice(), core::VideoCodec::H264, h264Lossless.colorSpace);
        if (!nv->capabilities.h264.supports444 || !strictStatus.has_value()) {
            ASSERT_FALSE(strictStatus.has_value());
            EXPECT_EQ(strictStatus.error().code, core::ErrorCode::Unsupported);
        }
    }

    // 2. Opt-in allowSoftwareFallback = true activates multi-threaded SIMD fallback with telemetry
    // warning, 0-frame lag, VRAM SRV upload, and 0 differing pixels on 1px Red/Blue text!
    {
        auto swDecoder = createPlatformVideoDecoder(DecoderOptions{
            .preferredBackend = DecoderBackend::Auto,
            .allowSoftwareFallback = true,
        });
        const auto swInit = swDecoder->initialize(nvCtx->nativeDevice(), core::VideoCodec::H264,
                                                  h264Lossless.colorSpace);
        ASSERT_TRUE(swInit.has_value()) << swInit.error().message;
        const auto caps = swDecoder->capabilities();
        EXPECT_EQ(caps.activeBackend, DecoderBackend::SoftwareSimd);
        EXPECT_FALSE(caps.isHardwareAccelerated);
        EXPECT_TRUE(caps.softwareFallbackActive);
        EXPECT_FALSE(caps.telemetryWarning.empty());

        core::EncodedVideoPacket pkt{
            .payload = h264Bytes,
            .codec = core::VideoCodec::H264,
            .colorSpace = h264Lossless.colorSpace,
            .frameIndex = 0,
            .isIdr = true,
        };
        std::uint32_t emitted = 0;
        ASSERT_TRUE(swDecoder
                        ->decode(pkt,
                                 [&](const core::GpuVideoFrame& out) {
                                     ++emitted;
                                     EXPECT_EQ(out.surface.pixelFormat,
                                               core::PixelFormat::Yuv444P8);
                                     verifyExactYuv444P8Texture(
                                         nvDev, nvImmCtx,
                                         static_cast<ID3D11Texture2D*>(out.surface.texture), kW, kH,
                                         refY, refU, refV);
                                 })
                        .has_value());
        EXPECT_EQ(emitted, 1U);
        swDecoder->shutdown();
    }

    // 3. Also test opt-in SoftwareSimd on the primary display GPU (e.g. AMD Radeon 860M lacking
    // 4:4:4 HW decode) decoding HEVC 4:4:4 Lossless!
    auto primaryCtx = createPlatformGpuContext();
    if (auto displays = primaryCtx->enumerateDisplays();
        displays.has_value() && !displays->empty() &&
        primaryCtx->initializeForMonitor(0).has_value()) {
        auto primaryCaps = probeDecoderCapabilities(primaryCtx->nativeDevice());
        if (primaryCaps.has_value() && !primaryCaps->supportsHevc_444) {
            core::VideoProfile hevcLossless = h264Lossless;
            hevcLossless.codec = core::VideoCodec::Hevc;
            ASSERT_TRUE(encoder->initialize(nvCtx->nativeDevice(), hevcLossless).has_value());
            std::vector<std::byte> hevcBytes;
            ASSERT_TRUE(encoder
                            ->encode(inFrame, EncodeHints{},
                                     [&](const core::EncodedVideoPacket& pkt) {
                                         hevcBytes.assign(pkt.payload.begin(), pkt.payload.end());
                                     })
                            .has_value());
            encoder->shutdown();

            // Strict mode must reject on non-4:4:4 iGPU
            auto strictIgpu = createPlatformVideoDecoder(DecoderOptions{
                .preferredBackend = DecoderBackend::Auto,
                .allowSoftwareFallback = false,
            });
            const auto strictRes = strictIgpu->initialize(
                primaryCtx->nativeDevice(), core::VideoCodec::Hevc, hevcLossless.colorSpace);
            ASSERT_FALSE(strictRes.has_value());
            EXPECT_EQ(strictRes.error().code, core::ErrorCode::Unsupported);

            // Opt-in SIMD mode decodes bit-exactly onto iGPU VRAM!
            auto swIgpu = createPlatformVideoDecoder(DecoderOptions{
                .preferredBackend = DecoderBackend::Auto,
                .allowSoftwareFallback = true,
            });
            ASSERT_TRUE(swIgpu
                            ->initialize(primaryCtx->nativeDevice(), core::VideoCodec::Hevc,
                                         hevcLossless.colorSpace)
                            .has_value());
            EXPECT_TRUE(swIgpu->capabilities().softwareFallbackActive);

            auto* igpuDev = static_cast<ID3D11Device*>(primaryCtx->nativeDevice().device);
            auto* igpuImm =
                static_cast<ID3D11DeviceContext*>(primaryCtx->nativeDevice().immediateContext);

            core::EncodedVideoPacket hevcPkt{
                .payload = hevcBytes,
                .codec = core::VideoCodec::Hevc,
                .colorSpace = hevcLossless.colorSpace,
                .frameIndex = 0,
                .isIdr = true,
            };
            std::uint32_t emitted = 0;
            ASSERT_TRUE(swIgpu
                            ->decode(hevcPkt,
                                     [&](const core::GpuVideoFrame& out) {
                                         ++emitted;
                                         verifyExactYuv444P8Texture(
                                             igpuDev, igpuImm,
                                             static_cast<ID3D11Texture2D*>(out.surface.texture), kW,
                                             kH, refY, refU, refV);
                                     })
                            .has_value());
            EXPECT_EQ(emitted, 1U);
            swIgpu->shutdown();
        }
        primaryCtx->shutdown();
    }

    nvCtx->shutdown();
}

TEST(Dec002ColorHdrTest, SoftwareSimd_10Bit444_MsbAlignedUploadAndLatchedHdr10AcrossPFrames) {
    const auto nv = findNvidiaAdapter();
    if (!nv.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nv->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    auto* d3d11Ctx = static_cast<ID3D11DeviceContext*>(gpuCtx->nativeDevice().immediateContext);

    constexpr std::uint32_t kW = 640;
    constexpr std::uint32_t kH = 360;

    core::VideoProfile profile{};
    profile.width = kW;
    profile.height = kH;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    profile.colorSpace.hdr.maxLuminanceNits = 1500.0F;
    profile.colorSpace.hdr.maxContentLightLevel = 1200U;
    profile.colorSpace.hdr.maxFrameAverageLightLevel = 450U;
    profile.bitrateKbps = 0;
    profile.constQp = 14;
    profile.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), profile).has_value());

    std::vector<std::uint32_t> rgb10(static_cast<std::size_t>(kW) * kH);
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::uint32_t r = (x * 1023U) / kW;
            const std::uint32_t g = (y * 1023U) / kH;
            const std::uint32_t b = 512U;
            rgb10[static_cast<std::size_t>(y) * kW + x] =
                (r & 0x3FFU) | ((g & 0x3FFU) << 10U) | ((b & 0x3FFU) << 20U) | (3U << 30U);
        }
    }
    auto tex =
        createD3D11Texture(d3d11Dev, kW, kH, DXGI_FORMAT_R10G10B10A2_UNORM, rgb10.data(), kW * 4U);
    ASSERT_NE(tex, nullptr);

    std::vector<OwnedPacket> packets;
    for (std::uint32_t f = 0; f < 4U; ++f) {
        core::GpuVideoFrame inFrame{};
        inFrame.surface = {
            .texture = tex.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Rgb10A2,
            .width = kW,
            .height = kH,
        };
        inFrame.colorSpace = profile.colorSpace;
        inFrame.frameIndex = f;
        ASSERT_TRUE(encoder
                        ->encode(inFrame, EncodeHints{},
                                 [&](const core::EncodedVideoPacket& pkt) {
                                     OwnedPacket owned{};
                                     owned.bytes.assign(pkt.payload.begin(), pkt.payload.end());
                                     owned.codec = pkt.codec;
                                     owned.colorSpace = pkt.colorSpace;
                                     owned.frameIndex = f;
                                     owned.isIdr = pkt.isIdr;
                                     packets.push_back(std::move(owned));
                                 })
                        .has_value());
    }
    encoder->shutdown();

    // Initialize SoftwareSimd with default SDR fallback ColorSpaceInfo to prove that SPS/VUI +
    // HDR10 SEI parsed from frame 0 latches and propagates accurately across P-frames 1..3!
    auto decoder = createPlatformVideoDecoder(DecoderOptions{
        .preferredBackend = DecoderBackend::SoftwareSimd,
        .allowSoftwareFallback = true,
    });
    ASSERT_TRUE(decoder
                    ->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Hevc,
                                 core::ColorSpaceInfo::sdrBt709Full444())
                    .has_value());

    for (std::uint32_t f = 0; f < packets.size(); ++f) {
        core::EncodedVideoPacket pkt{
            .payload = packets[f].bytes,
            .codec = core::VideoCodec::Hevc,
            .colorSpace = core::ColorSpaceInfo::sdrBt709Full444(),
            .frameIndex = f,
            .isIdr = packets[f].isIdr,
        };
        std::uint32_t emitted = 0;
        ASSERT_TRUE(
            decoder
                ->decode(pkt,
                         [&](const core::GpuVideoFrame& out) {
                             ++emitted;
                             EXPECT_EQ(out.surface.pixelFormat, core::PixelFormat::Yuv444P10);
                             EXPECT_EQ(out.colorSpace.primaries, core::ColorPrimaries::Bt2020);
                             EXPECT_EQ(out.colorSpace.transfer, core::TransferFunction::PqSt2084);
                             EXPECT_EQ(out.colorSpace.range, core::ColorRange::Full);
                             EXPECT_EQ(out.colorSpace.bitDepth, 10U);
                             EXPECT_TRUE(out.colorSpace.hdr.enabled);
                             EXPECT_NEAR(out.colorSpace.hdr.maxLuminanceNits, 1500.0F, 0.5F);
                             EXPECT_EQ(out.colorSpace.hdr.maxContentLightLevel, 1200U);
                             EXPECT_EQ(out.colorSpace.hdr.maxFrameAverageLightLevel, 450U);

                             if (f == 0U) {
                                 auto* outTex = static_cast<ID3D11Texture2D*>(out.surface.texture);
                                 D3D11_TEXTURE2D_DESC desc{};
                                 outTex->GetDesc(&desc);
                                 ASSERT_EQ(desc.Format, DXGI_FORMAT_R16_UNORM);
                                 ASSERT_EQ(desc.ArraySize, 3U);

                                 D3D11_TEXTURE2D_DESC stageDesc = desc;
                                 stageDesc.Usage = D3D11_USAGE_STAGING;
                                 stageDesc.BindFlags = 0U;
                                 stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                                 ComPtr<ID3D11Texture2D> staging;
                                 ASSERT_TRUE(SUCCEEDED(
                                     d3d11Dev->CreateTexture2D(&stageDesc, nullptr, &staging)));
                                 d3d11Ctx->CopyResource(staging.Get(), outTex);

                                 D3D11_MAPPED_SUBRESOURCE mapped{};
                                 ASSERT_TRUE(SUCCEEDED(
                                     d3d11Ctx->Map(staging.Get(), 0U, D3D11_MAP_READ, 0, &mapped)));
                                 const auto* row0 = static_cast<const std::uint16_t*>(mapped.pData);
                                 for (std::uint32_t x = 0; x < kW; ++x) {
                                     // MSB-aligned 10-bit in R16_UNORM: lowest 6 bits must be 0
                                     EXPECT_EQ(row0[x] & 0x003FU, 0U);
                                 }
                                 d3d11Ctx->Unmap(staging.Get(), 0U);
                             }
                         })
                .has_value());
        EXPECT_EQ(emitted, 1U);
    }

    decoder->shutdown();
    gpuCtx->shutdown();
}

TEST(Dec002ColorHdrTest, Hdr10Passthrough_ActivatesDxgiSwapchainColorSpaceAndMetadata) {
    // 1. Pure swapchain policy resolution for HDR10 display vs SDR display
    DisplayOutputInfo hdrDisplay{};
    hdrDisplay.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    DisplayOutputInfo sdrDisplay{};
    sdrDisplay.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    const auto hdrStream = core::ColorSpaceInfo::hdr10Bt2020Full444();
    const auto sdrStream = core::ColorSpaceInfo::sdrBt709Full444();

    const auto onHdrMonitor = resolveSwapchainColorConfig(hdrStream, hdrDisplay);
    EXPECT_EQ(onHdrMonitor.mode, SwapchainColorMode::Hdr10Bt2020Pq);
    EXPECT_EQ(onHdrMonitor.swapchainFormat, core::PixelFormat::Rgb10A2);
    EXPECT_FALSE(onHdrMonitor.requiresToneMapping);
    EXPECT_TRUE(onHdrMonitor.hdrMetadata.enabled);

    const auto onSdrMonitor = resolveSwapchainColorConfig(hdrStream, sdrDisplay);
    EXPECT_EQ(onSdrMonitor.mode, SwapchainColorMode::SdrToneMapped);
    EXPECT_TRUE(onSdrMonitor.requiresToneMapping);

    const auto sdrOnSdr = resolveSwapchainColorConfig(sdrStream, sdrDisplay);
    EXPECT_EQ(sdrOnSdr.mode, SwapchainColorMode::SdrBt709Full);
    EXPECT_FALSE(sdrOnSdr.requiresToneMapping);

    // 2. Real Windows DXGI Flip-Model 10-bit SwapChain4 activation check
    auto gpuCtx = createPlatformGpuContext();
    auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No attached displays for DXGI SwapChain4 test";
    }
    ASSERT_TRUE(gpuCtx->initializeForMonitor(0).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RemotePlayDec002HdrTestWindow";
    ::RegisterClassExW(&wc);

    HWND hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"HDR10Test", WS_OVERLAPPEDWINDOW, 0, 0, 320,
                                  240, nullptr, nullptr, wc.hInstance, nullptr);
    ASSERT_NE(hwnd, nullptr);
    struct WindowGuard {
        HWND h;
        HINSTANCE inst;
        const wchar_t* cls;
        ~WindowGuard() noexcept {
            if (h != nullptr) {
                ::DestroyWindow(h);
            }
            ::UnregisterClassW(cls, inst);
        }
    } winGuard{hwnd, wc.hInstance, wc.lpszClassName};

    ComPtr<IDXGIDevice> dxgiDev;
    ASSERT_TRUE(SUCCEEDED(d3d11Dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))));
    ComPtr<IDXGIAdapter> adapter;
    ASSERT_TRUE(SUCCEEDED(dxgiDev->GetAdapter(&adapter)));
    ComPtr<IDXGIFactory2> factory2;
    ASSERT_TRUE(SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&factory2))));

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = 320;
    scDesc.Height = 240;
    scDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = 2;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapChain1;
    ASSERT_TRUE(SUCCEEDED(
        factory2->CreateSwapChainForHwnd(d3d11Dev, hwnd, &scDesc, nullptr, nullptr, &swapChain1)));

    const auto hdrApply = applyDxgiSwapchainColorSpace(swapChain1.Get(), hdrStream);
    ASSERT_TRUE(hdrApply.has_value()) << hdrApply.error().message;
    std::cout << "[DXGI HDR10 SwapChain4] active_display_hdr="
              << gpuCtx->activeDisplay().colorSpace.hdr.enabled
              << ", applied_mode=" << static_cast<int>(*hdrApply) << "\n";
    if (gpuCtx->activeDisplay().colorSpace.hdr.enabled) {
        EXPECT_EQ(*hdrApply, SwapchainColorMode::Hdr10Bt2020Pq);
    } else {
        EXPECT_TRUE(*hdrApply == SwapchainColorMode::Hdr10Bt2020Pq ||
                    *hdrApply == SwapchainColorMode::SdrToneMapped);
    }

    const auto sdrApply = applyDxgiSwapchainColorSpace(swapChain1.Get(), sdrStream);
    ASSERT_TRUE(sdrApply.has_value()) << sdrApply.error().message;
    EXPECT_EQ(*sdrApply, SwapchainColorMode::SdrBt709Full);

    swapChain1.Reset();
    gpuCtx->shutdown();
}

} // namespace remoteplay::media::test
