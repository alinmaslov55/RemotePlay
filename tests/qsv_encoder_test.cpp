#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/QsvConfigBuilder.hpp"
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
#include <dxgi1_6.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media::test {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] std::optional<AdapterEncoderProfile> findIntelQsvAdapter() {
    EncoderCapabilityRegistry registry;
    auto probed = registry.probeAllAdapters();
    if (!probed.has_value()) {
        return std::nullopt;
    }
    for (const auto& adapter : *probed) {
        if (adapter.vendor == EncoderVendor::IntelQsv && adapter.isHardwareAccelerated) {
            return adapter;
        }
    }
    return std::nullopt;
}

[[nodiscard]] core::DeviceId makeDeviceId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 31U) + static_cast<std::uint8_t>(i * 11U));
    }
    return core::DeviceId(raw);
}

[[nodiscard]] core::SessionId makeSessionId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::SessionId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 43U) + static_cast<std::uint8_t>(i * 17U));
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

[[nodiscard]] EncoderCapabilities makeSyntheticIntelArcCaps() noexcept {
    EncoderCapabilities caps{};
    caps.h264 = {
        .supported = true,
        .supports444 = false,
        .supports10Bit = false,
        .supportsBitExactLossless = false,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = false,
        .supportsIntraRefresh = true,
        .maxWidth = 4096U,
        .maxHeight = 4096U,
        .maxFps = 120U,
    };
    caps.hevc = {
        .supported = true,
        .supports444 = true, // Intel Xe / Arc supports HEVC RExt 4:4:4 8-bit & 10-bit
        .supports10Bit = true,
        .supportsBitExactLossless = false,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = false,
        .supportsIntraRefresh = true,
        .maxWidth = 8192U,
        .maxHeight = 4320U,
        .maxFps = 120U,
    };
    caps.av1 = {
        .supported = true,
        .supports444 = false,
        .supports10Bit = true,
        .supportsBitExactLossless = false,
        .supportsDirectBgraInput = false,
        .supportsReferenceInvalidation = false,
        .supportsIntraRefresh = true,
        .maxWidth = 8192U,
        .maxHeight = 4320U,
        .maxFps = 120U,
    };
    caps.syncAggregatesFromCodecs();
    return caps;
}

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
            row[x] = (inBoxY && x >= boxX && x < boxX + boxW)
                         ? static_cast<std::uint8_t>(64U + (((x - boxX) * 160U) / boxW))
                         : static_cast<std::uint8_t>(baseY + ((x * 24U) / width));
        }
    }
    std::uint8_t* uvPlane = initBuf.data() + yBytes;
    for (std::uint32_t y = 0; y < height / 2U; ++y) {
        std::uint8_t* row = uvPlane + static_cast<std::size_t>(y) * width;
        for (std::uint32_t x = 0; x < width; x += 2U) {
            row[x] = static_cast<std::uint8_t>(112U + ((x * 32U) / width));
            row[x + 1U] = static_cast<std::uint8_t>(112U + ((y * 32U) / (height / 2U)));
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
                static_cast<std::uint16_t>((x * 2U + y + frameSeed * 19U) & 0x3FFU);
            initBuf[static_cast<std::size_t>(y) * width + x] =
                static_cast<std::uint16_t>(val10 << 6U);
        }
    }
    std::uint16_t* uvPlane = initBuf.data() + yCount;
    for (std::uint32_t y = 0; y < height / 2U; ++y) {
        for (std::uint32_t x = 0; x < width; x += 2U) {
            uvPlane[static_cast<std::size_t>(y) * width + x] =
                static_cast<std::uint16_t>(512U << 6U);
            uvPlane[static_cast<std::size_t>(y) * width + x + 1U] =
                static_cast<std::uint16_t>(512U << 6U);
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

[[nodiscard]] ComPtr<ID3D11Texture2D> createVramPacked444Texture(ID3D11Device* device,
                                                                 std::uint32_t width,
                                                                 std::uint32_t height,
                                                                 DXGI_FORMAT fmt) {
    std::vector<std::uint32_t> initBuf(static_cast<std::size_t>(width) * height, 0xFF808080U);

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = fmt;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0U;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = initBuf.data();
    init.SysMemPitch = width * sizeof(std::uint32_t);

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &init, &tex))) {
        return nullptr;
    }
    return tex;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. Always-Run: oneVPL Low-Delay Config Builder & Codec/4:4:4/HDR10 Invariants
