#pragma once

#include "remoteplay/media/IVideoEncoder.hpp"

#include <memory>

namespace remoteplay::media {

/// Creates a zero-copy NVIDIA NVENC hardware encoder (D3D11/D3D12 on Windows).
/// Returns nullptr on platforms where NVENC is not built in.
[[nodiscard]] std::unique_ptr<IVideoEncoder> createNvencVideoEncoder();

/// Creates a zero-copy AMD AMF hardware encoder (D3D11/D3D12 on Windows).
/// Returns nullptr on platforms where AMF is not built in.
[[nodiscard]] std::unique_ptr<IVideoEncoder> createAmfVideoEncoder();

/// Creates a zero-copy Intel QuickSync / oneVPL hardware encoder (D3D11 on Windows).
/// Returns nullptr on platforms where oneVPL is not built in.
[[nodiscard]] std::unique_ptr<IVideoEncoder> createQsvVideoEncoder();

/// Creates a hardware video encoder matching the requested silicon vendor.
/// Returns nullptr if the requested vendor backend is unavailable on this platform.
[[nodiscard]] std::unique_ptr<IVideoEncoder> createPlatformVideoEncoder(EncoderVendor vendor);

} // namespace remoteplay::media
