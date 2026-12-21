#include "remoteplay/media/AudioSampleConverter.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace remoteplay::media {

namespace {

[[nodiscard]] inline std::int32_t readInt24Le(const std::byte* p) noexcept {
    const auto b0 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[0]));
    const auto b1 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[1]));
    const auto b2 = static_cast<std::uint32_t>(static_cast<std::uint8_t>(p[2]));
    std::uint32_t u = b0 | (b1 << 8U) | (b2 << 16U);
    if ((b2 & 0x80U) != 0U) {
        u |= 0xFF000000U;
    }
    return static_cast<std::int32_t>(u);
}

inline void writeInt24Le(std::byte* dst, std::int32_t s24) noexcept {
    const std::int32_t clamped = std::clamp<std::int32_t>(s24, -8388608, 8388607);
    const auto u = static_cast<std::uint32_t>(clamped);
    dst[0] = static_cast<std::byte>(u & 0xFFU);
    dst[1] = static_cast<std::byte>((u >> 8U) & 0xFFU);
    dst[2] = static_cast<std::byte>((u >> 16U) & 0xFFU);
}

[[nodiscard]] inline std::int16_t readInt16Le(const std::byte* p) noexcept {
    std::int16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void writeInt16Le(std::byte* dst, std::int16_t s16) noexcept {
    std::memcpy(dst, &s16, sizeof(s16));
}

[[nodiscard]] inline std::int32_t readAsInt24(const std::byte* src,
                                              core::AudioSampleFormat fmt) noexcept {
    switch (fmt) {
    case core::AudioSampleFormat::Int16:
        return static_cast<std::int32_t>(readInt16Le(src)) << 8;
    case core::AudioSampleFormat::Int24Packed:
        return readInt24Le(src);
    case core::AudioSampleFormat::Float32: {
        float f = 0.0F;
        std::memcpy(&f, src, sizeof(f));
        const double scaled = std::clamp(static_cast<double>(f) * 8388608.0, -8388608.0, 8388607.0);
        return static_cast<std::int32_t>(std::llround(scaled));
    }
    }
    return 0;
}

inline void writeFromInt24(std::byte* dst, core::AudioSampleFormat fmt, std::int32_t s24) noexcept {
    switch (fmt) {
    case core::AudioSampleFormat::Int16: {
        const auto s16 =
            static_cast<std::int16_t>(std::clamp<std::int32_t>(s24 >> 8, -32768, 32767));
        writeInt16Le(dst, s16);
        break;
    }
    case core::AudioSampleFormat::Int24Packed:
        writeInt24Le(dst, s24);
        break;
    case core::AudioSampleFormat::Float32: {
        const float f = static_cast<float>(s24) / 8388608.0F;
        std::memcpy(dst, &f, sizeof(f));
        break;
    }
    }
}

} // namespace

float audioSampleToFloat(const std::byte* src, core::AudioSampleFormat fmt) noexcept {
    switch (fmt) {
    case core::AudioSampleFormat::Int16:
        return static_cast<float>(readInt16Le(src)) / 32768.0F;
    case core::AudioSampleFormat::Int24Packed:
        return static_cast<float>(readInt24Le(src)) / 8388608.0F;
    case core::AudioSampleFormat::Float32: {
        float v = 0.0F;
        std::memcpy(&v, src, sizeof(v));
        return std::clamp(v, -1.0F, 1.0F);
    }
    }
    return 0.0F;
}

void writeAudioSampleFromFloat(std::byte* dst, core::AudioSampleFormat fmt, float sample) noexcept {
    const float clamped = std::clamp(sample, -1.0F, 1.0F);
    switch (fmt) {
    case core::AudioSampleFormat::Float32:
        std::memcpy(dst, &clamped, sizeof(clamped));
        break;
    case core::AudioSampleFormat::Int24Packed: {
        const double scaled =
            std::clamp(static_cast<double>(clamped) * 8388608.0, -8388608.0, 8388607.0);
        writeInt24Le(dst, static_cast<std::int32_t>(std::llround(scaled)));
        break;
    }
    case core::AudioSampleFormat::Int16: {
        const double scaled = std::clamp(static_cast<double>(clamped) * 32768.0, -32768.0, 32767.0);
        writeInt16Le(dst, static_cast<std::int16_t>(std::llround(scaled)));
        break;
    }
    }
}

