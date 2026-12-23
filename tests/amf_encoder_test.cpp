#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/SessionFidelityNegotiator.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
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

[[nodiscard]] std::optional<AdapterEncoderProfile> findAmdAmfAdapter() {
    EncoderCapabilityRegistry registry;
    auto probed = registry.probeAllAdapters();
    if (!probed.has_value()) {
        return std::nullopt;
    }
    for (const auto& adapter : *probed) {
        if (adapter.vendor == EncoderVendor::AmdAmf && adapter.isHardwareAccelerated) {
            return adapter;
        }
    }
    return std::nullopt;
}

[[nodiscard]] core::DeviceId makeDeviceId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 29U) + static_cast<std::uint8_t>(i * 7U));
    }
    return core::DeviceId(raw);
}

[[nodiscard]] core::SessionId makeSessionId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::SessionId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 41U) + static_cast<std::uint8_t>(i * 13U));
    }
    return core::SessionId(raw);
}

[[nodiscard]] core::ColorSpaceInfo makeSdrBt709Limited420() noexcept {
    core::ColorSpaceInfo cs = core::ColorSpaceInfo::sdrBt709Full444();
    cs.chroma = core::ChromaSubsampling::Yuv420;
    cs.range = core::ColorRange::Limited;
    return cs;
}

[[nodiscard]] core::ColorSpaceInfo makeHdr10Bt2020Limited420() noexcept {
    core::ColorSpaceInfo cs = core::ColorSpaceInfo::hdr10Bt2020Full444();
    cs.chroma = core::ChromaSubsampling::Yuv420;
    cs.range = core::ColorRange::Limited;
    return cs;
}

/// Creates a VRAM-only NV12 D3D11 texture (D3D11_USAGE_DEFAULT, CPUAccessFlags = 0) initialized
/// with a realistic smooth-gradient + moving-object scene so zero CPU readbacks can possibly occur.
[[nodiscard]] ComPtr<ID3D11Texture2D> createVramNv12Texture(ID3D11Device* device,
                                                            std::uint32_t width,
                                                            std::uint32_t height,
                                                            std::uint32_t frameSeed) {
    const std::size_t yBytes = static_cast<std::size_t>(width) * height;
    const std::size_t uvBytes = static_cast<std::size_t>(width) * (height / 2U);
    std::vector<std::uint8_t> initBuf(yBytes + uvBytes);

    const std::uint32_t boxX = (width / 4U) + (frameSeed % 8U) * 32U;
    const std::uint32_t boxY = (height / 4U) + (frameSeed % 8U) * 16U;
    const std::uint32_t boxW = width / 4U;
    const std::uint32_t boxH = height / 4U;

    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint8_t baseY = static_cast<std::uint8_t>(24U + ((y * 180U) / height));
        const bool inBoxY = (y >= boxY && y < boxY + boxH);
        std::uint8_t* row = initBuf.data() + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; ++x) {
            if (inBoxY && x >= boxX && x < boxX + boxW) {
                row[x] = static_cast<std::uint8_t>(64U + (((x - boxX) * 160U) / boxW));
            } else {
                row[x] = static_cast<std::uint8_t>(baseY + ((x * 24U) / width));
            }
        }
    }
    std::uint8_t* uvPlane = initBuf.data() + yBytes;
    for (std::uint32_t y = 0; y < height / 2U; ++y) {
        const bool inBoxY = (y * 2U >= boxY && y * 2U < boxY + boxH);
        std::uint8_t* row = uvPlane + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; x += 2U) {
            if (inBoxY && x >= boxX && x < boxX + boxW) {
                row[x] = 96U;
                row[x + 1U] = 176U;
            } else {
                row[x] = static_cast<std::uint8_t>(112U + ((x * 32U) / width));
                row[x + 1U] = static_cast<std::uint8_t>(112U + ((y * 32U) / (height / 2U)));
            }
        }
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0U;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initBuf.data();
    init.SysMemPitch = width;

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &init, &tex))) {
        return nullptr;
    }
    return tex;
}

