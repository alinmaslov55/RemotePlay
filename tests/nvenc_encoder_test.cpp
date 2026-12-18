#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <optional>
#include <vector>

#include "test_alloc_tracker.hpp"

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}
// clang-format on

namespace remoteplay::media::test {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] std::optional<AdapterEncoderProfile> findNvidiaNvencAdapter() {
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

/// Builds a rich deterministic 8-bit AYUV 4:4:4 test pattern exercising full 0..255 Y/U/V
/// ramps, high-frequency 1px edges, and saturated chroma blocks.
/// DXGI_FORMAT_AYUV / NV_ENC_BUFFER_FORMAT_AYUV packs V in bits 0..7, U in 8..15, Y in 16..23,
/// A in 24..31 (little-endian byte order: [V, U, Y, A]).
void fillSyntheticAyuvPattern(std::uint32_t width, std::uint32_t height, std::uint32_t frameSeed,
                              std::vector<std::uint8_t>& outAyuv, std::vector<std::uint8_t>& outY,
                              std::vector<std::uint8_t>& outU, std::vector<std::uint8_t>& outV) {
    const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
    outAyuv.resize(pixelCount * 4U);
    outY.resize(pixelCount);
    outU.resize(pixelCount);
    outV.resize(pixelCount);

    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            std::uint8_t yVal = 0;
            std::uint8_t uVal = 128;
            std::uint8_t vVal = 128;

            if (y < height / 4U) {
                // Full 0..255 horizontal ramps across Y, U, V
                yVal = static_cast<std::uint8_t>((x + frameSeed * 7U) & 0xFFU);
                uVal = static_cast<std::uint8_t>(((x * 2U) + y + frameSeed * 3U) & 0xFFU);
                vVal = static_cast<std::uint8_t>((255U - ((x + frameSeed * 5U) & 0xFFU)) & 0xFFU);
            } else if (y < height / 2U) {
                // High-frequency 1px checkerboard (tests 4:4:4 chroma preservation)
                const bool odd = ((x + y + frameSeed) & 1U) != 0U;
                yVal = odd ? 250U : 5U;
                uVal = odd ? 16U : 240U;
                vVal = odd ? 245U : 10U;
            } else if (y < (3U * height) / 4U) {
                // Sharp vertical 1px colored text-like stripes
                const std::uint32_t col = (x + frameSeed) % 6U;
                yVal = (col == 0U) ? 255U : ((col == 3U) ? 0U : 128U);
                uVal = (col == 1U) ? 255U : ((col == 4U) ? 0U : 128U);
                vVal = (col == 2U) ? 255U : ((col == 5U) ? 0U : 128U);
            } else {
                // Smooth 2D diagonal gradient + edge extremes
                yVal = static_cast<std::uint8_t>(((x ^ y) + frameSeed * 11U) & 0xFFU);
                uVal = static_cast<std::uint8_t>(((x * 3U + y * 5U + frameSeed) % 256U));
                vVal = static_cast<std::uint8_t>(((x * 7U - y * 3U + frameSeed) & 0xFFU));
            }

            const std::size_t idx = static_cast<std::size_t>(y) * width + x;
            outY[idx] = yVal;
            outU[idx] = uVal;
            outV[idx] = vVal;

            outAyuv[idx * 4U + 0U] = vVal;
            outAyuv[idx * 4U + 1U] = uVal;
            outAyuv[idx * 4U + 2U] = yVal;
            outAyuv[idx * 4U + 3U] = 255U;
        }
    }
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
    const HRESULT hr =
        device->CreateTexture2D(&desc, initialData != nullptr ? &init : nullptr, &tex);
    if (FAILED(hr)) {
        return nullptr;
    }
    return tex;
}

class FfmpegDecoderHelper {
public:
    explicit FfmpegDecoderHelper(AVCodecID codecId) {
        const AVCodec* codec = ::avcodec_find_decoder(codecId);
        if (codec == nullptr) {
            return;
        }
        ctx_ = ::avcodec_alloc_context3(codec);
        if (ctx_ == nullptr) {
            return;
        }
        ctx_->thread_count = 1;
        if (::avcodec_open2(ctx_, codec, nullptr) < 0) {
            ::avcodec_free_context(&ctx_);
            return;
        }
        frame_ = ::av_frame_alloc();
        pkt_ = ::av_packet_alloc();
    }

