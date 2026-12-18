#pragma once

#include "remoteplay/media/IVideoCapture.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-native zero-copy screen capture backend (DXGI Desktop Duplication on
/// Windows).
[[nodiscard]] std::unique_ptr<IVideoCapture> createPlatformVideoCapture();

} // namespace remoteplay::media
