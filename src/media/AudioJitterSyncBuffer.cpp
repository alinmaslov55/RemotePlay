#include "remoteplay/media/AudioJitterSyncBuffer.hpp"

#include "remoteplay/media/AudioSampleConverter.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace remoteplay::media {

namespace {

constexpr std::uint32_t kFadeSamples = 48U; // 1.0 ms @ 48 kHz click-free ramp
constexpr double kDeadbandSkewUs = 1500.0;  // +/- 1.5 ms bypass deadband (exact 1:1)
constexpr double kResampleMaxDelta = 0.002; // +/- 0.2% (+/- 3.45 cents, inaudible)
constexpr double kIntegralMaxDelta = 0.0015;
constexpr double kHardSpliceThresholdUs = 32000.0;

[[nodiscard]] float hermite4(float y0, float y1, float y2, float y3, float t) noexcept {
    // 4-point Catmull-Rom cubic Hermite interpolation
    const float c0 = y1;
    const float c1 = 0.5F * (y2 - y0);
    const float c2 = y0 - 2.5F * y1 + 2.0F * y2 - 0.5F * y3;
    const float c3 = 0.5F * (y3 - y0) + 1.5F * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

} // namespace

core::Status AudioJitterSyncBuffer::configure(std::uint32_t sampleRateHz, std::uint8_t channels,
                                              const JitterSyncConfig& config) {
    if (sampleRateHz == 0U || channels == 0U || channels > 8U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Invalid AudioJitterSyncBuffer sampleRate or channel count");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    config_ = config;
    config_.minTargetUs = std::max<std::uint32_t>(1000U, config_.minTargetUs);
    config_.maxTargetUs = std::max(config_.minTargetUs, config_.maxTargetUs);
    config_.defaultTargetUs =
        std::clamp(config_.defaultTargetUs, config_.minTargetUs, config_.maxTargetUs);
    config_.hardMaxBufferUs =
        std::max<std::uint32_t>(config_.maxTargetUs + 10000U, config_.hardMaxBufferUs);

    sampleRateHz_ = sampleRateHz;
    channels_ = channels;
    capacityFrames_ = std::max<std::uint32_t>(4096U, (sampleRateHz_ * 160U) / 1000U);
    maxBufferFrames_ = std::min<std::uint32_t>(
        capacityFrames_ - 16U, (sampleRateHz_ * config_.hardMaxBufferUs) / 1'000'000U);

    ring_.assign(static_cast<std::size_t>(capacityFrames_) * channels_, 0.0F);
    convertScratch_.resize(static_cast<std::size_t>(capacityFrames_) * channels_ * sizeof(float));
    lastOutSample_.assign(channels_, 0.0F);

    readPos_ = 0U;
    writePos_ = 0U;
    count_ = 0U;
    readFrac_ = 0.0;
    primed_ = false;
    fadeInRemaining_ = 0U;
    fadeOutRemaining_ = 0U;
    targetDelayUs_ = static_cast<double>(config_.defaultTargetUs);
    jitterEmaUs_ = 1000.0;
    hasLastArrival_ = false;
    lastArrivalGuestUs_ = 0;
    lastHostFrameUs_ = 0;
    hasHostAudioTs_ = false;
    lastPushedHostEndUs_ = 0;
    hasVideoAnchor_ = false;
    videoTransitEmaUs_ = 0.0;
    filteredSkewUs_ = 0.0;
    integralRatio_ = 0.0;
    activeRatio_ = 1.0;
    renderedFrames_ = 0U;
    underrunCount_ = 0U;
    overrunDrops_ = 0U;
    driftAdjustmentCount_ = 0U;
    return {};
}

void AudioJitterSyncBuffer::setTargetRangeUs(std::uint32_t minUs, std::uint32_t maxUs) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.minTargetUs = std::max<std::uint32_t>(1000U, minUs);
    config_.maxTargetUs = std::max(config_.minTargetUs, maxUs);
    targetDelayUs_ = std::clamp(targetDelayUs_, static_cast<double>(config_.minTargetUs),
                                static_cast<double>(config_.maxTargetUs));
}

core::Status AudioJitterSyncBuffer::pushFrame(const core::AudioFrameView& frame,
                                              std::int64_t arrivalGuestUs) noexcept {
    if (frame.samples.empty()) {
        return {};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (ring_.empty()) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "AudioJitterSyncBuffer not configured");
    }

