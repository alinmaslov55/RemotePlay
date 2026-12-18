#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <string>

namespace remoteplay::media {

/// Hardware video decode backend family.
enum class DecoderBackend : std::uint8_t {
    Auto = 0,     ///< Automatically select best zero-copy HW backend for device + chroma
    D3D11VA,      ///< Direct3D 11 Video Acceleration (AV_PIX_FMT_D3D11, zero extra copy)
    D3D12VA,      ///< Direct3D 12 Video Acceleration (AV_PIX_FMT_D3D12 + ID3D12Fence)
    NvdecCuda,    ///< NVIDIA NVDEC via CUDA -> D3D11 VRAM interop (4:4:4 & lossless on Windows)
    SoftwareSimd, ///< Explicit opt-in multi-threaded SIMD CPU decode + VRAM upload
};

struct DecoderCapabilities {
    DecoderBackend activeBackend{DecoderBackend::Auto};
    bool isHardwareAccelerated{false};
    bool supportsH264{false};
    bool supportsHevc{false};
    bool supportsAv1{false};
    bool supports444{false};
    bool supportsH264_444{false};
    bool supportsHevc_444{false};
    bool supportsAv1_444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    std::uint32_t maxWidth{3840};
    std::uint32_t maxHeight{2160};
    bool softwareFallbackActive{false};
    std::string telemetryWarning{};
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