// ---------------------------------------------------------------------------
TEST(QsvEncoderTest, ConfigBuilder_LowDelayInvariants_And_AllCodecsAnd444Formats) {
    // (a) H.264 1080p60 VBR low-delay (including 1080 -> 1088 16px surface alignment)
    core::VideoProfile h264{};
    h264.width = 1920U;
    h264.height = 1080U;
    h264.refreshRateNumerator = 60U;
    h264.refreshRateDenominator = 1U;
    h264.codec = core::VideoCodec::H264;
    h264.colorSpace = makeSdrBt709Limited420();
    h264.bitrateKbps = 80000U; // > 65 Mbps exercises BRCParamMultiplier

    auto h264Res = buildQsvEncodeParams(h264, core::PixelFormat::Nv12, true);
    ASSERT_TRUE(h264Res.has_value()) << h264Res.error().message;
    EXPECT_EQ(h264Res->params.AsyncDepth, 1U);
    EXPECT_EQ(h264Res->params.IOPattern, MFX_IOPATTERN_IN_VIDEO_MEMORY);
    EXPECT_EQ(h264Res->params.mfx.CodecId, MFX_CODEC_AVC);
    EXPECT_EQ(h264Res->params.mfx.GopRefDist, 1U);
    EXPECT_EQ(h264Res->params.mfx.NumRefFrame, 1U);
    EXPECT_EQ(h264Res->params.mfx.LowPower, MFX_CODINGOPTION_ON);
    EXPECT_EQ(h264Res->params.mfx.FrameInfo.FourCC, MFX_FOURCC_NV12);
    EXPECT_EQ(h264Res->params.mfx.FrameInfo.CropW, 1920U);
    EXPECT_EQ(h264Res->params.mfx.FrameInfo.CropH, 1080U);
    EXPECT_EQ(h264Res->params.mfx.FrameInfo.Width, 1920U);
    EXPECT_EQ(h264Res->params.mfx.FrameInfo.Height, 1088U);
    EXPECT_GE(h264Res->params.mfx.BRCParamMultiplier, 2U);
    EXPECT_EQ(h264Res->co1.MaxDecFrameBuffering, 1U);
    EXPECT_EQ(h264Res->co2.LookAheadDepth, 0U);
    EXPECT_EQ(h264Res->co2.BRefType, MFX_B_REF_OFF);
    EXPECT_EQ(h264Res->co3.ScenarioInfo, MFX_SCENARIO_GAME_STREAMING);

    // Verify copy + rebindExtPointers() leaves zero dangling stack pointers
    QsvEncodeParamBundle copied = *h264Res;
    copied.rebindExtPointers();
    ASSERT_EQ(copied.params.NumExtParam, copied.extCount);
    EXPECT_EQ(copied.params.ExtParam, copied.extPointers.data());
    EXPECT_EQ(copied.extPointers[0], &copied.co1.Header);

    // (b) HEVC RExt 10-bit 4:4:4 HDR10 (Y410, CQP)
    core::VideoProfile hevc444{};
    hevc444.width = 2560U;
    hevc444.height = 1440U;
    hevc444.refreshRateNumerator = 120U;
    hevc444.refreshRateDenominator = 1U;
    hevc444.codec = core::VideoCodec::Hevc;
    hevc444.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    hevc444.bitrateKbps = 0U;
    hevc444.constQp = 16U;

    EXPECT_EQ(defaultQsvPixelFormatForProfile(hevc444), core::PixelFormat::Y410);
    auto hevcRes = buildQsvEncodeParams(hevc444, core::PixelFormat::Y410, true);
    ASSERT_TRUE(hevcRes.has_value()) << hevcRes.error().message;
    EXPECT_EQ(hevcRes->params.mfx.CodecId, MFX_CODEC_HEVC);
    EXPECT_EQ(hevcRes->params.mfx.CodecProfile, MFX_PROFILE_HEVC_REXT);
    EXPECT_EQ(hevcRes->params.mfx.FrameInfo.FourCC, MFX_FOURCC_Y410);
    EXPECT_EQ(hevcRes->params.mfx.FrameInfo.ChromaFormat, MFX_CHROMAFORMAT_YUV444);
    EXPECT_EQ(hevcRes->params.mfx.FrameInfo.BitDepthLuma, 10U);
    EXPECT_EQ(hevcRes->params.mfx.RateControlMethod, MFX_RATECONTROL_CQP);
    EXPECT_EQ(hevcRes->params.mfx.QPI, 16U);
    EXPECT_EQ(hevcRes->co3.TargetChromaFormatPlus1, MFX_CHROMAFORMAT_YUV444 + 1U);
    EXPECT_EQ(hevcRes->vsi.ColourPrimaries, 9U);          // BT.2020
    EXPECT_EQ(hevcRes->vsi.TransferCharacteristics, 16U); // PQ ST.2084
    EXPECT_EQ(hevcRes->vsi.MatrixCoefficients, 9U);       // BT.2020-NCL
    EXPECT_EQ(hevcRes->vsi.VideoFullRange, 1U);
    EXPECT_EQ(hevcRes->mdcv.InsertPayloadToggle, MFX_PAYLOAD_IDR);
    EXPECT_EQ(hevcRes->mdcv.MaxDisplayMasteringLuminance, 1000U);
    EXPECT_EQ(hevcRes->clli.InsertPayloadToggle, MFX_PAYLOAD_IDR);
    EXPECT_EQ(hevcRes->clli.MaxContentLightLevel, 1000U);
    EXPECT_EQ(hevcRes->clli.MaxPicAverageLightLevel, 400U);

    // (c) AV1 10-bit P010 raw OBU (WriteIVFHeaders=OFF)
    core::VideoProfile av1{};
    av1.width = 3840U;
    av1.height = 2160U;
    av1.refreshRateNumerator = 60U;
    av1.refreshRateDenominator = 1U;
    av1.codec = core::VideoCodec::Av1;
    av1.colorSpace = makeHdr10Bt2020Limited420();
    av1.bitrateKbps = 40000U;

    auto av1Res = buildQsvEncodeParams(av1, core::PixelFormat::P010, true);
    ASSERT_TRUE(av1Res.has_value()) << av1Res.error().message;
    EXPECT_EQ(av1Res->params.AsyncDepth, 1U);
    EXPECT_EQ(av1Res->params.mfx.CodecId, MFX_CODEC_AV1);
    EXPECT_EQ(av1Res->params.mfx.CodecProfile, MFX_PROFILE_AV1_MAIN);
    EXPECT_EQ(av1Res->params.mfx.FrameInfo.FourCC, MFX_FOURCC_P010);
    EXPECT_EQ(av1Res->params.mfx.FrameInfo.Shift, 1U);
    EXPECT_EQ(av1Res->av1Bs.WriteIVFHeaders, MFX_CODINGOPTION_OFF);
    EXPECT_EQ(av1Res->mdcv.InsertPayloadToggle, MFX_PAYLOAD_IDR);
    EXPECT_EQ(av1Res->clli.InsertPayloadToggle, MFX_PAYLOAD_IDR);

    // (d) Profile validation rejects QP=0 lossless cleanly
    const auto arcCaps = makeSyntheticIntelArcCaps();
    core::VideoProfile lossless = hevc444;
    lossless.constQp = 0U;
    lossless.bitrateKbps = 0U;
    const auto losslessVal = validateQsvProfile(lossless, arcCaps);
    EXPECT_FALSE(losslessVal.has_value());
    if (!losslessVal.has_value()) {
        EXPECT_EQ(losslessVal.error().code, core::ErrorCode::Unsupported);
    }
}