/// Creates a VRAM-only P010 (10-bit 4:2:0 MSB-aligned) D3D11 texture (D3D11_USAGE_DEFAULT,
/// CPUAccessFlags = 0) initialized with synthetic PQ BT.2020 values.
[[nodiscard]] ComPtr<ID3D11Texture2D> createVramP010Texture(ID3D11Device* device,
                                                            std::uint32_t width,
                                                            std::uint32_t height,
                                                            std::uint32_t frameSeed) {
    const std::size_t yCount = static_cast<std::size_t>(width) * height;
    const std::size_t uvCount = static_cast<std::size_t>(width) * (height / 2U);
    std::vector<std::uint16_t> initBuf(yCount + uvCount);

    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint16_t val10 =
                static_cast<std::uint16_t>((x * 2U + y + frameSeed * 23U) & 0x3FFU);
            initBuf[static_cast<std::size_t>(y) * width + x] =
                static_cast<std::uint16_t>(val10 << 6U);
        }
    }
    std::uint16_t* uvPlane = initBuf.data() + yCount;
    for (std::uint32_t y = 0; y < height / 2U; ++y) {
        for (std::uint32_t x = 0; x < width; x += 2U) {
            const std::uint16_t u10 = static_cast<std::uint16_t>((512U + (x & 0xFFU)) & 0x3FFU);
            const std::uint16_t v10 = static_cast<std::uint16_t>((512U - (y & 0xFFU)) & 0x3FFU);
            uvPlane[static_cast<std::size_t>(y) * width + x] =
                static_cast<std::uint16_t>(u10 << 6U);
            uvPlane[static_cast<std::size_t>(y) * width + x + 1U] =
                static_cast<std::uint16_t>(v10 << 6U);
        }
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = DXGI_FORMAT_P010;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0U;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initBuf.data();
    init.SysMemPitch = width * sizeof(std::uint16_t);

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &init, &tex))) {
        return nullptr;
    }
    return tex;
}