core::Result<std::size_t> convertAudioSamples(const core::AudioFrameView& src,
                                              const core::AudioProfile& dstProfile,
                                              std::span<std::byte> dstBuffer) noexcept {
    if (src.format.sampleRateHz == 0U || dstProfile.sampleRateHz == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Audio sample rate must be non-zero");
    }
    if (src.format.sampleRateHz != dstProfile.sampleRateHz) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Sample rate mismatch rejected (unintended resampling forbidden)");
    }
    if (src.format.channels == 0U || dstProfile.channels == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Audio channel count must be non-zero");
    }

    const std::size_t srcBps = core::audioBytesPerSample(src.format.sampleFormat);
    const std::size_t srcAlign = static_cast<std::size_t>(src.format.channels) * srcBps;
    if (srcAlign == 0U || (src.samples.size() % srcAlign) != 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Source audio buffer size is not aligned to whole frames");
    }

    const std::uint32_t derivedFrames = static_cast<std::uint32_t>(src.samples.size() / srcAlign);
    const std::uint32_t sampleFrames = (src.sampleFrames > 0U) ? src.sampleFrames : derivedFrames;
    const std::size_t requiredSrcBytes = static_cast<std::size_t>(sampleFrames) * srcAlign;
    if (src.samples.size() < requiredSrcBytes) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Source audio buffer smaller than sampleFrames");
    }

    const std::size_t dstBps = core::audioBytesPerSample(dstProfile.sampleFormat);
    const std::size_t dstBytes = static_cast<std::size_t>(sampleFrames) *
                                 static_cast<std::size_t>(dstProfile.channels) * dstBps;
    if (dstBuffer.size() < dstBytes) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Destination audio scratch buffer too small");
    }
    if (dstBytes == 0U) {
        return 0U;
    }

    if (src.format.sampleFormat == dstProfile.sampleFormat &&
        src.format.channels == dstProfile.channels) {
        std::memcpy(dstBuffer.data(), src.samples.data(), dstBytes);
        return dstBytes;
    }

    const std::size_t srcCh = src.format.channels;
    const std::size_t dstCh = dstProfile.channels;
    const std::byte* inBase = src.samples.data();
    std::byte* outBase = dstBuffer.data();

    // Bijective direct path when converting between integer/float at identical channel counts.
    if (srcCh == dstCh) {
        const std::size_t totalSamples = static_cast<std::size_t>(sampleFrames) * srcCh;
        const auto inFmt = src.format.sampleFormat;
        const auto outFmt = dstProfile.sampleFormat;

        if (inFmt == core::AudioSampleFormat::Float32) {
            for (std::size_t i = 0U; i < totalSamples; ++i) {
                float f = 0.0F;
                std::memcpy(&f, inBase + i * sizeof(float), sizeof(float));
                writeAudioSampleFromFloat(outBase + i * dstBps, outFmt, f);
            }
            return dstBytes;
        }
        if (outFmt == core::AudioSampleFormat::Float32) {
            for (std::size_t i = 0U; i < totalSamples; ++i) {
                const float f = audioSampleToFloat(inBase + i * srcBps, inFmt);
                std::memcpy(outBase + i * sizeof(float), &f, sizeof(float));
            }
            return dstBytes;
        }
        // Integer <-> Integer (Int16 <-> Int24Packed)
        for (std::size_t i = 0U; i < totalSamples; ++i) {
            const std::int32_t s24 = readAsInt24(inBase + i * srcBps, inFmt);
            writeFromInt24(outBase + i * dstBps, outFmt, s24);
        }
        return dstBytes;
    }

    // Channel adaptation path (mono <-> stereo / multi-channel).
    for (std::uint32_t f = 0U; f < sampleFrames; ++f) {
        const std::byte* frameIn = inBase + static_cast<std::size_t>(f) * srcAlign;
        std::byte* frameOut = outBase + static_cast<std::size_t>(f) * dstCh * dstBps;
        for (std::size_t c = 0U; c < dstCh; ++c) {
            const std::size_t mappedCh = (srcCh == 1U) ? 0U : std::min(c, srcCh - 1U);
            const std::byte* sampleIn = frameIn + mappedCh * srcBps;
            if (dstProfile.sampleFormat == core::AudioSampleFormat::Float32) {
                const float v = audioSampleToFloat(sampleIn, src.format.sampleFormat);
                std::memcpy(frameOut + c * sizeof(float), &v, sizeof(float));
            } else if (src.format.sampleFormat == core::AudioSampleFormat::Float32) {
                float v = 0.0F;
                std::memcpy(&v, sampleIn, sizeof(float));
                writeAudioSampleFromFloat(frameOut + c * dstBps, dstProfile.sampleFormat, v);
            } else {
                const std::int32_t s24 = readAsInt24(sampleIn, src.format.sampleFormat);
                writeFromInt24(frameOut + c * dstBps, dstProfile.sampleFormat, s24);
            }
        }
    }

    return dstBytes;
}

} // namespace remoteplay::media
