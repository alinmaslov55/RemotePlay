#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>

namespace remoteplay::media {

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

    virtual void shutdown() noexcept = 0;

protected:
    IAudioRenderer() = default;
};

} // namespace remoteplay::media