[[nodiscard]] std::unique_ptr<IGpuContext> createGpuContextForAdapter(std::uint32_t adapterIndex) {
    auto ctx = createPlatformGpuContext();
    if (ctx == nullptr) {
        return nullptr;
    }
    if (!ctx->initializeForAdapter(adapterIndex).has_value()) {
        return nullptr;
    }
    return ctx;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Live AMD AMF Capability Probing & SessionFidelityNegotiator Integration
// ---------------------------------------------------------------------------
TEST(AmfEncoderTest, CapabilityProbe_AccuratelyReportsAmdConstraints_And_Av1Support) {
    const auto amdAdapter = findAmdAmfAdapter();
    if (!amdAdapter.has_value()) {
        GTEST_SKIP() << "No AMD AMF GPU adapter with amfrt64.dll detected on this machine";
    }

    const auto& caps = amdAdapter->capabilities;
    std::cout << "[AMF Probe] adapter='" << amdAdapter->adapterName
              << "' h264=" << caps.supportsH264 << " hevc=" << caps.supportsHevc
              << " av1=" << caps.supportsAv1 << " 10bit=" << caps.supports10Bit
              << " 444=" << caps.supports444 << " lossless=" << caps.supportsBitExactLossless
              << " directBgra=" << caps.supportsDirectBgraInput << " max=" << caps.maxWidth << "x"
              << caps.maxHeight << "\n";

    EXPECT_TRUE(caps.supportsH264);
    EXPECT_TRUE(caps.supportsHevc);
    EXPECT_FALSE(caps.supports444);
    EXPECT_FALSE(caps.supportsBitExactLossless);
    EXPECT_FALSE(caps.supportsReferenceInvalidation);
    EXPECT_GE(caps.maxWidth, 3840U);
    EXPECT_GE(caps.maxHeight, 2160U);

    // Verify factory creates an AMD AMF encoder cleanly.
    auto factoryEncoder = createPlatformVideoEncoder(EncoderVendor::AmdAmf);
    ASSERT_NE(factoryEncoder, nullptr);

    // Verify SessionFidelityNegotiator handles AMD 4:2:0 / 10-bit constraints explicitly:
    // 1) Strict BitExactLossless policy must return ErrorCode::Unsupported (never silently
    // degrade).
    DisplayOutputInfo display{};
    display.width = 1920U;
    display.height = 1080U;
    display.refreshRateNum = 60U;
    display.refreshRateDen = 1U;
    display.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();

    DecoderCapabilities guestDec{};
    guestDec.isHardwareAccelerated = true;
    guestDec.supportsH264 = true;
    guestDec.supportsHevc = true;
    guestDec.supportsAv1 = caps.supportsAv1;
    guestDec.supports444 = true;
    guestDec.supports10Bit = true;
    guestDec.supportsBitExactLossless = true;
    guestDec.maxWidth = 3840U;
    guestDec.maxHeight = 2160U;

    const protocol::AudioCapabilityWire audioCaps{};
    const auto sessionId = makeSessionId(1U);

    core::QualityPolicy strictLossless{};
    strictLossless.preferredTier = core::QualityTier::BitExactLossless;
    strictLossless.minimumTier = core::QualityTier::BitExactLossless;

    const auto strictHost = buildHostCapabilitiesOffer(sessionId, makeDeviceId(1U), display, caps,
                                                       audioCaps, strictLossless);
    const auto strictGuest = buildGuestCapabilitiesResponse(sessionId, makeDeviceId(2U), display,
                                                            guestDec, audioCaps, strictLossless);
    const auto strictResult = negotiateSessionFidelity(strictHost, strictGuest);
    EXPECT_FALSE(strictResult.has_value());
    if (!strictResult.has_value()) {
        EXPECT_EQ(strictResult.error().code, core::ErrorCode::Unsupported);
        EXPECT_FALSE(strictResult.error().message.empty());
    }

    // 2) Flexible policy downgrades cleanly from BitExactLossless to ConstrainedHighFidelity 4:2:0
    //    (10-bit HDR10 if supported) with a clear human-readable hardware mismatch explanation.
    core::QualityPolicy flexible{};
    flexible.preferredTier = core::QualityTier::BitExactLossless;
    flexible.minimumTier = core::QualityTier::ConstrainedHighFidelity;

    const auto flexHost =
        buildHostCapabilitiesOffer(sessionId, makeDeviceId(1U), display, caps, audioCaps, flexible);
    const auto flexGuest = buildGuestCapabilitiesResponse(sessionId, makeDeviceId(2U), display,
                                                          guestDec, audioCaps, flexible);
    const auto flexResult = negotiateSessionFidelity(flexHost, flexGuest);
    ASSERT_TRUE(flexResult.has_value()) << flexResult.error().message;
    EXPECT_EQ(flexResult->videoProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv420);
    EXPECT_TRUE(flexResult->degradedFromPreferred);
    EXPECT_FALSE(flexResult->explanation.empty());
    if (caps.hevc.supports10Bit) {
        EXPECT_EQ(flexResult->videoProfile.colorSpace.bitDepth, 10U);
        EXPECT_TRUE(flexResult->hdr10PassthroughActive);
    }
}

// ---------------------------------------------------------------------------
// 2. D3D11 H.264 & HEVC 8-bit Zero-Copy, Ultra-Low-Latency, IDR & Reconfigure
// ---------------------------------------------------------------------------
TEST(AmfEncoderTest, D3D11_H264_And_Hevc8Bit_UltraLowLatency_ZeroCpuReadback_And_OnDemandIdr) {
    const auto amdAdapter = findAmdAmfAdapter();
    if (!amdAdapter.has_value()) {
        GTEST_SKIP() << "No AMD AMF GPU adapter detected on this machine";
    }

    auto gpuCtx = createGpuContextForAdapter(amdAdapter->adapterIndex);
    ASSERT_NE(gpuCtx, nullptr);
    auto* d3d11Device = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Device, nullptr);

    constexpr std::uint32_t kWidth = 1280U;
    constexpr std::uint32_t kHeight = 720U;
    constexpr std::uint32_t kFrames = 30U;

    std::array<ComPtr<ID3D11Texture2D>, 4> ringTextures;
    for (std::uint32_t i = 0; i < ringTextures.size(); ++i) {
        ringTextures[i] = createVramNv12Texture(d3d11Device, kWidth, kHeight, i);
        ASSERT_NE(ringTextures[i], nullptr);
        D3D11_TEXTURE2D_DESC verifyDesc{};
        ringTextures[i]->GetDesc(&verifyDesc);
        EXPECT_EQ(verifyDesc.Usage, D3D11_USAGE_DEFAULT);
        EXPECT_EQ(verifyDesc.CPUAccessFlags, 0U);
    }

    for (const core::VideoCodec codec : {core::VideoCodec::H264, core::VideoCodec::Hevc}) {
        core::VideoProfile profile{};
        profile.width = kWidth;
        profile.height = kHeight;
        profile.refreshRateNumerator = 60U;
        profile.refreshRateDenominator = 1U;
        profile.codec = codec;
        profile.colorSpace = makeSdrBt709Limited420();
        profile.bitrateKbps = 25000U;
        profile.constQp = 0U;

        auto encoder = createAmfVideoEncoder();
        ASSERT_NE(encoder, nullptr);
        const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
        ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

        std::size_t totalBytes = 0;
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            if (f == 15U) {
                encoder->requestIdr();
            }

            core::GpuVideoFrame frame{};
            frame.surface = {
                .texture = ringTextures[f % ringTextures.size()].Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = core::PixelFormat::Nv12,
                .width = kWidth,
                .height = kHeight,
            };
            frame.colorSpace = profile.colorSpace;
            frame.frameIndex = f;
            frame.captureTimestampUs = core::nowUs();

            bool gotPacket = false;
            bool wasIdr = false;
            const auto encStatus = encoder->encode(
                frame, EncodeHints{.forceIdr = (f == 25U)},
                [&](const core::EncodedVideoPacket& pkt) {
                    gotPacket = true;
                    wasIdr = pkt.isIdr;
                    totalBytes += pkt.payload.size();
                    EXPECT_EQ(pkt.codec, codec);
                    EXPECT_GT(pkt.payload.size(), 0U);
                    EXPECT_GE(pkt.encodeCompleteTimestampUs, pkt.captureTimestampUs);

                    if (f == 0U || f == 15U || f == 25U) {
                        const auto summary = inspectAnnexBNals(codec, pkt.payload);
                        EXPECT_TRUE(summary.hasSps);
                        EXPECT_TRUE(summary.hasPps);
                        EXPECT_TRUE(summary.hasIdr);
                        if (codec == core::VideoCodec::Hevc) {
                            EXPECT_TRUE(summary.hasVps);
                        }
                    }
                });
            ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;
            ASSERT_TRUE(gotPacket);

            if (f == 0U || f == 15U || f == 25U) {
                EXPECT_TRUE(wasIdr) << "Expected IDR at frame " << f;
            }
        }

        // Dynamic live bitrate reconfiguration without tearing down the AMF context.
        profile.bitrateKbps = 45000U;
        const auto reconfStatus = encoder->reconfigure(profile);
        ASSERT_TRUE(reconfStatus.has_value()) << reconfStatus.error().message;

        core::GpuVideoFrame reconfFrame{};
        reconfFrame.surface = {
            .texture = ringTextures[0].Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::Nv12,
            .width = kWidth,
            .height = kHeight,
        };
        reconfFrame.colorSpace = profile.colorSpace;
        reconfFrame.frameIndex = kFrames;
        reconfFrame.captureTimestampUs = core::nowUs();

        bool reconfGotIdr = false;
        const auto postReconfStatus =
            encoder->encode(reconfFrame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                reconfGotIdr = pkt.isIdr;
                EXPECT_GT(pkt.payload.size(), 0U);
            });
        ASSERT_TRUE(postReconfStatus.has_value()) << postReconfStatus.error().message;
        EXPECT_TRUE(reconfGotIdr);

        std::cout << "[AMF D3D11 " << (codec == core::VideoCodec::H264 ? "H.264" : "HEVC")
                  << " 720p] frames=" << kFrames << " total_bytes=" << totalBytes << "\n";

        encoder->shutdown();
    }

    gpuCtx->shutdown();
}

