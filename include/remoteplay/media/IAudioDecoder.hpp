#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace remoteplay::media {

/// Capability & active-configuration telemetry exposed by an IAudioDecoder instance.
struct AudioDecoderCapabilities {
    core::AudioCodec codec{core::AudioCodec::RawPcm};
    std::uint32_t sampleRateHz{48000U};
    std::uint8_t channels{2U};
    core::AudioSampleFormat outputFormat{core::AudioSampleFormat::Float32};
    std::uint32_t algorithmicDelaySamples{0U};
    bool supportsInBandFec{false};
    bool supportsPlc{false};
};

using DecodedAudioCallback = core::FunctionRef<void(const core::AudioFrameView&)>;

/// Platform-independent low-latency audio decoder interface (Lossless Raw PCM & Fullband Opus).
class IAudioDecoder {
public:
    virtual ~IAudioDecoder() = default;

    IAudioDecoder(const IAudioDecoder&) = delete;
    IAudioDecoder& operator=(const IAudioDecoder&) = delete;
    IAudioDecoder(IAudioDecoder&&) = delete;
    IAudioDecoder& operator=(IAudioDecoder&&) = delete;

    [[nodiscard]] virtual core::Status
    initialize(const core::AudioProfile& streamProfile,
               std::optional<core::AudioSampleFormat> outputFormatOverride = {}) = 0;

    [[nodiscard]] virtual AudioDecoderCapabilities capabilities() const noexcept = 0;

    [[nodiscard]] virtual core::Status decode(const core::EncodedAudioPacket& packet,
                                              DecodedAudioCallback onDecodedFrame) = 0;

    /// Recovers a missing audio slice using Opus in-band FEC (`nextPacketForFecOrEmpty` is the
    /// subsequent packet) or Packet Loss Concealment (empty span -> smooth PLC / silence).
    [[nodiscard]] virtual core::Status
    decodeConcealment(std::span<const std::byte> nextPacketForFecOrEmpty,
                      std::uint32_t expectedSampleFrames, std::int64_t captureTimestampUs,
                      DecodedAudioCallback onDecodedFrame) = 0;

    virtual void reset() noexcept = 0;
    virtual void shutdown() noexcept = 0;

protected:
    IAudioDecoder() = default;
};

} // namespace remoteplay::media
