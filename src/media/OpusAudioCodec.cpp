#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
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
#include <opus/opus.h>
#include <span>
#include <string>
#include <vector>

namespace remoteplay::media {

namespace {

constexpr std::uint32_t kMinFullbandBitrateKbps = 256U;
constexpr std::uint32_t kMaxFullbandBitrateKbps = 512U;
constexpr std::size_t kMaxOpusPacketBytes = 4096U;
constexpr std::uint32_t kMaxOpusFrameSamples = 2880U; // 60 ms @ 48 kHz

[[nodiscard]] bool isValidOpusFrameSamples(std::uint32_t sampleRateHz,
                                           std::uint32_t sampleFrames) noexcept {
    if (sampleRateHz != 48000U) {
        return false;
    }
    return sampleFrames == 120U || sampleFrames == 240U || sampleFrames == 480U ||
           sampleFrames == 960U || sampleFrames == 1920U || sampleFrames == 2880U;
}

class OpusAudioEncoder final : public IAudioEncoder {
public:
    OpusAudioEncoder() = default;
    ~OpusAudioEncoder() override {
        shutdown();
    }

    core::Status initialize(const core::AudioProfile& profile) override {
        if (profile.codec != core::AudioCodec::Opus) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "OpusAudioEncoder requires AudioCodec::Opus");
        }
        if (profile.sampleRateHz != 48000U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Fullband Opus requires 48000 Hz sample rate");
        }
        if (profile.channels != 1U && profile.channels != 2U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "OpusAudioEncoder supports mono or stereo channels");
        }

        const std::uint32_t requestedSamples =
            core::audioSamplesPerFrame(profile.sampleRateHz, profile.frameDurationUs);
        if (!isValidOpusFrameSamples(profile.sampleRateHz, requestedSamples)) {
            return core::makeError(
                core::ErrorCode::InvalidArgument,
                "Opus frameDurationUs must map to 2.5, 5, 10, 20, 40, or 60 ms at 48 kHz");
        }

        core::AudioProfile normalized = profile;
        normalized.bitrateKbps =
            (profile.bitrateKbps == 0U)
                ? kMaxFullbandBitrateKbps
                : std::clamp(profile.bitrateKbps, kMinFullbandBitrateKbps, kMaxFullbandBitrateKbps);

        shutdown();

        int opusErr = OPUS_OK;
        OpusEncoder* rawEnc = ::opus_encoder_create(
            static_cast<opus_int32>(normalized.sampleRateHz), static_cast<int>(normalized.channels),
            OPUS_APPLICATION_AUDIO, &opusErr);
        if (rawEnc == nullptr || opusErr != OPUS_OK) {
            return core::makeError(core::ErrorCode::AudioError,
                                   std::string("opus_encoder_create failed: ") +
                                       ::opus_strerror(opusErr));
        }
        enc_ = rawEnc;
        activeProfile_ = normalized;

        if (auto ctlSt = applyOpusCtls(); !ctlSt.has_value()) {
            shutdown();
            return ctlSt;
        }

