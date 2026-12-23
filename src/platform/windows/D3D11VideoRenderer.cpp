#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/FramePacer.hpp"
#include "remoteplay/media/HdrSwapchainConfig.hpp"
#include "remoteplay/media/VideoRendererFactory.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "PresentCursor_ps.h"
#include "PresentCursor_vs.h"
#include "PresentFullscreen_vs.h"
#include "PresentYuvToRgb_Lanczos_ps.h"
#include "PresentYuvToRgb_ps.h"
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kSrvCacheCapacity = 16;
constexpr std::size_t kTimestampRingSize = 3;

struct alignas(16) PresentParamsCb {
    std::uint32_t inputFormatMode{0};
    std::uint32_t useBt2020{0};
    std::uint32_t fullRange{1};
    std::uint32_t is10BitMsb{0};
    std::uint32_t toneMapHdrToSdr{0};
    std::uint32_t exactTexelFetch{1};
    float chromaCenter{128.0F / 255.0F};
    float maxLuminanceNits{1000.0F};
    std::uint32_t integerScaleFactor{1};
    std::uint32_t srcWidth{1920};
    std::uint32_t srcHeight{1080};
    float viewportOriginX{0.0F};
    float viewportOriginY{0.0F};
    float pad0{0.0F};
    float pad1{0.0F};
    float pad2{0.0F};
};
static_assert(sizeof(PresentParamsCb) == 64, "PresentParamsCb must be 16-byte aligned (64 bytes)");

struct alignas(16) CursorParamsCb {
    float cursorX{0.0F};
    float cursorY{0.0F};
    float cursorW{0.0F};
    float cursorH{0.0F};
    float viewportW{1920.0F};
    float viewportH{1080.0F};
    std::uint32_t hdr10Active{0};
    float sdrWhiteNits{203.0F};
};
static_assert(sizeof(CursorParamsCb) == 32, "CursorParamsCb must be 16-byte aligned (32 bytes)");

struct CachedSrvEntry {
    ID3D11Texture2D* texturePtr{nullptr};
    ComPtr<ID3D11Texture2D> textureRef{};
    std::uint32_t subresourceIndex{0};
    core::PixelFormat pixelFormat{core::PixelFormat::Unknown};
    ComPtr<ID3D11ShaderResourceView> srv0{};
    ComPtr<ID3D11ShaderResourceView> srv1{};
    std::uint64_t lastUsedSeq{0};
};

struct GpuTimestampSlot {
    ComPtr<ID3D11Query> disjoint{};
    ComPtr<ID3D11Query> start{};
    ComPtr<ID3D11Query> end{};
    bool issued{false};
};

