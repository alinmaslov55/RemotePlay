#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <optional>
#include <string>

namespace remoteplay::media {

/// Hardware encoder silicon vendor / backend family.
enum class EncoderVendor : std::uint8_t {
    Unknown = 0,
    NvidiaNvenc,
    AmdAmf,
    IntelQsv,
    SoftwareFallback,
};

/// Granular per-codec hardware capability flags probed from the GPU driver.
struct CodecCapabilities {
    bool supported{false};
    bool supports444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    bool supportsDirectBgraInput{false};
    bool supportsReferenceInvalidation{false};
    bool supportsIntraRefresh{false};
    std::uint32_t maxWidth{0};
    std::uint32_t maxHeight{0};
    std::uint32_t maxFps{0};

    [[nodiscard]] constexpr bool operator==(const CodecCapabilities&) const noexcept = default;
};

/// Aggregate + per-codec encoder capabilities for a GPU adapter or encoder instance.
struct EncoderCapabilities {
    bool supportsH264{false};
    bool supportsHevc{false};
    bool supportsAv1{false};
    bool supports444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    bool supportsDirectBgraInput{false};
    bool supportsReferenceInvalidation{false};
    std::uint32_t maxWidth{3840};
    std::uint32_t maxHeight{2160};
    std::uint32_t maxFps{60};

    CodecCapabilities h264{};
    CodecCapabilities hevc{};
    CodecCapabilities av1{};

    [[nodiscard]] constexpr const CodecCapabilities&
    forCodec(core::VideoCodec codec) const noexcept {
        switch (codec) {
        case core::VideoCodec::H264:
            return h264;
        case core::VideoCodec::Hevc:
            return hevc;
        case core::VideoCodec::Av1:
            return av1;
        }
        return hevc;
    }

    /// Recomputes top-level summary flags from per-codec capability structs.
    constexpr void syncAggregatesFromCodecs() noexcept {
        supportsH264 = h264.supported;
        supportsHevc = hevc.supported;
        supportsAv1 = av1.supported;
        supports444 = h264.supports444 || hevc.supports444 || av1.supports444;
        supports10Bit = h264.supports10Bit || hevc.supports10Bit || av1.supports10Bit;
        supportsBitExactLossless = h264.supportsBitExactLossless || hevc.supportsBitExactLossless ||
                                   av1.supportsBitExactLossless;
        supportsDirectBgraInput = h264.supportsDirectBgraInput || hevc.supportsDirectBgraInput ||
                                  av1.supportsDirectBgraInput;
        supportsReferenceInvalidation = h264.supportsReferenceInvalidation ||
                                        hevc.supportsReferenceInvalidation ||
                                        av1.supportsReferenceInvalidation;

        auto max3 = [](std::uint32_t a, std::uint32_t b, std::uint32_t c) noexcept {
            const auto ab = a > b ? a : b;
            return ab > c ? ab : c;
        };
        const auto mw = max3(h264.maxWidth, hevc.maxWidth, av1.maxWidth);
        const auto mh = max3(h264.maxHeight, hevc.maxHeight, av1.maxHeight);
        const auto mf = max3(h264.maxFps, hevc.maxFps, av1.maxFps);
        if (mw > 0U) {
            maxWidth = mw;
        }
        if (mh > 0U) {
            maxHeight = mh;
        }
        if (mf > 0U) {
            maxFps = mf;
        }
    }
};

/// Probed hardware encoder profile bound to a specific physical GPU adapter.
struct AdapterEncoderProfile {
    std::uint32_t adapterIndex{0};
    std::string adapterName{};
    std::uint32_t vendorId{0};
    std::uint32_t deviceId{0};
    std::int32_t adapterLuidHigh{0};
    std::uint32_t adapterLuidLow{0};
    EncoderVendor vendor{EncoderVendor::Unknown};
    EncoderCapabilities capabilities{};
    bool isHardwareAccelerated{false};
};

struct EncodeHints {
    bool forceIdr{false};
    bool startIntraRefresh{false};
    std::uint32_t intraRefreshFrames{0U}; ///< 0 = encoder default wave length
    std::optional<std::uint64_t> invalidateFrameIndex{};
};

using EncodedPacketCallback = core::FunctionRef<void(const core::EncodedVideoPacket&)>;

/// Platform-independent zero-copy hardware video encoder interface (NVENC / AMF / QSV / VA-API).
class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    IVideoEncoder(const IVideoEncoder&) = delete;
    IVideoEncoder& operator=(const IVideoEncoder&) = delete;
    IVideoEncoder(IVideoEncoder&&) = delete;
    IVideoEncoder& operator=(IVideoEncoder&&) = delete;

    [[nodiscard]] virtual core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                                                  const core::VideoProfile& profile) = 0;

    [[nodiscard]] virtual EncoderCapabilities capabilities() const noexcept = 0;

    [[nodiscard]] virtual core::Status encode(const core::GpuVideoFrame& frame,
                                              const EncodeHints& hints,
                                              EncodedPacketCallback onPacket) = 0;

    [[nodiscard]] virtual core::Status reconfigure(const core::VideoProfile& profile) = 0;
    virtual void requestIdr() noexcept = 0;
    virtual void invalidateReferenceFrame(std::uint64_t frameIndex) noexcept = 0;
    virtual void shutdown() noexcept = 0;

protected:
    IVideoEncoder() = default;
};

} // namespace remoteplay::media
