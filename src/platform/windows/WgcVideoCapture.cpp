#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/CaptureMetadataUtils.hpp"
#include "remoteplay/media/CaptureTargets.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <roapi.h>
#include <winstring.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.directx.direct3d11.interop.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::media {

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
namespace WGC = ABI::Windows::Graphics::Capture;
namespace WGD = ABI::Windows::Graphics::DirectX;
namespace WGD3D = ABI::Windows::Graphics::DirectX::Direct3D11;

constexpr std::size_t kTextureRingSize = 3U;
constexpr INT32 kWgcPoolBufferCount = 2;
constexpr std::size_t kInitialCursorBufferBytes = 65536U;

void ensureWgcDpiAwareness() noexcept {
    static std::once_flag once;
    std::call_once(once, []() noexcept {
        (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    });
}

void ensureWinRtMtaInitialized() noexcept {
    static std::once_flag once;
    std::call_once(once, []() noexcept { (void)::RoInitialize(RO_INIT_MULTITHREADED); });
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

struct WgcOutputMode {
    HMONITOR hMonitor{nullptr};
    std::uint32_t width{0U};
    std::uint32_t height{0U};
    std::uint32_t refreshRateNum{60000U};
    std::uint32_t refreshRateDen{1000U};
    std::int32_t desktopLeft{0};
    std::int32_t desktopTop{0};
    core::ColorSpaceInfo colorSpace{core::ColorSpaceInfo::sdrBt709Full444()};
};

[[nodiscard]] WgcOutputMode queryDxgiOutputMode(IDXGIOutput* output) noexcept {
    WgcOutputMode mode{};
    if (output == nullptr) {
        return mode;
    }
    DXGI_OUTPUT_DESC desc{};
    if (SUCCEEDED(output->GetDesc(&desc))) {
        mode.hMonitor = desc.Monitor;
        mode.desktopLeft = desc.DesktopCoordinates.left;
        mode.desktopTop = desc.DesktopCoordinates.top;
        mode.width = static_cast<std::uint32_t>(
            std::max<LONG>(0, desc.DesktopCoordinates.right - desc.DesktopCoordinates.left));
        mode.height = static_cast<std::uint32_t>(
            std::max<LONG>(0, desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top));
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (::EnumDisplaySettingsExW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0U) != FALSE &&
            dm.dmDisplayFrequency > 1U) {
            mode.refreshRateNum = dm.dmDisplayFrequency * 1000U;
            mode.refreshRateDen = 1000U;
        }
    }
    ComPtr<IDXGIOutput6> out6;
    if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&out6)))) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(out6->GetDesc1(&desc1))) {
            if (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                auto hdr = core::ColorSpaceInfo::hdr10Bt2020Full444();
                hdr.hdr.minLuminanceNits = desc1.MinLuminance;
                hdr.hdr.maxLuminanceNits = desc1.MaxLuminance > 0.0F ? desc1.MaxLuminance : 1000.0F;
                hdr.hdr.maxFrameAverageLightLevel = static_cast<std::uint16_t>(
                    desc1.MaxFullFrameLuminance > 0.0F ? desc1.MaxFullFrameLuminance : 400.0F);
                hdr.hdr.maxContentLightLevel = static_cast<std::uint16_t>(hdr.hdr.maxLuminanceNits);
                mode.colorSpace = hdr;
            } else {
                auto sdr = core::ColorSpaceInfo::sdrBt709Full444();
                if (desc1.BitsPerColor >= 10U) {
                    sdr.bitDepth = 10U;
                }
                mode.colorSpace = sdr;
            }
        }
    }
    return mode;
}

[[nodiscard]] core::Result<WgcOutputMode> resolveMonitorModeByIndex(std::uint32_t monitorIndex) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return core::makeError(core::ErrorCode::CaptureFailed, "CreateDXGIFactory1 failed");
    }

    std::uint32_t current = 0U;
    for (UINT aIdx = 0U;; ++aIdx) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT hrA = factory->EnumAdapters1(aIdx, &adapter);
        if (hrA == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hrA)) {
            continue;
        }
        DXGI_ADAPTER_DESC1 aDesc{};
        if (FAILED(adapter->GetDesc1(&aDesc)) || (aDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
            continue;
        }

        for (UINT oIdx = 0U;; ++oIdx) {
            ComPtr<IDXGIOutput> output;
            const HRESULT hrO = adapter->EnumOutputs(oIdx, &output);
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
            if (current == monitorIndex) {
                return queryDxgiOutputMode(output.Get());
            }
            ++current;
        }
    }
    return core::makeError(core::ErrorCode::DeviceNotFound,
                           "Monitor index " + std::to_string(monitorIndex) + " not found");
}

