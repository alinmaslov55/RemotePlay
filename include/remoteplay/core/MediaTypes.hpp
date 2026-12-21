#pragma once

#include <cstddef>
#include <cstdint>

namespace remoteplay::core {

/// Surface pixel layout used across zero-copy GPU capture, encode, decode, and render stages.
enum class PixelFormat : std::uint8_t {
    Unknown = 0,
    Bgra8,       ///< DXGI_FORMAT_B8G8R8A8_UNORM (SDR 8-bit)
    Rgba16Float, ///< DXGI_FORMAT_R16G16B16A16_FLOAT (scRGB / HDR linear)
    Rgb10A2,     ///< DXGI_FORMAT_R10G10B10A2_UNORM (HDR10 PQ / 10-bit SDR)
    Yuv444P8,    ///< Planar 8-bit YUV 4:4:4
    Yuv444P10,   ///< Planar 10-bit YUV 4:4:4
    Ayuv,        ///< Packed 8-bit 4:4:4 (D3D11/NVENC)
    Y410,        ///< Packed 10-bit 4:4:4 (D3D11/NVENC)
    Nv12,        ///< Semi-planar 8-bit 4:2:0 (fallback)
    P010,        ///< Semi-planar 10-bit 4:2:0 (fallback)
};

enum class ChromaSubsampling : std::uint8_t {
    Yuv444 = 0,
    Yuv422,
    Yuv420,
    Rgb,
};

enum class ColorPrimaries : std::uint8_t {
    Bt709 = 0,
    Bt2020,
    DisplayP3,
};

enum class TransferFunction : std::uint8_t {
    Srgb = 0,
    Bt709,
    PqSt2084,
    Hlg,
    Linear,
};

enum class ColorRange : std::uint8_t {
    Full = 0,    ///< 0-255 (8-bit) / 0-1023 (10-bit)
    Limited = 1, ///< 16-235 (8-bit) / 64-940 (10-bit)
};

/// Static HDR10 mastering display and content light level metadata.
struct HdrMetadata {
    bool enabled{false};
    float minLuminanceNits{0.005F};
    float maxLuminanceNits{1000.0F};
    std::uint16_t maxContentLightLevel{1000};
    std::uint16_t maxFrameAverageLightLevel{400};

    [[nodiscard]] constexpr bool operator==(const HdrMetadata&) const noexcept = default;
};

/// Authoritative end-to-end color pipeline descriptor propagated from DXGI to Guest SwapChain.
struct ColorSpaceInfo {
    ColorPrimaries primaries{ColorPrimaries::Bt709};
    TransferFunction transfer{TransferFunction::Srgb};
    ColorRange range{ColorRange::Full};
    std::uint8_t bitDepth{8};
    ChromaSubsampling chroma{ChromaSubsampling::Yuv444};
    HdrMetadata hdr{};

    [[nodiscard]] constexpr bool operator==(const ColorSpaceInfo&) const noexcept = default;

    [[nodiscard]] static constexpr ColorSpaceInfo sdrBt709Full444() noexcept {
        return ColorSpaceInfo{
            .primaries = ColorPrimaries::Bt709,
            .transfer = TransferFunction::Srgb,
            .range = ColorRange::Full,
            .bitDepth = 8,
            .chroma = ChromaSubsampling::Yuv444,
            .hdr = {},
        };
    }

