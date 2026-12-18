#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/FidelityProfiles.hpp"

// Verify zero OS or vendor SDK headers leak through public ENC-001 headers.
#if defined(_WINDOWS_) || defined(WINAPI) || defined(NVENCAPI_VERSION)
#error "OS or vendor headers leaked into public ENC-001 headers!"
#endif

#include <gtest/gtest.h>
#include <iostream>
#include <vector>

namespace {

using namespace remoteplay;

TEST(EncoderCapabilitiesTest, ProbesAllLocalHardwareAdaptersWithoutCrashing) {
    media::EncoderCapabilityRegistry registry;
    const auto probed = registry.probeAllAdapters();
    ASSERT_TRUE(probed.has_value()) << probed.error().message;

    if (probed->empty()) {
        GTEST_SKIP() << "No hardware GPU adapters detected.";
    }

    for (const auto& a : *probed) {
        std::cout << "[ENC-001] Adapter #" << a.adapterIndex << ": '" << a.adapterName
                  << "' hw=" << (a.isHardwareAccelerated ? "yes" : "no")
                  << " h264=" << a.capabilities.supportsH264
                  << " hevc=" << a.capabilities.supportsHevc
                  << " av1=" << a.capabilities.supportsAv1
                  << " 4:4:4=" << a.capabilities.supports444
                  << " 10bit=" << a.capabilities.supports10Bit
                  << " lossless=" << a.capabilities.supportsBitExactLossless
                  << " directBGRA=" << a.capabilities.supportsDirectBgraInput
                  << " rpi=" << a.capabilities.supportsReferenceInvalidation
                  << " max=" << a.capabilities.maxWidth << "x" << a.capabilities.maxHeight << "\n";
        EXPECT_FALSE(a.adapterName.empty());
    }

    const auto* best = registry.selectBestHardwareEncoder();
    ASSERT_NE(best, nullptr);
    EXPECT_TRUE(best->isHardwareAccelerated);
    std::cout << "[ENC-001] Selected best hardware encoder: '" << best->adapterName << "'\n";
}

TEST(EncoderCapabilitiesTest, ResolvesAllThreeFidelityProfilesAndEnforcesNoSilentDegradation) {
    media::DisplayOutputInfo display{};
    display.width = 2560;
    display.height = 1600;
    display.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();

    // Full-featured NVIDIA Blackwell-class capabilities
    media::EncoderCapabilities nvCaps{};
    nvCaps.h264 = {.supported = true,
                   .supports444 = true,
                   .supports10Bit = false,
                   .supportsBitExactLossless = true,
                   .supportsDirectBgraInput = true,
                   .supportsReferenceInvalidation = true,
                   .supportsIntraRefresh = true,
                   .maxWidth = 4096,
                   .maxHeight = 4096,
                   .maxFps = 240};
    nvCaps.hevc = {.supported = true,
                   .supports444 = true,
                   .supports10Bit = true,
                   .supportsBitExactLossless = true,
                   .supportsDirectBgraInput = true,
                   .supportsReferenceInvalidation = true,
                   .supportsIntraRefresh = true,
                   .maxWidth = 8192,
                   .maxHeight = 8192,
                   .maxFps = 240};
    nvCaps.av1 = {.supported = true,
                  .supports444 = false,
                  .supports10Bit = true,
                  .supportsBitExactLossless = false,
                  .supportsDirectBgraInput = true,
                  .supportsReferenceInvalidation = true,
                  .supportsIntraRefresh = true,
                  .maxWidth = 8192,
                  .maxHeight = 8192,
                  .maxFps = 240};
    nvCaps.syncAggregatesFromCodecs();

    core::QualityPolicy strictPolicy{};
    strictPolicy.preferredTier = core::QualityTier::BitExactLossless;
    strictPolicy.minimumTier = core::QualityTier::VisuallyLossless;

    // 1. BitExactLossless -> HEVC 4:4:4 10-bit QP=0 + Direct NVENC RGB10A2 bypass
    const auto lossless = media::resolveVideoProfile(media::FidelityPreset::BitExactLossless,
                                                     display, nvCaps, strictPolicy);
    ASSERT_TRUE(lossless.has_value()) << lossless.error().message;
    EXPECT_EQ(lossless->activePreset, media::FidelityPreset::BitExactLossless);
    EXPECT_EQ(lossless->videoProfile.codec, core::VideoCodec::Hevc);
    EXPECT_EQ(lossless->videoProfile.constQp, 0U);
    EXPECT_EQ(lossless->videoProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv444);
    EXPECT_TRUE(lossless->colorProcessConfig.allowDirectNvencBypass);
    EXPECT_EQ(lossless->colorProcessConfig.outputFormat, core::PixelFormat::Rgb10A2);
    EXPECT_FALSE(lossless->degradedFromPreferred);

    // 2. VisuallyLossless_444_10bit -> HEVC 10-bit 4:4:4 CQP 14
    const auto visual = media::resolveVideoProfile(
        media::FidelityPreset::VisuallyLossless_444_10bit, display, nvCaps, strictPolicy);
    ASSERT_TRUE(visual.has_value()) << visual.error().message;
    EXPECT_EQ(visual->videoProfile.codec, core::VideoCodec::Hevc);
    EXPECT_EQ(visual->videoProfile.colorSpace.bitDepth, 10U);
    EXPECT_EQ(visual->videoProfile.constQp, 14U);
    EXPECT_FALSE(visual->degradedFromPreferred);

    // 3. ConstrainedHighFidelity -> AV1 10-bit with explicit bandwidth cap
    core::QualityPolicy wanPolicy = strictPolicy;
    wanPolicy.minimumTier = core::QualityTier::ConstrainedHighFidelity;
    const auto wan = media::resolveVideoProfile(media::FidelityPreset::ConstrainedHighFidelity,
                                                display, nvCaps, wanPolicy, 40000);
    ASSERT_TRUE(wan.has_value()) << wan.error().message;
    EXPECT_EQ(wan->videoProfile.codec, core::VideoCodec::Av1);
    EXPECT_EQ(wan->videoProfile.bitrateKbps, 40000U);

    // 4. Limited 4:2:0-only GPU MUST be rejected under strict minimumTier=VisuallyLossless
    media::EncoderCapabilities limitedCaps{};
    limitedCaps.hevc = {.supported = true,
                        .supports444 = false,
                        .supports10Bit = true,
                        .maxWidth = 3840,
                        .maxHeight = 2160,
                        .maxFps = 60};
    limitedCaps.syncAggregatesFromCodecs();

    const auto rejected = media::resolveVideoProfile(media::FidelityPreset::BitExactLossless,
                                                     display, limitedCaps, strictPolicy);
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().code, core::ErrorCode::Unsupported);
}

