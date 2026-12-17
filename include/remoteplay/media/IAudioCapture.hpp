#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>
#include <functional>

namespace remoteplay::media {

struct AudioCaptureConfig {
    core::AudioProfile profile{};
    std::uint32_t targetProcessId{0}; ///< 0 = system loopback; non-zero = per-process loopback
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

protected:
    IAudioCapture() = default;
};

} // namespace remoteplay::media