    ~FfmpegDecoderHelper() noexcept {
        if (pkt_ != nullptr) {
            ::av_packet_free(&pkt_);
        }
        if (frame_ != nullptr) {
            ::av_frame_free(&frame_);
        }
        if (ctx_ != nullptr) {
            ::avcodec_free_context(&ctx_);
        }
    }

    [[nodiscard]] bool valid() const noexcept {
        return ctx_ != nullptr && frame_ != nullptr && pkt_ != nullptr;
    }

    [[nodiscard]] const AVFrame* decodePacket(std::span<const std::byte> bitstream) {
        if (!valid() || bitstream.empty()) {
            return nullptr;
        }
        ::av_packet_unref(pkt_);
        if (::av_new_packet(pkt_, static_cast<int>(bitstream.size())) < 0) {
            return nullptr;
        }
        std::memcpy(pkt_->data, bitstream.data(), bitstream.size());

        if (::avcodec_send_packet(ctx_, pkt_) < 0) {
            return nullptr;
        }
        ::av_frame_unref(frame_);
        if (::avcodec_receive_frame(ctx_, frame_) < 0) {
            return nullptr;
        }
        return frame_;
    }

    [[nodiscard]] const AVCodecContext* context() const noexcept {
        return ctx_;
    }

private:
    AVCodecContext* ctx_{nullptr};
    AVFrame* frame_{nullptr};
    AVPacket* pkt_{nullptr};
};

void verifyBitExactLosslessCodec(core::VideoCodec codec, AVCodecID avCodecId) {
    const auto nvAdapter = findNvidiaNvencAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }
    const auto& codecCaps = nvAdapter->capabilities.forCodec(codec);
    if (!codecCaps.supported || !codecCaps.supportsBitExactLossless || !codecCaps.supports444) {
        GTEST_SKIP() << "NVIDIA adapter does not support 4:4:4 bit-exact lossless for this codec";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    const auto ctxStatus = gpuCtx->initializeForAdapter(nvAdapter->adapterIndex);
    ASSERT_TRUE(ctxStatus.has_value()) << ctxStatus.error().message;

    constexpr std::uint32_t kWidth = 640;
    constexpr std::uint32_t kHeight = 360;

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60;
    profile.refreshRateDenominator = 1;
    profile.codec = codec;
    profile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    profile.bitrateKbps = 0;
    profile.constQp = 0;
    profile.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
    ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

    FfmpegDecoderHelper decoder(avCodecId);
    ASSERT_TRUE(decoder.valid()) << "FFmpeg software decoder unavailable";

    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Dev, nullptr);

    std::vector<std::uint8_t> ayuvBytes;
    std::vector<std::uint8_t> refY;
    std::vector<std::uint8_t> refU;
    std::vector<std::uint8_t> refV;

    // Test 4 consecutive frames (IDR frame 0 + P-frames 1..3 with moving patterns)
    for (std::uint32_t frameIdx = 0; frameIdx < 4U; ++frameIdx) {
        fillSyntheticAyuvPattern(kWidth, kHeight, frameIdx, ayuvBytes, refY, refU, refV);

        auto tex = createD3D11Texture(d3d11Dev, kWidth, kHeight, DXGI_FORMAT_AYUV, ayuvBytes.data(),
                                      kWidth * 4U);
        ASSERT_NE(tex, nullptr);

        core::GpuVideoFrame gpuFrame{};
        gpuFrame.surface = {
            .texture = tex.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Ayuv,
            .width = kWidth,
            .height = kHeight,
        };
        gpuFrame.colorSpace = profile.colorSpace;
        gpuFrame.frameIndex = frameIdx;
        gpuFrame.captureTimestampUs = core::nowUs();

        std::vector<std::byte> encodedBytes;
        bool gotPacket = false;
        bool isIdr = false;
        const auto encStatus =
            encoder->encode(gpuFrame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                gotPacket = true;
                isIdr = pkt.isIdr;
                encodedBytes.assign(pkt.payload.begin(), pkt.payload.end());
            });
        ASSERT_TRUE(encStatus.has_value())
            << "Frame " << frameIdx << " encode failed: " << encStatus.error().message;
        ASSERT_TRUE(gotPacket);
        ASSERT_FALSE(encodedBytes.empty());
        if (frameIdx == 0U) {
            EXPECT_TRUE(isIdr);
        }

        const AVFrame* decoded = decoder.decodePacket(encodedBytes);
        ASSERT_NE(decoded, nullptr) << "FFmpeg decode failed on frame " << frameIdx;
        ASSERT_EQ(decoded->width, static_cast<int>(kWidth));
        ASSERT_EQ(decoded->height, static_cast<int>(kHeight));
        ASSERT_TRUE(decoded->format == AV_PIX_FMT_YUV444P || decoded->format == AV_PIX_FMT_YUVJ444P)
            << "Unexpected decoded pixel format: " << decoded->format;

        std::size_t diffPixels = 0;
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            const std::uint8_t* decY =
                decoded->data[0] +
                static_cast<std::size_t>(y) * static_cast<std::size_t>(decoded->linesize[0]);
            const std::uint8_t* decU =
                decoded->data[1] +
                static_cast<std::size_t>(y) * static_cast<std::size_t>(decoded->linesize[1]);
            const std::uint8_t* decV =
                decoded->data[2] +
                static_cast<std::size_t>(y) * static_cast<std::size_t>(decoded->linesize[2]);
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * kWidth + x;
                if (decY[x] != refY[idx] || decU[x] != refU[idx] || decV[x] != refV[idx]) {
                    ++diffPixels;
                }
            }
        }
        EXPECT_EQ(diffPixels, 0U) << "Bit-exact lossless violation on frame " << frameIdx
                                  << " (differing pixels = " << diffPixels << ")";
    }

    encoder->shutdown();
    gpuCtx->shutdown();
}

} // namespace