        packetBuffer_.resize(kMaxOpusPacketBytes);
        floatScratch_.resize(static_cast<std::size_t>(kMaxOpusFrameSamples) *
                             static_cast<std::size_t>(activeProfile_.channels));
        nextFrameIndex_ = 0U;
        initialized_ = true;
        return {};
    }

    AudioEncoderCapabilities capabilities() const noexcept override {
        AudioEncoderCapabilities caps{};
        caps.codec = core::AudioCodec::Opus;
        caps.sampleRateHz = activeProfile_.sampleRateHz;
        caps.channels = activeProfile_.channels;
        caps.sampleFormat = activeProfile_.sampleFormat;
        caps.frameDurationUs = activeProfile_.frameDurationUs;
        caps.bitrateKbps = activeProfile_.bitrateKbps;
        caps.algorithmicDelaySamples = lookaheadSamples_;
        caps.algorithmicDelayUs =
            (activeProfile_.sampleRateHz > 0U)
                ? static_cast<std::uint32_t>(
                      (static_cast<std::uint64_t>(lookaheadSamples_) * 1'000'000ULL) /
                      static_cast<std::uint64_t>(activeProfile_.sampleRateHz))
                : 0U;
        caps.inBandFecEnabled = inBandFecEnabled_;
        caps.dtxEnabled = dtxEnabled_;
        return caps;
    }

    core::Status encode(const core::AudioFrameView& input, EncodedAudioCallback onPacket) override {
        if (!initialized_ || enc_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "OpusAudioEncoder is not initialized");
        }
        if (input.samples.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Input audio frame samples must not be empty");
        }
        if (input.format.sampleRateHz != activeProfile_.sampleRateHz) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "OpusAudioEncoder sample rate mismatch (resampling disabled)");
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

        if (!isValidOpusFrameSamples(activeProfile_.sampleRateHz, sampleFrames)) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Input frame sample count is invalid for 48 kHz Opus");
        }

        opus_int32 encodedBytes = -1;
        if (input.format.sampleFormat == core::AudioSampleFormat::Float32 &&
            input.format.channels == activeProfile_.channels) {
            const auto* floatPtr = reinterpret_cast<const float*>(input.samples.data());
            encodedBytes =
                ::opus_encode_float(enc_, floatPtr, static_cast<int>(sampleFrames),
                                    reinterpret_cast<unsigned char*>(packetBuffer_.data()),
                                    static_cast<opus_int32>(packetBuffer_.size()));
        } else if (input.format.sampleFormat == core::AudioSampleFormat::Int16 &&
                   input.format.channels == activeProfile_.channels) {
            const auto* int16Ptr = reinterpret_cast<const opus_int16*>(input.samples.data());
            encodedBytes = ::opus_encode(enc_, int16Ptr, static_cast<int>(sampleFrames),
                                         reinterpret_cast<unsigned char*>(packetBuffer_.data()),
                                         static_cast<opus_int32>(packetBuffer_.size()));
        } else {
            core::AudioProfile floatProfile = activeProfile_;
            floatProfile.sampleFormat = core::AudioSampleFormat::Float32;
            const auto floatBytesSpan = std::as_writable_bytes(std::span<float>(floatScratch_));
            const auto convRes = convertAudioSamples(input, floatProfile, floatBytesSpan);
            if (!convRes.has_value()) {
                return std::unexpected(convRes.error());
            }
            encodedBytes =
                ::opus_encode_float(enc_, floatScratch_.data(), static_cast<int>(sampleFrames),
                                    reinterpret_cast<unsigned char*>(packetBuffer_.data()),
                                    static_cast<opus_int32>(packetBuffer_.size()));
        }

        if (encodedBytes < 0) {
            return core::makeError(core::ErrorCode::AudioError,
                                   std::string("opus_encode failed: ") +
                                       ::opus_strerror(encodedBytes));
        }

        core::EncodedAudioPacket pkt{};
        pkt.payload = std::span<const std::byte>(packetBuffer_.data(),
                                                 static_cast<std::size_t>(encodedBytes));
        pkt.format = activeProfile_;
        pkt.sampleFrames = sampleFrames;
        pkt.frameIndex = nextFrameIndex_++;
        pkt.captureTimestampUs = input.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.hasFecData = inBandFecEnabled_;
        onPacket(pkt);
        return {};
    }

    core::Status reconfigure(const core::AudioProfile& profile) override {
        if (initialized_ && enc_ != nullptr && profile.codec == core::AudioCodec::Opus &&
            profile.sampleRateHz == activeProfile_.sampleRateHz &&
            profile.channels == activeProfile_.channels) {
            const std::uint32_t requestedSamples =
                core::audioSamplesPerFrame(profile.sampleRateHz, profile.frameDurationUs);
            if (!isValidOpusFrameSamples(profile.sampleRateHz, requestedSamples)) {
                return core::makeError(core::ErrorCode::InvalidArgument,
                                       "Invalid Opus frameDurationUs during reconfigure");
            }
            activeProfile_ = profile;
            activeProfile_.bitrateKbps =
                (profile.bitrateKbps == 0U)
                    ? kMaxFullbandBitrateKbps
                    : std::clamp(profile.bitrateKbps, kMinFullbandBitrateKbps,
                                 kMaxFullbandBitrateKbps);
            return applyOpusCtls();
        }
        return initialize(profile);
    }

    void setExpectedPacketLossPercent(std::uint32_t lossPct) noexcept override {
        expectedLossPct_ = std::min<std::uint32_t>(lossPct, 100U);
        if (enc_ != nullptr) {
            (void)::opus_encoder_ctl(
                enc_, OPUS_SET_PACKET_LOSS_PERC(static_cast<opus_int32>(expectedLossPct_)));
        }
    }

    void reset() noexcept override {
        nextFrameIndex_ = 0U;
        if (enc_ != nullptr) {
            (void)::opus_encoder_ctl(enc_, OPUS_RESET_STATE);
        }
    }

    void shutdown() noexcept override {
        initialized_ = false;
        if (enc_ != nullptr) {
            ::opus_encoder_destroy(enc_);
            enc_ = nullptr;
        }
        packetBuffer_.clear();
        packetBuffer_.shrink_to_fit();
        floatScratch_.clear();
        floatScratch_.shrink_to_fit();
    }