    const std::uint32_t srcRate =
        (frame.format.sampleRateHz > 0U) ? frame.format.sampleRateHz : sampleRateHz_;
    const std::uint8_t srcCh = (frame.format.channels > 0U) ? frame.format.channels : channels_;
    if (srcRate != sampleRateHz_) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "AudioJitterSyncBuffer sampleRate mismatch");
    }

    const std::size_t srcBps = core::audioBytesPerSample(frame.format.sampleFormat);
    const std::size_t srcAlign = static_cast<std::size_t>(srcCh) * srcBps;
    if (srcAlign == 0U || (frame.samples.size() % srcAlign) != 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Audio frame unaligned to sample boundary");
    }

    const std::uint32_t sampleFrames =
        (frame.sampleFrames > 0U &&
         static_cast<std::size_t>(frame.sampleFrames) * srcAlign <= frame.samples.size())
            ? frame.sampleFrames
            : static_cast<std::uint32_t>(frame.samples.size() / srcAlign);
    if (sampleFrames == 0U) {
        return {};
    }

    const std::int64_t sliceDurUs =
        (static_cast<std::int64_t>(sampleFrames) * 1'000'000LL) / sampleRateHz_;

    // Update adaptive LAN jitter target inside [minTargetUs, maxTargetUs] (5-15 ms).
    if (hasLastArrival_ && arrivalGuestUs >= lastArrivalGuestUs_) {
        std::int64_t expectedUs = sliceDurUs;
        if (frame.captureTimestampUs > 0 && lastHostFrameUs_ > 0 &&
            frame.captureTimestampUs > lastHostFrameUs_) {
            const std::int64_t hostDiff = frame.captureTimestampUs - lastHostFrameUs_;
            if (hostDiff > 500LL && hostDiff < 100'000LL) {
                expectedUs = hostDiff;
            }
        }
        const std::int64_t actualUs = arrivalGuestUs - lastArrivalGuestUs_;
        const double instJitterUs = static_cast<double>(std::llabs(actualUs - expectedUs));
        jitterEmaUs_ = 0.90 * jitterEmaUs_ + 0.10 * std::min(instJitterUs, 30000.0);
        const double desiredTarget = std::clamp(
            static_cast<double>(config_.minTargetUs) + 2.2 * jitterEmaUs_,
            static_cast<double>(config_.minTargetUs), static_cast<double>(config_.maxTargetUs));
        targetDelayUs_ = 0.94 * targetDelayUs_ + 0.06 * desiredTarget;
    }
    hasLastArrival_ = true;
    lastArrivalGuestUs_ = arrivalGuestUs;
    if (frame.captureTimestampUs > 0) {
        lastHostFrameUs_ = frame.captureTimestampUs;
    }

    const float* floatSrc = nullptr;
    if (frame.format.sampleFormat == core::AudioSampleFormat::Float32 && srcCh == channels_) {
        floatSrc = reinterpret_cast<const float*>(frame.samples.data());
    } else {
        core::AudioFrameView normalizedView = frame;
        normalizedView.format.sampleRateHz = srcRate;
        normalizedView.format.channels = srcCh;
        normalizedView.sampleFrames = sampleFrames;

        core::AudioProfile dstProf{};
        dstProf.codec = core::AudioCodec::RawPcm;
        dstProf.sampleRateHz = sampleRateHz_;
        dstProf.channels = channels_;
        dstProf.sampleFormat = core::AudioSampleFormat::Float32;

        const std::size_t neededBytes =
            static_cast<std::size_t>(sampleFrames) * channels_ * sizeof(float);
        if (neededBytes > convertScratch_.size()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Audio push slice exceeds pre-allocated capacity");
        }
        const auto convRes = convertAudioSamples(
            normalizedView, dstProf, std::span<std::byte>(convertScratch_.data(), neededBytes));
        if (!convRes.has_value()) {
            return std::unexpected(convRes.error());
        }
        floatSrc = reinterpret_cast<const float*>(convertScratch_.data());
    }

    // Prevent ring overflow or stale backlog growth above maxBufferFrames_.
    const std::uint32_t maxAllowed = capacityFrames_ - 4U;
    std::uint32_t pushFrames = std::min(sampleFrames, maxAllowed);
    const std::uint32_t offsetFrames = sampleFrames - pushFrames;
    const float* copyPtr = floatSrc + static_cast<std::size_t>(offsetFrames) * channels_;

    if (count_ + pushFrames > maxAllowed) {
        const std::uint32_t dropFrames = (count_ + pushFrames) - maxAllowed;
        advanceReadLocked(std::min(dropFrames, count_));
        readFrac_ = 0.0;
        ++overrunDrops_;
    }

    for (std::uint32_t f = 0U; f < pushFrames; ++f) {
        const std::size_t dstOff = static_cast<std::size_t>(writePos_) * channels_;
        const std::size_t srcOff = static_cast<std::size_t>(f) * channels_;
        for (std::uint8_t ch = 0U; ch < channels_; ++ch) {
            ring_[dstOff + ch] = copyPtr[srcOff + ch];
        }
        writePos_ = (writePos_ + 1U) % capacityFrames_;
    }
    count_ += pushFrames;

    // Trim gently if network burst grew queued audio beyond hardMaxBufferUs.
    if (count_ > maxBufferFrames_) {
        const std::uint32_t targetKeep = std::max<std::uint32_t>(
            (sampleRateHz_ * static_cast<std::uint32_t>(targetDelayUs_)) / 1'000'000U, 1U);
        if (count_ > targetKeep) {
            const std::uint32_t trim = count_ - targetKeep;
            advanceReadLocked(trim);
            readFrac_ = 0.0;
            ++overrunDrops_;
        }
    }

    if (frame.captureTimestampUs > 0) {
        lastPushedHostEndUs_ = frame.captureTimestampUs + sliceDurUs;
        hasHostAudioTs_ = true;
    } else if (hasHostAudioTs_) {
        lastPushedHostEndUs_ += sliceDurUs;
    }

    return {};
}

