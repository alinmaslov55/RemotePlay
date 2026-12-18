#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/NativeHandles.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"

#include <cstdint>
#include <memory>

namespace remoteplay::media {

/// Construction options controlling hardware backend selection and explicit software fallback.
struct DecoderOptions {
    DecoderBackend preferredBackend{DecoderBackend::Auto};
    /// When false (default), requesting a 4:4:4/lossless profile unsupported by GPU silicon fails
    /// fast with ErrorCode::Unsupported (zero silent degradation). Set true only when the user
    /// explicitly opts into multi-threaded SIMD software fallback.
    bool allowSoftwareFallback{false};
    /// Slice-thread count for opt-in SoftwareSimd fallback (0 = auto min(8, hardware_concurrency)).
    std::uint32_t softwareThreadCount{0};
};

/// Creates the platform-native zero-copy hardware video decoder using explicit options.
[[nodiscard]] std::unique_ptr<IVideoDecoder>
createPlatformVideoDecoder(const DecoderOptions& options);

/// Convenience overload creating a decoder with `allowSoftwareFallback = false`.
[[nodiscard]] std::unique_ptr<IVideoDecoder>
createPlatformVideoDecoder(DecoderBackend preferredBackend = DecoderBackend::Auto);

/// Probes real hardware decode capabilities on the given authoritative Guest GPU device
/// (D3D11VideoDevice profiles + cuvidGetDecoderCaps on NVIDIA adapters).
[[nodiscard]] core::Result<DecoderCapabilities>
probeDecoderCapabilities(core::NativeGpuDeviceHandle gpuDevice);

} // namespace remoteplay::media
