#include "remoteplay/media/AudioCodecFactory.hpp"

namespace remoteplay::media {

std::unique_ptr<IAudioEncoder> createRawPcmAudioEncoder();
std::unique_ptr<IAudioDecoder> createRawPcmAudioDecoder();
std::unique_ptr<IAudioEncoder> createOpusAudioEncoder();
std::unique_ptr<IAudioDecoder> createOpusAudioDecoder();

std::unique_ptr<IAudioEncoder> createAudioEncoder(core::AudioCodec codec) {
    switch (codec) {
    case core::AudioCodec::RawPcm:
        return createRawPcmAudioEncoder();
    case core::AudioCodec::Opus:
        return createOpusAudioEncoder();
    }
    return createOpusAudioEncoder();
}

std::unique_ptr<IAudioDecoder> createAudioDecoder(core::AudioCodec codec) {
    switch (codec) {
    case core::AudioCodec::RawPcm:
        return createRawPcmAudioDecoder();
    case core::AudioCodec::Opus:
        return createOpusAudioDecoder();
    }
    return createOpusAudioDecoder();
}

} // namespace remoteplay::media