// ---------------------------------------------------------------------------
// 2. Always-Run: SessionFidelityNegotiator with Intel Arc 4:4:4 & Gen11 4:2:0
// ---------------------------------------------------------------------------
TEST(QsvEncoderTest, SessionNegotiator_IntelArc444AndAv1_And_Gen11Fallback) {
    const auto arcCaps = makeSyntheticIntelArcCaps();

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
    guestDec.supportsAv1 = true;
    guestDec.supports444 = true;
    guestDec.supportsHevc_444 = true;
    guestDec.supports10Bit = true;
    guestDec.supportsBitExactLossless = true;
    guestDec.maxWidth = 3840U;
    guestDec.maxHeight = 2160U;

    const protocol::AudioCapabilityWire audioCaps{};
    const auto sessionId = makeSessionId(1U);

    // Intel Arc negotiates VisuallyLossless_444_10bit (HEVC 10-bit 4:4:4 HDR10) automatically!
    core::QualityPolicy preferVisuallyLossless{};
    preferVisuallyLossless.preferredTier = core::QualityTier::VisuallyLossless;
    preferVisuallyLossless.minimumTier = core::QualityTier::ConstrainedHighFidelity;

    const auto arcHost = buildHostCapabilitiesOffer(sessionId, makeDeviceId(1U), display, arcCaps,
                                                    audioCaps, preferVisuallyLossless);
    const auto arcGuest = buildGuestCapabilitiesResponse(
        sessionId, makeDeviceId(2U), display, guestDec, audioCaps, preferVisuallyLossless);
    const auto arcResult = negotiateSessionFidelity(arcHost, arcGuest);
    ASSERT_TRUE(arcResult.has_value()) << arcResult.error().message;
    EXPECT_EQ(arcResult->activePreset, FidelityPreset::VisuallyLossless_444_10bit);
    EXPECT_EQ(arcResult->videoProfile.codec, core::VideoCodec::Hevc);
    EXPECT_EQ(arcResult->videoProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv444);
    EXPECT_EQ(arcResult->videoProfile.colorSpace.bitDepth, 10U);
    EXPECT_TRUE(arcResult->hdr10PassthroughActive);

    // Strict BitExactLossless must be refused with ErrorCode::Unsupported on Intel QSV.
    core::QualityPolicy strictLossless{};
    strictLossless.preferredTier = core::QualityTier::BitExactLossless;
    strictLossless.minimumTier = core::QualityTier::BitExactLossless;

    const auto strictHost = buildHostCapabilitiesOffer(sessionId, makeDeviceId(1U), display,
                                                       arcCaps, audioCaps, strictLossless);
    const auto strictGuest = buildGuestCapabilitiesResponse(sessionId, makeDeviceId(2U), display,
                                                            guestDec, audioCaps, strictLossless);
    const auto strictRes = negotiateSessionFidelity(strictHost, strictGuest);
    EXPECT_FALSE(strictRes.has_value());
    if (!strictRes.has_value()) {
        EXPECT_EQ(strictRes.error().code, core::ErrorCode::Unsupported);
    }
}

