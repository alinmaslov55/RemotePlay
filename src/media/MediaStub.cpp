#include "remoteplay/media/MediaStub.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
}

#include <opus/opus.h>

namespace remoteplay::media {

std::string_view opusVersionString() noexcept {
    return opus_get_version_string();
}

std::string_view ffmpegVersionString() noexcept {
    const unsigned codecVersion = avcodec_version();
    return codecVersion > 0 ? av_version_info() : "";
}

} // namespace remoteplay::media
