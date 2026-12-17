#pragma once

#include <string_view>

namespace remoteplay::media {

/// Returns the Opus codec library version string linked into rp_media.
[[nodiscard]] std::string_view opusVersionString() noexcept;

/// Returns the linked FFmpeg libavutil version string.
[[nodiscard]] std::string_view ffmpegVersionString() noexcept;

} // namespace remoteplay::media
