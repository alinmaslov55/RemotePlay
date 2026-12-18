#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"

#include <array>
#include <mutex>
#include <vector>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kTextureRingSize = 3;

void ensureCaptureDpiAwareness() noexcept {
    static std::once_flag once;
    std::call_once(once, []() noexcept {
        (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    });
}

[[nodiscard]] std::int64_t qpcTicksToUs(std::int64_t ticks) noexcept {
    static const std::int64_t freq = []() noexcept {
        LARGE_INTEGER li{};
        ::QueryPerformanceFrequency(&li);
        return li.QuadPart > 0 ? static_cast<std::int64_t>(li.QuadPart) : 10000000LL;
    }();
    const std::int64_t wholeSec = ticks / freq;
    const std::int64_t remTicks = ticks % freq;
    return wholeSec * 1000000LL + (remTicks * 1000000LL) / freq;
}

[[nodiscard]] core::PixelFormat mapDxgiFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return core::PixelFormat::Bgra8;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return core::PixelFormat::Rgba16Float;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return core::PixelFormat::Rgb10A2;
    default:
        return core::PixelFormat::Unknown;
    }
}

[[nodiscard]] core::ColorSpaceInfo queryOutputColorSpace(IDXGIOutput* output) noexcept {
    ComPtr<IDXGIOutput6> output6;
    if (output == nullptr || FAILED(output->QueryInterface(IID_PPV_ARGS(&output6)))) {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }

    DXGI_OUTPUT_DESC1 desc1{};
    if (FAILED(output6->GetDesc1(&desc1))) {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }

    if (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
        auto hdr = core::ColorSpaceInfo::hdr10Bt2020Full444();
        hdr.hdr.minLuminanceNits = desc1.MinLuminance;
        hdr.hdr.maxLuminanceNits = desc1.MaxLuminance > 0.0F ? desc1.MaxLuminance : 1000.0F;
        hdr.hdr.maxFrameAverageLightLevel = static_cast<std::uint16_t>(
            desc1.MaxFullFrameLuminance > 0.0F ? desc1.MaxFullFrameLuminance : 400.0F);
        hdr.hdr.maxContentLightLevel = static_cast<std::uint16_t>(hdr.hdr.maxLuminanceNits);
        return hdr;
    }

    auto sdr = core::ColorSpaceInfo::sdrBt709Full444();
    if (desc1.BitsPerColor >= 10U) {
        sdr.bitDepth = 10U;
    }
    return sdr;
}