[[nodiscard]] DXGI_FORMAT chooseBackbufferFormat(const VideoRendererConfig& cfg) noexcept {
    if (cfg.useFloat16Backbuffer) {
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    if (cfg.enableHdr10 || cfg.prefer10BitOutput) {
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    }
    return DXGI_FORMAT_R8G8B8A8_UNORM;
}

class D3D11VideoRenderer final : public IVideoRenderer {
public:
    D3D11VideoRenderer() = default;
    ~D3D11VideoRenderer() override {
        shutdown();
    }

    core::Status initialize(core::NativeWindowHandle window, core::NativeGpuDeviceHandle gpuDevice,
                            const VideoRendererConfig& config) override {
        shutdown();

        if (!window.valid() || window.backend != core::WindowBackend::Win32Hwnd) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "D3D11VideoRenderer requires a valid Win32 HWND window handle");
        }
        if (!gpuDevice.valid() || gpuDevice.backend != core::GpuBackend::D3D11) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "D3D11VideoRenderer requires a valid D3D11 GPU device handle");
        }
        if (config.viewportWidth == 0U || config.viewportHeight == 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "VideoRendererConfig viewport dimensions must be non-zero");
        }

        hwnd_ = static_cast<HWND>(window.ptr);
        device_ = static_cast<ID3D11Device*>(gpuDevice.device);
        if (gpuDevice.immediateContext != nullptr) {
            context_ = static_cast<ID3D11DeviceContext*>(gpuDevice.immediateContext);
        } else {
            device_->GetImmediateContext(&context_);
        }
        if (!device_ || !context_) {
            shutdown();
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to acquire D3D11 device/context");
        }

        config_ = config;
        if (config_.scalingMode == VideoScalingMode::Native1to1 && !config_.requireNative1to1) {
            config_.scalingMode = VideoScalingMode::BilinearFit;
        }
        backbufferFormat_ = chooseBackbufferFormat(config_);

        if (auto scStatus = createFlipModelSwapChain(); !scStatus.has_value()) {
            shutdown();
            return scStatus;
        }
        if (auto pipeStatus = createPipelineObjects(); !pipeStatus.has_value()) {
            shutdown();
            return pipeStatus;
        }
        createTimestampQueries();

        framePacer_.reset();
        framePacer_.setTargetRefreshHz(config_.targetRefreshHz > 0.0 ? config_.targetRefreshHz
                                                                     : 120.0);

        initialized_ = true;
        stats_ = {};
        stats_.tearingActive = tearingActive_;
        stats_.hdr10Active = (activeColorMode_ == SwapchainColorMode::Hdr10Bt2020Pq);
        stats_.activeScalingMode = config_.scalingMode;
        stats_.activeFramePacingMode = config_.framePacingMode;

        RP_LOG_INFO(core::LogCategory::Render,
                    "Initialized D3D11 Flip-Model VideoRenderer ({}x{}, fmt={}, tearing={}, "
                    "waitableLatency=1, hdr10={})",
                    config_.viewportWidth, config_.viewportHeight,
                    static_cast<int>(backbufferFormat_), tearingActive_, stats_.hdr10Active);
        return {};
    }

    core::Status resize(std::uint32_t width, std::uint32_t height) override {
        if (!initialized_ || !swapChain_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "D3D11VideoRenderer is not initialized");
        }
        if (width == 0U || height == 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Resize dimensions must be non-zero");
        }
        if (width == config_.viewportWidth && height == config_.viewportHeight && backbufferRtv_) {
            return {};
        }

        return resizeSwapChainBuffers(width, height, backbufferFormat_);
    }

    core::Status present(const core::GpuVideoFrame& frame, const PresentHints& hints) override {
        if (!initialized_ || !swapChain_ || !backbufferRtv_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "D3D11VideoRenderer is not initialized");
        }
        if (!frame.surface.valid() || frame.surface.backend != core::GpuBackend::D3D11) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "D3D11VideoRenderer requires a valid D3D11 GpuVideoFrame");
        }

        const std::int64_t tStartUs = core::nowUs();

        // Wait on DXGI waitable object (MaxFrameLatency = 1) so CPU never queues ahead of scanout.
        if (frameLatencyWaitable_ != nullptr) {
            (void)::WaitForSingleObjectEx(frameLatencyWaitable_, 50U, FALSE);
        }

        // Apply/update DXGI swapchain HDR10 / SDR color space whenever stream colorSpace changes.
        if (!colorSpaceApplied_ || frame.colorSpace != lastColorSpace_) {
            const bool needHdr10Format =
                (frame.colorSpace.hdr.enabled ||
                 frame.colorSpace.transfer == core::TransferFunction::PqSt2084) &&
                backbufferFormat_ == DXGI_FORMAT_R8G8B8A8_UNORM;
            if (needHdr10Format) {
                if (auto upg = resizeSwapChainBuffers(config_.viewportWidth, config_.viewportHeight,
                                                      DXGI_FORMAT_R10G10B10A2_UNORM);
                    !upg.has_value()) {
                    return upg;
                }
            }

            auto csRes = applyDxgiSwapchainColorSpace(swapChain_.Get(), frame.colorSpace);
            if (csRes.has_value()) {
                activeColorMode_ = *csRes;
            } else {
                activeColorMode_ = SwapchainColorMode::SdrBt709Full;
            }
            lastColorSpace_ = frame.colorSpace;
            colorSpaceApplied_ = true;
            stats_.hdr10Active = (activeColorMode_ == SwapchainColorMode::Hdr10Bt2020Pq);
        }

        // Acquire cached SRV(s) for zero-copy VRAM texture (zero steady-state heap allocations).
        auto srvEntryRes = acquireSrvs(frame.surface);
        if (!srvEntryRes.has_value()) {
            return std::unexpected(std::move(srvEntryRes.error()));
        }
        const CachedSrvEntry* srvEntry = *srvEntryRes;

        // Populate shader parameters constant buffer
        PresentParamsCb cb{};
        switch (frame.surface.pixelFormat) {
        case core::PixelFormat::Yuv444P8:
            cb.inputFormatMode = 0U;
            cb.is10BitMsb = 0U;
            cb.chromaCenter = 128.0F / 255.0F;
            break;
        case core::PixelFormat::Yuv444P10:
            cb.inputFormatMode = 0U;
            cb.is10BitMsb = 1U;
            cb.chromaCenter = 512.0F / 1023.0F;
            break;
        case core::PixelFormat::Nv12:
            cb.inputFormatMode = 1U;
            cb.is10BitMsb = 0U;
            cb.chromaCenter = 128.0F / 255.0F;
            break;
        case core::PixelFormat::P010:
            cb.inputFormatMode = 1U;
            cb.is10BitMsb = 1U;
            cb.chromaCenter = 512.0F / 1023.0F;
            break;
        case core::PixelFormat::Ayuv:
            cb.inputFormatMode = 2U;
            cb.is10BitMsb = 0U;
            cb.chromaCenter = 128.0F / 255.0F;
            break;
        case core::PixelFormat::Y410:
            cb.inputFormatMode = 3U;
            cb.is10BitMsb = 0U;
            cb.chromaCenter = 512.0F / 1023.0F;
            break;
        case core::PixelFormat::Bgra8:
        case core::PixelFormat::Rgb10A2:
        case core::PixelFormat::Rgba16Float:
            cb.inputFormatMode = 4U;
            break;
        default:
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported GpuVideoFrame PixelFormat in D3D11VideoRenderer");
        }

        cb.useBt2020 = (frame.colorSpace.primaries == core::ColorPrimaries::Bt2020) ? 1U : 0U;
        cb.fullRange = (frame.colorSpace.range == core::ColorRange::Full) ? 1U : 0U;
        cb.toneMapHdrToSdr = (activeColorMode_ == SwapchainColorMode::SdrToneMapped) ? 1U : 0U;
        cb.maxLuminanceNits = (frame.colorSpace.hdr.maxLuminanceNits > 0.0F)
                                  ? frame.colorSpace.hdr.maxLuminanceNits
                                  : 1000.0F;

        // Compute viewport and exact scaling / bypass strategy (DEC-004)
        std::uint32_t integerScaleK = 1U;
        D3D11_VIEWPORT vp =
            computeViewport(frame.surface.width, frame.surface.height, integerScaleK);
        stats_.contentX = vp.TopLeftX;
        stats_.contentY = vp.TopLeftY;
        stats_.contentWidth = vp.Width;
        stats_.contentHeight = vp.Height;
        stats_.activeScalingMode = config_.scalingMode;
        stats_.activeFramePacingMode = config_.framePacingMode;

        const bool isExact1to1 = (frame.surface.width == config_.viewportWidth &&
                                  frame.surface.height == config_.viewportHeight);
        const bool isExactCentered1to1 = (config_.scalingMode == VideoScalingMode::Native1to1 &&
                                          frame.surface.width <= config_.viewportWidth &&
                                          frame.surface.height <= config_.viewportHeight);
        const bool isIntegerExact =
            (config_.scalingMode == VideoScalingMode::IntegerScale && integerScaleK >= 1U &&
             frame.surface.width * integerScaleK <= config_.viewportWidth &&
             frame.surface.height * integerScaleK <= config_.viewportHeight);
        const bool useExactTexelFetch = (isExact1to1 || isExactCentered1to1 || isIntegerExact);
        const bool useLanczosShader =
            (!useExactTexelFetch && config_.scalingMode == VideoScalingMode::Lanczos &&
             pixelShaderLanczos_ != nullptr);

        cb.exactTexelFetch = useExactTexelFetch ? 1U : 0U;
        cb.integerScaleFactor = isIntegerExact ? integerScaleK : 1U;
        cb.srcWidth = frame.surface.width;
        cb.srcHeight = frame.surface.height;
        cb.viewportOriginX = vp.TopLeftX;
        cb.viewportOriginY = vp.TopLeftY;
        stats_.exactPixelBypassActive = useExactTexelFetch;

        D3D11_MAPPED_SUBRESOURCE mappedCb{};
        if (FAILED(
                context_->Map(constantBuffer_.Get(), 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mappedCb))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to map PresentParams constant buffer");
        }
        std::memcpy(mappedCb.pData, &cb, sizeof(cb));
        context_->Unmap(constantBuffer_.Get(), 0U);

        ID3D11RenderTargetView* rtv = backbufferRtv_.Get();
        context_->OMSetRenderTargets(1U, &rtv, nullptr);
        if (!isExact1to1) {
            constexpr float kBlack[4] = {0.0F, 0.0F, 0.0F, 1.0F};
            context_->ClearRenderTargetView(rtv, kBlack);
        }

        pollTimestampQueries();
        auto& tsSlot = tsRing_[tsWriteIdx_];
        const bool canTime = (!tsSlot.issued && tsSlot.disjoint && tsSlot.start && tsSlot.end);
        if (canTime) {
            context_->Begin(tsSlot.disjoint.Get());
            context_->End(tsSlot.start.Get());
        }

        context_->RSSetViewports(1U, &vp);
        context_->RSSetState(rasterizerState_.Get());
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        context_->VSSetShader(vertexShader_.Get(), nullptr, 0U);
        context_->PSSetShader(useLanczosShader ? pixelShaderLanczos_.Get() : pixelShader_.Get(),
                              nullptr, 0U);
        ID3D11Buffer* cbPtr = constantBuffer_.Get();
        context_->PSSetConstantBuffers(0U, 1U, &cbPtr);

        std::array<ID3D11ShaderResourceView*, 2> srvs = {srvEntry->srv0.Get(),
                                                         srvEntry->srv1.Get()};
        context_->PSSetShaderResources(0U, 2U, srvs.data());
        std::array<ID3D11SamplerState*, 2> samplers = {pointSampler_.Get(), linearSampler_.Get()};
        context_->PSSetSamplers(0U, 2U, samplers.data());

        // Single fullscreen triangle draw (zero vertex buffer)
        context_->Draw(3U, 0U);

        if (canTime) {
            context_->End(tsSlot.end.Get());
            context_->End(tsSlot.disjoint.Get());
            tsSlot.issued = true;
            tsWriteIdx_ = (tsWriteIdx_ + 1U) % kTimestampRingSize;
        }

        // Immediately unbind SRVs to avoid D3D11VA / NVDEC decoder write hazards on next frame.
        constexpr std::array<ID3D11ShaderResourceView*, 2> kNullSrvs = {nullptr, nullptr};
        context_->PSSetShaderResources(0U, 2U, kNullSrvs.data());

        // Same-pass GPU hardware cursor sprite overlay (zero compositor copies, HDR10 aware)
        stats_.gpuCursorRendered =
            drawGpuCursorSprite(frame.surface.width, frame.surface.height, vp, rtv);

        // Render Dear ImGui / HUD overlay directly into the bound backbuffer RTV (0 extra copies).
        if (hints.renderOverlayHud && overlayCallback_) {
            D3D11_VIEWPORT fullVp{};
            fullVp.Width = static_cast<float>(config_.viewportWidth);
            fullVp.Height = static_cast<float>(config_.viewportHeight);
            fullVp.MaxDepth = 1.0F;
            context_->RSSetViewports(1U, &fullVp);
            context_->OMSetRenderTargets(1U, &rtv, nullptr);

            const OverlayRenderTarget target{
                .nativeDevice = device_.Get(),
                .nativeContext = context_.Get(),
                .renderTargetView = rtv,
                .backBufferTexture = backbufferTex_.Get(),
                .width = config_.viewportWidth,
                .height = config_.viewportHeight,
                .hdr10Active = stats_.hdr10Active,
            };
            overlayCallback_(target);
        }

        // Optional high-resolution smooth fixed-refresh pacing (DEC-004)
        if (config_.framePacingMode == FramePacingMode::SmoothFixedRefresh) {
            (void)framePacer_.waitForNextSlot();
        }

        // DXGI forbids DXGI_PRESENT_ALLOW_TEARING during Exclusive Fullscreen (SetFullscreenState).
        const bool useTearingFlip =
            (tearingActive_ && !exclusiveFullscreenActive_ && hints.allowTearing);
        const UINT syncInterval = useTearingFlip ? 0U : 1U;
        const UINT presentFlags = useTearingFlip ? DXGI_PRESENT_ALLOW_TEARING : 0U;

        const HRESULT hrPresent = swapChain_->Present(syncInterval, presentFlags);
        const std::int64_t tEndUs = core::nowUs();
        framePacer_.recordPresentTimestamp(tEndUs);

        if (FAILED(hrPresent)) {
            if (hrPresent == DXGI_ERROR_DEVICE_REMOVED || hrPresent == DXGI_ERROR_DEVICE_RESET) {
                return core::makeError(core::ErrorCode::GpuDeviceLost,
                                       "DXGI Present failed: GPU device removed or reset");
            }
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGISwapChain::Present failed");
        }

        ++stats_.presentedFrames;
        stats_.blanked = false;
        stats_.lastPresentSubmitMs = static_cast<double>(tEndUs - tStartUs) / 1000.0;
        stats_.lastFrameIntervalMs = framePacer_.lastFrameIntervalMs();
        stats_.frameTimeJitterMs = framePacer_.frameTimeJitterMs();
        return {};
    }

    core::Status presentBlank(const PresentHints& hints) override {
        if (!initialized_ || !swapChain_ || !backbufferRtv_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "D3D11VideoRenderer is not initialized");
        }

        if (frameLatencyWaitable_ != nullptr) {
            (void)::WaitForSingleObjectEx(frameLatencyWaitable_, 50U, FALSE);
        }

        ID3D11RenderTargetView* rtv = backbufferRtv_.Get();
        constexpr float kBlack[4] = {0.0F, 0.0F, 0.0F, 1.0F};
        context_->OMSetRenderTargets(1U, &rtv, nullptr);
        context_->ClearRenderTargetView(rtv, kBlack);

        if (hints.renderOverlayHud && overlayCallback_) {
            D3D11_VIEWPORT fullVp{};
            fullVp.Width = static_cast<float>(config_.viewportWidth);
            fullVp.Height = static_cast<float>(config_.viewportHeight);
            fullVp.MaxDepth = 1.0F;
            context_->RSSetViewports(1U, &fullVp);
            context_->OMSetRenderTargets(1U, &rtv, nullptr);

            const OverlayRenderTarget target{
                .nativeDevice = device_.Get(),
                .nativeContext = context_.Get(),
                .renderTargetView = rtv,
                .backBufferTexture = backbufferTex_.Get(),
                .width = config_.viewportWidth,
                .height = config_.viewportHeight,
                .hdr10Active = stats_.hdr10Active,
            };
            overlayCallback_(target);
        }

        const bool useTearingFlip =
            (tearingActive_ && !exclusiveFullscreenActive_ && hints.allowTearing);
        const UINT syncInterval = useTearingFlip ? 0U : 1U;
        const UINT presentFlags = useTearingFlip ? DXGI_PRESENT_ALLOW_TEARING : 0U;

        const HRESULT hrPresent = swapChain_->Present(syncInterval, presentFlags);
        if (FAILED(hrPresent)) {
            if (hrPresent == DXGI_ERROR_DEVICE_REMOVED || hrPresent == DXGI_ERROR_DEVICE_RESET) {
                return core::makeError(core::ErrorCode::GpuDeviceLost,
                                       "DXGI PresentBlank failed: GPU device removed or reset");
            }
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGISwapChain::Present (blank) failed");
        }

        stats_.blanked = true;
        return {};
    }

    core::Status setExclusiveFullscreen(bool enabled) override {
        if (!initialized_ || !swapChain_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "D3D11VideoRenderer is not initialized");
        }
        if (enabled == exclusiveFullscreenActive_) {
            return {};
        }

        const HRESULT hr = swapChain_->SetFullscreenState(enabled ? TRUE : FALSE, nullptr);
        if (FAILED(hr)) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGISwapChain::SetFullscreenState failed");
        }
        exclusiveFullscreenActive_ = enabled;
        stats_.exclusiveFullscreenActive = enabled;
        return {};
    }

    void updateCursor(const core::CursorMetadata& cursor) noexcept override {
        latestCursor_ = cursor;
    }

    void updateCursorShape(const core::CursorShapeData& shape) noexcept override {
        if (!initialized_ || !device_ || shape.width == 0U || shape.height == 0U) {
            return;
        }
        const std::size_t expectedBytes = static_cast<std::size_t>(shape.width) * shape.height * 4U;
        if (shape.bgraPixels.size() < expectedBytes) {
            return;
        }
        if (shape.shapeHash != 0U && shape.shapeHash == cursorShapeHash_ && cursorSrv_) {
            cursorHotspotX_ = shape.hotspotX;
            cursorHotspotY_ = shape.hotspotY;
            return;
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = shape.width;
        desc.Height = shape.height;
        desc.MipLevels = 1U;
        desc.ArraySize = 1U;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = shape.bgraPixels.data();
        init.SysMemPitch = shape.width * 4U;

        ComPtr<ID3D11Texture2D> newTex;
        ComPtr<ID3D11ShaderResourceView> newSrv;
        if (SUCCEEDED(device_->CreateTexture2D(&desc, &init, &newTex)) &&
            SUCCEEDED(device_->CreateShaderResourceView(newTex.Get(), nullptr, &newSrv))) {
            cursorTex_ = std::move(newTex);
            cursorSrv_ = std::move(newSrv);
            cursorWidth_ = shape.width;
            cursorHeight_ = shape.height;
            cursorHotspotX_ = shape.hotspotX;
            cursorHotspotY_ = shape.hotspotY;
            cursorShapeHash_ = shape.shapeHash;
        }
    }

    void setScalingMode(VideoScalingMode mode) noexcept override {
        config_.scalingMode = mode;
        config_.requireNative1to1 = (mode == VideoScalingMode::Native1to1);
        stats_.activeScalingMode = mode;
    }

    void setFramePacingMode(FramePacingMode mode, double targetRefreshHz) noexcept override {
        config_.framePacingMode = mode;
        stats_.activeFramePacingMode = mode;
        if (targetRefreshHz > 0.0) {
            config_.targetRefreshHz = targetRefreshHz;
            framePacer_.setTargetRefreshHz(targetRefreshHz);
        }
        framePacer_.reset();
    }

    void setOverlayCallback(OverlayRenderCallback callback) override {
        overlayCallback_ = std::move(callback);
    }

    RendererStats stats() const noexcept override {
        return stats_;
    }

    void shutdown() noexcept override {
        overlayCallback_ = nullptr;
        clearSrvCache();
        for (auto& slot : tsRing_) {
            slot = {};
        }

        if (context_) {
            context_->ClearState();
            context_->Flush();
        }

        if (swapChain_ && exclusiveFullscreenActive_) {
            (void)swapChain_->SetFullscreenState(FALSE, nullptr);
            exclusiveFullscreenActive_ = false;
        }

        backbufferRtv_.Reset();
        backbufferTex_.Reset();

        if (frameLatencyWaitable_ != nullptr) {
            ::CloseHandle(frameLatencyWaitable_);
            frameLatencyWaitable_ = nullptr;
        }

        swapChain_.Reset();
        cursorSrv_.Reset();
        cursorTex_.Reset();
        cursorBlendState_.Reset();
        cursorCb_.Reset();
        cursorPs_.Reset();
        cursorVs_.Reset();
        rasterizerState_.Reset();
        linearSampler_.Reset();
        pointSampler_.Reset();
        constantBuffer_.Reset();
        pixelShaderLanczos_.Reset();
        pixelShader_.Reset();
        vertexShader_.Reset();
        context_.Reset();
        device_.Reset();
        framePacer_.reset();
        cursorWidth_ = 0U;
        cursorHeight_ = 0U;
        cursorHotspotX_ = 0;
        cursorHotspotY_ = 0;
        cursorShapeHash_ = 0U;

        hwnd_ = nullptr;
        config_ = {};
        lastColorSpace_ = {};
        latestCursor_ = {};
        stats_ = {};
        backbufferFormat_ = DXGI_FORMAT_R10G10B10A2_UNORM;
        swapChainFlags_ = 0U;
        activeColorMode_ = SwapchainColorMode::SdrBt709Full;
        tearingActive_ = false;
        exclusiveFullscreenActive_ = false;
        colorSpaceApplied_ = false;
        srvUseCounter_ = 0U;
        tsWriteIdx_ = 0U;
        initialized_ = false;
    }

private:
    [[nodiscard]] core::Status createFlipModelSwapChain() {
        ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(device_.As(&dxgiDev))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to query IDXGIDevice from D3D11 device");
        }
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgiDev->GetAdapter(&adapter))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to query IDXGIAdapter from IDXGIDevice");
        }
        ComPtr<IDXGIFactory2> factory2;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2)))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to query IDXGIFactory2 from IDXGIAdapter");
        }

        BOOL allowTearing = FALSE;
        ComPtr<IDXGIFactory5> factory5;
        if (SUCCEEDED(factory2.As(&factory5))) {
            (void)factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allowTearing,
                                                sizeof(allowTearing));
        }

        tearingActive_ = (allowTearing == TRUE && config_.allowTearingVrr);
        swapChainFlags_ = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT |
                          (tearingActive_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0U);

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = config_.viewportWidth;
        scDesc.Height = config_.viewportHeight;
        scDesc.Format = backbufferFormat_;
        scDesc.Stereo = FALSE;
        scDesc.SampleDesc.Count = 1U;
        scDesc.SampleDesc.Quality = 0U;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2U;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        scDesc.Flags = swapChainFlags_;

        ComPtr<IDXGISwapChain1> sc1;
        HRESULT hr =
            factory2->CreateSwapChainForHwnd(device_.Get(), hwnd_, &scDesc, nullptr, nullptr, &sc1);
        if (FAILED(hr) && backbufferFormat_ != DXGI_FORMAT_R8G8B8A8_UNORM) {
            // Fallback to 8-bit flip-model if 10-bit/FP16 creation fails on legacy virtual adapter
            backbufferFormat_ = DXGI_FORMAT_R8G8B8A8_UNORM;
            scDesc.Format = backbufferFormat_;
            hr = factory2->CreateSwapChainForHwnd(device_.Get(), hwnd_, &scDesc, nullptr, nullptr,
                                                  &sc1);
        }
        if (FAILED(hr) || !sc1) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGIFactory2::CreateSwapChainForHwnd (FLIP_DISCARD) failed");
        }

        (void)factory2->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

        if (FAILED(sc1.As(&swapChain_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to query IDXGISwapChain4");
        }

        // Strict latency = 1 frame waitable handle
        (void)swapChain_->SetMaximumFrameLatency(1U);
        frameLatencyWaitable_ = swapChain_->GetFrameLatencyWaitableObject();

        // Initialize baseline color space cleanly
        const core::ColorSpaceInfo initColor = config_.enableHdr10
                                                   ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                                                   : core::ColorSpaceInfo::sdrBt709Full444();
        if (auto csRes = applyDxgiSwapchainColorSpace(swapChain_.Get(), initColor);
            csRes.has_value()) {
            activeColorMode_ = *csRes;
        }

        return createBackbufferRtv();
    }

    [[nodiscard]] core::Status createBackbufferRtv() {
        backbufferRtv_.Reset();
        backbufferTex_.Reset();

        if (FAILED(swapChain_->GetBuffer(0U, IID_PPV_ARGS(&backbufferTex_)))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGISwapChain::GetBuffer(0) failed");
        }
        if (FAILED(
                device_->CreateRenderTargetView(backbufferTex_.Get(), nullptr, &backbufferRtv_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "ID3D11Device::CreateRenderTargetView failed");
        }
        return {};
    }

    [[nodiscard]] core::Status resizeSwapChainBuffers(std::uint32_t width, std::uint32_t height,
                                                      DXGI_FORMAT format) {
        context_->OMSetRenderTargets(0U, nullptr, nullptr);
        backbufferRtv_.Reset();
        backbufferTex_.Reset();
        context_->Flush();

        const HRESULT hr = swapChain_->ResizeBuffers(2U, width, height, format, swapChainFlags_);
        if (FAILED(hr)) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGISwapChain::ResizeBuffers failed");
        }

        config_.viewportWidth = width;
        config_.viewportHeight = height;
        backbufferFormat_ = format;
        colorSpaceApplied_ = false;
        ++stats_.resizeCount;
        return createBackbufferRtv();
    }

    [[nodiscard]] core::Status createPipelineObjects() {
        if (FAILED(device_->CreateVertexShader(g_vsPresentFullscreen, sizeof(g_vsPresentFullscreen),
                                               nullptr, &vertexShader_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateVertexShader(PresentFullscreen) failed");
        }
        if (FAILED(device_->CreatePixelShader(g_psPresentYuvToRgb, sizeof(g_psPresentYuvToRgb),
                                              nullptr, &pixelShader_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreatePixelShader(PresentYuvToRgb) failed");
        }
        if (FAILED(device_->CreatePixelShader(g_psPresentYuvToRgbLanczos,
                                              sizeof(g_psPresentYuvToRgbLanczos), nullptr,
                                              &pixelShaderLanczos_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreatePixelShader(PresentYuvToRgbLanczos) failed");
        }
        if (FAILED(device_->CreateVertexShader(g_vsPresentCursor, sizeof(g_vsPresentCursor),
                                               nullptr, &cursorVs_)) ||
            FAILED(device_->CreatePixelShader(g_psPresentCursor, sizeof(g_psPresentCursor), nullptr,
                                              &cursorPs_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateShader(PresentCursor) failed");
        }

        D3D11_BUFFER_DESC cursorCbDesc{};
        cursorCbDesc.ByteWidth = sizeof(CursorParamsCb);
        cursorCbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cursorCbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cursorCbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cursorCbDesc, nullptr, &cursorCb_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateBuffer(CursorParamsCb) failed");
        }

        D3D11_BLEND_DESC blendDesc{};
        blendDesc.RenderTarget[0].BlendEnable = TRUE;
        blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(device_->CreateBlendState(&blendDesc, &cursorBlendState_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateBlendState(cursor) failed");
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(PresentParamsCb);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &constantBuffer_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateBuffer(PresentParamsCb) failed");
        }

        D3D11_SAMPLER_DESC sampDesc{};
        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device_->CreateSamplerState(&sampDesc, &pointSampler_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateSamplerState(point) failed");
        }

        sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        if (FAILED(device_->CreateSamplerState(&sampDesc, &linearSampler_))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateSamplerState(linear) failed");
        }

        D3D11_RASTERIZER_DESC rastDesc{};
        rastDesc.FillMode = D3D11_FILL_SOLID;
        rastDesc.CullMode = D3D11_CULL_NONE;
        rastDesc.DepthClipEnable = FALSE;
        if (FAILED(device_->CreateRasterizerState(&rastDesc, &rasterizerState_))) {
            return core::makeError(core::ErrorCode::RendererError, "CreateRasterizerState failed");
        }

        return {};
    }

    void createTimestampQueries() noexcept {
        D3D11_QUERY_DESC qDisjoint{};
        qDisjoint.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        D3D11_QUERY_DESC qTs{};
        qTs.Query = D3D11_QUERY_TIMESTAMP;
        for (auto& slot : tsRing_) {
            (void)device_->CreateQuery(&qDisjoint, &slot.disjoint);
            (void)device_->CreateQuery(&qTs, &slot.start);
            (void)device_->CreateQuery(&qTs, &slot.end);
            slot.issued = false;
        }
        tsWriteIdx_ = 0U;
    }

    void pollTimestampQueries() noexcept {
        for (auto& slot : tsRing_) {
            if (!slot.issued) {
                continue;
            }
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
            if (context_->GetData(slot.disjoint.Get(), &disjointData, sizeof(disjointData),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                continue;
            }
            UINT64 t0 = 0U;
            UINT64 t1 = 0U;
            if (context_->GetData(slot.start.Get(), &t0, sizeof(t0),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                context_->GetData(slot.end.Get(), &t1, sizeof(t1),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                continue;
            }
            slot.issued = false;
            if (disjointData.Disjoint == FALSE && disjointData.Frequency > 0U && t1 >= t0) {
                stats_.lastGpuShaderMs = static_cast<double>(t1 - t0) * 1000.0 /
                                         static_cast<double>(disjointData.Frequency);
            }
        }
    }

    [[nodiscard]] bool drawGpuCursorSprite(std::uint32_t srcW, std::uint32_t srcH,
                                           const D3D11_VIEWPORT& contentVp,
                                           ID3D11RenderTargetView* rtv) noexcept {
        if (!config_.enableGpuCursorOverlay || !latestCursor_.visible || !cursorSrv_ ||
            !cursorVs_ || !cursorPs_ || !cursorCb_ || !cursorBlendState_ || cursorWidth_ == 0U ||
            cursorHeight_ == 0U || srcW == 0U || srcH == 0U) {
            return false;
        }

        const float scaleX = contentVp.Width / static_cast<float>(srcW);
        const float scaleY = contentVp.Height / static_cast<float>(srcH);
        const std::int32_t hotX =
            (latestCursor_.hotspotX != 0) ? latestCursor_.hotspotX : cursorHotspotX_;
        const std::int32_t hotY =
            (latestCursor_.hotspotY != 0) ? latestCursor_.hotspotY : cursorHotspotY_;

        CursorParamsCb ccb{};
        ccb.cursorX = contentVp.TopLeftX + (static_cast<float>(latestCursor_.x - hotX) * scaleX);
        ccb.cursorY = contentVp.TopLeftY + (static_cast<float>(latestCursor_.y - hotY) * scaleY);
        ccb.cursorW = static_cast<float>(cursorWidth_) * scaleX;
        ccb.cursorH = static_cast<float>(cursorHeight_) * scaleY;
        ccb.viewportW = static_cast<float>(config_.viewportWidth);
        ccb.viewportH = static_cast<float>(config_.viewportHeight);
        ccb.hdr10Active = stats_.hdr10Active ? 1U : 0U;
        ccb.sdrWhiteNits = 203.0F;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(cursorCb_.Get(), 0U, D3D11_MAP_WRITE_DISCARD, 0U, &mapped))) {
            return false;
        }
        std::memcpy(mapped.pData, &ccb, sizeof(ccb));
        context_->Unmap(cursorCb_.Get(), 0U);

        D3D11_VIEWPORT fullVp{};
        fullVp.Width = static_cast<float>(config_.viewportWidth);
        fullVp.Height = static_cast<float>(config_.viewportHeight);
        fullVp.MaxDepth = 1.0F;
        context_->RSSetViewports(1U, &fullVp);
        context_->OMSetRenderTargets(1U, &rtv, nullptr);
        constexpr float kBlendFactor[4] = {0.0F, 0.0F, 0.0F, 0.0F};
        context_->OMSetBlendState(cursorBlendState_.Get(), kBlendFactor, 0xFFFFFFFFU);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);

        ID3D11Buffer* ccbPtr = cursorCb_.Get();
        context_->VSSetShader(cursorVs_.Get(), nullptr, 0U);
        context_->VSSetConstantBuffers(0U, 1U, &ccbPtr);
        context_->PSSetShader(cursorPs_.Get(), nullptr, 0U);
        context_->PSSetConstantBuffers(0U, 1U, &ccbPtr);

        ID3D11ShaderResourceView* srvPtr = cursorSrv_.Get();
        context_->PSSetShaderResources(0U, 1U, &srvPtr);
        ID3D11SamplerState* sampPtr =
            (std::fabs(scaleX - 1.0F) < 0.01F && std::fabs(scaleY - 1.0F) < 0.01F)
                ? pointSampler_.Get()
                : linearSampler_.Get();
        context_->PSSetSamplers(0U, 1U, &sampPtr);

        context_->Draw(4U, 0U);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        context_->PSSetShaderResources(0U, 1U, &nullSrv);
        context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFFU);
        return true;
    }

    [[nodiscard]] D3D11_VIEWPORT computeViewport(std::uint32_t srcW, std::uint32_t srcH,
                                                 std::uint32_t& outIntegerK) const noexcept {
        D3D11_VIEWPORT vp{};
        vp.MinDepth = 0.0F;
        vp.MaxDepth = 1.0F;
        outIntegerK = 1U;

        const float dstW = static_cast<float>(config_.viewportWidth);
        const float dstH = static_cast<float>(config_.viewportHeight);
        if (srcW == 0U || srcH == 0U ||
            (srcW == config_.viewportWidth && srcH == config_.viewportHeight)) {
            vp.TopLeftX = 0.0F;
            vp.TopLeftY = 0.0F;
            vp.Width = dstW;
            vp.Height = dstH;
            return vp;
        }

        if (config_.scalingMode == VideoScalingMode::Native1to1 && srcW <= config_.viewportWidth &&
            srcH <= config_.viewportHeight) {
            vp.Width = static_cast<float>(srcW);
            vp.Height = static_cast<float>(srcH);
            vp.TopLeftX = static_cast<float>((config_.viewportWidth - srcW) / 2U);
            vp.TopLeftY = static_cast<float>((config_.viewportHeight - srcH) / 2U);
            return vp;
        }

        if (config_.scalingMode == VideoScalingMode::IntegerScale &&
            srcW <= config_.viewportWidth && srcH <= config_.viewportHeight) {
            const std::uint32_t kx = config_.viewportWidth / srcW;
            const std::uint32_t ky = config_.viewportHeight / srcH;
            outIntegerK = std::max(1U, std::min(kx, ky));
            const std::uint32_t scaledW = srcW * outIntegerK;
            const std::uint32_t scaledH = srcH * outIntegerK;
            vp.Width = static_cast<float>(scaledW);
            vp.Height = static_cast<float>(scaledH);
            vp.TopLeftX = static_cast<float>((config_.viewportWidth - scaledW) / 2U);
            vp.TopLeftY = static_cast<float>((config_.viewportHeight - scaledH) / 2U);
            return vp;
        }

        const float srcAspect = static_cast<float>(srcW) / static_cast<float>(srcH);
        const float dstAspect = dstW / dstH;
        if (srcAspect > dstAspect) {
            vp.Width = dstW;
            vp.Height = std::round(dstW / srcAspect);
            vp.TopLeftX = 0.0F;
            vp.TopLeftY = std::floor((dstH - vp.Height) * 0.5F);
        } else {
            vp.Height = dstH;
            vp.Width = std::round(dstH * srcAspect);
            vp.TopLeftX = std::floor((dstW - vp.Width) * 0.5F);
            vp.TopLeftY = 0.0F;
        }
        return vp;
    }

    void clearSrvCache() noexcept {
        for (auto& e : srvCache_) {
            e = {};
        }
        srvUseCounter_ = 0U;
    }

    [[nodiscard]] core::Result<const CachedSrvEntry*>
    acquireSrvs(const core::NativeGpuTextureHandle& surface) {
        auto* tex = static_cast<ID3D11Texture2D*>(surface.texture);
        ++srvUseCounter_;

        std::size_t freeIdx = kSrvCacheCapacity;
        std::size_t lruIdx = 0U;
        std::uint64_t oldest = UINT64_MAX;

        for (std::size_t i = 0; i < kSrvCacheCapacity; ++i) {
            auto& e = srvCache_[i];
            if (e.texturePtr != nullptr) {
                if (e.texturePtr == tex && e.subresourceIndex == surface.subresourceIndex &&
                    e.pixelFormat == surface.pixelFormat) {
                    e.lastUsedSeq = srvUseCounter_;
                    return &e;
                }
                if (e.lastUsedSeq < oldest) {
                    oldest = e.lastUsedSeq;
                    lruIdx = i;
                }
            } else if (freeIdx == kSrvCacheCapacity) {
                freeIdx = i;
            }
        }

        const std::size_t targetIdx = (freeIdx < kSrvCacheCapacity) ? freeIdx : lruIdx;
        auto& slot = srvCache_[targetIdx];
        slot = {};

        D3D11_SHADER_RESOURCE_VIEW_DESC desc0{};
        desc0.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        desc0.Texture2DArray.MostDetailedMip = 0U;
        desc0.Texture2DArray.MipLevels = 1U;
        desc0.Texture2DArray.FirstArraySlice = surface.subresourceIndex;
        desc0.Texture2DArray.ArraySize = 1U;

        bool needPlane1 = false;
        D3D11_SHADER_RESOURCE_VIEW_DESC desc1 = desc0;

        switch (surface.pixelFormat) {
        case core::PixelFormat::Yuv444P8:
            desc0.Format = DXGI_FORMAT_R8_UNORM;
            desc0.Texture2DArray.FirstArraySlice = 0U;
            desc0.Texture2DArray.ArraySize = 3U;
            break;
        case core::PixelFormat::Yuv444P10:
            desc0.Format = DXGI_FORMAT_R16_UNORM;
            desc0.Texture2DArray.FirstArraySlice = 0U;
            desc0.Texture2DArray.ArraySize = 3U;
            break;
        case core::PixelFormat::Nv12:
            desc0.Format = DXGI_FORMAT_R8_UNORM;
            desc1.Format = DXGI_FORMAT_R8G8_UNORM;
            needPlane1 = true;
            break;
        case core::PixelFormat::P010:
            desc0.Format = DXGI_FORMAT_R16_UNORM;
            desc1.Format = DXGI_FORMAT_R16G16_UNORM;
            needPlane1 = true;
            break;
        case core::PixelFormat::Ayuv:
            desc0.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            break;
        case core::PixelFormat::Y410:
        case core::PixelFormat::Rgb10A2:
            desc0.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            break;
        case core::PixelFormat::Bgra8:
            desc0.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            break;
        case core::PixelFormat::Rgba16Float:
            desc0.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
            break;
        default:
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported PixelFormat for D3D11VideoRenderer SRV creation");
        }

        if (FAILED(device_->CreateShaderResourceView(tex, &desc0, &slot.srv0))) {
            return core::makeError(
                core::ErrorCode::RendererError,
                "CreateShaderResourceView(plane 0) failed in D3D11VideoRenderer");
        }
        if (needPlane1 && FAILED(device_->CreateShaderResourceView(tex, &desc1, &slot.srv1))) {
            slot = {};
            return core::makeError(
                core::ErrorCode::RendererError,
                "CreateShaderResourceView(plane 1) failed in D3D11VideoRenderer");
        }

        slot.texturePtr = tex;
        slot.textureRef = tex;
        slot.subresourceIndex = surface.subresourceIndex;
        slot.pixelFormat = surface.pixelFormat;
        slot.lastUsedSeq = srvUseCounter_;
        return &slot;
    }

    HWND hwnd_{nullptr};
    ComPtr<ID3D11Device> device_{};
    ComPtr<ID3D11DeviceContext> context_{};
    ComPtr<IDXGISwapChain4> swapChain_{};
    ComPtr<ID3D11Texture2D> backbufferTex_{};
    ComPtr<ID3D11RenderTargetView> backbufferRtv_{};
    HANDLE frameLatencyWaitable_{nullptr};

    ComPtr<ID3D11VertexShader> vertexShader_{};
    ComPtr<ID3D11PixelShader> pixelShader_{};
    ComPtr<ID3D11PixelShader> pixelShaderLanczos_{};
    ComPtr<ID3D11Buffer> constantBuffer_{};
    ComPtr<ID3D11SamplerState> pointSampler_{};
    ComPtr<ID3D11SamplerState> linearSampler_{};
    ComPtr<ID3D11RasterizerState> rasterizerState_{};

    ComPtr<ID3D11VertexShader> cursorVs_{};
    ComPtr<ID3D11PixelShader> cursorPs_{};
    ComPtr<ID3D11Buffer> cursorCb_{};
    ComPtr<ID3D11BlendState> cursorBlendState_{};
    ComPtr<ID3D11Texture2D> cursorTex_{};
    ComPtr<ID3D11ShaderResourceView> cursorSrv_{};
    std::uint32_t cursorWidth_{0U};
    std::uint32_t cursorHeight_{0U};
    std::int32_t cursorHotspotX_{0};
    std::int32_t cursorHotspotY_{0};
    std::uint64_t cursorShapeHash_{0U};

    FramePacer framePacer_{};

    VideoRendererConfig config_{};
    DXGI_FORMAT backbufferFormat_{DXGI_FORMAT_R10G10B10A2_UNORM};
    UINT swapChainFlags_{0U};
    SwapchainColorMode activeColorMode_{SwapchainColorMode::SdrBt709Full};
    core::ColorSpaceInfo lastColorSpace_{};
    core::CursorMetadata latestCursor_{};
    bool tearingActive_{false};
    bool exclusiveFullscreenActive_{false};
    bool colorSpaceApplied_{false};

    std::array<CachedSrvEntry, kSrvCacheCapacity> srvCache_{};
    std::uint64_t srvUseCounter_{0U};

    std::array<GpuTimestampSlot, kTimestampRingSize> tsRing_{};
    std::size_t tsWriteIdx_{0U};

    OverlayRenderCallback overlayCallback_{};
    RendererStats stats_{};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoRenderer> createPlatformVideoRenderer() {
    return std::make_unique<D3D11VideoRenderer>();
}

} // namespace remoteplay::media