[[nodiscard]] WgcOutputMode resolveOutputModeForWindow(HWND hwnd) noexcept {
    WgcOutputMode mode{};
    const HMONITOR targetMon = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    ComPtr<IDXGIFactory1> factory;
    if (targetMon != nullptr && SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        for (UINT aIdx = 0U;; ++aIdx) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(aIdx, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (!adapter) {
                continue;
            }
            for (UINT oIdx = 0U;; ++oIdx) {
                ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(oIdx, &output) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (!output) {
                    continue;
                }
                DXGI_OUTPUT_DESC oDesc{};
                if (SUCCEEDED(output->GetDesc(&oDesc)) && oDesc.Monitor == targetMon) {
                    mode = queryDxgiOutputMode(output.Get());
                    break;
                }
            }
            if (mode.hMonitor != nullptr) {
                break;
            }
        }
    }

    RECT rc{};
    if (::GetClientRect(hwnd, &rc) != FALSE && rc.right > rc.left && rc.bottom > rc.top) {
        mode.width = static_cast<std::uint32_t>(rc.right - rc.left);
        mode.height = static_cast<std::uint32_t>(rc.bottom - rc.top);
    } else if (::GetWindowRect(hwnd, &rc) != FALSE && rc.right > rc.left && rc.bottom > rc.top) {
        mode.width = static_cast<std::uint32_t>(rc.right - rc.left);
        mode.height = static_cast<std::uint32_t>(rc.bottom - rc.top);
    }
    return mode;
}

class ScopedHString final {
public:
    explicit ScopedHString(std::wstring_view str) noexcept {
        (void)::WindowsCreateString(str.data(), static_cast<UINT32>(str.size()), &hstr_);
    }
    ~ScopedHString() noexcept {
        if (hstr_ != nullptr) {
            (void)::WindowsDeleteString(hstr_);
        }
    }
    ScopedHString(const ScopedHString&) = delete;
    ScopedHString& operator=(const ScopedHString&) = delete;

    [[nodiscard]] HSTRING get() const noexcept {
        return hstr_;
    }

private:
    HSTRING hstr_{nullptr};
};

/// Shared thread-safe callback state preventing UAF if WinRT threadpool fires during shutdown.
struct WgcCallbackState {
    HANDLE frameArrivedEvent{nullptr};
    std::atomic<bool> itemClosed{false};
    std::atomic<bool> alive{true};

