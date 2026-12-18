#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/VideoDecoderFactory.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <optional>
#include <vector>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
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

void fillSyntheticAyuvPattern(std::uint32_t width, std::uint32_t height, std::uint32_t seed,
                              std::vector<std::uint8_t>& outAyuv, std::vector<std::uint8_t>& outY,
                              std::vector<std::uint8_t>& outU, std::vector<std::uint8_t>& outV) {
    const std::size_t count = static_cast<std::size_t>(width) * height;
    outAyuv.resize(count * 4U);
    outY.resize(count);
    outU.resize(count);
    outV.resize(count);

    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint8_t yv = 0;
            std::uint8_t uv = 128;
            std::uint8_t vv = 128;
            if (y < height / 3U) {
                yv = static_cast<std::uint8_t>((x + seed * 7U) & 0xFFU);
                uv = static_cast<std::uint8_t>((x * 2U + y + seed * 3U) & 0xFFU);
                vv = static_cast<std::uint8_t>((255U - ((x + seed * 5U) & 0xFFU)) & 0xFFU);
            } else if (y < (2U * height) / 3U) {
                const bool odd = ((x + y + seed) & 1U) != 0U;
                yv = odd ? 250U : 5U;
                uv = odd ? 12U : 244U;
                vv = odd ? 242U : 14U;
            } else {
                yv = static_cast<std::uint8_t>(((x ^ y) + seed * 11U) & 0xFFU);
                uv = static_cast<std::uint8_t>((x * 3U + y * 5U + seed) & 0xFFU);
                vv = static_cast<std::uint8_t>((x * 7U - y * 3U + seed) & 0xFFU);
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

struct OwnedEncodedPacket {
    std::vector<std::byte> bytes{};
    core::VideoCodec codec{core::VideoCodec::Hevc};
    core::ColorSpaceInfo colorSpace{};
    std::uint64_t frameIndex{0};
    std::int64_t captureTimestampUs{0};
    bool isIdr{false};
};

[[nodiscard]] std::vector<OwnedEncodedPacket>
encodeSequenceWithNvenc(const core::NativeGpuDeviceHandle& gpuDev,
                        const core::VideoProfile& profile, std::uint32_t frameCount,
                        core::PixelFormat inputPixFmt, DXGI_FORMAT dxgiFmt) {
    std::vector<OwnedEncodedPacket> packets;
    auto encoder = createNvencVideoEncoder();
    if (!encoder || !encoder->initialize(gpuDev, profile).has_value()) {
        return packets;
    }

    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuDev.device);
    constexpr std::size_t kRingSize = 3;
    std::array<ComPtr<ID3D11Texture2D>, kRingSize> ring{};

    const std::size_t byteSize =
        (dxgiFmt == DXGI_FORMAT_NV12)
            ? (static_cast<std::size_t>(profile.width) * (profile.height + profile.height / 2U))
        : (dxgiFmt == DXGI_FORMAT_P010)
            ? (static_cast<std::size_t>(profile.width) * (profile.height + profile.height / 2U) *
               2U)
            : (static_cast<std::size_t>(profile.width) * profile.height * 4U);
    const std::uint32_t rowPitch =
        (dxgiFmt == DXGI_FORMAT_NV12)
            ? profile.width
            : (dxgiFmt == DXGI_FORMAT_P010 ? profile.width * 2U : profile.width * 4U);

    std::vector<std::uint8_t> buf(byteSize);
    for (std::size_t s = 0; s < kRingSize; ++s) {
        if (dxgiFmt == DXGI_FORMAT_NV12) {
            std::fill(buf.begin(), buf.end(), static_cast<std::uint8_t>(48U + s * 32U));
        } else if (dxgiFmt == DXGI_FORMAT_P010) {
            auto* p16 = reinterpret_cast<std::uint16_t*>(buf.data());
            const std::size_t elems = byteSize / 2U;
            std::fill(p16, p16 + elems, static_cast<std::uint16_t>((256U + s * 128U) << 6U));
        } else {
            const std::uint32_t boxX = (profile.width / 4U) + static_cast<std::uint32_t>(s) * 48U;
            const std::uint32_t boxY = (profile.height / 4U) + static_cast<std::uint32_t>(s) * 24U;
            const std::uint32_t boxW = profile.width / 4U;
            const std::uint32_t boxH = profile.height / 4U;
            for (std::uint32_t y = 0; y < profile.height; ++y) {
                std::uint8_t* row = buf.data() + static_cast<std::size_t>(y) * profile.width * 4U;
                const std::uint8_t bgG = static_cast<std::uint8_t>((y * 255U) / profile.height);
                const bool inBoxY = (y >= boxY && y < boxY + boxH);
                for (std::uint32_t x = 0; x < profile.width; ++x) {
                    std::uint8_t b = static_cast<std::uint8_t>((x * 255U) / profile.width);
                    std::uint8_t g = bgG;
                    std::uint8_t r = static_cast<std::uint8_t>(((x + y) * 127U) /
                                                               (profile.width + profile.height));
                    if (inBoxY && x >= boxX && x < boxX + boxW) {
                        r = static_cast<std::uint8_t>(((x - boxX) * 4U) & 0xFFU);
                        g = static_cast<std::uint8_t>(((y - boxY) * 4U) & 0xFFU);
                        b = (((x + y) & 8U) != 0U) ? 235U : 20U;
                    }
                    row[x * 4U + 0U] = b;
                    row[x * 4U + 1U] = g;
                    row[x * 4U + 2U] = r;
                    row[x * 4U + 3U] = 255U;
                }
            }
        }
        ring[s] = createD3D11Texture(d3d11Dev, profile.width, profile.height, dxgiFmt, buf.data(),
                                     rowPitch);
        if (!ring[s]) {
            encoder->shutdown();
            return {};
        }
    }

    packets.reserve(frameCount);
    for (std::uint32_t f = 0; f < frameCount; ++f) {
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = ring[f % kRingSize].Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = inputPixFmt,
            .width = profile.width,
            .height = profile.height,
        };
        frame.colorSpace = profile.colorSpace;
        frame.frameIndex = f;
        frame.captureTimestampUs = static_cast<std::int64_t>(f) * 16667;

        const auto st =
            encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                OwnedEncodedPacket owned{};
                owned.bytes.assign(pkt.payload.begin(), pkt.payload.end());
                owned.codec = pkt.codec;
                owned.colorSpace = pkt.colorSpace;
                owned.frameIndex = pkt.frameIndex;
                owned.captureTimestampUs = pkt.captureTimestampUs;
                owned.isIdr = pkt.isIdr;
                packets.push_back(std::move(owned));
            });
        if (!st.has_value()) {
            encoder->shutdown();
            return {};
        }
    }

    encoder->shutdown();
    return packets;
}