// ---------------------------------------------------------------------------
// 3. D3D11 HEVC 10-Bit HDR10 (BT.2020 PQ ST.2084 + SEI 137 & 144 Verification)
// ---------------------------------------------------------------------------
TEST(AmfEncoderTest, D3D11_Hevc10Bit_Hdr10_Bt2020Pq_MetadataVerified) {
    const auto amdAdapter = findAmdAmfAdapter();
    if (!amdAdapter.has_value()) {
        GTEST_SKIP() << "No AMD AMF GPU adapter detected on this machine";
    }
    if (!amdAdapter->capabilities.hevc.supports10Bit) {
        GTEST_SKIP() << "AMD adapter does not report HEVC 10-bit hardware encoding support";
    }

    auto gpuCtx = createGpuContextForAdapter(amdAdapter->adapterIndex);
    ASSERT_NE(gpuCtx, nullptr);
    auto* d3d11Device = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Device, nullptr);

    constexpr std::uint32_t kWidth = 1280U;
    constexpr std::uint32_t kHeight = 720U;

    auto p010Tex = createVramP010Texture(d3d11Device, kWidth, kHeight, 7U);
    ASSERT_NE(p010Tex, nullptr);

    core::ColorSpaceInfo hdrColor = makeHdr10Bt2020Limited420();
    hdrColor.hdr.enabled = true;
    hdrColor.hdr.minLuminanceNits = 0.005F;
    hdrColor.hdr.maxLuminanceNits = 1000.0F;
    hdrColor.hdr.maxContentLightLevel = 1000U;
    hdrColor.hdr.maxFrameAverageLightLevel = 400U;

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60U;
    profile.refreshRateDenominator = 1U;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = hdrColor;
    profile.bitrateKbps = 0U;
    profile.constQp = 18U;

    auto encoder = createAmfVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
    ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

    for (std::uint64_t f = 0; f < 4U; ++f) {
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = p010Tex.Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::P010,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = hdrColor;
        frame.frameIndex = f;
        frame.captureTimestampUs = core::nowUs();

        bool gotPacket = false;
        const auto encStatus =
            encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                gotPacket = true;
                EXPECT_GT(pkt.payload.size(), 0U);
                if (f == 0U) {
                    EXPECT_TRUE(pkt.isIdr);
                    const auto summary = inspectAnnexBNals(core::VideoCodec::Hevc, pkt.payload);
                    EXPECT_TRUE(summary.hasVps);
                    EXPECT_TRUE(summary.hasSps);
                    EXPECT_TRUE(summary.hasPps);
                    EXPECT_TRUE(summary.hasSei);
                    EXPECT_TRUE(summary.hasIdr);

                    const auto parsed =
                        parseBitstreamColorMetadata(core::VideoCodec::Hevc, pkt.payload);
                    EXPECT_TRUE(parsed.hasMasteringDisplay);
                    EXPECT_TRUE(parsed.hasContentLightLevel);
                    EXPECT_EQ(parsed.hdr.maxContentLightLevel, 1000U);
                    EXPECT_EQ(parsed.hdr.maxFrameAverageLightLevel, 400U);
                    EXPECT_NEAR(parsed.hdr.maxLuminanceNits, 1000.0F, 1.0F);
                    if (parsed.hasVuiColor) {
                        EXPECT_EQ(parsed.vui.colourPrimaries, 9U);          // BT.2020
                        EXPECT_EQ(parsed.vui.transferCharacteristics, 16U); // PQ ST.2084
                        EXPECT_EQ(parsed.vui.matrixCoefficients, 9U);       // BT.2020-NCL
                    }
                    if (parsed.bitDepth.has_value()) {
                        EXPECT_EQ(*parsed.bitDepth, 10U);
                    }
                }
            });
        ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;
        ASSERT_TRUE(gotPacket);
    }

    encoder->shutdown();
    gpuCtx->shutdown();
}