private:
    core::Status applyOpusCtls() noexcept {
        const opus_int32 bps = static_cast<opus_int32>(activeProfile_.bitrateKbps * 1000U);
        if (::opus_encoder_ctl(enc_, OPUS_SET_BITRATE(bps)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_FULLBAND)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_SIGNAL(OPUS_SIGNAL_MUSIC)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_VBR(1)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_VBR_CONSTRAINT(0)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_DTX(0)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_INBAND_FEC(1)) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_PACKET_LOSS_PERC(
                                         static_cast<opus_int32>(expectedLossPct_))) != OPUS_OK ||
            ::opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(8)) != OPUS_OK) {
            return core::makeError(core::ErrorCode::AudioError,
                                   "Failed to configure fullband Opus encoder parameters");
        }

        opus_int32 lookahead = 0;
        if (::opus_encoder_ctl(enc_, OPUS_GET_LOOKAHEAD(&lookahead)) == OPUS_OK && lookahead > 0) {
            lookaheadSamples_ = static_cast<std::uint32_t>(lookahead);
        } else {
            lookaheadSamples_ = 0U;
        }

        opus_int32 fecVal = 0;
        opus_int32 dtxVal = 0;
        (void)::opus_encoder_ctl(enc_, OPUS_GET_INBAND_FEC(&fecVal));
        (void)::opus_encoder_ctl(enc_, OPUS_GET_DTX(&dtxVal));
        inBandFecEnabled_ = (fecVal == 1);
        dtxEnabled_ = (dtxVal == 1);
        return {};
    }

    OpusEncoder* enc_{nullptr};
    bool initialized_{false};
    core::AudioProfile activeProfile_{};
    std::uint32_t expectedLossPct_{5U};
    std::uint32_t lookaheadSamples_{0U};
    bool inBandFecEnabled_{true};
    bool dtxEnabled_{false};
    std::uint64_t nextFrameIndex_{0U};
    std::vector<std::byte> packetBuffer_{};
    std::vector<float> floatScratch_{};
};

class OpusAudioDecoder final : public IAudioDecoder {
public:
    OpusAudioDecoder() = default;
    ~OpusAudioDecoder() override {
        shutdown();
    }

    core::Status
    initialize(const core::AudioProfile& streamProfile,
               std::optional<core::AudioSampleFormat> outputFormatOverride = {}) override {
        if (streamProfile.sampleRateHz != 48000U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Fullband Opus decoder requires 48000 Hz sample rate");
        }
        if (streamProfile.channels != 1U && streamProfile.channels != 2U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "OpusAudioDecoder supports mono or stereo channels");
        }

        shutdown();

        int opusErr = OPUS_OK;
        OpusDecoder* rawDec =
            ::opus_decoder_create(static_cast<opus_int32>(streamProfile.sampleRateHz),
                                  static_cast<int>(streamProfile.channels), &opusErr);
        if (rawDec == nullptr || opusErr != OPUS_OK) {
            return core::makeError(core::ErrorCode::AudioError,
                                   std::string("opus_decoder_create failed: ") +
                                       ::opus_strerror(opusErr));
        }