void verifyNvdecBitExactLosslessLoopback(core::VideoCodec codec) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available for NVENC/NVDEC 4:4:4 loopback";
    }
    const auto& encCaps = nvAdapter->capabilities.forCodec(codec);
    if (!encCaps.supported || !encCaps.supportsBitExactLossless || !encCaps.supports444) {
        GTEST_SKIP() << "Adapter does not support 4:4:4 lossless encode for this codec";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    auto* d3d11Ctx = static_cast<ID3D11DeviceContext*>(gpuCtx->nativeDevice().immediateContext);

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;

    core::VideoProfile encProfile{};
    encProfile.width = kWidth;
    encProfile.height = kHeight;
    encProfile.refreshRateNumerator = 60;
    encProfile.refreshRateDenominator = 1;
    encProfile.codec = codec;
    encProfile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    encProfile.bitrateKbps = 0;
    encProfile.constQp = 0;
    encProfile.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), encProfile).has_value());

    auto decoder = createPlatformVideoDecoder(DecoderBackend::Auto);
    ASSERT_NE(decoder, nullptr);
    const auto decInit = decoder->initialize(gpuCtx->nativeDevice(), codec, encProfile.colorSpace);
    ASSERT_TRUE(decInit.has_value()) << decInit.error().message;
    EXPECT_EQ(decoder->capabilities().activeBackend, DecoderBackend::NvdecCuda);

    // Staging texture solely inside the test to verify bit-exact decoded VRAM pixels
    D3D11_TEXTURE2D_DESC stageDesc{};
    stageDesc.Width = kWidth;
    stageDesc.Height = kHeight;
    stageDesc.MipLevels = 1U;
    stageDesc.ArraySize = 3U;
    stageDesc.Format = DXGI_FORMAT_R8_UNORM;
    stageDesc.SampleDesc.Count = 1U;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stagingTex;
    ASSERT_TRUE(SUCCEEDED(d3d11Dev->CreateTexture2D(&stageDesc, nullptr, &stagingTex)));

    std::vector<std::uint8_t> ayuvBytes;
    std::vector<std::uint8_t> refY;
    std::vector<std::uint8_t> refU;
    std::vector<std::uint8_t> refV;

    for (std::uint32_t f = 0; f < 4U; ++f) {
        fillSyntheticAyuvPattern(kWidth, kHeight, f, ayuvBytes, refY, refU, refV);
        auto inTex = createD3D11Texture(d3d11Dev, kWidth, kHeight, DXGI_FORMAT_AYUV,
                                        ayuvBytes.data(), kWidth * 4U);
        ASSERT_NE(inTex, nullptr);

        core::GpuVideoFrame inFrame{};
        inFrame.surface = {
            .texture = inTex.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Ayuv,
            .width = kWidth,
            .height = kHeight,
        };
        inFrame.colorSpace = encProfile.colorSpace;
        inFrame.frameIndex = f;
        inFrame.captureTimestampUs = static_cast<std::int64_t>(f) * 16667;

        std::vector<std::byte> encodedBytes;
        bool isIdr = false;
        ASSERT_TRUE(encoder
                        ->encode(inFrame, EncodeHints{},
                                 [&](const core::EncodedVideoPacket& pkt) {
                                     encodedBytes.assign(pkt.payload.begin(), pkt.payload.end());
                                     isIdr = pkt.isIdr;
                                 })
                        .has_value());
        ASSERT_FALSE(encodedBytes.empty());

        core::EncodedVideoPacket decPkt{
            .payload = encodedBytes,
            .codec = codec,
            .colorSpace = encProfile.colorSpace,
            .frameIndex = f,
            .captureTimestampUs = inFrame.captureTimestampUs,
            .encodeCompleteTimestampUs = core::nowUs(),
            .isIdr = isIdr,
        };

        std::uint32_t emittedCount = 0;
        const auto decStatus = decoder->decode(decPkt, [&](const core::GpuVideoFrame& outFrame) {
            ++emittedCount;
            EXPECT_EQ(outFrame.frameIndex, f);
            EXPECT_EQ(outFrame.surface.backend, core::GpuBackend::D3D11);
            EXPECT_EQ(outFrame.surface.pixelFormat, core::PixelFormat::Yuv444P8);
            EXPECT_EQ(outFrame.surface.width, kWidth);
            EXPECT_EQ(outFrame.surface.height, kHeight);
            ASSERT_NE(outFrame.surface.texture, nullptr);

            auto* outTex = static_cast<ID3D11Texture2D*>(outFrame.surface.texture);
            D3D11_TEXTURE2D_DESC outDesc{};
            outTex->GetDesc(&outDesc);
            EXPECT_EQ(outDesc.Usage, D3D11_USAGE_DEFAULT);
            EXPECT_EQ(outDesc.CPUAccessFlags, 0U);
            EXPECT_NE(outDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE, 0U);
            EXPECT_EQ(outDesc.ArraySize, 3U);
            EXPECT_EQ(outDesc.Format, DXGI_FORMAT_R8_UNORM);

            ComPtr<ID3D11Device> ownerDev;
            outTex->GetDevice(&ownerDev);
            EXPECT_EQ(ownerDev.Get(), d3d11Dev);

            d3d11Ctx->CopyResource(stagingTex.Get(), outTex);

            const std::array<const std::vector<std::uint8_t>*, 3> refs = {&refY, &refU, &refV};
            std::size_t diffPixels = 0;
            for (UINT slice = 0; slice < 3U; ++slice) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                ASSERT_TRUE(
                    SUCCEEDED(d3d11Ctx->Map(stagingTex.Get(), slice, D3D11_MAP_READ, 0, &mapped)));
                const auto* base = static_cast<const std::uint8_t*>(mapped.pData);
                const auto& expectedPlane = *refs[slice];
                for (std::uint32_t y = 0; y < kHeight; ++y) {
                    const std::uint8_t* row = base + static_cast<std::size_t>(y) * mapped.RowPitch;
                    for (std::uint32_t x = 0; x < kWidth; ++x) {
                        if (row[x] != expectedPlane[static_cast<std::size_t>(y) * kWidth + x]) {
                            ++diffPixels;
                        }
                    }
                }
                d3d11Ctx->Unmap(stagingTex.Get(), slice);
            }
            EXPECT_EQ(diffPixels, 0U) << "NVENC->NVDEC bit-exact lossless mismatch on frame " << f;
        });

        ASSERT_TRUE(decStatus.has_value()) << decStatus.error().message;
        // Strictly 0-frame buffering lag: frame N emitted synchronously inside decode(packet_N)
        EXPECT_EQ(emittedCount, 1U) << "Expected immediate 0-lag emit on frame " << f;
    }

    decoder->shutdown();
    encoder->shutdown();
    gpuCtx->shutdown();
}

} // namespace

