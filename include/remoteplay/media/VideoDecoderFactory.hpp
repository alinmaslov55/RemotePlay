#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/NativeHandles.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates the platform-native zero-copy hardware video decoder
/// (D3D11VA / D3D12VA / CUDA-NVDEC on Windows).
[[nodiscard]] std::unique_ptr<IVideoDecoder>
createPlatformVideoDecoder(DecoderBackend preferredBackend = DecoderBackend::Auto);

/// Probes real hardware decode capabilities on the given authoritative Guest GPU device
/// (D3D11VideoDevice profiles + cuvidGetDecoderCaps on NVIDIA adapters).
[[nodiscard]] core::Result<DecoderCapabilities>
probeDecoderCapabilities(core::NativeGpuDeviceHandle gpuDevice);

} // namespace remoteplay::media
