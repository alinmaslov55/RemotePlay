#pragma once

#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/IAudioDecoder.hpp"
#include "remoteplay/media/IAudioEncoder.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-independent audio encoder for `codec` (`RawPcm` or `Opus`).
[[nodiscard]] std::unique_ptr<IAudioEncoder> createAudioEncoder(core::AudioCodec codec);

/// Creates the platform-independent audio decoder for `codec` (`RawPcm` or `Opus`).
[[nodiscard]] std::unique_ptr<IAudioDecoder> createAudioDecoder(core::AudioCodec codec);

} // namespace remoteplay::media
