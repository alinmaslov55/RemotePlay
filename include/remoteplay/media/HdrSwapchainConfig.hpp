#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/GpuContext.hpp"

#include <cstdint>

namespace remoteplay::media {

/// Swapchain output color mode resolved from decoded stream ColorSpaceInfo and target display.
enum class SwapchainColorMode : std::uint8_t {
    SdrBt709Full = 0,  ///< DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 (SDR 8-bit/10-bit)
    Hdr10Bt2020Pq = 1, ///< DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 + DXGI_HDR_METADATA_HDR10
    SdrToneMapped = 2, ///< HDR10 stream targeting an SDR-only display (shader tone-maps to SDR)
};

/// Resolved swapchain surface format, DXGI color space mode, and HDR10 metadata descriptor.
struct SwapchainColorConfig {
    SwapchainColorMode mode{SwapchainColorMode::SdrBt709Full};
    core::PixelFormat swapchainFormat{core::PixelFormat::Bgra8};
    core::HdrMetadata hdrMetadata{};
    bool requiresToneMapping{false};

    [[nodiscard]] constexpr bool operator==(const SwapchainColorConfig&) const noexcept = default;
};

/// Resolves the exact swapchain color mode for a decoded frame targeting `display`.
[[nodiscard]] SwapchainColorConfig
resolveSwapchainColorConfig(const core::ColorSpaceInfo& frameColor,
                            const DisplayOutputInfo& display) noexcept;

/// Configures a Windows IDXGISwapChain3/4 color space and static HDR10 mastering metadata
/// (`DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020` + `DXGI_HDR_METADATA_TYPE_HDR10`) when
/// `frameColor.hdr.enabled` is true and the target swapchain/display supports HDR10 output.
/// Returns the active SwapchainColorMode (`Hdr10Bt2020Pq`, `SdrToneMapped`, or `SdrBt709Full`).
[[nodiscard]] core::Result<SwapchainColorMode>
applyDxgiSwapchainColorSpace(void* dxgiSwapChain, const core::ColorSpaceInfo& frameColor);

} // namespace remoteplay::media