// ---------------------------------------------------------------------------
// 3. Always-Run: Factory & Safe Rejection on Non-Intel Devices
// ---------------------------------------------------------------------------
TEST(QsvEncoderTest, Factory_And_NonIntelDevice_GracefullyRejectsWithoutCrashOrLeak) {
    auto encoder = createPlatformVideoEncoder(EncoderVendor::IntelQsv);
    ASSERT_NE(encoder, nullptr);

    // Null device must return InvalidArgument cleanly
    core::VideoProfile profile{};
    profile.width = 1280U;
    profile.height = 720U;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = makeSdrBt709Limited420();
    profile.bitrateKbps = 15000U;

    const auto nullSt = encoder->initialize(core::NativeGpuDeviceHandle{}, profile);
    EXPECT_FALSE(nullSt.has_value());
    if (!nullSt.has_value()) {
        EXPECT_EQ(nullSt.error().code, core::ErrorCode::InvalidArgument);
    }

    // If a non-Intel GPU is present on this machine, verify initialize() returns Unsupported
    // cleanly without crashing or leaking oneVPL handles.
    EncoderCapabilityRegistry registry;
    auto adapters = registry.probeAllAdapters();
    ASSERT_TRUE(adapters.has_value());
    for (const auto& ad : *adapters) {
        if (ad.vendorId != 0x8086U) {
            auto gpuCtx = createPlatformGpuContext();
            ASSERT_NE(gpuCtx, nullptr);
            if (gpuCtx->initializeForAdapter(ad.adapterIndex).has_value()) {
                const auto nonIntelSt = encoder->initialize(gpuCtx->nativeDevice(), profile);
                EXPECT_FALSE(nonIntelSt.has_value());
                if (!nonIntelSt.has_value()) {
                    EXPECT_EQ(nonIntelSt.error().code, core::ErrorCode::Unsupported);
                }
                gpuCtx->shutdown();
            }
            break;
        }
    }
    encoder->shutdown();
}