// ---------------------------------------------------------------------------
// 4. D3D11 AV1 (8-bit & 10-bit) Hardware Encoding on RDNA 3 / 3.5+
// ---------------------------------------------------------------------------
TEST(AmfEncoderTest, D3D11_Av1_10Bit_WhenSupportedBySilicon) {
    const auto amdAdapter = findAmdAmfAdapter();
    if (!amdAdapter.has_value()) {
        GTEST_SKIP() << "No AMD AMF GPU adapter detected on this machine";
    }
    if (!amdAdapter->capabilities.supportsAv1) {
        GTEST_SKIP() << "AMD adapter does not support AV1 hardware encoding";
    }

    auto gpuCtx = createGpuContextForAdapter(amdAdapter->adapterIndex);
    ASSERT_NE(gpuCtx, nullptr);
    auto* d3d11Device = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Device, nullptr);

    constexpr std::uint32_t kWidth = 1280U;
    constexpr std::uint32_t kHeight = 720U;

    const auto runAv1Encode = [&](bool use10Bit) {
        ComPtr<ID3D11Texture2D> tex = use10Bit
                                          ? createVramP010Texture(d3d11Device, kWidth, kHeight, 3U)
                                          : createVramNv12Texture(d3d11Device, kWidth, kHeight, 3U);
        ASSERT_NE(tex, nullptr);

        core::VideoProfile profile{};
        profile.width = kWidth;
        profile.height = kHeight;
        profile.refreshRateNumerator = 60U;
        profile.refreshRateDenominator = 1U;
        profile.codec = core::VideoCodec::Av1;
        profile.colorSpace = use10Bit ? makeHdr10Bt2020Limited420() : makeSdrBt709Limited420();
        profile.bitrateKbps = 25000U;

        auto encoder = createAmfVideoEncoder();
        ASSERT_NE(encoder, nullptr);
        const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
        ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

        std::size_t totalBytes = 0;
        for (std::uint64_t f = 0; f < 10U; ++f) {
            core::GpuVideoFrame frame{};
            frame.surface = {
                .texture = tex.Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = use10Bit ? core::PixelFormat::P010 : core::PixelFormat::Nv12,
                .width = kWidth,
                .height = kHeight,
            };
            frame.colorSpace = profile.colorSpace;
            frame.frameIndex = f;
            frame.captureTimestampUs = core::nowUs();

            bool gotPacket = false;
            const auto encStatus = encoder->encode(frame, EncodeHints{.forceIdr = (f == 5U)},
                                                   [&](const core::EncodedVideoPacket& pkt) {
                                                       gotPacket = true;
                                                       totalBytes += pkt.payload.size();
                                                       EXPECT_EQ(pkt.codec, core::VideoCodec::Av1);
                                                       EXPECT_GT(pkt.payload.size(), 0U);
                                                       if (f == 0U || f == 5U) {
                                                           EXPECT_TRUE(pkt.isIdr);
                                                       }
                                                   });
            ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;
            ASSERT_TRUE(gotPacket);
        }

        std::cout << "[AMF D3D11 AV1 " << (use10Bit ? "10-bit P010" : "8-bit NV12")
                  << " 720p] frames=10 total_bytes=" << totalBytes << "\n";

        encoder->shutdown();
    };

    runAv1Encode(false);
    if (amdAdapter->capabilities.av1.supports10Bit) {
        runAv1Encode(true);
    }

    gpuCtx->shutdown();
}