    WgcCallbackState() noexcept {
        frameArrivedEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~WgcCallbackState() noexcept {
        if (frameArrivedEvent != nullptr) {
            ::CloseHandle(frameArrivedEvent);
            frameArrivedEvent = nullptr;
        }
    }
};

class WgcVideoCapture final : public IVideoCapture {
public:
    WgcVideoCapture() = default;
    ~WgcVideoCapture() override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                            const VideoCaptureConfig& config) override {
        ensureWgcDpiAwareness();
        shutdown();

        if (!gpuDevice.valid() || gpuDevice.backend != core::GpuBackend::D3D11 ||
            gpuDevice.immediateContext == nullptr) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "WgcVideoCapture requires a valid D3D11 NativeGpuDeviceHandle "
                                   "with immediateContext");
        }
        if (!isWindowsGraphicsCaptureSupported()) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Windows.Graphics.Capture is not supported on this OS build");
        }

        ensureWinRtMtaInitialized();

        device_ = static_cast<ID3D11Device*>(gpuDevice.device);
        context_ = static_cast<ID3D11DeviceContext*>(gpuDevice.immediateContext);
        config_ = config;

        ComPtr<IDXGIDevice> dxgiDevice;
        if (FAILED(device_.As(&dxgiDevice))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query IDXGIDevice for WGC");
        }

        ComPtr<IInspectable> inspectableDev;
        if (FAILED(::CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.Get(), &inspectableDev)) ||
            !inspectableDev || FAILED(inspectableDev.As(&winrtDevice_)) || !winrtDevice_) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "CreateDirect3D11DeviceFromDXGIDevice failed");
        }

        if (auto st = startWgcSession(); !st.has_value()) {
            shutdown();
            return st;
        }

        normalizedCursorBgra_.resize(kInitialCursorBufferBytes);
        lastHcursor_ = nullptr;
        latestCursor_ = {};
        latestCursorShape_.reset();
        stats_ = {};
        frameIndex_ = 0U;
        ringWriteIdx_ = 0U;
        lastPublishedRingIdx_ = 0U;
        hasValidRingFrame_ = false;
        lastFrameEmitUs_ = 0;
        ringWidth_ = 0U;
        ringHeight_ = 0U;
        ringFormat_ = DXGI_FORMAT_UNKNOWN;
        initialized_ = true;

        RP_LOG_INFO(core::LogCategory::Capture,
                    "WGC zero-copy capture initialized (target={}, {}x{}, hdr={}, border_off={})",
                    config_.targetWindow.valid() ? "window" : "monitor", poolSize_.Width,
                    poolSize_.Height, outputMode_.colorSpace.hdr.enabled, borderDisabled_);
        return {};
    }

    core::Result<std::optional<core::GpuVideoFrame>>
    acquireFrame(std::uint32_t timeoutUs) override {
        if (!initialized_ || !framePool_ || !cbState_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "WgcVideoCapture is not initialized");
        }

        if (device_->GetDeviceRemovedReason() != S_OK ||
            cbState_->itemClosed.load(std::memory_order_acquire) ||
            (config_.targetWindow.valid() &&
             ::IsWindow(static_cast<HWND>(config_.targetWindow.ptr)) == FALSE)) {
            return core::makeError(core::ErrorCode::CaptureAccessLost,
                                   "WGC capture target closed or GPU device removed");
        }

        if (config_.captureCursorMetadata) {
            pollWin32Cursor();
        }

        ComPtr<WGC::IDirect3D11CaptureFrame> frame = drainToLatestFrame();
        if (!frame && timeoutUs > 0U && cbState_->frameArrivedEvent != nullptr) {
            const DWORD waitMs = std::max<DWORD>(1U, (timeoutUs + 999U) / 1000U);
            (void)::WaitForSingleObject(cbState_->frameArrivedEvent, waitMs);
            if (cbState_->itemClosed.load(std::memory_order_acquire) ||
                (config_.targetWindow.valid() &&
                 ::IsWindow(static_cast<HWND>(config_.targetWindow.ptr)) == FALSE)) {
                return core::makeError(core::ErrorCode::CaptureAccessLost,
                                       "WGC capture target closed");
            }
            frame = drainToLatestFrame();
        }

        if (!frame) {
            return maybeEmitVfrHeartbeat();
        }

        ABI::Windows::Graphics::SizeInt32 contentSize{};
        if (FAILED(frame->get_ContentSize(&contentSize)) || contentSize.Width <= 0 ||
            contentSize.Height <= 0) {
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }

        // Handle dynamic monitor mode change or single-window resize cleanly in-place
        if (contentSize.Width != poolSize_.Width || contentSize.Height != poolSize_.Height) {
            poolSize_ = contentSize;
            outputMode_.width = static_cast<std::uint32_t>(contentSize.Width);
            outputMode_.height = static_cast<std::uint32_t>(contentSize.Height);
            (void)framePool_->Recreate(winrtDevice_.Get(), poolPixelFormat_, kWgcPoolBufferCount,
                                       poolSize_);
        }

        ComPtr<WGD3D::IDirect3DSurface> surface;
        if (FAILED(frame->get_Surface(&surface)) || !surface) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "WGC IDirect3D11CaptureFrame::get_Surface failed");
        }

        ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> dxgiAccess;
        ComPtr<ID3D11Texture2D> srcTex;
        if (FAILED(surface.As(&dxgiAccess)) || !dxgiAccess ||
            FAILED(dxgiAccess->GetInterface(IID_PPV_ARGS(&srcTex))) || !srcTex) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to unwrap ID3D11Texture2D from WGC Direct3DSurface");
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);

        const UINT copyW = std::min<UINT>(srcDesc.Width, static_cast<UINT>(contentSize.Width));
        const UINT copyH = std::min<UINT>(srcDesc.Height, static_cast<UINT>(contentSize.Height));
        if (copyW == 0U || copyH == 0U) {
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }

        ID3D11Texture2D* outputTexturePtr = nullptr;
        if (config_.useInternalTextureRing) {
            if (auto ringSt = ensureTextureRing(copyW, copyH, srcDesc.Format);
                !ringSt.has_value()) {
                return std::unexpected(std::move(ringSt.error()));
            }
            const std::size_t writeSlot = ringWriteIdx_;
            ID3D11Texture2D* dstTex = ringTextures_[writeSlot].Get();
            if (copyW == srcDesc.Width && copyH == srcDesc.Height) {
                context_->CopyResource(dstTex, srcTex.Get());
            } else {
                D3D11_BOX srcBox{};
                srcBox.left = 0U;
                srcBox.top = 0U;
                srcBox.front = 0U;
                srcBox.right = copyW;
                srcBox.bottom = copyH;
                srcBox.back = 1U;
                context_->CopySubresourceRegion(dstTex, 0U, 0U, 0U, 0U, srcTex.Get(), 0U, &srcBox);
            }
            lastPublishedRingIdx_ = writeSlot;
            hasValidRingFrame_ = true;
            ringWriteIdx_ = (ringWriteIdx_ + 1U) % kTextureRingSize;
            outputTexturePtr = dstTex;
        } else {
            acquiredTexture_ = srcTex;
            outputTexturePtr = acquiredTexture_.Get();
        }

        // Release WGC frame immediately back to the capture pool
        srcTex.Reset();
        dxgiAccess.Reset();
        surface.Reset();
        frame.Reset();

        const std::int64_t nowUs = core::nowUs();
        core::GpuVideoFrame out{};
        out.surface = core::NativeGpuTextureHandle{
            .texture = outputTexturePtr,
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = mapDxgiFormat(srcDesc.Format),
            .width = copyW,
            .height = copyH,
        };
        out.colorSpace = outputMode_.colorSpace;
        out.frameIndex = ++frameIndex_;
        out.captureTimestampUs = nowUs;
        out.dirtyRectCount = 1U;
        out.dirtyBoundingBox = core::CaptureRect{0, 0, static_cast<std::int32_t>(copyW),
                                                 static_cast<std::int32_t>(copyH)};
        out.isHeartbeatFrame = false;

        lastFrameEmitUs_ = nowUs;
        ++stats_.framesCaptured;
        return std::optional<core::GpuVideoFrame>{out};
    }

    void releaseFrame() noexcept override {
        acquiredTexture_.Reset();
    }

    core::Result<CaptureRecoveryResult> recover(std::uint32_t maxWaitMs) override {
        (void)maxWaitMs;
        if (!initialized_ || !device_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "WgcVideoCapture is not initialized");
        }

        const std::int64_t t0Us = core::nowUs();
        const WgcOutputMode prevMode = outputMode_;

        stopWgcSession();

        if (device_->GetDeviceRemovedReason() != S_OK) {
            ++stats_.recoveryFailures;
            CaptureRecoveryResult res{};
            res.recovered = false;
            res.deviceRemoved = true;
            res.displayModeChanged = true;
            res.recoveryMs = static_cast<double>(core::nowUs() - t0Us) / 1000.0;
            stats_.lastRecoveryMs = res.recoveryMs;
            return res;
        }

        auto st = startWgcSession();
        const double elapsedMs = static_cast<double>(core::nowUs() - t0Us) / 1000.0;
        if (!st.has_value()) {
            ++stats_.recoveryFailures;
            stats_.lastRecoveryMs = elapsedMs;
            return std::unexpected(std::move(st.error()));
        }

        const bool modeChanged =
            (outputMode_.width != prevMode.width) || (outputMode_.height != prevMode.height) ||
            (outputMode_.colorSpace.hdr.enabled != prevMode.colorSpace.hdr.enabled) ||
            (outputMode_.colorSpace.bitDepth != prevMode.colorSpace.bitDepth);
        if (modeChanged) {
            for (auto& tex : ringTextures_) {
                tex.Reset();
            }
            ringWidth_ = 0U;
            ringHeight_ = 0U;
            ringFormat_ = DXGI_FORMAT_UNKNOWN;
            hasValidRingFrame_ = false;
        }

        ++stats_.recoveryCount;
        stats_.lastRecoveryMs = elapsedMs;

        CaptureRecoveryResult res{};
        res.recovered = true;
        res.displayModeChanged = modeChanged;
        res.deviceRemoved = false;
        res.width = outputMode_.width;
        res.height = outputMode_.height;
        res.refreshRateNum = outputMode_.refreshRateNum;
        res.refreshRateDen = outputMode_.refreshRateDen;
        res.colorSpace = outputMode_.colorSpace;
        res.recoveryMs = elapsedMs;
        return res;
    }

    core::CursorMetadata latestCursor() const noexcept override {
        return latestCursor_;
    }

    std::optional<core::CursorShapeView> latestCursorShape() const noexcept override {
        return latestCursorShape_;
    }

    CaptureRuntimeStats stats() const noexcept override {
        return stats_;
    }

    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return outputMode_.colorSpace;
    }

    void shutdown() noexcept override {
        stopWgcSession();
        releaseFrame();
        for (auto& tex : ringTextures_) {
            tex.Reset();
        }
        winrtDevice_.Reset();
        context_.Reset();
        device_.Reset();
        normalizedCursorBgra_.clear();
        latestCursorShape_.reset();
        latestCursor_ = {};
        lastHcursor_ = nullptr;
        ringWidth_ = 0U;
        ringHeight_ = 0U;
        ringFormat_ = DXGI_FORMAT_UNKNOWN;
        ringWriteIdx_ = 0U;
        lastPublishedRingIdx_ = 0U;
        hasValidRingFrame_ = false;
        lastFrameEmitUs_ = 0;
        frameIndex_ = 0U;
        initialized_ = false;
    }