TEST(HwDecoderTest, ProbeCapabilities_ReportsHardwareDecodeOnLocalGpus) {
    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    auto displaysRes = gpuCtx->enumerateDisplays();
    ASSERT_TRUE(displaysRes.has_value());
    if (displaysRes->empty()) {
        GTEST_SKIP() << "No desktop displays detected";
    }

    ASSERT_TRUE(gpuCtx->initializeForMonitor(0).has_value());
    auto primaryCaps = probeDecoderCapabilities(gpuCtx->nativeDevice());
    ASSERT_TRUE(primaryCaps.has_value()) << primaryCaps.error().message;
    EXPECT_TRUE(primaryCaps->isHardwareAccelerated);
    EXPECT_TRUE(primaryCaps->supportsH264);
    EXPECT_TRUE(primaryCaps->supportsHevc);
    std::cout << "[Primary Display GPU Decode Caps] hw=" << primaryCaps->isHardwareAccelerated
              << " h264=" << primaryCaps->supportsH264 << " hevc=" << primaryCaps->supportsHevc
              << " av1=" << primaryCaps->supportsAv1 << " 10bit=" << primaryCaps->supports10Bit
              << " 444=" << primaryCaps->supports444 << "\n";
    gpuCtx->shutdown();

    if (const auto nv = findNvidiaAdapter(); nv.has_value()) {
        ASSERT_TRUE(gpuCtx->initializeForAdapter(nv->adapterIndex).has_value());
        auto nvCaps = probeDecoderCapabilities(gpuCtx->nativeDevice());
        ASSERT_TRUE(nvCaps.has_value()) << nvCaps.error().message;
        EXPECT_TRUE(nvCaps->isHardwareAccelerated);
        EXPECT_TRUE(nvCaps->supportsH264);
        EXPECT_TRUE(nvCaps->supportsHevc);
        EXPECT_TRUE(nvCaps->supports444);
        EXPECT_TRUE(nvCaps->supports10Bit);
        EXPECT_TRUE(nvCaps->supportsBitExactLossless);
        std::cout << "[NVIDIA GPU Decode Caps] hw=" << nvCaps->isHardwareAccelerated
                  << " h264=" << nvCaps->supportsH264 << " hevc=" << nvCaps->supportsHevc
                  << " av1=" << nvCaps->supportsAv1 << " 10bit=" << nvCaps->supports10Bit
                  << " 444=" << nvCaps->supports444
                  << " lossless=" << nvCaps->supportsBitExactLossless << " max=" << nvCaps->maxWidth
                  << "x" << nvCaps->maxHeight << "\n";
        gpuCtx->shutdown();
    }
}

