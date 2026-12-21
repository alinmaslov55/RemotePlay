#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/AudioCodecFactory.hpp"
#include "remoteplay/media/AudioSampleConverter.hpp"
#include "remoteplay/media/IAudioDecoder.hpp"
#include "remoteplay/media/IAudioEncoder.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace remoteplay::media {

namespace {

constexpr std::uint32_t kMaxScratchSampleFrames = 2880U;
constexpr std::uint8_t kMaxAudioChannels = 8U;

[[nodiscard]] bool isValidPcmProfile(const core::AudioProfile& p) noexcept {
    return (p.sampleRateHz == 48000U || p.sampleRateHz == 44100U || p.sampleRateHz == 96000U) &&
           p.channels >= 1U && p.channels <= kMaxAudioChannels && p.frameDurationUs >= 1000U &&
           p.frameDurationUs <= 60000U;
}

class RawPcmAudioEncoder final : public IAudioEncoder {
public:
    core::Status initialize(const core::AudioProfile& profile) override {
        if (profile.codec != core::AudioCodec::RawPcm) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "RawPcmAudioEncoder requires AudioCodec::RawPcm");
        }
        if (!isValidPcmProfile(profile)) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Unsupported PCM AudioProfile parameters");
        }
        profile_ = profile;
        profile_.bitrateKbps = 0U;
        nextFrameIndex_ = 0U;

        const std::size_t maxBytes = static_cast<std::size_t>(kMaxScratchSampleFrames) *
                                     static_cast<std::size_t>(profile_.channels) *
                                     core::audioBytesPerSample(profile_.sampleFormat);
        scratchBuffer_.resize(maxBytes);
        initialized_ = true;
        return {};
    }

    AudioEncoderCapabilities capabilities() const noexcept override {
        AudioEncoderCapabilities caps{};
        caps.codec = core::AudioCodec::RawPcm;
        caps.sampleRateHz = profile_.sampleRateHz;
        caps.channels = profile_.channels;
        caps.sampleFormat = profile_.sampleFormat;
        caps.frameDurationUs = profile_.frameDurationUs;
        caps.bitrateKbps = 0U;
        caps.algorithmicDelaySamples = 0U;
        caps.algorithmicDelayUs = 0U;
        caps.inBandFecEnabled = false;
        caps.dtxEnabled = false;
        return caps;
    }

    core::Status encode(const core::AudioFrameView& input, EncodedAudioCallback onPacket) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "RawPcmAudioEncoder is not initialized");
        }
        if (input.samples.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Input audio frame samples must not be empty");
        }
        if (input.format.sampleRateHz != profile_.sampleRateHz) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "RawPcmAudioEncoder sample rate mismatch (resampling disabled)");
        }

        const std::size_t srcBps = core::audioBytesPerSample(input.format.sampleFormat);
        const std::size_t srcAlign = static_cast<std::size_t>(input.format.channels) * srcBps;
        if (srcAlign == 0U || (input.samples.size() % srcAlign) != 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Input audio byte size is not aligned to whole frames");
        }

        const std::uint32_t sampleFrames =
            (input.sampleFrames > 0U &&
             static_cast<std::size_t>(input.sampleFrames) * srcAlign <= input.samples.size())
                ? input.sampleFrames
                : static_cast<std::uint32_t>(input.samples.size() / srcAlign);

        core::EncodedAudioPacket pkt{};
        pkt.format = profile_;
        pkt.sampleFrames = sampleFrames;
        pkt.frameIndex = nextFrameIndex_++;
        pkt.captureTimestampUs = input.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = input.captureTimestampUs;
        pkt.hasFecData = false;

        // Zero-copy pass-through when sample format & channels match configured wire PCM format.
        if (input.format.sampleFormat == profile_.sampleFormat &&
            input.format.channels == profile_.channels) {
            const std::size_t exactBytes =
                (input.samples.size() == static_cast<std::size_t>(sampleFrames) * srcAlign)
                    ? input.samples.size()
                    : static_cast<std::size_t>(sampleFrames) * srcAlign;
            pkt.payload = input.samples.subspan(0U, exactBytes);
            onPacket(pkt);
            return {};
        }

        // Pre-allocated dither-free conversion path.
        const auto convRes = convertAudioSamples(input, profile_, scratchBuffer_);
        if (!convRes.has_value()) {
            return std::unexpected(convRes.error());
        }
        pkt.payload = std::span<const std::byte>(scratchBuffer_.data(), *convRes);
        onPacket(pkt);
        return {};
    }

    core::Status reconfigure(const core::AudioProfile& profile) override {
        return initialize(profile);
    }

    void setExpectedPacketLossPercent(std::uint32_t) noexcept override {}

    void reset() noexcept override {
        nextFrameIndex_ = 0U;
    }

    void shutdown() noexcept override {
        initialized_ = false;
        scratchBuffer_.clear();
        scratchBuffer_.shrink_to_fit();
    }

private:
    bool initialized_{false};
    core::AudioProfile profile_{};
    std::uint64_t nextFrameIndex_{0U};
    std::vector<std::byte> scratchBuffer_{};
};

class RawPcmAudioDecoder final : public IAudioDecoder {
public:
    core::Status
    initialize(const core::AudioProfile& streamProfile,
               std::optional<core::AudioSampleFormat> outputFormatOverride = {}) override {
        if (!isValidPcmProfile(streamProfile)) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Unsupported PCM stream AudioProfile");
        }
        streamProfile_ = streamProfile;
        streamProfile_.codec = core::AudioCodec::RawPcm;