        dec_ = rawDec;
        streamProfile_ = streamProfile;
        streamProfile_.codec = core::AudioCodec::Opus;

        outputProfile_ = streamProfile_;
        outputProfile_.codec = core::AudioCodec::RawPcm;
        outputProfile_.bitrateKbps = 0U;
        if (outputFormatOverride.has_value()) {
            outputProfile_.sampleFormat = *outputFormatOverride;
        }

        floatScratch_.resize(static_cast<std::size_t>(kMaxOpusFrameSamples) *
                             static_cast<std::size_t>(outputProfile_.channels));
        outScratch_.resize(static_cast<std::size_t>(kMaxOpusFrameSamples) *
                           static_cast<std::size_t>(outputProfile_.channels) * sizeof(float));
        initialized_ = true;
        return {};
    }

    AudioDecoderCapabilities capabilities() const noexcept override {
        AudioDecoderCapabilities caps{};
        caps.codec = core::AudioCodec::Opus;
        caps.sampleRateHz = outputProfile_.sampleRateHz;
        caps.channels = outputProfile_.channels;
        caps.outputFormat = outputProfile_.sampleFormat;
        caps.algorithmicDelaySamples = 0U;
        caps.supportsInBandFec = true;
        caps.supportsPlc = true;
        return caps;
    }

    core::Status decode(const core::EncodedAudioPacket& packet,
                        DecodedAudioCallback onDecodedFrame) override {
        if (!initialized_ || dec_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "OpusAudioDecoder is not initialized");
        }
        if (packet.payload.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Opus packet payload must not be empty");
        }
        if (packet.format.sampleRateHz != 0U &&
            packet.format.sampleRateHz != outputProfile_.sampleRateHz) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "OpusAudioDecoder sample rate mismatch (resampling disabled)");
        }

        std::uint32_t expectedFrames = packet.sampleFrames;
        if (expectedFrames == 0U) {
            expectedFrames = core::audioSamplesPerFrame(outputProfile_.sampleRateHz,
                                                        outputProfile_.frameDurationUs);
        }
        if (expectedFrames == 0U || expectedFrames > kMaxOpusFrameSamples) {
            expectedFrames = kMaxOpusFrameSamples;
        }

        return decodeInternal(packet.payload, expectedFrames, false, packet.captureTimestampUs,
                              onDecodedFrame);
    }

    core::Status decodeConcealment(std::span<const std::byte> nextPacketForFecOrEmpty,
                                   std::uint32_t expectedSampleFrames,
                                   std::int64_t captureTimestampUs,
                                   DecodedAudioCallback onDecodedFrame) override {
        if (!initialized_ || dec_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "OpusAudioDecoder is not initialized");
        }
        std::uint32_t frames = expectedSampleFrames;
        if (frames == 0U) {
            frames = core::audioSamplesPerFrame(outputProfile_.sampleRateHz,
                                                outputProfile_.frameDurationUs);
        }
        if (frames == 0U || frames > kMaxOpusFrameSamples) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Concealment expectedSampleFrames out of range");
        }
        const bool useFec = !nextPacketForFecOrEmpty.empty();
        return decodeInternal(nextPacketForFecOrEmpty, frames, useFec, captureTimestampUs,
                              onDecodedFrame);
    }

    void reset() noexcept override {
        if (dec_ != nullptr) {
            (void)::opus_decoder_ctl(dec_, OPUS_RESET_STATE);
        }
    }

    void shutdown() noexcept override {
        initialized_ = false;
        if (dec_ != nullptr) {
            ::opus_decoder_destroy(dec_);
            dec_ = nullptr;
        }
        floatScratch_.clear();
        floatScratch_.shrink_to_fit();
        outScratch_.clear();
        outScratch_.shrink_to_fit();
    }