TEST(HwDecoderTest, D3D11VA_ZeroLag_And_Latency_1080p_And_4K) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available to generate live hardware bitstream";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    auto runDecodeBenchmark = [&](std::uint32_t width, std::uint32_t height, double maxAvgMs,
                                  const char* label) {
        constexpr std::uint32_t kWarmupFrames = 30;
        constexpr std::uint32_t kMeasuredFrames = 60;
        constexpr std::uint32_t kTotalFrames = kWarmupFrames + kMeasuredFrames;

        core::VideoProfile encProfile{};
        encProfile.width = width;
        encProfile.height = height;
        encProfile.refreshRateNumerator = 60;
        encProfile.refreshRateDenominator = 1;
        encProfile.codec = core::VideoCodec::Hevc;
        encProfile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        encProfile.colorSpace.chroma = core::ChromaSubsampling::Yuv420;
        encProfile.bitrateKbps = 0;
        encProfile.constQp = 16;
        encProfile.intraRefreshEnabled = false;

        auto packets = encodeSequenceWithNvenc(gpuCtx->nativeDevice(), encProfile, kTotalFrames,
                                               core::PixelFormat::Nv12, DXGI_FORMAT_NV12);
        ASSERT_EQ(packets.size(), kTotalFrames);

        auto decoder = createPlatformVideoDecoder(DecoderBackend::D3D11VA);
        ASSERT_NE(decoder, nullptr);
        const auto decInit = decoder->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Hevc,
                                                 encProfile.colorSpace);
        ASSERT_TRUE(decInit.has_value()) << decInit.error().message;
        EXPECT_EQ(decoder->capabilities().activeBackend, DecoderBackend::D3D11VA);

        std::int64_t totalMeasuredUs = 0;
        for (std::uint32_t i = 0; i < kTotalFrames; ++i) {
            const auto& owned = packets[i];
            core::EncodedVideoPacket pkt{
                .payload = owned.bytes,
                .codec = owned.codec,
                .colorSpace = owned.colorSpace,
                .frameIndex = owned.frameIndex,
                .captureTimestampUs = owned.captureTimestampUs,
                .encodeCompleteTimestampUs = owned.captureTimestampUs,
                .isIdr = owned.isIdr,
            };

            std::uint32_t emitted = 0;
            const std::int64_t t0 = core::nowUs();
            const auto st = decoder->decode(pkt, [&](const core::GpuVideoFrame& out) {
                ++emitted;
                EXPECT_EQ(out.frameIndex, owned.frameIndex);
                EXPECT_EQ(out.surface.backend, core::GpuBackend::D3D11);
                EXPECT_EQ(out.surface.pixelFormat, core::PixelFormat::Nv12);
                EXPECT_EQ(out.surface.width, width);
                EXPECT_EQ(out.surface.height, height);
                ASSERT_NE(out.surface.texture, nullptr);

                if (i == kWarmupFrames) {
                    auto* tex = static_cast<ID3D11Texture2D*>(out.surface.texture);
                    D3D11_TEXTURE2D_DESC desc{};
                    tex->GetDesc(&desc);
                    EXPECT_EQ(desc.Usage, D3D11_USAGE_DEFAULT);
                    EXPECT_EQ(desc.CPUAccessFlags, 0U);
                    EXPECT_NE(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE, 0U);

                    ComPtr<ID3D11Device> owner;
                    tex->GetDevice(&owner);
                    EXPECT_EQ(owner.Get(), d3d11Dev);
                }
            });
            const std::int64_t t1 = core::nowUs();

            ASSERT_TRUE(st.has_value())
                << "Frame " << i << " decode failed: " << st.error().message;
            ASSERT_EQ(emitted, 1U) << "Buffering lag detected on frame " << i;
            if (i >= kWarmupFrames) {
                totalMeasuredUs += (t1 - t0);
            }
        }

        const double avgMs =
            static_cast<double>(totalMeasuredUs) / (static_cast<double>(kMeasuredFrames) * 1000.0);
        std::cout << "[D3D11VA " << label << "] avg_decode_ms=" << avgMs << "\n";
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
        EXPECT_LE(avgMs, maxAvgMs);
