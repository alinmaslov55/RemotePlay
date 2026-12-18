#pragma once

#include "remoteplay/media/IVideoRenderer.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-native zero-copy flip-model video renderer
/// (Direct3D 11 Flip-Model with Waitable Latency=1 & ALLOW_TEARING on Windows).
[[nodiscard]] std::unique_ptr<IVideoRenderer> createPlatformVideoRenderer();

} // namespace remoteplay::media