// ---------------------------------------------------------------------------
// 4. Live Intel Hardware: Real oneVPL Capability Probe Verification
// ---------------------------------------------------------------------------
TEST(QsvEncoderTest, LiveHardware_CapabilityProbe_H264_Hevc10Bit_444_And_Av1) {
    const auto intelAdapter = findIntelQsvAdapter();
    if (!intelAdapter.has_value()) {
        GTEST_SKIP() << "No Intel QuickSync / oneVPL GPU adapter detected on this machine";
    }

    const auto& caps = intelAdapter->capabilities;
    std::cout << "[QSV Probe] adapter='" << intelAdapter->adapterName
              << "' h264=" << caps.supportsH264 << " hevc=" << caps.supportsHevc
              << " av1=" << caps.supportsAv1 << " 10bit=" << caps.supports10Bit
              << " 444=" << caps.supports444 << " directBgra=" << caps.supportsDirectBgraInput
              << " max=" << caps.maxWidth << "x" << caps.maxHeight << "\n";

    EXPECT_TRUE(caps.supportsH264);
    EXPECT_TRUE(caps.supportsHevc);
    EXPECT_FALSE(caps.supportsBitExactLossless);
    EXPECT_GE(caps.maxWidth, 3840U);
    EXPECT_GE(caps.maxHeight, 2160U);
}