void AudioJitterSyncBuffer::notifyVideoPresentation(std::int64_t hostCaptureTimestampUs,
                                                    std::int64_t guestPresentTimestampUs) noexcept {
    if (hostCaptureTimestampUs <= 0 || guestPresentTimestampUs <= 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const double sampleTransitUs =
        static_cast<double>(guestPresentTimestampUs - hostCaptureTimestampUs);
    if (!hasVideoAnchor_) {
        videoTransitEmaUs_ = sampleTransitUs;
        hasVideoAnchor_ = true;
    } else {
        // Track baseline transit smoothly so transient decode/VSync jitter does not skew audio.
        videoTransitEmaUs_ = 0.90 * videoTransitEmaUs_ + 0.10 * sampleTransitUs;
    }
}

void AudioJitterSyncBuffer::pullFrames(std::span<float> dstInterleaved, std::uint32_t outFrames,
                                       std::uint32_t deviceBufferedFrames,
                                       std::int64_t nowGuestUs) noexcept {
    if (outFrames == 0U) {
        return;
    }
    const std::size_t expectedElems = static_cast<std::size_t>(outFrames) * channels_;
    if (dstInterleaved.size() < expectedElems) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const double queuedExactFrames = queuedSamplesExactLocked();
    const double queuedUs = (queuedExactFrames * 1'000'000.0) / static_cast<double>(sampleRateHz_);

    const double outDurationUs =
        (static_cast<double>(outFrames) * 1'000'000.0) / static_cast<double>(sampleRateHz_);
    const double minPrimeUs = std::min(static_cast<double>(config_.hardMaxBufferUs) - 5000.0,
                                       std::max(targetDelayUs_, outDurationUs + 2500.0));

    // Startup / post-underrun priming up to adaptive targetDelayUs_ (never below period + cushion).
    if (!primed_) {
        if (count_ < outFrames || queuedUs < minPrimeUs) {
            std::fill_n(dstInterleaved.data(), expectedElems, 0.0F);
            return;
        }
        primed_ = true;
        fadeInRemaining_ = kFadeSamples;
    }

    // Closed-loop A/V skew computation & PI sub-cent crystal drift controller.
    const double dtSec = static_cast<double>(outFrames) / static_cast<double>(sampleRateHz_);
    const double minSafeUs =
        std::max<double>(static_cast<double>(config_.minTargetUs), outDurationUs + 1500.0);

    if (hasVideoAnchor_ && hasHostAudioTs_) {
        const double deviceBufUs = (static_cast<double>(deviceBufferedFrames) * 1'000'000.0) /
                                   static_cast<double>(sampleRateHz_);
        const double audioPlayGuestUs = static_cast<double>(nowGuestUs) + deviceBufUs;
        const double audioReadHostUs = static_cast<double>(lastPushedHostEndUs_) - queuedUs;
        const double audioTransitUs = audioPlayGuestUs - audioReadHostUs;
        const double instSkewUs = audioTransitUs - videoTransitEmaUs_;

        filteredSkewUs_ = 0.92 * filteredSkewUs_ + 0.08 * instSkewUs;

        if (std::abs(filteredSkewUs_) > kHardSpliceThresholdUs) {
            // Extreme step (> 32 ms): snap queue once cleanly while preserving minSafeUs floor.
            const auto minSafeFrames = static_cast<std::uint32_t>(
                (minSafeUs * static_cast<double>(sampleRateHz_)) / 1'000'000.0);
            if (filteredSkewUs_ > 0.0 && count_ > outFrames + minSafeFrames) {
                const auto dropMax = count_ - (outFrames + minSafeFrames);
                const auto wantDrop = static_cast<std::uint32_t>(
                    ((filteredSkewUs_ - targetDelayUs_) * sampleRateHz_) / 1'000'000.0);
                if (wantDrop > 0U) {
                    advanceReadLocked(std::min(wantDrop, dropMax));
                    readFrac_ = 0.0;
                    fadeInRemaining_ = kFadeSamples;
                    filteredSkewUs_ = 0.0;
                    ++driftAdjustmentCount_;
                }
            }
        }

        if (std::abs(filteredSkewUs_) <= kDeadbandSkewUs && std::abs(integralRatio_) < 1.0e-5) {
            activeRatio_ = 1.0;
        } else {
            const bool atSafetyFloor = (filteredSkewUs_ > 0.0 && queuedUs <= minSafeUs);
            if (!atSafetyFloor) {
                integralRatio_ = std::clamp(integralRatio_ + filteredSkewUs_ * 2.0e-7 * dtSec,
                                            -kIntegralMaxDelta, kIntegralMaxDelta);
            }
            const double pTerm = filteredSkewUs_ * 2.5e-7;
            double nextRatio = std::clamp(1.0 + pTerm + integralRatio_, 1.0 - kResampleMaxDelta,
                                          1.0 + kResampleMaxDelta);
            if (atSafetyFloor) {
                nextRatio = std::min(nextRatio, 1.0);
            }
            if (std::abs(nextRatio - 1.0) > 1.0e-7) {
                ++driftAdjustmentCount_;
            }
            activeRatio_ = nextRatio;
        }
    } else {
        // Video anchor absent: gently regulate buffer depth around adaptive targetDelayUs_.
        const double depthErrorUs = queuedUs - std::max(targetDelayUs_, minSafeUs);
        filteredSkewUs_ = 0.95 * filteredSkewUs_ + 0.05 * depthErrorUs;
        if (std::abs(filteredSkewUs_) <= kDeadbandSkewUs && std::abs(integralRatio_) < 1.0e-5) {
            activeRatio_ = 1.0;
        } else {
            const bool atSafetyFloor = (filteredSkewUs_ > 0.0 && queuedUs <= minSafeUs);
            if (!atSafetyFloor) {
                integralRatio_ = std::clamp(integralRatio_ + filteredSkewUs_ * 1.5e-7 * dtSec,
                                            -kIntegralMaxDelta, kIntegralMaxDelta);
            }
            const double pTerm = filteredSkewUs_ * 2.0e-7;
            double nextRatio = std::clamp(1.0 + pTerm + integralRatio_, 1.0 - kResampleMaxDelta,
                                          1.0 + kResampleMaxDelta);
            if (atSafetyFloor) {
                nextRatio = std::min(nextRatio, 1.0);
            }
            activeRatio_ = nextRatio;
        }
    }

    // Need enough queued samples to feed resampler (up to ceil(readFrac_ + outFrames * ratio) + 2).
    const std::uint32_t maxInputNeeded =
        static_cast<std::uint32_t>(
            std::ceil(readFrac_ + static_cast<double>(outFrames) * activeRatio_)) +
        2U;
    const std::uint32_t neededFrames =
        (activeRatio_ == 1.0 && readFrac_ == 0.0) ? outFrames : maxInputNeeded;

    if (count_ < neededFrames) {
        // Buffer underrun: emit smooth fade-to-zero over <= 1 ms so no click occurs.
        ++underrunCount_;
        primed_ = false;
        const std::uint32_t rampLen = std::min<std::uint32_t>(outFrames, kFadeSamples);
        for (std::uint32_t f = 0U; f < outFrames; ++f) {
            const float gain =
                (f < rampLen) ? (1.0F - static_cast<float>(f + 1U) / static_cast<float>(rampLen))
                              : 0.0F;
            for (std::uint8_t ch = 0U; ch < channels_; ++ch) {
                const float v = lastOutSample_[ch] * gain;
                dstInterleaved[static_cast<std::size_t>(f) * channels_ + ch] = v;
                if (f + 1U == outFrames) {
                    lastOutSample_[ch] = v;
                }
            }
        }
        return;
    }

    // 1:1 Bit-Exact Fast Path (ratio == 1.0 && readFrac_ == 0.0)
    if (activeRatio_ == 1.0 && readFrac_ == 0.0 && count_ >= outFrames) {
        for (std::uint32_t f = 0U; f < outFrames; ++f) {
            float env = 1.0F;
            if (fadeInRemaining_ > 0U) {
                env = static_cast<float>(kFadeSamples - fadeInRemaining_ + 1U) /
                      static_cast<float>(kFadeSamples);
                --fadeInRemaining_;
            }
            for (std::uint8_t ch = 0U; ch < channels_; ++ch) {
                const float s = readRingSampleLocked(f, ch) * env;
                dstInterleaved[static_cast<std::size_t>(f) * channels_ + ch] = s;
                lastOutSample_[ch] = s;
            }
        }
        advanceReadLocked(outFrames);
        renderedFrames_ += outFrames;
        return;
    }

    // Sub-cent Catmull-Rom Cubic Hermite Resampling Path (ratio in [0.998, 1.002])
    std::uint32_t consumed = 0U;
    double pos = readFrac_;
    for (std::uint32_t f = 0U; f < outFrames; ++f) {
        const auto baseIdx = static_cast<std::uint32_t>(std::floor(pos));
        if (baseIdx + 2U >= count_) {
            // End-of-ring safety guard: hold last valid sample softly
            for (std::uint8_t ch = 0U; ch < channels_; ++ch) {
                dstInterleaved[static_cast<std::size_t>(f) * channels_ + ch] = lastOutSample_[ch];
            }
            continue;
        }

        const float frac = static_cast<float>(pos - static_cast<double>(baseIdx));
        const std::uint32_t i0 = (baseIdx > 0U) ? (baseIdx - 1U) : 0U;
        const std::uint32_t i1 = baseIdx;
        const std::uint32_t i2 = std::min(baseIdx + 1U, count_ - 1U);
        const std::uint32_t i3 = std::min(baseIdx + 2U, count_ - 1U);

        float env = 1.0F;
        if (fadeInRemaining_ > 0U) {
            env = static_cast<float>(kFadeSamples - fadeInRemaining_ + 1U) /
                  static_cast<float>(kFadeSamples);
            --fadeInRemaining_;
        }

        for (std::uint8_t ch = 0U; ch < channels_; ++ch) {
            const float y0 = readRingSampleLocked(i0, ch);
            const float y1 = readRingSampleLocked(i1, ch);
            const float y2 = readRingSampleLocked(i2, ch);
            const float y3 = readRingSampleLocked(i3, ch);
            const float interp = std::clamp(hermite4(y0, y1, y2, y3, frac), -1.0F, 1.0F) * env;
            dstInterleaved[static_cast<std::size_t>(f) * channels_ + ch] = interp;
            lastOutSample_[ch] = interp;
        }

        pos += activeRatio_;
        consumed = baseIdx + 1U;
    }

    const auto intAdvance = static_cast<std::uint32_t>(std::floor(pos));
    const std::uint32_t actualAdvance = std::min(std::max(consumed, intAdvance), count_);
    advanceReadLocked(actualAdvance);
    readFrac_ = (actualAdvance == intAdvance) ? (pos - static_cast<double>(intAdvance)) : 0.0;
    renderedFrames_ += outFrames;
}

std::uint32_t AudioJitterSyncBuffer::queuedDurationUs() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sampleRateHz_ == 0U) {
        return 0U;
    }
    const double us =
        (queuedSamplesExactLocked() * 1'000'000.0) / static_cast<double>(sampleRateHz_);
    return static_cast<std::uint32_t>(std::max(0.0, us));
}