#else
        (void)maxAvgMs;
#endif
        decoder->shutdown();
    };

    runDecodeBenchmark(1920U, 1080U, 2.0, "1080p HEVC NV12");
    runDecodeBenchmark(3840U, 2160U, 3.5, "4K HEVC NV12");
    gpuCtx->shutdown();
}

TEST(HwDecoderTest, NvdecCuda_H264_444_RejectedCleanlyOrDecodesLosslessly) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());

    auto decoder = createPlatformVideoDecoder(DecoderBackend::Auto);
    const auto st = decoder->initialize(gpuCtx->nativeDevice(), core::VideoCodec::H264,
                                        core::ColorSpaceInfo::sdrBt709Full444());
    if (!st.has_value()) {
        // Current NVIDIA NVDEC silicon supports HEVC 4:4:4 (not H.264 4:4:4); verify fail-fast
        // ErrorCode::Unsupported instead of silent CPU fallback or crash.
        EXPECT_EQ(st.error().code, core::ErrorCode::Unsupported);
        gpuCtx->shutdown();
        return;
    }

    decoder->shutdown();
    gpuCtx->shutdown();
    verifyNvdecBitExactLosslessLoopback(core::VideoCodec::H264);
}

TEST(HwDecoderTest, NvdecCuda_ZeroCopy_BitExactLossless_444_Hevc) {
    verifyNvdecBitExactLosslessLoopback(core::VideoCodec::Hevc);
}