TEST(NvencEncoderTest, BitExactLosslessH264_444_ZeroPixelDelta) {
    verifyBitExactLosslessCodec(core::VideoCodec::H264, AV_CODEC_ID_H264);
}

TEST(NvencEncoderTest, BitExactLosslessHevc_444_ZeroPixelDelta) {
    verifyBitExactLosslessCodec(core::VideoCodec::Hevc, AV_CODEC_ID_HEVC);
}

TEST(NvencEncoderTest, LatencyAndZeroAlloc_1080p_And_4K_DirectBgraBypass) {
    const auto nvAdapter = findNvidiaNvencAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    auto runBenchmark = [&](std::uint32_t width, std::uint32_t height,
                            core::ChromaSubsampling chroma, core::PixelFormat pixFmt,
                            DXGI_FORMAT dxgiFmt, double maxAvgMs, const char* label) {
        core::VideoProfile profile{};
        profile.width = width;
        profile.height = height;
        profile.refreshRateNumerator = 60;
        profile.refreshRateDenominator = 1;
        profile.codec = core::VideoCodec::Hevc;
        profile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        profile.colorSpace.chroma = chroma;
        profile.bitrateKbps = 0;
        profile.constQp = 16;
        profile.intraRefreshEnabled = true;

        auto encoder = createNvencVideoEncoder();
        ASSERT_NE(encoder, nullptr);
        const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
        ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

        // 3-slot VRAM texture ring mimicking live 60 FPS game/desktop capture
        constexpr std::size_t kRingSize = 3;
        std::array<ComPtr<ID3D11Texture2D>, kRingSize> ring{};
        const std::size_t byteSize =
            (dxgiFmt == DXGI_FORMAT_NV12)
                ? (static_cast<std::size_t>(width) * (height + height / 2U))
                : (static_cast<std::size_t>(width) * height * 4U);
        const std::uint32_t rowPitch = (dxgiFmt == DXGI_FORMAT_NV12) ? width : (width * 4U);
        std::vector<std::uint8_t> buf(byteSize);
        for (std::size_t s = 0; s < kRingSize; ++s) {
            if (dxgiFmt == DXGI_FORMAT_NV12) {
                std::fill(buf.begin(), buf.end(), static_cast<std::uint8_t>(64U + s * 16U));
            } else {
                const std::uint32_t boxX = (width / 4U) + static_cast<std::uint32_t>(s) * 48U;
                const std::uint32_t boxY = (height / 4U) + static_cast<std::uint32_t>(s) * 24U;
                const std::uint32_t boxW = width / 4U;
                const std::uint32_t boxH = height / 4U;
                for (std::uint32_t y = 0; y < height; ++y) {
                    std::uint8_t* row = buf.data() + static_cast<std::size_t>(y) * width * 4U;
                    const std::uint8_t bgG = static_cast<std::uint8_t>((y * 255U) / height);
                    const bool inBoxY = (y >= boxY && y < boxY + boxH);
                    for (std::uint32_t x = 0; x < width; ++x) {
                        std::uint8_t b = static_cast<std::uint8_t>((x * 255U) / width);
                        std::uint8_t g = bgG;
                        std::uint8_t r =
                            static_cast<std::uint8_t>(((x + y) * 127U) / (width + height));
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
            ring[s] = createD3D11Texture(d3d11Dev, width, height, dxgiFmt, buf.data(), rowPitch);
            ASSERT_NE(ring[s], nullptr);
        }

        // Warm up resource registration & discrete GPU boost clocks (30 frames)
        constexpr std::uint64_t kWarmupFrames = 30;
        for (std::uint64_t f = 0; f < kWarmupFrames; ++f) {
            core::GpuVideoFrame frame{};
            frame.surface = {
                .texture = ring[f % kRingSize].Get(),
                .subresourceIndex = 0,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = pixFmt,
                .width = width,
                .height = height,
            };
            frame.colorSpace = profile.colorSpace;
            frame.frameIndex = f;
            frame.captureTimestampUs = core::nowUs();
            ASSERT_TRUE(
                encoder->encode(frame, EncodeHints{}, [](const core::EncodedVideoPacket&) {})
                    .has_value());
        }

        constexpr std::uint64_t kMeasuredFrames = 60;
        std::size_t totalBytes = 0;
        std::int64_t totalUs = 0;

        std::size_t steadyStateAllocs = 0;
        {
            remoteplay::test::ScopedAllocationCounter allocGuard;
            for (std::uint64_t i = 0; i < kMeasuredFrames; ++i) {
                const std::uint64_t frameIdx = kWarmupFrames + i;
                core::GpuVideoFrame frame{};
                frame.surface = {
                    .texture = ring[frameIdx % kRingSize].Get(),
                    .subresourceIndex = 0,
                    .backend = core::GpuBackend::D3D11,
                    .pixelFormat = pixFmt,
                    .width = width,
                    .height = height,
                };
                frame.colorSpace = profile.colorSpace;
                frame.frameIndex = frameIdx;
                const std::int64_t t0 = core::nowUs();
                frame.captureTimestampUs = t0;

                const auto st =
                    encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                        totalBytes += pkt.payload.size();
                    });
                const std::int64_t t1 = core::nowUs();
                ASSERT_TRUE(st.has_value()) << st.error().message;
                totalUs += (t1 - t0);
            }
            steadyStateAllocs = allocGuard.allocations();
        }

        const double avgMs =
            static_cast<double>(totalUs) / (static_cast<double>(kMeasuredFrames) * 1000.0);
        std::cout << "[NVENC " << label << "] avg_encode_ms=" << avgMs
                  << ", total_bytes=" << totalBytes << ", steady_allocs=" << steadyStateAllocs
                  << "\n";

        EXPECT_GT(totalBytes, 0U);
        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(steadyStateAllocs, 0U);
        }
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
        EXPECT_LE(avgMs, maxAvgMs);
#else
        (void)maxAvgMs;
#endif
        encoder->shutdown();
    };

    runBenchmark(1920U, 1080U, core::ChromaSubsampling::Yuv444, core::PixelFormat::Bgra8,
                 DXGI_FORMAT_B8G8R8A8_UNORM, 2.5, "1080p 4:4:4 BGRA8");
    runBenchmark(3840U, 2160U, core::ChromaSubsampling::Yuv420, core::PixelFormat::Nv12,
                 DXGI_FORMAT_NV12, 4.0, "4K 4:2:0 NV12");
    runBenchmark(3840U, 2160U, core::ChromaSubsampling::Yuv444, core::PixelFormat::Ayuv,
                 DXGI_FORMAT_AYUV, 8.0, "4K 4:4:4 AYUV");
    runBenchmark(3840U, 2160U, core::ChromaSubsampling::Yuv444, core::PixelFormat::Bgra8,
                 DXGI_FORMAT_B8G8R8A8_UNORM, 8.0, "4K 4:4:4 BGRA8");
    gpuCtx->shutdown();
}

