#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace remoteplay::media {

struct JitterSyncConfig {
    std::uint32_t minTargetUs{5000U};      ///< Minimum adaptive LAN jitter target (5 ms)
    std::uint32_t defaultTargetUs{8000U};  ///< Initial target before jitter converges (8 ms)
    std::uint32_t maxTargetUs{15000U};     ///< Maximum LAN jitter target (15 ms)
    std::uint32_t hardMaxBufferUs{45000U}; ///< Trim excess latency above 45 ms
};

struct JitterSyncMetrics {
    std::uint32_t targetJitterBufferUs{8000U};
    std::uint32_t queuedAudioUs{0U};
    std::uint64_t renderedFrames{0U};
    std::uint64_t underrunCount{0U};
    std::uint64_t overrunDrops{0U};
    std::uint64_t driftAdjustmentCount{0U};
    double estimatedSkewMs{0.0};
    double clockDriftPpm{0.0};
    double activeResampleRatio{1.0};
    bool primed{false};
};

/// Thread-safe, zero-steady-state-allocation adaptive audio jitter buffer with closed-loop
/// PI sub-cent crystal clock-drift compensation tied to video presentation timestamps.
class AudioJitterSyncBuffer final {
public:
    AudioJitterSyncBuffer() = default;

    /// Pre-allocates ring and scratch storage for `sampleRateHz` / `channels`.
    [[nodiscard]] core::Status configure(std::uint32_t sampleRateHz, std::uint8_t channels,
                                         const JitterSyncConfig& config = {});

    void setTargetRangeUs(std::uint32_t minUs, std::uint32_t maxUs) noexcept;

    /// Enqueues a decoded audio frame (zero allocations; converts Int16/Int24Packed cleanly).
    [[nodiscard]] core::Status pushFrame(const core::AudioFrameView& frame,
                                         std::int64_t arrivalGuestUs) noexcept;

    /// Supplies latest presented video timestamps (common Host origin + Guest present wall clock).
    void notifyVideoPresentation(std::int64_t hostCaptureTimestampUs,
                                 std::int64_t guestPresentTimestampUs) noexcept;

    /// Pulls `outFrames` interleaved float32 frames ready for DAC submission (`outFrames *
    /// channels` elements), updating adaptive A/V skew and applying sub-cent cubic Hermite
    /// compensation when crystal drift exceeds deadband (`+/- 1.5 ms`). Zero allocations.
    void pullFrames(std::span<float> dstInterleaved, std::uint32_t outFrames,
                    std::uint32_t deviceBufferedFrames, std::int64_t nowGuestUs) noexcept;

    [[nodiscard]] std::uint32_t queuedDurationUs() const noexcept;
    [[nodiscard]] JitterSyncMetrics metrics() const noexcept;
    void reset() noexcept;

private:
    [[nodiscard]] double queuedSamplesExactLocked() const noexcept;
    [[nodiscard]] float readRingSampleLocked(std::uint32_t offsetFromRead,
                                             std::uint8_t ch) const noexcept;
    void advanceReadLocked(std::uint32_t frames) noexcept;

    mutable std::mutex mutex_{};
    JitterSyncConfig config_{};
    std::uint32_t sampleRateHz_{48000U};
    std::uint8_t channels_{2U};
    std::uint32_t capacityFrames_{7680U}; // 160 ms @ 48 kHz
    std::uint32_t maxBufferFrames_{2160U};

    // Pre-allocated contiguous float32 ring buffer & staging scratch
    std::vector<float> ring_{};
    std::vector<std::byte> convertScratch_{};
    std::vector<float> lastOutSample_{};
    std::uint32_t readPos_{0U};
    std::uint32_t writePos_{0U};
    std::uint32_t count_{0U};
    double readFrac_{0.0};

    // Adaptive jitter state
    bool primed_{false};
    std::uint32_t fadeInRemaining_{0U};
    std::uint32_t fadeOutRemaining_{0U};
    double targetDelayUs_{8000.0};
    double jitterEmaUs_{1000.0};
    bool hasLastArrival_{false};
    std::int64_t lastArrivalGuestUs_{0};
    std::int64_t lastHostFrameUs_{0};

    // Common Host-timeline & A/V drift PI controller state
    bool hasHostAudioTs_{false};
    std::int64_t lastPushedHostEndUs_{0};
    bool hasVideoAnchor_{false};
    double videoTransitEmaUs_{0.0};
    double filteredSkewUs_{0.0};
    double integralRatio_{0.0};
    double activeRatio_{1.0};

    // Telemetry counters
    std::uint64_t renderedFrames_{0U};
    std::uint64_t underrunCount_{0U};
    std::uint64_t overrunDrops_{0U};
    std::uint64_t driftAdjustmentCount_{0U};
};

} // namespace remoteplay::media