TEST(HwDecoderTest, NvdecCuda_Latency_1080p_And_4K_Hevc444) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }
    if (!nvAdapter->capabilities.hevc.supports444) {
        GTEST_SKIP() << "NVIDIA adapter does not support HEVC 4:4:4";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());

    auto runBench = [&](std::uint32_t width, std::uint32_t height, double maxAvgMs,
                        const char* label) {
        constexpr std::uint32_t kWarmupFrames = 30;
        constexpr std::uint32_t kMeasuredFrames = 60;
        constexpr std::uint32_t kTotalFrames = kWarmupFrames + kMeasuredFrames;

        core::VideoProfile encProfile{};
        encProfile.width = width;
        encProfile.height = height;
        encProfile.refreshRateNumerator = 60;
        encProfile.refreshRateDenominator = 1;
        encProfile.codec = core::VideoCodec::Hevc;
        encProfile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        encProfile.bitrateKbps = 0;
        encProfile.constQp = 16;
        encProfile.intraRefreshEnabled = false;

        auto packets =
            encodeSequenceWithNvenc(gpuCtx->nativeDevice(), encProfile, kTotalFrames,
                                    core::PixelFormat::Bgra8, DXGI_FORMAT_B8G8R8A8_UNORM);
        ASSERT_EQ(packets.size(), kTotalFrames);

        auto decoder = createPlatformVideoDecoder(DecoderBackend::Auto);
        ASSERT_TRUE(
            decoder
                ->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Hevc, encProfile.colorSpace)
                .has_value());
        EXPECT_EQ(decoder->capabilities().activeBackend, DecoderBackend::NvdecCuda);

        std::int64_t totalMeasuredUs = 0;
        for (std::uint32_t i = 0; i < kTotalFrames; ++i) {
            core::EncodedVideoPacket pkt{
                .payload = packets[i].bytes,
                .codec = packets[i].codec,
                .colorSpace = packets[i].colorSpace,
                .frameIndex = packets[i].frameIndex,
                .captureTimestampUs = packets[i].captureTimestampUs,
                .encodeCompleteTimestampUs = packets[i].captureTimestampUs,
                .isIdr = packets[i].isIdr,
            };
            std::uint32_t emitted = 0;
            const std::int64_t t0 = core::nowUs();
            const auto st = decoder->decode(pkt, [&](const core::GpuVideoFrame& out) {
                ++emitted;
                EXPECT_EQ(out.frameIndex, i);
                EXPECT_EQ(out.surface.pixelFormat, core::PixelFormat::Yuv444P8);
            });
            const std::int64_t t1 = core::nowUs();
            ASSERT_TRUE(st.has_value()) << st.error().message;
            ASSERT_EQ(emitted, 1U);
            if (i >= kWarmupFrames) {
                totalMeasuredUs += (t1 - t0);
            }
        }

        const double avgMs =
            static_cast<double>(totalMeasuredUs) / (static_cast<double>(kMeasuredFrames) * 1000.0);
        std::cout << "[NVDEC/CUDA " << label << "] avg_decode_ms=" << avgMs << "\n";
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
        EXPECT_LE(avgMs, maxAvgMs);
#else
        (void)maxAvgMs;
#endif
        decoder->shutdown();
    };

    runBench(1920U, 1080U, 2.0, "1080p HEVC 4:4:4");
    runBench(3840U, 2160U, 4.5, "4K HEVC 4:4:4");
    gpuCtx->shutdown();
}