TEST(NvencEncoderTest, VisuallyLossless_Hevc10Bit444_Hdr10SeiAndVui) {
    const auto nvAdapter = findNvidiaNvencAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }
    if (!nvAdapter->capabilities.hevc.supports10Bit || !nvAdapter->capabilities.hevc.supports444) {
        GTEST_SKIP() << "NVIDIA adapter does not support HEVC 10-bit 4:4:4";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60;
    profile.refreshRateDenominator = 1;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    profile.bitrateKbps = 0;
    profile.constQp = 14;
    profile.intraRefreshEnabled = true;

    auto encoder = createNvencVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
    ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

    // Populate R10G10B10A2_UNORM (ABGR10 direct bypass) surface
    std::vector<std::uint32_t> rgb10(static_cast<std::size_t>(kWidth) * kHeight);
    for (std::uint32_t y = 0; y < kHeight; ++y) {
        for (std::uint32_t x = 0; x < kWidth; ++x) {
            const std::uint32_t r = (x * 1023U) / kWidth;
            const std::uint32_t g = (y * 1023U) / kHeight;
            const std::uint32_t b = ((x + y) * 511U) / (kWidth + kHeight);
            rgb10[static_cast<std::size_t>(y) * kWidth + x] =
                (r & 0x3FFU) | ((g & 0x3FFU) << 10U) | ((b & 0x3FFU) << 20U) | (3U << 30U);
        }
    }

    auto tex = createD3D11Texture(d3d11Dev, kWidth, kHeight, DXGI_FORMAT_R10G10B10A2_UNORM,
                                  rgb10.data(), kWidth * 4U);
    ASSERT_NE(tex, nullptr);

    core::GpuVideoFrame frame{};
    frame.surface = {
        .texture = tex.Get(),
        .subresourceIndex = 0,
        .backend = core::GpuBackend::D3D11,
        .pixelFormat = core::PixelFormat::Rgb10A2,
        .width = kWidth,
        .height = kHeight,
    };
    frame.colorSpace = profile.colorSpace;
    frame.frameIndex = 0;
    frame.captureTimestampUs = core::nowUs();

    std::vector<std::byte> idrBytes;
    bool isIdr = false;
    const auto encStatus =
        encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
            isIdr = pkt.isIdr;
            idrBytes.assign(pkt.payload.begin(), pkt.payload.end());
        });
    ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;
    ASSERT_TRUE(isIdr);
    ASSERT_FALSE(idrBytes.empty());

    const AnnexBNalSummary summary = inspectAnnexBNals(core::VideoCodec::Hevc, idrBytes);
    EXPECT_TRUE(summary.hasVps);
    EXPECT_TRUE(summary.hasSps);
    EXPECT_TRUE(summary.hasPps);
    EXPECT_TRUE(summary.hasSei);
    EXPECT_TRUE(summary.hasIdr);

    FfmpegDecoderHelper decoder(AV_CODEC_ID_HEVC);
    ASSERT_TRUE(decoder.valid());
    const AVFrame* decoded = decoder.decodePacket(idrBytes);
    ASSERT_NE(decoded, nullptr);
    EXPECT_EQ(decoded->width, static_cast<int>(kWidth));
    EXPECT_EQ(decoded->height, static_cast<int>(kHeight));
    EXPECT_EQ(decoded->format, AV_PIX_FMT_YUV444P10LE);
    EXPECT_EQ(decoded->color_primaries, AVCOL_PRI_BT2020);
    EXPECT_EQ(decoded->color_trc, AVCOL_TRC_SMPTE2084);
    EXPECT_EQ(decoded->color_range, AVCOL_RANGE_JPEG);

    encoder->shutdown();
    gpuCtx->shutdown();
}

