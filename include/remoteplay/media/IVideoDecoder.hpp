#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>

namespace remoteplay::media {

struct DecoderCapabilities {
    bool supportsH264{false};
    bool supportsHevc{false};
    bool supportsAv1{false};
    bool supports444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    std::uint32_t maxWidth{3840};
    std::uint32_t maxHeight{2160};
};

using DecodedFrameCallback = core::FunctionRef<void(const core::GpuVideoFrame&)>;

/// Platform-independent zero-copy hardware video decoder interface (D3D11VA / NVDEC / VA-API).
class IVideoDecoder {
public:
    virtual ~IVideoDecoder() = default;

    IVideoDecoder(const IVideoDecoder&) = delete;
    IVideoDecoder& operator=(const IVideoDecoder&) = delete;
    IVideoDecoder(IVideoDecoder&&) = delete;
    IVideoDecoder& operator=(IVideoDecoder&&) = delete;

    [[nodiscard]] virtual core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                                                  core::VideoCodec codec,
                                                  const core::ColorSpaceInfo& colorSpace) = 0;

    [[nodiscard]] virtual DecoderCapabilities capabilities() const noexcept = 0;

    [[nodiscard]] virtual core::Status decode(const core::EncodedVideoPacket& packet,
                                              DecodedFrameCallback onDecodedFrame) = 0;

    virtual void reset() noexcept = 0;
    virtual void shutdown() noexcept = 0;

protected:
    IVideoDecoder() = default;
};

} // namespace remoteplay::media
