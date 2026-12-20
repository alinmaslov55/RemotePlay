#pragma once

#include "remoteplay/media/IAudioCapture.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-native low-latency audio capture backend
/// (Event-driven WASAPI + Win10 2004+ Per-Process Loopback on Windows).
[[nodiscard]] std::unique_ptr<IAudioCapture> createPlatformAudioCapture();

} // namespace remoteplay::media