TEST(NvencEncoderTest, VisuallyLossless_Av1_10Bit_SingleFrameVbv) {
    const auto nvAdapter = findNvidiaNvencAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }
    if (!nvAdapter->capabilities.av1.supported || !nvAdapter->capabilities.av1.supports10Bit) {
        GTEST_SKIP() << "NVIDIA adapter does not support AV1 10-bit hardware encode";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60;
    profile.refreshRateDenominator = 1;
    profile.codec = core::VideoCodec::Av1;
    profile.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    profile.colorSpace.chroma = core::ChromaSubsampling::Yuv420;
    profile.bitrateKbps = 50000;
    profile.constQp = 0;
    profile.intraRefreshEnabled = true;

    auto encoder = createNvencVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
    ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

    // P010 texture (Y plane: height * width * 2 bytes, UV plane: (height/2) * width * 2 bytes)
    std::vector<std::uint16_t> p010(static_cast<std::size_t>(kWidth) * (kHeight + kHeight / 2U),
                                    static_cast<std::uint16_t>(512U << 6U));
    auto tex =
        createD3D11Texture(d3d11Dev, kWidth, kHeight, DXGI_FORMAT_P010, p010.data(), kWidth * 2U);
    ASSERT_NE(tex, nullptr);

    std::size_t idrCount = 0;
    std::size_t totalPackets = 0;
    for (std::uint64_t f = 0; f < 6U; ++f) {
        if (f == 4U) {
            encoder->requestIdr();
        }
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = tex.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::P010,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = profile.colorSpace;
        frame.frameIndex = f;
        frame.captureTimestampUs = core::nowUs();

        const auto st =
            encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                ++totalPackets;
                EXPECT_GT(pkt.payload.size(), 0U);
                EXPECT_EQ(pkt.codec, core::VideoCodec::Av1);
                if (pkt.isIdr) {
                    ++idrCount;
                }
            });
        ASSERT_TRUE(st.has_value()) << st.error().message;
    }

    EXPECT_EQ(totalPackets, 6U);
    EXPECT_EQ(idrCount, 2U); // frame 0 and forced frame 4

    encoder->shutdown();
    gpuCtx->shutdown();
}