    [[nodiscard]] static constexpr ColorSpaceInfo hdr10Bt2020Full444() noexcept {
        return ColorSpaceInfo{
            .primaries = ColorPrimaries::Bt2020,
            .transfer = TransferFunction::PqSt2084,
            .range = ColorRange::Full,
            .bitDepth = 10,
            .chroma = ChromaSubsampling::Yuv444,
            .hdr =
                HdrMetadata{
                    .enabled = true,
                    .minLuminanceNits = 0.005F,
                    .maxLuminanceNits = 1000.0F,
                    .maxContentLightLevel = 1000,
                    .maxFrameAverageLightLevel = 400,
                },
        };
    }
};

enum class VideoCodec : std::uint8_t {
    H264 = 0,
    Hevc,
    Av1,
};

enum class QualityTier : std::uint8_t {
    BitExactLossless = 0,        ///< QP=0 4:4:4 hardware lossless + lossless Raw PCM audio
    VisuallyLossless = 1,        ///< 10-bit 4:4:4 HEVC/AV1 low-QP CQP / high-bitrate
    ConstrainedHighFidelity = 2, ///< Explicit WAN high-fidelity fallback
};

enum class DegradationAction : std::uint8_t {
    HoldQualityAndWarn = 0,         ///< Never silently degrade; surface HUD/Host alert
    StepDownToVisuallyLossless = 1, ///< Step Tier 1 -> Tier 2 with warning
    ReduceFpsBeforeQuality = 2,     ///< Preserve pixel fidelity over frame rate
};

/// Negotiated video stream profile.
struct VideoProfile {
    std::uint32_t width{1920};
    std::uint32_t height{1080};
    std::uint32_t refreshRateNumerator{60};
    std::uint32_t refreshRateDenominator{1};
    VideoCodec codec{VideoCodec::Hevc};
    ColorSpaceInfo colorSpace{ColorSpaceInfo::sdrBt709Full444()};
    std::uint32_t bitrateKbps{0}; ///< 0 indicates CQP / lossless rate control
    std::uint8_t constQp{0};      ///< 0 for bit-exact lossless; 12-16 for visually lossless
    bool intraRefreshEnabled{true};
    std::uint8_t fecPercent{10};

    [[nodiscard]] constexpr double refreshRateHz() const noexcept {
        return refreshRateDenominator == 0 ? 0.0
                                           : static_cast<double>(refreshRateNumerator) /
                                                 static_cast<double>(refreshRateDenominator);
    }

    [[nodiscard]] constexpr bool operator==(const VideoProfile&) const noexcept = default;
};

enum class AudioCodec : std::uint8_t {
    RawPcm = 0, ///< 0 ms codec latency, bit-exact 24-bit/48 kHz PCM
    Opus = 1,   ///< 2.5-5 ms frames, up to 512 kbps CELT fullband
};

enum class AudioSampleFormat : std::uint8_t {
    Int16 = 0,
    Int24Packed,
    Float32,
};

[[nodiscard]] constexpr std::size_t audioBytesPerSample(AudioSampleFormat fmt) noexcept {
    switch (fmt) {
    case AudioSampleFormat::Int16:
        return 2U;
    case AudioSampleFormat::Int24Packed:
        return 3U;
    case AudioSampleFormat::Float32:
        return 4U;
    }
    return 4U;
}

[[nodiscard]] constexpr std::uint32_t audioSamplesPerFrame(std::uint32_t sampleRateHz,
                                                           std::uint32_t frameDurationUs) noexcept {
    if (sampleRateHz == 0U || frameDurationUs == 0U) {
        return 0U;
    }
    return static_cast<std::uint32_t>(
        (static_cast<std::uint64_t>(sampleRateHz) * static_cast<std::uint64_t>(frameDurationUs)) /
        1'000'000ULL);
}

/// Negotiated audio stream profile.
struct AudioProfile {
    AudioCodec codec{AudioCodec::RawPcm};
    std::uint32_t sampleRateHz{48000};
    std::uint8_t channels{2};
    AudioSampleFormat sampleFormat{AudioSampleFormat::Int24Packed};
    std::uint32_t frameDurationUs{2500}; ///< 2.5 ms default for ultra-low latency
    std::uint32_t bitrateKbps{0};        ///< 0 for RawPcm; 256-512 for Opus

    [[nodiscard]] constexpr bool operator==(const AudioProfile&) const noexcept = default;
};

/// User-configured quality fidelity floor and degradation rules.
struct QualityPolicy {
    QualityTier preferredTier{QualityTier::BitExactLossless};
    QualityTier minimumTier{QualityTier::VisuallyLossless};
    DegradationAction degradationAction{DegradationAction::HoldQualityAndWarn};
    bool requireNative1to1{true};
    bool allowTearingVrr{true};
    bool preferLosslessAudio{true};
    bool allowSoftwareFallback{false};

    [[nodiscard]] constexpr bool operator==(const QualityPolicy&) const noexcept = default;
};

} // namespace remoteplay::core