class DxgiDesktopDuplication final : public IVideoCapture {
public:
    DxgiDesktopDuplication() = default;
    ~DxgiDesktopDuplication() override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                            const VideoCaptureConfig& config) override {
        ensureCaptureDpiAwareness();
        shutdown();

        if (!gpuDevice.valid() || gpuDevice.backend != core::GpuBackend::D3D11 ||
            gpuDevice.immediateContext == nullptr) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "DxgiDesktopDuplication requires a valid D3D11 "
                                   "NativeGpuDeviceHandle with immediateContext");
        }

        device_ = static_cast<ID3D11Device*>(gpuDevice.device);
        context_ = static_cast<ID3D11DeviceContext*>(gpuDevice.immediateContext);
        config_ = config;

        ComPtr<IDXGIDevice> dxgiDevice;
        if (FAILED(device_.As(&dxgiDevice))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query IDXGIDevice from provided ID3D11Device");
        }

        ComPtr<IDXGIAdapter> deviceAdapter;
        if (FAILED(dxgiDevice->GetAdapter(&deviceAdapter))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query owning IDXGIAdapter from ID3D11Device");
        }

        DXGI_ADAPTER_DESC deviceAdapterDesc{};
        if (FAILED(deviceAdapter->GetDesc(&deviceAdapterDesc))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to read owning IDXGIAdapter description");
        }

        // Locate global monitorIndex across hardware adapters and verify adapter LUID matches.
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed, "CreateDXGIFactory1 failed");
        }

        ComPtr<IDXGIOutput> targetOutput;
        std::uint32_t currentMonitor = 0;
        bool found = false;

        for (UINT adapterIdx = 0; !found; ++adapterIdx) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hrA = factory->EnumAdapters1(adapterIdx, &adapter);
            if (hrA == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(hrA)) {
                continue;
            }

            DXGI_ADAPTER_DESC1 aDesc{};
            if (FAILED(adapter->GetDesc1(&aDesc)) ||
                (aDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
                continue;
            }

            for (UINT outIdx = 0; !found; ++outIdx) {
                ComPtr<IDXGIOutput> output;
                const HRESULT hrO = adapter->EnumOutputs(outIdx, &output);
                if (hrO == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (FAILED(hrO)) {
                    continue;
                }

                DXGI_OUTPUT_DESC oDesc{};
                if (FAILED(output->GetDesc(&oDesc)) || oDesc.AttachedToDesktop == FALSE) {
                    continue;
                }

                if (currentMonitor == config.monitorIndex) {
                    const bool sameLuid =
                        (aDesc.AdapterLuid.HighPart == deviceAdapterDesc.AdapterLuid.HighPart &&
                         aDesc.AdapterLuid.LowPart == deviceAdapterDesc.AdapterLuid.LowPart);
                    if (!sameLuid) {
                        shutdown();
                        return core::makeError(
                            core::ErrorCode::InvalidArgument,
                            "Provided ID3D11Device belongs to a different GPU adapter than "
                            "requested monitorIndex");
                    }
                    targetOutput = std::move(output);
                    found = true;
                }
                ++currentMonitor;
            }
        }

        if (!targetOutput) {
            shutdown();
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Monitor index " + std::to_string(config.monitorIndex) +
                                       " not found");
        }

        outputColorSpace_ = queryOutputColorSpace(targetOutput.Get());

        // Prefer IDXGIOutput5::DuplicateOutput1 for native HDR10 + 10-bit + SDR zero-copy capture.
        constexpr DXGI_FORMAT kSupportedFormats[] = {
            DXGI_FORMAT_R16G16B16A16_FLOAT,
            DXGI_FORMAT_R10G10B10A2_UNORM,
            DXGI_FORMAT_B8G8R8A8_UNORM,
        };

        HRESULT hrDup = E_FAIL;
        ComPtr<IDXGIOutput5> output5;
        if (SUCCEEDED(targetOutput.As(&output5))) {
            hrDup = output5->DuplicateOutput1(device_.Get(), 0U,
                                              static_cast<UINT>(std::size(kSupportedFormats)),
                                              kSupportedFormats, &duplication_);
        }

        if (FAILED(hrDup)) {
            ComPtr<IDXGIOutput1> output1;
            if (SUCCEEDED(targetOutput.As(&output1))) {
                hrDup = output1->DuplicateOutput(device_.Get(), &duplication_);
            }
        }

        if (FAILED(hrDup) || !duplication_) {
            shutdown();
            if (hrDup == E_ACCESSDENIED || hrDup == DXGI_ERROR_UNSUPPORTED) {
                return core::makeError(
                    core::ErrorCode::CaptureAccessLost,
                    "DXGI Desktop Duplication unavailable (secure desktop or unsupported session)");
            }
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IDXGIOutput5::DuplicateOutput1 failed");
        }

        // Pre-allocate dirty-rect scratch storage so steady-state acquireFrame() does 0
        // allocations.
        dirtyRectScratch_.resize(256);
        frameIndex_ = 0;
        ringWriteIdx_ = 0;
        ringWidth_ = 0;
        ringHeight_ = 0;
        ringFormat_ = DXGI_FORMAT_UNKNOWN;
        initialized_ = true;

        RP_LOG_INFO(core::LogCategory::Capture,
                    "DXGI Desktop Duplication initialized (monitor={}, ring_mode={}, hdr={})",
                    config_.monitorIndex, config_.useInternalTextureRing,
                    outputColorSpace_.hdr.enabled);
        return {};
    }

    core::Result<std::optional<core::GpuVideoFrame>>
    acquireFrame(std::uint32_t timeoutUs) override {
        if (!initialized_ || !duplication_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "DxgiDesktopDuplication is not initialized");
        }

        if (frameAcquired_) {
            releaseFrame();
        }

        const UINT timeoutMs = (timeoutUs == 0U) ? 0U : ((timeoutUs + 999U) / 1000U);
        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> desktopResource;

        const HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED ||
            hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_INVALID_CALL) {
            return core::makeError(core::ErrorCode::CaptureAccessLost,
                                   "DXGI desktop duplication access lost (mode switch / UAC)");
        }
        if (FAILED(hr)) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IDXGIOutputDuplication::AcquireNextFrame failed");
        }

        frameAcquired_ = true;

        // Track hardware cursor state even on cursor-only desktop updates.
        if (config_.captureCursorMetadata && frameInfo.LastMouseUpdateTime.QuadPart != 0) {
            latestCursor_.visible = (frameInfo.PointerPosition.Visible != FALSE);
            latestCursor_.x = frameInfo.PointerPosition.Position.x;
            latestCursor_.y = frameInfo.PointerPosition.Position.y;
        }

        // Skip redundant video frames if only the hardware cursor moved.
        if (frameInfo.AccumulatedFrames == 0U) {
            releaseFrame();
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }

        ComPtr<ID3D11Texture2D> srcTexture;
        if (FAILED(desktopResource.As(&srcTexture))) {
            releaseFrame();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query ID3D11Texture2D from DXGI desktop resource");
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTexture->GetDesc(&srcDesc);

        std::uint32_t dirtyRectCount = 0;
        if (frameInfo.TotalMetadataBufferSize > 0U) {
            const UINT maxBytes = static_cast<UINT>(dirtyRectScratch_.size() * sizeof(RECT));
            UINT neededBytes = 0;
            if (SUCCEEDED(duplication_->GetFrameDirtyRects(maxBytes, dirtyRectScratch_.data(),
                                                           &neededBytes))) {
                dirtyRectCount = neededBytes / static_cast<UINT>(sizeof(RECT));
            }
        }

        const std::int64_t captureTsUs = (frameInfo.LastPresentTime.QuadPart > 0)
                                             ? qpcTicksToUs(frameInfo.LastPresentTime.QuadPart)
                                             : core::nowUs();

        ID3D11Texture2D* outputTexturePtr = nullptr;

        if (config_.useInternalTextureRing) {
            auto ringStatus = ensureTextureRing(srcDesc.Width, srcDesc.Height, srcDesc.Format);
            if (!ringStatus.has_value()) {
                releaseFrame();
                return std::unexpected(std::move(ringStatus.error()));
            }

            ID3D11Texture2D* dstTex = ringTextures_[ringWriteIdx_].Get();
            context_->CopyResource(dstTex, srcTexture.Get());
            ringWriteIdx_ = (ringWriteIdx_ + 1U) % kTextureRingSize;

            // Immediately release DWM's frame so desktop presentation is never blocked.
            srcTexture.Reset();
            desktopResource.Reset();
            releaseFrame();
            outputTexturePtr = dstTex;
        } else {
            acquiredTexture_ = std::move(srcTexture);
            outputTexturePtr = acquiredTexture_.Get();
        }

        core::GpuVideoFrame frame{};
        frame.surface = core::NativeGpuTextureHandle{
            .texture = outputTexturePtr,
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = mapDxgiFormat(srcDesc.Format),
            .width = srcDesc.Width,
            .height = srcDesc.Height,
        };
        frame.colorSpace = outputColorSpace_;
        frame.frameIndex = ++frameIndex_;
        frame.captureTimestampUs = captureTsUs;
        frame.dirtyRectCount = dirtyRectCount;

        return std::optional<core::GpuVideoFrame>{frame};
    }

    void releaseFrame() noexcept override {
        acquiredTexture_.Reset();
        if (frameAcquired_ && duplication_) {
            (void)duplication_->ReleaseFrame();
        }
        frameAcquired_ = false;
    }

    core::CursorMetadata latestCursor() const noexcept override {
        return latestCursor_;
    }

    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return outputColorSpace_;
    }

    void shutdown() noexcept override {
        releaseFrame();
        for (auto& tex : ringTextures_) {
            tex.Reset();
        }
        duplication_.Reset();
        context_.Reset();
        device_.Reset();
        dirtyRectScratch_.clear();
        ringWidth_ = 0;
        ringHeight_ = 0;
        ringFormat_ = DXGI_FORMAT_UNKNOWN;
        ringWriteIdx_ = 0;
        frameIndex_ = 0;
        initialized_ = false;
    }