        outputProfile_ = streamProfile_;
        if (outputFormatOverride.has_value()) {
            outputProfile_.sampleFormat = *outputFormatOverride;
        }

        const std::size_t maxBytes = static_cast<std::size_t>(kMaxScratchSampleFrames) *
                                     static_cast<std::size_t>(outputProfile_.channels) *
                                     core::audioBytesPerSample(outputProfile_.sampleFormat);
        scratchBuffer_.resize(maxBytes);
        silenceBuffer_.assign(maxBytes, std::byte{0});
        initialized_ = true;
        return {};
    }

    AudioDecoderCapabilities capabilities() const noexcept override {
        AudioDecoderCapabilities caps{};
        caps.codec = core::AudioCodec::RawPcm;
        caps.sampleRateHz = outputProfile_.sampleRateHz;
        caps.channels = outputProfile_.channels;
        caps.outputFormat = outputProfile_.sampleFormat;
        caps.algorithmicDelaySamples = 0U;
        caps.supportsInBandFec = false;
        caps.supportsPlc = true;
        return caps;
    }

    core::Status decode(const core::EncodedAudioPacket& packet,
                        DecodedAudioCallback onDecodedFrame) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "RawPcmAudioDecoder is not initialized");
        }
        if (packet.payload.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Encoded RawPcm audio payload must not be empty");
        }

        core::AudioProfile srcFmt = packet.format;
        if (srcFmt.sampleRateHz == 0U) {
            srcFmt.sampleRateHz = streamProfile_.sampleRateHz;
        }
        if (srcFmt.channels == 0U) {
            srcFmt.channels = streamProfile_.channels;
        }
        if (srcFmt.sampleRateHz != outputProfile_.sampleRateHz) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "RawPcmAudioDecoder sample rate mismatch (resampling disabled)");
        }

        const std::size_t srcAlign = static_cast<std::size_t>(srcFmt.channels) *
                                     core::audioBytesPerSample(srcFmt.sampleFormat);
        if (srcAlign == 0U || (packet.payload.size() % srcAlign) != 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Encoded RawPcm payload not aligned to sample frame size");
        }

        const std::uint32_t sampleFrames =
            (packet.sampleFrames > 0U &&
             static_cast<std::size_t>(packet.sampleFrames) * srcAlign <= packet.payload.size())
                ? packet.sampleFrames
                : static_cast<std::uint32_t>(packet.payload.size() / srcAlign);

        core::AudioFrameView srcView{};
        srcView.samples = packet.payload;
        srcView.format = srcFmt;
        srcView.sampleFrames = sampleFrames;
        srcView.captureTimestampUs = packet.captureTimestampUs;

        if (srcFmt.sampleFormat == outputProfile_.sampleFormat &&
            srcFmt.channels == outputProfile_.channels) {
            srcView.format = outputProfile_;
            onDecodedFrame(srcView);
            return {};
        }

        const auto convRes = convertAudioSamples(srcView, outputProfile_, scratchBuffer_);
        if (!convRes.has_value()) {
            return std::unexpected(convRes.error());
        }
        core::AudioFrameView outView{};
        outView.samples = std::span<const std::byte>(scratchBuffer_.data(), *convRes);
        outView.format = outputProfile_;
        outView.sampleFrames = sampleFrames;
        outView.captureTimestampUs = packet.captureTimestampUs;
        onDecodedFrame(outView);
        return {};
    }

    core::Status decodeConcealment(std::span<const std::byte>, std::uint32_t expectedSampleFrames,
                                   std::int64_t captureTimestampUs,
                                   DecodedAudioCallback onDecodedFrame) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "RawPcmAudioDecoder is not initialized");
        }
        const std::uint32_t frames =
            (expectedSampleFrames > 0U)
                ? expectedSampleFrames
                : core::audioSamplesPerFrame(outputProfile_.sampleRateHz,
                                             outputProfile_.frameDurationUs);
        const std::size_t bytes = audioFrameByteSize(outputProfile_, frames);
        if (bytes > silenceBuffer_.size()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Concealment sample count exceeds pre-allocated capacity");
        }
        core::AudioFrameView view{};
        view.samples = std::span<const std::byte>(silenceBuffer_.data(), bytes);
        view.format = outputProfile_;
        view.sampleFrames = frames;
        view.captureTimestampUs = captureTimestampUs;
        onDecodedFrame(view);
        return {};
    }

    void reset() noexcept override {}

    void shutdown() noexcept override {
        initialized_ = false;
        scratchBuffer_.clear();
        scratchBuffer_.shrink_to_fit();
        silenceBuffer_.clear();
        silenceBuffer_.shrink_to_fit();
    }

private:
    bool initialized_{false};
    core::AudioProfile streamProfile_{};
    core::AudioProfile outputProfile_{};
    std::vector<std::byte> scratchBuffer_{};
    std::vector<std::byte> silenceBuffer_{};
};

} // namespace

std::unique_ptr<IAudioEncoder> createRawPcmAudioEncoder() {
    return std::make_unique<RawPcmAudioEncoder>();
}

std::unique_ptr<IAudioDecoder> createRawPcmAudioDecoder() {
    return std::make_unique<RawPcmAudioDecoder>();
}

} // namespace remoteplay::media