TEST(HwDecoderTest, NvdecCuda_Hevc10Bit444_Hdr10_MetadataAndZeroLag) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }
    if (!nvAdapter->capabilities.hevc.supports10Bit || !nvAdapter->capabilities.hevc.supports444) {
        GTEST_SKIP() << "NVIDIA adapter does not support HEVC 10-bit 4:4:4";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;

    core::VideoProfile encProfile{};
    encProfile.width = kWidth;
    encProfile.height = kHeight;
    encProfile.refreshRateNumerator = 60;
    encProfile.refreshRateDenominator = 1;
    encProfile.codec = core::VideoCodec::Hevc;
    encProfile.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    encProfile.bitrateKbps = 0;
    encProfile.constQp = 14;
    encProfile.intraRefreshEnabled = false;

    auto packets =
        encodeSequenceWithNvenc(gpuCtx->nativeDevice(), encProfile, 4U, core::PixelFormat::Rgb10A2,
                                DXGI_FORMAT_R10G10B10A2_UNORM);
    ASSERT_EQ(packets.size(), 4U);

    auto decoder = createPlatformVideoDecoder(DecoderBackend::Auto);
    ASSERT_TRUE(
        decoder->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Hevc, encProfile.colorSpace)
            .has_value());
    EXPECT_EQ(decoder->capabilities().activeBackend, DecoderBackend::NvdecCuda);

    for (std::uint32_t i = 0; i < packets.size(); ++i) {
        core::EncodedVideoPacket pkt{
            .payload = packets[i].bytes,
            .codec = packets[i].codec,
            .colorSpace = packets[i].colorSpace,
            .frameIndex = packets[i].frameIndex,
            .captureTimestampUs = packets[i].captureTimestampUs,
            .encodeCompleteTimestampUs = packets[i].captureTimestampUs,
            .isIdr = packets[i].isIdr,
        };
        std::uint32_t emitted = 0;
        const auto st = decoder->decode(pkt, [&](const core::GpuVideoFrame& out) {
            ++emitted;
            EXPECT_EQ(out.frameIndex, i);
            EXPECT_EQ(out.surface.pixelFormat, core::PixelFormat::Yuv444P10);
            EXPECT_EQ(out.colorSpace.primaries, core::ColorPrimaries::Bt2020);
            EXPECT_EQ(out.colorSpace.transfer, core::TransferFunction::PqSt2084);
            EXPECT_EQ(out.colorSpace.range, core::ColorRange::Full);
            EXPECT_EQ(out.colorSpace.bitDepth, 10U);
            EXPECT_TRUE(out.colorSpace.hdr.enabled);

            auto* tex = static_cast<ID3D11Texture2D*>(out.surface.texture);
            D3D11_TEXTURE2D_DESC desc{};
            tex->GetDesc(&desc);
            EXPECT_EQ(desc.Format, DXGI_FORMAT_R16_UNORM);
            EXPECT_EQ(desc.ArraySize, 3U);
            EXPECT_EQ(desc.Usage, D3D11_USAGE_DEFAULT);
            EXPECT_EQ(desc.CPUAccessFlags, 0U);
        });
        ASSERT_TRUE(st.has_value()) << st.error().message;
        EXPECT_EQ(emitted, 1U);
    }

    decoder->shutdown();
    gpuCtx->shutdown();
}

TEST(HwDecoderTest, D3D11VA_Av1_10Bit_And_ResetRecovery) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }
    if (!nvAdapter->capabilities.av1.supported || !nvAdapter->capabilities.av1.supports10Bit) {
        GTEST_SKIP() << "NVIDIA adapter does not support AV1 10-bit";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;

    core::VideoProfile encProfile{};
    encProfile.width = kWidth;
    encProfile.height = kHeight;
    encProfile.refreshRateNumerator = 60;
    encProfile.refreshRateDenominator = 1;
    encProfile.codec = core::VideoCodec::Av1;
    encProfile.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    encProfile.colorSpace.chroma = core::ChromaSubsampling::Yuv420;
    encProfile.bitrateKbps = 40000;
    encProfile.constQp = 0;
    encProfile.intraRefreshEnabled = false;

    auto packets = encodeSequenceWithNvenc(gpuCtx->nativeDevice(), encProfile, 4U,
                                           core::PixelFormat::P010, DXGI_FORMAT_P010);
    ASSERT_EQ(packets.size(), 4U);

    auto decoder = createPlatformVideoDecoder(DecoderBackend::D3D11VA);
    ASSERT_TRUE(
        decoder->initialize(gpuCtx->nativeDevice(), core::VideoCodec::Av1, encProfile.colorSpace)
            .has_value());

    auto decodeOne = [&](const OwnedEncodedPacket& owned) {
        core::EncodedVideoPacket pkt{
            .payload = owned.bytes,
            .codec = owned.codec,
            .colorSpace = owned.colorSpace,
            .frameIndex = owned.frameIndex,
            .captureTimestampUs = owned.captureTimestampUs,
            .encodeCompleteTimestampUs = owned.captureTimestampUs,
            .isIdr = owned.isIdr,
        };
        std::uint32_t emitted = 0;
        const auto st = decoder->decode(pkt, [&](const core::GpuVideoFrame& out) {
            ++emitted;
            EXPECT_EQ(out.surface.pixelFormat, core::PixelFormat::P010);
            EXPECT_EQ(out.surface.width, kWidth);
            EXPECT_EQ(out.surface.height, kHeight);
        });
        ASSERT_TRUE(st.has_value()) << st.error().message;
        EXPECT_EQ(emitted, 1U);
    };

    decodeOne(packets[0]);
    decodeOne(packets[1]);

    // Flush mid-stream and recover immediately on IDR frame 0 + P-frame 1
    decoder->reset();
    decodeOne(packets[0]);
    decodeOne(packets[1]);

    decoder->shutdown();
    gpuCtx->shutdown();
}

