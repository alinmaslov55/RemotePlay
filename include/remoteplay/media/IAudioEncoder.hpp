#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>

namespace remoteplay::media {

/// Capability & active-configuration telemetry exposed by an IAudioEncoder instance.
struct AudioEncoderCapabilities {
    core::AudioCodec codec{core::AudioCodec::RawPcm};
    std::uint32_t sampleRateHz{48000U};
    std::uint8_t channels{2U};
    core::AudioSampleFormat sampleFormat{core::AudioSampleFormat::Int24Packed};
    std::uint32_t frameDurationUs{2500U};
    std::uint32_t bitrateKbps{0U};
    std::uint32_t algorithmicDelaySamples{0U};
    std::uint32_t algorithmicDelayUs{0U};
    bool inBandFecEnabled{false};
    bool dtxEnabled{false};
};

using EncodedAudioCallback = core::FunctionRef<void(const core::EncodedAudioPacket&)>;

/// Platform-independent low-latency audio encoder interface (Lossless Raw PCM & Fullband Opus).
class IAudioEncoder {
public:
    virtual ~IAudioEncoder() = default;

    IAudioEncoder(const IAudioEncoder&) = delete;
    IAudioEncoder& operator=(const IAudioEncoder&) = delete;
    IAudioEncoder(IAudioEncoder&&) = delete;
    IAudioEncoder& operator=(IAudioEncoder&&) = delete;

    [[nodiscard]] virtual core::Status initialize(const core::AudioProfile& profile) = 0;

    [[nodiscard]] virtual AudioEncoderCapabilities capabilities() const noexcept = 0;

    [[nodiscard]] virtual core::Status encode(const core::AudioFrameView& input,
                                              EncodedAudioCallback onPacket) = 0;

    [[nodiscard]] virtual core::Status reconfigure(const core::AudioProfile& profile) = 0;

    virtual void setExpectedPacketLossPercent(std::uint32_t lossPct) noexcept = 0;
    virtual void reset() noexcept = 0;
    virtual void shutdown() noexcept = 0;

protected:
    IAudioEncoder() = default;
};

} // namespace remoteplay::media