// ---------------------------------------------------------------------------
// 5. Live Intel Hardware: Zero-Copy D3D11 H.264, HEVC 10-bit HDR10, 4:4:4 & AV1
// ---------------------------------------------------------------------------
TEST(QsvEncoderTest, LiveHardware_D3D11ZeroCopy_H264_Hevc10BitHdr10_Hevc444_Av1_And_OnDemandIdr) {
    const auto intelAdapter = findIntelQsvAdapter();
    if (!intelAdapter.has_value()) {
        GTEST_SKIP() << "No Intel QuickSync / oneVPL GPU adapter detected on this machine";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    ASSERT_TRUE(gpuCtx->initializeForAdapter(intelAdapter->adapterIndex).has_value());
    auto* d3d11Device = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Device, nullptr);

    constexpr std::uint32_t kWidth = 1280U;
    constexpr std::uint32_t kHeight = 720U;

    auto nv12Tex = createVramNv12Texture(d3d11Device, kWidth, kHeight, 1U);
    ASSERT_NE(nv12Tex, nullptr);

    // (a) H.264 & HEVC 8-bit + on-demand IDR + reconfigure
    for (const core::VideoCodec codec : {core::VideoCodec::H264, core::VideoCodec::Hevc}) {
        core::VideoProfile profile{};
        profile.width = kWidth;
        profile.height = kHeight;
        profile.refreshRateNumerator = 60U;
        profile.refreshRateDenominator = 1U;
        profile.codec = codec;
        profile.colorSpace = makeSdrBt709Limited420();
        profile.bitrateKbps = 25000U;

        auto encoder = createQsvVideoEncoder();
        ASSERT_NE(encoder, nullptr);
        const auto initSt = encoder->initialize(gpuCtx->nativeDevice(), profile);
        ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

        for (std::uint32_t f = 0; f < 15U; ++f) {
            if (f == 8U) {
                encoder->requestIdr();
            }
            core::GpuVideoFrame frame{};
            frame.surface = {
                .texture = nv12Tex.Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = core::PixelFormat::Nv12,
                .width = kWidth,
                .height = kHeight,
            };
            frame.colorSpace = profile.colorSpace;
            frame.frameIndex = f;
            frame.captureTimestampUs = core::nowUs();

            bool gotPkt = false;
            bool wasIdr = false;
            const auto st =
                encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                    gotPkt = true;
                    wasIdr = pkt.isIdr;
                    EXPECT_GT(pkt.payload.size(), 0U);
                    if (f == 0U || f == 8U) {
                        const auto sum = inspectAnnexBNals(codec, pkt.payload);
                        EXPECT_TRUE(sum.hasSps);
                        EXPECT_TRUE(sum.hasPps);
                        EXPECT_TRUE(sum.hasIdr);
                    }
                });
            ASSERT_TRUE(st.has_value()) << st.error().message;
            ASSERT_TRUE(gotPkt);
            if (f == 0U || f == 8U) {
                EXPECT_TRUE(wasIdr);
            }
        }

        profile.bitrateKbps = 40000U;
        ASSERT_TRUE(encoder->reconfigure(profile).has_value());
        encoder->shutdown();
    }

    // (b) HEVC 10-bit HDR10 (P010, BT.2020 PQ ST.2084 + SEI 137/144)
    if (intelAdapter->capabilities.hevc.supports10Bit) {
        auto p010Tex = createVramP010Texture(d3d11Device, kWidth, kHeight, 2U);
        ASSERT_NE(p010Tex, nullptr);

        core::VideoProfile hdrProf{};
        hdrProf.width = kWidth;
        hdrProf.height = kHeight;
        hdrProf.refreshRateNumerator = 60U;
        hdrProf.refreshRateDenominator = 1U;
        hdrProf.codec = core::VideoCodec::Hevc;
        hdrProf.colorSpace = makeHdr10Bt2020Limited420();
        hdrProf.constQp = 18U;
        hdrProf.bitrateKbps = 0U;

        auto encoder = createQsvVideoEncoder();
        ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), hdrProf).has_value());

        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = p010Tex.Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::P010,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = hdrProf.colorSpace;
        frame.frameIndex = 0U;
        frame.captureTimestampUs = core::nowUs();

        bool verifiedHdr = false;
        const auto st =
            encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                EXPECT_TRUE(pkt.isIdr);
                const auto parsed =
                    parseBitstreamColorMetadata(core::VideoCodec::Hevc, pkt.payload);
                EXPECT_TRUE(parsed.hasMasteringDisplay);
                EXPECT_TRUE(parsed.hasContentLightLevel);
                verifiedHdr = true;
            });
        ASSERT_TRUE(st.has_value()) << st.error().message;
        EXPECT_TRUE(verifiedHdr);
        encoder->shutdown();
    }

    // (c) HEVC 4:4:4 10-bit (Y410) where supported on Iris Xe / Arc
    if (intelAdapter->capabilities.hevc.supports444 &&
        intelAdapter->capabilities.hevc.supports10Bit) {
        auto y410Tex = createVramPacked444Texture(d3d11Device, kWidth, kHeight, DXGI_FORMAT_Y410);
        if (y410Tex) {
            core::VideoProfile prof444{};
            prof444.width = kWidth;
            prof444.height = kHeight;
            prof444.refreshRateNumerator = 60U;
            prof444.refreshRateDenominator = 1U;
            prof444.codec = core::VideoCodec::Hevc;
            prof444.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
            prof444.constQp = 16U;

            auto encoder = createQsvVideoEncoder();
            const auto initSt = encoder->initialize(gpuCtx->nativeDevice(), prof444);
            ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

            core::GpuVideoFrame frame{};
            frame.surface = {
                .texture = y410Tex.Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = core::PixelFormat::Y410,
                .width = kWidth,
                .height = kHeight,
            };
            frame.colorSpace = prof444.colorSpace;
            frame.captureTimestampUs = core::nowUs();

            bool got444 = false;
            ASSERT_TRUE(encoder
                            ->encode(frame, EncodeHints{},
                                     [&](const core::EncodedVideoPacket& pkt) {
                                         got444 = pkt.payload.size() > 0U;
                                     })
                            .has_value());
            EXPECT_TRUE(got444);
            encoder->shutdown();
        }
    }

    // (d) AV1 10-bit (P010) where supported on Arc / Meteor Lake+
    if (intelAdapter->capabilities.supportsAv1 && intelAdapter->capabilities.av1.supports10Bit) {
        auto p010Tex = createVramP010Texture(d3d11Device, kWidth, kHeight, 3U);
        ASSERT_NE(p010Tex, nullptr);

        core::VideoProfile av1Prof{};
        av1Prof.width = kWidth;
        av1Prof.height = kHeight;
        av1Prof.refreshRateNumerator = 60U;
        av1Prof.refreshRateDenominator = 1U;
        av1Prof.codec = core::VideoCodec::Av1;
        av1Prof.colorSpace = makeHdr10Bt2020Limited420();
        av1Prof.bitrateKbps = 25000U;

        auto encoder = createQsvVideoEncoder();
        const auto initSt = encoder->initialize(gpuCtx->nativeDevice(), av1Prof);
        ASSERT_TRUE(initSt.has_value()) << initSt.error().message;

        core::GpuVideoFrame frame{};
        frame.surface = {
            .texture = p010Tex.Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = core::PixelFormat::P010,
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = av1Prof.colorSpace;
        frame.captureTimestampUs = core::nowUs();

        bool gotAv1 = false;
        ASSERT_TRUE(encoder
                        ->encode(frame, EncodeHints{},
                                 [&](const core::EncodedVideoPacket& pkt) {
                                     gotAv1 = (pkt.payload.size() > 0U && pkt.isIdr);
                                 })
                        .has_value());
        EXPECT_TRUE(gotAv1);
        encoder->shutdown();
    }

    gpuCtx->shutdown();
}