private:
    core::Status startWgcSession() {
        stopWgcSession();

        // 1. Resolve target monitor or single window
        ComPtr<IGraphicsCaptureItemInterop> itemInterop;
        {
            ScopedHString className(L"Windows.Graphics.Capture.GraphicsCaptureItem");
            if (FAILED(::RoGetActivationFactory(className.get(), IID_PPV_ARGS(&itemInterop))) ||
                !itemInterop) {
                return core::makeError(core::ErrorCode::CaptureFailed,
                                       "RoGetActivationFactory(GraphicsCaptureItem) failed");
            }
        }

        if (config_.targetWindow.valid()) {
            auto* hwnd = static_cast<HWND>(config_.targetWindow.ptr);
            if (::IsWindow(hwnd) == FALSE) {
                return core::makeError(core::ErrorCode::CaptureAccessLost,
                                       "Target HWND is invalid or closed");
            }
            outputMode_ = resolveOutputModeForWindow(hwnd);
            if (FAILED(itemInterop->CreateForWindow(hwnd, IID_PPV_ARGS(&captureItem_))) ||
                !captureItem_) {
                return core::makeError(core::ErrorCode::CaptureFailed,
                                       "IGraphicsCaptureItemInterop::CreateForWindow failed");
            }
        } else {
            auto modeRes = resolveMonitorModeByIndex(config_.monitorIndex);
            if (!modeRes.has_value()) {
                return std::unexpected(std::move(modeRes.error()));
            }
            outputMode_ = *modeRes;
            if (outputMode_.hMonitor == nullptr ||
                FAILED(itemInterop->CreateForMonitor(outputMode_.hMonitor,
                                                     IID_PPV_ARGS(&captureItem_))) ||
                !captureItem_) {
                return core::makeError(core::ErrorCode::CaptureFailed,
                                       "IGraphicsCaptureItemInterop::CreateForMonitor failed");
            }
        }

        ABI::Windows::Graphics::SizeInt32 itemSize{};
        if (FAILED(captureItem_->get_Size(&itemSize)) || itemSize.Width <= 0 ||
            itemSize.Height <= 0) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IGraphicsCaptureItem reported empty size");
        }
        poolSize_ = itemSize;
        outputMode_.width = static_cast<std::uint32_t>(itemSize.Width);
        outputMode_.height = static_cast<std::uint32_t>(itemSize.Height);

        // 2. Create free-threaded Direct3D11CaptureFramePool (no UI message loop required!)
        ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> poolStatics2;
        {
            ScopedHString className(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
            if (FAILED(::RoGetActivationFactory(className.get(), IID_PPV_ARGS(&poolStatics2))) ||
                !poolStatics2) {
                return core::makeError(
                    core::ErrorCode::CaptureFailed,
                    "RoGetActivationFactory(IDirect3D11CaptureFramePoolStatics2) failed");
            }
        }

        poolPixelFormat_ = outputMode_.colorSpace.hdr.enabled
                               ? WGD::DirectXPixelFormat_R16G16B16A16Float
                               : WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized;

        if (FAILED(poolStatics2->CreateFreeThreaded(winrtDevice_.Get(), poolPixelFormat_,
                                                    kWgcPoolBufferCount, poolSize_, &framePool_)) ||
            !framePool_) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Direct3D11CaptureFramePool::CreateFreeThreaded failed");
        }

        cbState_ = std::make_shared<WgcCallbackState>();

        using FrameArrivedHandler =
            ABI::Windows::Foundation::ITypedEventHandler<WGC::Direct3D11CaptureFramePool*,
                                                         IInspectable*>;
        using AgileFrameArrivedHandler = Microsoft::WRL::Implements<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, FrameArrivedHandler,
            Microsoft::WRL::FtmBase>;
        auto stateForFrame = cbState_;
        auto onFrameArrived = Callback<AgileFrameArrivedHandler>(
            [stateForFrame](WGC::IDirect3D11CaptureFramePool*, IInspectable*) -> HRESULT {
                if (stateForFrame && stateForFrame->alive.load(std::memory_order_acquire) &&
                    stateForFrame->frameArrivedEvent != nullptr) {
                    (void)::SetEvent(stateForFrame->frameArrivedEvent);
                }
                return S_OK;
            });
        const HRESULT hrAddFrame =
            framePool_->add_FrameArrived(onFrameArrived.Get(), &frameArrivedToken_);
        if (FAILED(hrAddFrame)) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Direct3D11CaptureFramePool::add_FrameArrived failed (hr=" +
                                       std::to_string(static_cast<std::uint32_t>(hrAddFrame)) +
                                       ")");
        }
        hasFrameArrivedToken_ = true;

        using ClosedHandler =
            ABI::Windows::Foundation::ITypedEventHandler<WGC::GraphicsCaptureItem*, IInspectable*>;
        using AgileClosedHandler = Microsoft::WRL::Implements<
            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, ClosedHandler,
            Microsoft::WRL::FtmBase>;
        auto stateForClose = cbState_;
        auto onClosed = Callback<AgileClosedHandler>(
            [stateForClose](WGC::IGraphicsCaptureItem*, IInspectable*) -> HRESULT {
                if (stateForClose && stateForClose->alive.load(std::memory_order_acquire)) {
                    stateForClose->itemClosed.store(true, std::memory_order_release);
                    if (stateForClose->frameArrivedEvent != nullptr) {
                        (void)::SetEvent(stateForClose->frameArrivedEvent);
                    }
                }
                return S_OK;
            });
        if (SUCCEEDED(captureItem_->add_Closed(onClosed.Get(), &itemClosedToken_))) {
            hasItemClosedToken_ = true;
        }

        if (FAILED(framePool_->CreateCaptureSession(captureItem_.Get(), &captureSession_)) ||
            !captureSession_) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Direct3D11CaptureFramePool::CreateCaptureSession failed");
        }

        // Disable baked-in OS cursor when capturing cursor metadata separately
        if (config_.captureCursorMetadata) {
            ComPtr<WGC::IGraphicsCaptureSession2> session2;
            if (SUCCEEDED(captureSession_.As(&session2)) && session2) {
                (void)session2->put_IsCursorCaptureEnabled(FALSE);
            }
        }

        // Disable yellow capture border on Windows 10 2104+ / Windows 11 when requested
        borderDisabled_ = false;
        if (config_.disableCaptureBorder) {
            ComPtr<WGC::IGraphicsCaptureSession3> session3;
            if (SUCCEEDED(captureSession_.As(&session3)) && session3) {
                borderDisabled_ = SUCCEEDED(session3->put_IsBorderRequired(FALSE));
            }
        }

        if (FAILED(captureSession_->StartCapture())) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IGraphicsCaptureSession::StartCapture failed");
        }

        return {};
    }

    void stopWgcSession() noexcept {
        if (cbState_) {
            cbState_->alive.store(false, std::memory_order_release);
        }
        if (framePool_ && hasFrameArrivedToken_) {
            (void)framePool_->remove_FrameArrived(frameArrivedToken_);
            hasFrameArrivedToken_ = false;
        }
        if (captureItem_ && hasItemClosedToken_) {
            (void)captureItem_->remove_Closed(itemClosedToken_);
            hasItemClosedToken_ = false;
        }
        if (captureSession_) {
            ComPtr<ABI::Windows::Foundation::IClosable> closable;
            if (SUCCEEDED(captureSession_.As(&closable)) && closable) {
                (void)closable->Close();
            }
            captureSession_.Reset();
        }
        if (framePool_) {
            ComPtr<ABI::Windows::Foundation::IClosable> closable;
            if (SUCCEEDED(framePool_.As(&closable)) && closable) {
                (void)closable->Close();
            }
            framePool_.Reset();
        }
        captureItem_.Reset();
        cbState_.reset();
    }

    [[nodiscard]] ComPtr<WGC::IDirect3D11CaptureFrame> drainToLatestFrame() noexcept {
        ComPtr<WGC::IDirect3D11CaptureFrame> latest;
        if (!framePool_) {
            return latest;
        }
        for (;;) {
            ComPtr<WGC::IDirect3D11CaptureFrame> next;
            if (FAILED(framePool_->TryGetNextFrame(&next)) || !next) {
                break;
            }
            latest = std::move(next);
        }
        return latest;
    }

    void pollWin32Cursor() noexcept {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (::GetCursorInfo(&ci) == FALSE) {
            return;
        }
        latestCursor_.visible = (ci.flags & CURSOR_SHOWING) != 0U;
        latestCursor_.x = ci.ptScreenPos.x - outputMode_.desktopLeft;
        latestCursor_.y = ci.ptScreenPos.y - outputMode_.desktopTop;
        latestCursor_.positionUpdated = true;
        latestCursor_.lastUpdateTimestampUs = core::nowUs();

        if (ci.hCursor == nullptr || ci.hCursor == lastHcursor_) {
            return;
        }
        lastHcursor_ = ci.hCursor;

        ICONINFO ii{};
        if (::GetIconInfo(ci.hCursor, &ii) == FALSE) {
            return;
        }
        BITMAP bm{};
        HBITMAP targetBmp = (ii.hbmColor != nullptr) ? ii.hbmColor : ii.hbmMask;
        if (targetBmp != nullptr && ::GetObjectW(targetBmp, sizeof(bm), &bm) > 0 &&
            bm.bmWidth > 0 && bm.bmHeight > 0) {
            const auto w = static_cast<std::uint32_t>(bm.bmWidth);
            const auto h = static_cast<std::uint32_t>((ii.hbmColor != nullptr) ? bm.bmHeight
                                                                               : (bm.bmHeight / 2));
            if (w > 0U && h > 0U && w <= kMaxCursorDimension && h <= kMaxCursorDimension) {
                const std::size_t outBytes =
                    static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U;
                if (outBytes <= normalizedCursorBgra_.size()) {
                    HDC screenDc = ::GetDC(nullptr);
                    if (screenDc != nullptr) {
                        BITMAPINFO bmi{};
                        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                        bmi.bmiHeader.biWidth = static_cast<LONG>(w);
                        bmi.bmiHeader.biHeight = -static_cast<LONG>(h); // Top-down BGRA32
                        bmi.bmiHeader.biPlanes = 1;
                        bmi.bmiHeader.biBitCount = 32;
                        bmi.bmiHeader.biCompression = BI_RGB;

                        if (ii.hbmColor != nullptr &&
                            ::GetDIBits(screenDc, ii.hbmColor, 0, h, normalizedCursorBgra_.data(),
                                        &bmi, DIB_RGB_COLORS) > 0) {
                            const std::span<const std::byte> packed(normalizedCursorBgra_.data(),
                                                                    outBytes);
                            const auto hx =
                                std::clamp<std::int32_t>(static_cast<std::int32_t>(ii.xHotspot), 0,
                                                         static_cast<std::int32_t>(w - 1U));
                            const auto hy =
                                std::clamp<std::int32_t>(static_cast<std::int32_t>(ii.yHotspot), 0,
                                                         static_cast<std::int32_t>(h - 1U));
                            const std::uint64_t hash = computeCursorShapeHash(
                                core::CursorShapeType::ColorBgra, w, h, hx, hy, packed);
                            latestCursor_.width = w;
                            latestCursor_.height = h;
                            latestCursor_.hotspotX = hx;
                            latestCursor_.hotspotY = hy;
                            latestCursor_.shapeType = core::CursorShapeType::ColorBgra;
                            latestCursor_.shapeHash = hash;
                            latestCursorShape_ = core::CursorShapeView{
                                .width = w,
                                .height = h,
                                .pitch = w * 4U,
                                .hotspotX = hx,
                                .hotspotY = hy,
                                .type = core::CursorShapeType::ColorBgra,
                                .shapeHash = hash,
                                .bgraPixels = packed,
                            };
                        }
                        ::ReleaseDC(nullptr, screenDc);
                    }
                }
            }
        }
        if (ii.hbmColor != nullptr) {
            ::DeleteObject(ii.hbmColor);
        }
        if (ii.hbmMask != nullptr) {
            ::DeleteObject(ii.hbmMask);
        }
    }

    [[nodiscard]] core::Result<std::optional<core::GpuVideoFrame>>
    maybeEmitVfrHeartbeat() noexcept {
        if (config_.vfrHeartbeatIntervalUs == 0U || !config_.useInternalTextureRing ||
            !hasValidRingFrame_ || ringTextures_[lastPublishedRingIdx_] == nullptr) {
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }
        const std::int64_t nowUs = core::nowUs();
        if ((nowUs - lastFrameEmitUs_) <
            static_cast<std::int64_t>(config_.vfrHeartbeatIntervalUs)) {
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }
        core::GpuVideoFrame out{};
        out.surface = core::NativeGpuTextureHandle{
            .texture = ringTextures_[lastPublishedRingIdx_].Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = mapDxgiFormat(ringFormat_),
            .width = ringWidth_,
            .height = ringHeight_,
        };
        out.colorSpace = outputMode_.colorSpace;
        out.frameIndex = ++frameIndex_;
        out.captureTimestampUs = nowUs;
        out.isHeartbeatFrame = true;
        lastFrameEmitUs_ = nowUs;
        ++stats_.heartbeatFramesEmitted;
        return std::optional<core::GpuVideoFrame>{out};
    }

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
        desc.Usage = D3D11_USAGE_DEFAULT; // 100% VRAM-only; 0 CPU staging copies
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;

        for (std::size_t i = 0; i < kTextureRingSize; ++i) {
            ringTextures_[i].Reset();
            if (FAILED(device_->CreateTexture2D(&desc, nullptr, &ringTextures_[i]))) {
                return core::makeError(core::ErrorCode::CaptureFailed,
                                       "Failed to allocate VRAM-only WGC capture ring texture");
            }
        }

        ringWidth_ = width;
        ringHeight_ = height;
        ringFormat_ = format;
        ringWriteIdx_ = 0U;
        lastPublishedRingIdx_ = 0U;
        hasValidRingFrame_ = false;
        return {};
    }

    VideoCaptureConfig config_{};
    ComPtr<ID3D11Device> device_{};
    ComPtr<ID3D11DeviceContext> context_{};
    ComPtr<WGD3D::IDirect3DDevice> winrtDevice_{};
    ComPtr<WGC::IGraphicsCaptureItem> captureItem_{};
    ComPtr<WGC::IDirect3D11CaptureFramePool> framePool_{};
    ComPtr<WGC::IGraphicsCaptureSession> captureSession_{};
    ComPtr<ID3D11Texture2D> acquiredTexture_{};

    std::shared_ptr<WgcCallbackState> cbState_{};
    EventRegistrationToken frameArrivedToken_{};
    EventRegistrationToken itemClosedToken_{};
    bool hasFrameArrivedToken_{false};
    bool hasItemClosedToken_{false};

    ABI::Windows::Graphics::SizeInt32 poolSize_{0, 0};
    WGD::DirectXPixelFormat poolPixelFormat_{WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized};
    WgcOutputMode outputMode_{};
    bool borderDisabled_{false};

    std::array<ComPtr<ID3D11Texture2D>, kTextureRingSize> ringTextures_{};
    UINT ringWidth_{0U};
    UINT ringHeight_{0U};
    DXGI_FORMAT ringFormat_{DXGI_FORMAT_UNKNOWN};
    std::size_t ringWriteIdx_{0U};
    std::size_t lastPublishedRingIdx_{0U};
    bool hasValidRingFrame_{false};
    std::int64_t lastFrameEmitUs_{0};

    std::vector<std::byte> normalizedCursorBgra_{};
    HCURSOR lastHcursor_{nullptr};
    core::CursorMetadata latestCursor_{};
    std::optional<core::CursorShapeView> latestCursorShape_{};
    CaptureRuntimeStats stats_{};
    std::uint64_t frameIndex_{0U};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoCapture> createWgcVideoCapture() {
    return std::make_unique<WgcVideoCapture>();
}

} // namespace remoteplay::media