private:
    core::Status decodeInternal(std::span<const std::byte> payload, std::uint32_t maxFrames,
                                bool decodeFec, std::int64_t captureTimestampUs,
                                DecodedAudioCallback onDecodedFrame) {
        const unsigned char* pktPtr =
            payload.empty() ? nullptr : reinterpret_cast<const unsigned char*>(payload.data());
        const opus_int32 pktLen = static_cast<opus_int32>(payload.size());
        const int fecFlag = decodeFec ? 1 : 0;

        if (outputProfile_.sampleFormat == core::AudioSampleFormat::Float32) {
            const int decoded = ::opus_decode_float(dec_, pktPtr, pktLen, floatScratch_.data(),
                                                    static_cast<int>(maxFrames), fecFlag);
            if (decoded < 0) {
                return core::makeError(core::ErrorCode::AudioError,
                                       std::string("opus_decode_float failed: ") +
                                           ::opus_strerror(decoded));
            }
            const auto decodedFrames = static_cast<std::uint32_t>(decoded);
            const std::size_t bytes = audioFrameByteSize(outputProfile_, decodedFrames);
            core::AudioFrameView outView{};
            outView.samples = std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(floatScratch_.data()), bytes);
            outView.format = outputProfile_;
            outView.sampleFrames = decodedFrames;
            outView.captureTimestampUs = captureTimestampUs;
            onDecodedFrame(outView);
            return {};
        }

        if (outputProfile_.sampleFormat == core::AudioSampleFormat::Int16) {
            auto* outInt16 = reinterpret_cast<opus_int16*>(outScratch_.data());
            const int decoded =
                ::opus_decode(dec_, pktPtr, pktLen, outInt16, static_cast<int>(maxFrames), fecFlag);
            if (decoded < 0) {
                return core::makeError(core::ErrorCode::AudioError,
                                       std::string("opus_decode failed: ") +
                                           ::opus_strerror(decoded));
            }
            const auto decodedFrames = static_cast<std::uint32_t>(decoded);
            const std::size_t bytes = audioFrameByteSize(outputProfile_, decodedFrames);
            core::AudioFrameView outView{};
            outView.samples = std::span<const std::byte>(outScratch_.data(), bytes);
            outView.format = outputProfile_;
            outView.sampleFrames = decodedFrames;
            outView.captureTimestampUs = captureTimestampUs;
            onDecodedFrame(outView);
            return {};
        }

        // Int24Packed output via floatScratch_ -> dither-free power-of-two conversion
        const int decoded = ::opus_decode_float(dec_, pktPtr, pktLen, floatScratch_.data(),
                                                static_cast<int>(maxFrames), fecFlag);
        if (decoded < 0) {
            return core::makeError(core::ErrorCode::AudioError,
                                   std::string("opus_decode_float failed: ") +
                                       ::opus_strerror(decoded));
        }
        const auto decodedFrames = static_cast<std::uint32_t>(decoded);
        core::AudioProfile floatProfile = outputProfile_;
        floatProfile.sampleFormat = core::AudioSampleFormat::Float32;

        core::AudioFrameView floatView{};
        floatView.samples =
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(floatScratch_.data()),
                                       audioFrameByteSize(floatProfile, decodedFrames));
        floatView.format = floatProfile;
        floatView.sampleFrames = decodedFrames;
        floatView.captureTimestampUs = captureTimestampUs;

        const auto convRes = convertAudioSamples(floatView, outputProfile_, outScratch_);
        if (!convRes.has_value()) {
            return std::unexpected(convRes.error());
        }
        core::AudioFrameView outView{};
        outView.samples = std::span<const std::byte>(outScratch_.data(), *convRes);
        outView.format = outputProfile_;
        outView.sampleFrames = decodedFrames;
        outView.captureTimestampUs = captureTimestampUs;
        onDecodedFrame(outView);
        return {};
    }

    OpusDecoder* dec_{nullptr};
    bool initialized_{false};
    core::AudioProfile streamProfile_{};
    core::AudioProfile outputProfile_{};
    std::vector<float> floatScratch_{};
    std::vector<std::byte> outScratch_{};
};

} // namespace

std::unique_ptr<IAudioEncoder> createOpusAudioEncoder() {
    return std::make_unique<OpusAudioEncoder>();
}

std::unique_ptr<IAudioDecoder> createOpusAudioDecoder() {
    return std::make_unique<OpusAudioDecoder>();
}

} // namespace remoteplay::media