TEST(NvencEncoderTest, OnDemandIdr_IntraRefresh_Rpi_And_Reconfigure) {
    const auto nvAdapter = findNvidiaNvencAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_TRUE(gpuCtx->initializeForAdapter(nvAdapter->adapterIndex).has_value());
    auto* d3d11Dev = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);

    constexpr std::uint32_t kWidth = 1280;
    constexpr std::uint32_t kHeight = 720;

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60;
    profile.refreshRateDenominator = 1;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    profile.bitrateKbps = 40000;
    profile.constQp = 0;
    profile.intraRefreshEnabled = true;

    auto encoder = createNvencVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), profile).has_value());

    std::vector<std::uint8_t> bgra(static_cast<std::size_t>(kWidth) * kHeight * 4U, 0x7FU);
    auto tex = createD3D11Texture(d3d11Dev, kWidth, kHeight, DXGI_FORMAT_B8G8R8A8_UNORM,
                                  bgra.data(), kWidth * 4U);
    ASSERT_NE(tex, nullptr);

    auto encodeOne = [&](std::uint64_t frameIdx, EncodeHints hints, bool& outIsIdr) {
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = tex.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Bgra8,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = profile.colorSpace;
        frame.frameIndex = frameIdx;
        frame.captureTimestampUs = core::nowUs();

        bool gotPkt = false;
        const auto st = encoder->encode(frame, hints, [&](const core::EncodedVideoPacket& pkt) {
            gotPkt = true;
            outIsIdr = pkt.isIdr;
            EXPECT_GT(pkt.payload.size(), 0U);
            if (pkt.isIdr) {
                const auto summary = inspectAnnexBNals(core::VideoCodec::Hevc, pkt.payload);
                EXPECT_TRUE(summary.hasVps);
                EXPECT_TRUE(summary.hasSps);
                EXPECT_TRUE(summary.hasPps);
                EXPECT_TRUE(summary.hasIdr);
            }
        });
        ASSERT_TRUE(st.has_value()) << st.error().message;
        ASSERT_TRUE(gotPkt);
    };

    bool isIdr = false;
    encodeOne(0, {}, isIdr);
    EXPECT_TRUE(isIdr);

    for (std::uint64_t f = 1; f <= 4; ++f) {
        encodeOne(f, {}, isIdr);
        EXPECT_FALSE(isIdr);
    }

    // Request immediate IDR via lock-free requestIdr()
    encoder->requestIdr();
    encodeOne(5, {}, isIdr);
    EXPECT_TRUE(isIdr);

    // Encode a P-frame, then invalidate it via RPI (cross-thread API + hint API)
    encodeOne(6, {}, isIdr);
    EXPECT_FALSE(isIdr);
    encoder->invalidateReferenceFrame(6);
    encodeOne(7, EncodeHints{.forceIdr = false, .invalidateFrameIndex = std::nullopt}, isIdr);
    encodeOne(8, EncodeHints{.forceIdr = false, .invalidateFrameIndex = 7ULL}, isIdr);

    // Live reconfigure bitrate (nvEncReconfigureEncoder fast path)
    profile.bitrateKbps = 80000;
    const auto reconfStatus = encoder->reconfigure(profile);
    ASSERT_TRUE(reconfStatus.has_value()) << reconfStatus.error().message;
    encodeOne(9, {}, isIdr);
    EXPECT_TRUE(isIdr);

    encoder->shutdown();
    gpuCtx->shutdown();
}