// ---------------------------------------------------------------------------
// 5. D3D11 Ultra-Low-Latency Benchmark (1080p <= 3.5 ms, 4K <= 5.0 ms)
// ---------------------------------------------------------------------------
TEST(AmfEncoderTest, Latency_1080p_And_4K_D3D11) {
    const auto amdAdapter = findAmdAmfAdapter();
    if (!amdAdapter.has_value()) {
        GTEST_SKIP() << "No AMD AMF GPU adapter detected on this machine";
    }

    auto gpuCtx = createGpuContextForAdapter(amdAdapter->adapterIndex);
    ASSERT_NE(gpuCtx, nullptr);
    auto* d3d11Device = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Device, nullptr);

    const auto benchmarkResolution = [&](std::uint32_t width, std::uint32_t height, double maxAvgMs,
                                         const char* label) {
        std::array<ComPtr<ID3D11Texture2D>, 4> ring;
        for (std::uint32_t i = 0; i < ring.size(); ++i) {
            ring[i] = createVramNv12Texture(d3d11Device, width, height, i);
            ASSERT_NE(ring[i], nullptr);
        }

        core::VideoProfile profile{};
        profile.width = width;
        profile.height = height;
        profile.refreshRateNumerator = 60U;
        profile.refreshRateDenominator = 1U;
        profile.codec = core::VideoCodec::Hevc;
        profile.colorSpace = makeSdrBt709Limited420();
        profile.bitrateKbps = (width >= 3840U) ? 80000U : 35000U;

        auto encoder = createAmfVideoEncoder();
        ASSERT_NE(encoder, nullptr);
        const auto initStatus = encoder->initialize(gpuCtx->nativeDevice(), profile);
        ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

        constexpr std::uint32_t kWarmup = 30U;
        constexpr std::uint32_t kMeasured = 60U;
        std::int64_t totalEncodeUs = 0;
        std::size_t totalBytes = 0;

        for (std::uint32_t f = 0; f < kWarmup + kMeasured; ++f) {
            core::GpuVideoFrame frame{};
            frame.surface = {
                .texture = ring[f % ring.size()].Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = core::PixelFormat::Nv12,
                .width = width,
                .height = height,
            };
            frame.colorSpace = profile.colorSpace;
            frame.frameIndex = f;
            const std::int64_t tStartUs = core::nowUs();
            frame.captureTimestampUs = tStartUs;

            const auto encStatus =
                encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                    if (f >= kWarmup) {
                        totalEncodeUs += (pkt.encodeCompleteTimestampUs - tStartUs);
                        totalBytes += pkt.payload.size();
                    }
                });
            ASSERT_TRUE(encStatus.has_value()) << encStatus.error().message;
        }

        const double avgMs = static_cast<double>(totalEncodeUs) / (1000.0 * kMeasured);
        std::cout << "[AMF " << label << "] avg_encode_ms=" << avgMs << " (budget<=" << maxAvgMs
                  << " ms), total_bytes=" << totalBytes << "\n";
        EXPECT_GT(totalBytes, 0U);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
        EXPECT_LE(avgMs, maxAvgMs);
