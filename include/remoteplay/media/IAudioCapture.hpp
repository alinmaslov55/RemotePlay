#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>
#include <functional>
#include <string>

namespace remoteplay::media {

enum class ProcessLoopbackMode : std::uint8_t {
    IncludeProcessTree = 0, ///< Stream ONLY targetProcessId + its child processes
    ExcludeProcessTree = 1, ///< Stream system audio EXCEPT targetProcessId (e.g. voice chat)
};

struct AudioCaptureConfig {
    core::AudioProfile profile{};
    std::uint32_t targetProcessId{0}; ///< 0 = system loopback; non-zero = per-process loopback
    ProcessLoopbackMode processLoopbackMode{ProcessLoopbackMode::IncludeProcessTree};
    std::string endpointDeviceId{};   ///< Empty = follow default eRender endpoint + hot-swaps
    bool insertSilenceWhenIdle{true}; ///< Emit zeroed slices on idle/hot-swap for clock continuity
    bool enableHotSwap{true};         ///< Watch IMMNotificationClient for default endpoint switches
};

struct AudioCaptureStats {
    std::uint64_t framesCaptured{0};
    std::uint64_t silenceFramesInserted{0};
    std::uint64_t hotSwapCount{0};
    double lastHotSwapRecoveryMs{0.0};
    double avgCaptureSliceMs{0.0};
    bool eventDrivenActive{false};
    bool processLoopbackActive{false};
};

using AudioFrameCallback = std::function<void(const core::AudioFrameView&)>;

/// Platform-independent low-latency audio capture interface (WASAPI / PipeWire / CoreAudio).
class IAudioCapture {
public:
    virtual ~IAudioCapture() = default;

    IAudioCapture(const IAudioCapture&) = delete;
    IAudioCapture& operator=(const IAudioCapture&) = delete;
    IAudioCapture(IAudioCapture&&) = delete;
    IAudioCapture& operator=(IAudioCapture&&) = delete;

    [[nodiscard]] virtual core::Status initialize(const AudioCaptureConfig& config) = 0;
    [[nodiscard]] virtual core::Status start(AudioFrameCallback onFrame) = 0;
    virtual void stop() noexcept = 0;

    [[nodiscard]] virtual core::AudioProfile activeProfile() const noexcept = 0;

    [[nodiscard]] virtual AudioCaptureStats stats() const noexcept {
        return {};
    }

    /// Triggers an immediate endpoint reopen/refresh (useful for testing hot-swap recovery).
    virtual void triggerEndpointRefresh() noexcept {}

protected:
    IAudioCapture() = default;
};

} // namespace remoteplay::media
