#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/HdrSwapchainConfig.hpp"

#include <algorithm>
#include <cmath>

// clang-format off
#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

[[nodiscard]] DXGI_HDR_METADATA_HDR10
buildDxgiHdr10Metadata(const core::HdrMetadata& hdr) noexcept {
    DXGI_HDR_METADATA_HDR10 meta{};
    // ITU-R BT.2020 primaries + D65 white point scaled by 50000 (0.00002 chromaticity units)
    meta.RedPrimary[0] = 35400U;
    meta.RedPrimary[1] = 14600U;
    meta.GreenPrimary[0] = 8500U;
    meta.GreenPrimary[1] = 39850U;
    meta.BluePrimary[0] = 6550U;
    meta.BluePrimary[1] = 2300U;
    meta.WhitePoint[0] = 15635U;
    meta.WhitePoint[1] = 16450U;

    // MaxMasteringLuminance in 1 cd/m^2 units (per DXGI_HDR_METADATA_HDR10 docs);
    // MinMasteringLuminance in 0.0001 cd/m^2 units (10000 = 1.0 nit, 50 = 0.005 nits).
    const float maxNits = std::clamp(hdr.maxLuminanceNits, 100.0F, 10000.0F);
    const float minNits = std::clamp(hdr.minLuminanceNits, 0.0001F, 5.0F);
    meta.MaxMasteringLuminance = static_cast<UINT>(std::lround(maxNits));
    meta.MinMasteringLuminance = static_cast<UINT>(std::lround(minNits * 10000.0F));
    meta.MaxContentLightLevel = hdr.maxContentLightLevel;
    meta.MaxFrameAverageLightLevel = hdr.maxFrameAverageLightLevel;
    return meta;
}

} // namespace

SwapchainColorConfig resolveSwapchainColorConfig(const core::ColorSpaceInfo& frameColor,
                                                 const DisplayOutputInfo& display) noexcept {
    SwapchainColorConfig cfg{};
    const bool isHdrStream = frameColor.hdr.enabled ||
                             frameColor.transfer == core::TransferFunction::PqSt2084 ||
                             frameColor.transfer == core::TransferFunction::Hlg;

    if (isHdrStream) {
        if (display.colorSpace.hdr.enabled) {
            cfg.mode = SwapchainColorMode::Hdr10Bt2020Pq;
            cfg.swapchainFormat = core::PixelFormat::Rgb10A2;
            cfg.hdrMetadata = frameColor.hdr;
            cfg.hdrMetadata.enabled = true;
            cfg.requiresToneMapping = false;
            return cfg;
        }

        cfg.mode = SwapchainColorMode::SdrToneMapped;
        cfg.swapchainFormat = (display.colorSpace.bitDepth >= 10U) ? core::PixelFormat::Rgb10A2
                                                                   : core::PixelFormat::Bgra8;
        cfg.hdrMetadata = frameColor.hdr;
        cfg.requiresToneMapping = true;
        return cfg;
    }

    cfg.mode = SwapchainColorMode::SdrBt709Full;
    cfg.swapchainFormat = (frameColor.bitDepth >= 10U && display.colorSpace.bitDepth >= 10U)
                              ? core::PixelFormat::Rgb10A2
                              : core::PixelFormat::Bgra8;
    cfg.hdrMetadata = {};
    cfg.requiresToneMapping = false;
    return cfg;
}

core::Result<SwapchainColorMode>
applyDxgiSwapchainColorSpace(void* dxgiSwapChain, const core::ColorSpaceInfo& frameColor) {
    if (dxgiSwapChain == nullptr) {
        return core::makeError(core::ErrorCode::InvalidArgument, "dxgiSwapChain pointer is null");
    }

    auto* baseSwapChain = static_cast<IUnknown*>(dxgiSwapChain);
    ComPtr<IDXGISwapChain3> swapChain3;
    if (FAILED(baseSwapChain->QueryInterface(IID_PPV_ARGS(&swapChain3))) || !swapChain3) {
        return core::makeError(core::ErrorCode::RendererError,
                               "Swapchain does not implement IDXGISwapChain3");
    }

    const bool isHdrStream =
        frameColor.hdr.enabled || frameColor.transfer == core::TransferFunction::PqSt2084;

    if (isHdrStream) {
        UINT support = 0U;
        const HRESULT hrCheck = swapChain3->CheckColorSpaceSupport(
            DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support);
        if (SUCCEEDED(hrCheck) &&
            (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0U) {
            const HRESULT hrSet =
                swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            if (FAILED(hrSet)) {
                return core::makeError(
                    core::ErrorCode::RendererError,
                    "IDXGISwapChain3::SetColorSpace1(G2084_P2020) failed on HDR swapchain");
            }

            ComPtr<IDXGISwapChain4> swapChain4;
            if (SUCCEEDED(swapChain3.As(&swapChain4)) && swapChain4) {
                DXGI_HDR_METADATA_HDR10 meta = buildDxgiHdr10Metadata(frameColor.hdr);
                const HRESULT hrMeta = swapChain4->SetHDRMetaData(
                    DXGI_HDR_METADATA_TYPE_HDR10, static_cast<UINT>(sizeof(meta)), &meta);
                if (FAILED(hrMeta)) {
                    RP_LOG_WARN(core::LogCategory::Render,
                                "IDXGISwapChain4::SetHDRMetaData returned HRESULT 0x{:08X}",
                                static_cast<std::uint32_t>(hrMeta));
                }
            }

            RP_LOG_INFO(core::LogCategory::Render,
                        "Activated Windows HDR10 swapchain "
                        "(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, maxNits={:.1f}, "
                        "MaxCLL={}, MaxFALL={})",
                        frameColor.hdr.maxLuminanceNits, frameColor.hdr.maxContentLightLevel,
                        frameColor.hdr.maxFrameAverageLightLevel);
            return SwapchainColorMode::Hdr10Bt2020Pq;
        }

        // Display/swapchain does not accept PQ ST.2020 HDR10 — configure SDR and signal tone-map.
        (void)swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        return SwapchainColorMode::SdrToneMapped;
    }

    const HRESULT hrSdr = swapChain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    if (FAILED(hrSdr)) {
        return core::makeError(core::ErrorCode::RendererError,
                               "IDXGISwapChain3::SetColorSpace1(G22_P709) failed");
    }
    return SwapchainColorMode::SdrBt709Full;
}

} // namespace remoteplay::media