#else
        (void)maxAvgMs;
#endif

        encoder->shutdown();
    };

    bool isDiscreteAmdGpu = true;
    {
        ComPtr<IDXGIFactory1> dxgiFactory;
        ComPtr<IDXGIAdapter1> dxgiAdapter;
        if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory))) &&
            SUCCEEDED(dxgiFactory->EnumAdapters1(amdAdapter->adapterIndex, &dxgiAdapter))) {
            DXGI_ADAPTER_DESC1 adDesc{};
            if (SUCCEEDED(dxgiAdapter->GetDesc1(&adDesc))) {
                constexpr SIZE_T kDiscreteVramThreshold = 2ULL * 1024ULL * 1024ULL * 1024ULL;
                isDiscreteAmdGpu = (adDesc.DedicatedVideoMemory >= kDiscreteVramThreshold);
            }
        }
    }

    const double budget4kMs = isDiscreteAmdGpu ? 5.0 : 6.5;
    benchmarkResolution(1920U, 1080U, 3.5, "1080p HEVC NV12");
    benchmarkResolution(3840U, 2160U, budget4kMs,
                        isDiscreteAmdGpu ? "4K HEVC NV12 (dGPU)" : "4K HEVC NV12 (iGPU APU)");

    gpuCtx->shutdown();
}

// ---------------------------------------------------------------------------
// 6. D3D12 Zero-Copy Hardware HEVC Encode
// ---------------------------------------------------------------------------
TEST(AmfEncoderTest, D3D12_ZeroCopy_HevcEncode) {
    const auto amdAdapter = findAmdAmfAdapter();
    if (!amdAdapter.has_value()) {
        GTEST_SKIP() << "No AMD AMF GPU adapter detected on this machine";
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
    ASSERT_TRUE(SUCCEEDED(factory->EnumAdapters1(amdAdapter->adapterIndex, &adapter)));

    ComPtr<ID3D12Device> d3d12Device;
    if (FAILED(createD3D12DeviceFn(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                   IID_PPV_ARGS(&d3d12Device)))) {
        GTEST_SKIP() << "D3D12CreateDevice failed on AMD adapter";
    }

    constexpr std::uint32_t kWidth = 640U;
    constexpr std::uint32_t kHeight = 360U;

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
    texDesc.Format = DXGI_FORMAT_NV12;
    texDesc.SampleDesc.Count = 1U;
    texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    texDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

    ComPtr<ID3D12Resource> d3d12Texture;
    ASSERT_TRUE(SUCCEEDED(d3d12Device->CreateCommittedResource(
        &defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&d3d12Texture))));

    core::NativeGpuDeviceHandle devHandle{
        .device = d3d12Device.Get(),
        .immediateContext = nullptr,
        .backend = core::GpuBackend::D3D12,
    };

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60U;
    profile.refreshRateDenominator = 1U;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = makeSdrBt709Limited420();
    profile.bitrateKbps = 15000U;

    auto encoder = createAmfVideoEncoder();
    ASSERT_NE(encoder, nullptr);
    const auto initStatus = encoder->initialize(devHandle, profile);
    ASSERT_TRUE(initStatus.has_value()) << initStatus.error().message;

    for (std::uint64_t f = 0; f < 4U; ++f) {
        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = d3d12Texture.Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D12,
            .pixelFormat = core::PixelFormat::Nv12,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = profile.colorSpace;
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
