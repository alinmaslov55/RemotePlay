#pragma once

#include "remoteplay/media/IAudioRenderer.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-native low-latency audio renderer (Windows WASAPI IAudioClient3 /
/// Exclusive).
[[nodiscard]] std::unique_ptr<IAudioRenderer> createPlatformAudioRenderer();

} // namespace remoteplay::media