private:
    core::Status ensureTextureRing(UINT width, UINT height, DXGI_FORMAT format) {
        if (ringWidth_ == width && ringHeight_ == height && ringFormat_ == format &&
            ringTextures_[0] != nullptr) {
            return {};
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.SampleDesc.Quality = 0;
        desc.Usage = D3D11_USAGE_DEFAULT; // 100% VRAM-only; 0 CPU staging access
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;

        for (std::size_t i = 0; i < kTextureRingSize; ++i) {
            ringTextures_[i].Reset();
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &ringTextures_[i]))) {
                return core::makeError(core::ErrorCode::CaptureFailed,
                                       "Failed to allocate VRAM-only capture ring texture");
            }
        }

        ringWidth_ = width;
        ringHeight_ = height;
        ringFormat_ = format;
        ringWriteIdx_ = 0;
        return {};
    }

    VideoCaptureConfig config_{};
    ComPtr<ID3D11Device> device_{};
    ComPtr<ID3D11DeviceContext> context_{};
    ComPtr<IDXGIOutputDuplication> duplication_{};
    ComPtr<ID3D11Texture2D> acquiredTexture_{};

    std::array<ComPtr<ID3D11Texture2D>, kTextureRingSize> ringTextures_{};
    UINT ringWidth_{0};
    UINT ringHeight_{0};
    DXGI_FORMAT ringFormat_{DXGI_FORMAT_UNKNOWN};
    std::size_t ringWriteIdx_{0};

    std::vector<RECT> dirtyRectScratch_{};
    core::ColorSpaceInfo outputColorSpace_{core::ColorSpaceInfo::sdrBt709Full444()};
    core::CursorMetadata latestCursor_{};
    std::uint64_t frameIndex_{0};
    bool frameAcquired_{false};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoCapture> createPlatformVideoCapture() {
    return std::make_unique<DxgiDesktopDuplication>();
}

} // namespace remoteplay::media
