#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>

namespace remoteplay::media {

/// Live WASAPI / audio playback & A/V drift synchronization telemetry.
struct AudioRendererStats {
    bool eventDriven{false};
    bool exclusiveModeActive{false};
    bool usingIAudioClient3{false};
    std::uint32_t devicePeriodFrames{0U};
    std::uint32_t bufferCapacityFrames{0U};
    std::uint32_t targetJitterBufferUs{8000U};
    std::uint32_t queuedAudioUs{0U};
    std::uint64_t renderedFrames{0U};
    std::uint64_t underrunCount{0U};
    std::uint64_t overrunDrops{0U};
    std::uint64_t driftAdjustmentCount{0U};
    double estimatedSkewMs{0.0};
    double clockDriftPpm{0.0};
    double avgRenderLatencyMs{0.0};
};

/// Platform-independent ultra-low-latency audio playback interface (WASAPI / PipeWire / CoreAudio).
class IAudioRenderer {
public:
    virtual ~IAudioRenderer() = default;

    IAudioRenderer(const IAudioRenderer&) = delete;
    IAudioRenderer& operator=(const IAudioRenderer&) = delete;
    IAudioRenderer(IAudioRenderer&&) = delete;
    IAudioRenderer& operator=(IAudioRenderer&&) = delete;

    [[nodiscard]] virtual core::Status initialize(const core::AudioProfile& profile,
                                                  bool exclusiveMode) = 0;

    [[nodiscard]] virtual core::Status submitFrame(const core::AudioFrameView& frame) = 0;

    /// Returns currently buffered audio duration in microseconds for A/V drift synchronization.
    [[nodiscard]] virtual std::uint32_t bufferedDurationUs() const noexcept = 0;

    /// Supplies latest presented video frame timestamps (Host QPC origin -> Guest presentation
    /// clock) so audio clock-drift compensation keeps A/V skew within +/- 8 ms.
    virtual void notifyVideoPresentation(std::int64_t /*hostCaptureTimestampUs*/,
                                         std::int64_t /*guestPresentTimestampUs*/) noexcept {}

    /// Configures adaptive LAN/WAN jitter buffer bounds in microseconds (default 5000-15000 us).
    virtual void setTargetJitterBufferRangeUs(std::uint32_t /*minUs*/,
                                              std::uint32_t /*maxUs*/) noexcept {}

    [[nodiscard]] virtual AudioRendererStats stats() const noexcept {
        return {};
    }

    virtual void triggerEndpointRefresh() noexcept {}

    virtual void shutdown() noexcept = 0;

protected:
    IAudioRenderer() = default;
};

} // namespace remoteplay::media