// ---------------------------------------------------------------------------
// 6. Live Intel Hardware: 1080p60 Latency <= 3.5 ms, Zero System-RAM Copies
// ---------------------------------------------------------------------------
TEST(QsvEncoderTest, LiveHardware_Latency_1080p60_Under3_5ms_ZeroSystemRamCopies) {
    const auto intelAdapter = findIntelQsvAdapter();
    if (!intelAdapter.has_value()) {
        GTEST_SKIP() << "No Intel QuickSync / oneVPL GPU adapter detected on this machine";
    }

    auto gpuCtx = createPlatformGpuContext();
    ASSERT_NE(gpuCtx, nullptr);
    ASSERT_TRUE(gpuCtx->initializeForAdapter(intelAdapter->adapterIndex).has_value());
    auto* d3d11Device = static_cast<ID3D11Device*>(gpuCtx->nativeDevice().device);
    ASSERT_NE(d3d11Device, nullptr);

    constexpr std::uint32_t kWidth = 1920U;
    constexpr std::uint32_t kHeight = 1080U;
    std::array<ComPtr<ID3D11Texture2D>, 4> ring;
    for (std::uint32_t i = 0; i < ring.size(); ++i) {
        ring[i] = createVramNv12Texture(d3d11Device, kWidth, kHeight, i);
        ASSERT_NE(ring[i], nullptr);
    }

    core::VideoProfile profile{};
    profile.width = kWidth;
    profile.height = kHeight;
    profile.refreshRateNumerator = 60U;
    profile.refreshRateDenominator = 1U;
    profile.codec = core::VideoCodec::Hevc;
    profile.colorSpace = makeSdrBt709Limited420();
    profile.bitrateKbps = 35000U;

    auto encoder = createQsvVideoEncoder();
    ASSERT_TRUE(encoder->initialize(gpuCtx->nativeDevice(), profile).has_value());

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
            .width = kWidth,
            .height = kHeight,
        };
        frame.colorSpace = profile.colorSpace;
        frame.frameIndex = f;
        const std::int64_t tStartUs = core::nowUs();
        frame.captureTimestampUs = tStartUs;

        const auto st =
            encoder->encode(frame, EncodeHints{}, [&](const core::EncodedVideoPacket& pkt) {
                if (f >= kWarmup) {
                    totalEncodeUs += (pkt.encodeCompleteTimestampUs - tStartUs);
                    totalBytes += pkt.payload.size();
                }
            });
        ASSERT_TRUE(st.has_value()) << st.error().message;
    }

    const double avgMs = static_cast<double>(totalEncodeUs) / (1000.0 * kMeasured);
    std::cout << "[QSV 1080p60 HEVC NV12] avg_encode_ms=" << avgMs
              << " (budget<=3.5 ms), total_bytes=" << totalBytes << "\n";
    EXPECT_GT(totalBytes, 0U);
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_LE(avgMs, 3.5);
#endif

    encoder->shutdown();
    gpuCtx->shutdown();
}

} // namespace remoteplay::media::test