TEST(EncoderCapabilitiesTest, GeneratesSpecCompliantHevcHdr10SeiAndInjectsBeforeIdr) {
    const auto sdrCode = media::toH273ColorInfo(core::ColorSpaceInfo::sdrBt709Full444());
    EXPECT_EQ(sdrCode.colourPrimaries, 1U);
    EXPECT_EQ(sdrCode.matrixCoefficients, 1U);
    EXPECT_TRUE(sdrCode.fullRange);

    const auto hdrSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    const auto hdrCode = media::toH273ColorInfo(hdrSpace);
    EXPECT_EQ(hdrCode.colourPrimaries, 9U);
    EXPECT_EQ(hdrCode.transferCharacteristics, 16U);
    EXPECT_EQ(hdrCode.matrixCoefficients, 9U);
    EXPECT_TRUE(hdrCode.fullRange);

    const auto seiNals = media::buildHevcHdr10SeiNalUnits(hdrSpace.hdr);
    ASSERT_FALSE(seiNals.empty());

    // Confirm generated SEI NALs contain no unescaped 0x00 0x00 0x00..0x03 sequences inside RBSP
    const auto seiSummary = media::inspectAnnexBNals(core::VideoCodec::Hevc, seiNals);
    EXPECT_TRUE(seiSummary.hasSei);
    EXPECT_EQ(seiSummary.nalCount, 2U); // SEI 137 (MDCV) + SEI 144 (CLLI)

    // Build synthetic HEVC IDR packet: [VPS] [SPS] [PPS] [IDR_W_RADL slice]
    const std::vector<std::byte> syntheticIdr = {
        // VPS (nal_unit_type 32 -> 0x40 0x01)
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x01},
        std::byte{0x40},
        std::byte{0x01},
        std::byte{0xAA},
        // SPS (nal_unit_type 33 -> 0x42 0x01)
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x01},
        std::byte{0x42},
        std::byte{0x01},
        std::byte{0xBB},
        // PPS (nal_unit_type 34 -> 0x44 0x01)
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x01},
        std::byte{0x44},
        std::byte{0x01},
        std::byte{0xCC},
        // IDR_W_RADL (nal_unit_type 19 -> 0x26 0x01)
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x01},
        std::byte{0x26},
        std::byte{0x01},
        std::byte{0xDD},
        std::byte{0xEE},
    };

    const auto beforeSummary = media::inspectAnnexBNals(core::VideoCodec::Hevc, syntheticIdr);
    EXPECT_TRUE(beforeSummary.hasVps);
    EXPECT_TRUE(beforeSummary.hasSps);
    EXPECT_TRUE(beforeSummary.hasPps);
    EXPECT_FALSE(beforeSummary.hasSei);
    EXPECT_TRUE(beforeSummary.hasIdr);
    EXPECT_EQ(beforeSummary.firstVclOffset, 21U);

    std::vector<std::byte> enrichedIdr;
    ASSERT_TRUE(media::injectMetadataBeforeIdrSlice(core::VideoCodec::Hevc, syntheticIdr, seiNals,
                                                    enrichedIdr)
                    .has_value());

    const auto afterSummary = media::inspectAnnexBNals(core::VideoCodec::Hevc, enrichedIdr);
    EXPECT_TRUE(afterSummary.hasVps);
    EXPECT_TRUE(afterSummary.hasSps);
    EXPECT_TRUE(afterSummary.hasPps);
    EXPECT_TRUE(afterSummary.hasSei);
    EXPECT_TRUE(afterSummary.hasIdr);
    EXPECT_EQ(afterSummary.nalCount, 6U); // VPS + SPS + PPS + 2 HDR10 SEI + IDR
    EXPECT_EQ(afterSummary.firstVclOffset, 21U + seiNals.size());
}

} // namespace