JitterSyncMetrics AudioJitterSyncBuffer::metrics() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    JitterSyncMetrics m{};
    m.targetJitterBufferUs = static_cast<std::uint32_t>(std::llround(targetDelayUs_));
    if (sampleRateHz_ > 0U) {
        const double us =
            (queuedSamplesExactLocked() * 1'000'000.0) / static_cast<double>(sampleRateHz_);
        m.queuedAudioUs = static_cast<std::uint32_t>(std::max(0.0, us));
    }
    m.renderedFrames = renderedFrames_;
    m.underrunCount = underrunCount_;
    m.overrunDrops = overrunDrops_;
    m.driftAdjustmentCount = driftAdjustmentCount_;
    m.estimatedSkewMs = filteredSkewUs_ / 1000.0;
    m.clockDriftPpm = integralRatio_ * 1'000'000.0;
    m.activeResampleRatio = activeRatio_;
    m.primed = primed_;
    return m;
}

void AudioJitterSyncBuffer::reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    readPos_ = 0U;
    writePos_ = 0U;
    count_ = 0U;
    readFrac_ = 0.0;
    primed_ = false;
    fadeInRemaining_ = 0U;
    fadeOutRemaining_ = 0U;
    hasLastArrival_ = false;
    hasHostAudioTs_ = false;
    hasVideoAnchor_ = false;
    filteredSkewUs_ = 0.0;
    integralRatio_ = 0.0;
    activeRatio_ = 1.0;
    std::fill(lastOutSample_.begin(), lastOutSample_.end(), 0.0F);
}

double AudioJitterSyncBuffer::queuedSamplesExactLocked() const noexcept {
    if (count_ == 0U) {
        return 0.0;
    }
    return std::max(0.0, static_cast<double>(count_) - readFrac_);
}

float AudioJitterSyncBuffer::readRingSampleLocked(std::uint32_t offsetFromRead,
                                                  std::uint8_t ch) const noexcept {
    const std::uint32_t raw = readPos_ + offsetFromRead;
    const std::uint32_t idx = (raw < capacityFrames_) ? raw : (raw - capacityFrames_);
    return ring_[static_cast<std::size_t>(idx) * channels_ + ch];
}

void AudioJitterSyncBuffer::advanceReadLocked(std::uint32_t frames) noexcept {
    const std::uint32_t step = std::min(frames, count_);
    readPos_ = (readPos_ + step) % capacityFrames_;
    count_ -= step;
}

} // namespace remoteplay::media