TEST(NvencEncoderTest, D3D12ZeroCopy_DirectBgraEncode) {
    const auto nvAdapter = findNvidiaNvencAdapter();
    if (!nvAdapter.has_value()) {
        GTEST_SKIP() << "No NVIDIA NVENC GPU adapter detected on this machine";
    }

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
    if (FAILED(createD3D12DeviceFn(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                   IID_PPV_ARGS(&d3d12Device)))) {
        GTEST_SKIP() << "D3D12CreateDevice failed on NVIDIA adapter";
    }

    constexpr std::uint32_t kWidth = 640;
    constexpr std::uint32_t kHeight = 360;

    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    defaultHeap.CreationNodeMask = 1U;
    defaultHeap.VisibleNodeMask = 1U;

    D3D12_RESOURCE_DESC texDesc{};
    texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texDesc.Width = kWidth;
    texDesc.Height = kHeight;
    texDesc.DepthOrArraySize = 1U;
    texDesc.MipLevels = 1U;
    texDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texDesc.SampleDesc.Count = 1U;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> d3d12Texture;
    ASSERT_TRUE(SUCCEEDED(d3d12Device->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&d3d12Texture))));

    ComPtr<ID3D12Fence> inputFence;
    ASSERT_TRUE(SUCCEEDED(
        d3d12Device->CreateFence(1ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&inputFence))));

    core::NativeGpuDeviceHandle devHandle{
        .device = d3d12Device.Get(),
        .immediateContext = nullptr,
        .backend = core::GpuBackend::D3D12,
    };

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60;
    profile.refreshRateDenominator = 1;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    profile.bitrateKbps = 0;
    profile.constQp = 16;
    profile.intraRefreshEnabled = false;

    auto encoder = createNvencVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    const auto initStatus = encoder->initialize(devHandle, profile);
    ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

    for (std::uint64_t f = 0; f < 3U; ++f) {
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = d3d12Texture.Get(),
            .subresourceIndex = 0,
            .backend = core::GpuBackend::D3D12,
            .pixelFormat = core::PixelFormat::Bgra8,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = profile.colorSpace;
        frame.completionFence = {.fence = inputFence.Get(), .value = 1ULL};
        frame.frameIndex = f;
        frame.captureTimestampUs = core::nowUs();

        bool gotPkt = false;
        const auto encStatus =
            encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                gotPkt = true;
                EXPECT_GT(pkt.payload.size(), 0U);
                if (f == 0U) {
                    EXPECT_TRUE(pkt.isIdr);
                    const auto summary = inspectAnnexBNals(core::VideoCodec::Hevc, pkt.payload);
                    EXPECT_TRUE(summary.hasVps);
                    EXPECT_TRUE(summary.hasSps);
                    EXPECT_TRUE(summary.hasPps);
                    EXPECT_TRUE(summary.hasIdr);
                }
            });
        ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;
        ASSERT_TRUE(gotPkt);
    }

    encoder->shutdown();
}

} // namespace remoteplay::media::test