TEST(HwDecoderTest, D3D12VA_ZeroCopy_Decode) {
    const auto nvAdapter = findNvidiaAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA GPU adapter available";
    }

    // Generate valid HEVC 4:2:0 packets via D3D11 NVENC first
    auto d3d11Ctx = createPlatformGpuContext();
    ASSERT_TRUE(d3d11Ctx->initializeForAdapter(nvAdapter->adapterIndex).has_value());

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;
    core::VideoProfile encProfile{};
    encProfile.width = kWidth;
    encProfile.height = kHeight;
    encProfile.refreshRateNumerator = 60;
    encProfile.refreshRateDenominator = 1;
    encProfile.codec = core::VideoCodec::H264;
    encProfile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    encProfile.colorSpace.chroma = core::ChromaSubsampling::Yuv420;
    encProfile.bitrateKbps = 0;
    encProfile.constQp = 16;
    encProfile.intraRefreshEnabled = false;

    auto packets = encodeSequenceWithNvenc(d3d11Ctx->nativeDevice(), encProfile, 3U,
                                           core::PixelFormat::Nv12, DXGI_FORMAT_NV12);
    ASSERT_EQ(packets.size(), 3U);
    d3d11Ctx->shutdown();

    // Create native D3D12 device on the NVIDIA adapter
    HMODULE d3d12Mod = ::LoadLibraryW(L"d3d12.dll");
    if (d3d12Mod == nullptr) {
        GTEST_SKIP() << "d3d12.dll not available";
    }
    struct ModGuard {
        HMODULE m;
        ~ModGuard() noexcept {
            if (m != nullptr) {
                ::FreeLibrary(m);
            }
        }
    } modGuard{d3d12Mod};

    const auto createD3D12DeviceFn =
        reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(::GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
    ASSERT_NE(createD3D12DeviceFn, nullptr);

    ComPtr<IDXGIFactory1> factory;
    ASSERT_TRUE(SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory))));
    ComPtr<IDXGIAdapter1> adapter;
    ASSERT_TRUE(SUCCEEDED(factory->EnumAdapters1(nvAdapter->adapterIndex, &adapter)));

    ComPtr<ID3D12Device> d3d12Device;
    if (FAILED(createD3D12DeviceFn(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                   IID_PPV_ARGS(&d3d12Device)))) {
        GTEST_SKIP() << "D3D12CreateDevice failed";
    }

    core::NativeGpuDeviceHandle d3d12Handle{
        .device = d3d12Device.Get(),
        .immediateContext = nullptr,
        .backend = core::GpuBackend::D3D12,
    };

    auto decoder = createPlatformVideoDecoder(DecoderBackend::Auto);
    const auto decInit =
        decoder->initialize(d3d12Handle, core::VideoCodec::H264, encProfile.colorSpace);
    ASSERT_TRUE(decInit.has_value()) << decInit.error().message;
    EXPECT_EQ(decoder->capabilities().activeBackend, DecoderBackend::D3D12VA);

    for (std::uint32_t i = 0; i < packets.size(); ++i) {
        core::EncodedVideoPacket pkt{
            .payload = packets[i].bytes,
            .codec = packets[i].codec,
            .colorSpace = packets[i].colorSpace,
            .frameIndex = packets[i].frameIndex,
            .captureTimestampUs = packets[i].captureTimestampUs,
            .encodeCompleteTimestampUs = packets[i].captureTimestampUs,
            .isIdr = packets[i].isIdr,
        };
        std::uint32_t emitted = 0;
        const auto st = decoder->decode(pkt, [&](const core::GpuVideoFrame& out) {
            ++emitted;
            EXPECT_EQ(out.frameIndex, i);
            EXPECT_EQ(out.surface.backend, core::GpuBackend::D3D12);
            EXPECT_NE(out.surface.texture, nullptr);
            EXPECT_TRUE(out.completionFence.valid());
            EXPECT_EQ(out.surface.width, kWidth);
            EXPECT_EQ(out.surface.height, kHeight);
        });
        ASSERT_TRUE(st.has_value()) << st.error().message;
        EXPECT_EQ(emitted, 1U);
    }

    decoder->shutdown();
}

} // namespace remoteplay::media::test
