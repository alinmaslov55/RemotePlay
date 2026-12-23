#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/GpuContext.hpp"

#include <mutex>
#include <string>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

void ensurePerMonitorDpiAwareness() noexcept {
    static std::once_flag once;
    std::call_once(once, []() noexcept {
        (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    });
}

[[nodiscard]] std::string wideToUtf8(const wchar_t* wide) {
    if (wide == nullptr || *wide == L'\0') {
        return {};
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, wide, -1, utf8.data(), needed - 1, nullptr, nullptr);
    return utf8;
}

[[nodiscard]] core::ColorSpaceInfo extractOutputColorSpace(IDXGIOutput* output) noexcept {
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

class DxgiGpuContext final : public IGpuContext {
public:
    DxgiGpuContext() = default;
    ~DxgiGpuContext() override {
        shutdown();
    }

    core::Result<std::vector<DisplayOutputInfo>> enumerateDisplays() const override {
        ensurePerMonitorDpiAwareness();

        ComPtr<IDXGIFactory1> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "CreateDXGIFactory1 failed while enumerating displays");
        }

        std::vector<DisplayOutputInfo> displays;
        std::uint32_t globalMonitorIndex = 0;

        for (UINT adapterIdx = 0;; ++adapterIdx) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT hrAdapter = factory->EnumAdapters1(adapterIdx, &adapter);
            if (hrAdapter == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(hrAdapter)) {
                continue;
            }

            DXGI_ADAPTER_DESC1 adapterDesc{};
            if (FAILED(adapter->GetDesc1(&adapterDesc))) {
                continue;
            }
            if ((adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
                continue;
            }

            const std::string adapterName = wideToUtf8(adapterDesc.Description);

            for (UINT outIdx = 0;; ++outIdx) {
                ComPtr<IDXGIOutput> output;
                const HRESULT hrOut = adapter->EnumOutputs(outIdx, &output);
                if (hrOut == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (FAILED(hrOut)) {
                    continue;
                }

                DXGI_OUTPUT_DESC outDesc{};
                if (FAILED(output->GetDesc(&outDesc)) || outDesc.AttachedToDesktop == FALSE) {
                    continue;
                }

                DisplayOutputInfo info{};
                info.monitorIndex = globalMonitorIndex++;
                info.adapterIndex = adapterIdx;
                info.outputIndexOnAdapter = outIdx;
                info.monitorName = wideToUtf8(outDesc.DeviceName);
                info.adapterName = adapterName;
                info.adapterVendorId = adapterDesc.VendorId;
                info.desktopLeft = outDesc.DesktopCoordinates.left;
                info.desktopTop = outDesc.DesktopCoordinates.top;
                info.width = static_cast<std::uint32_t>(outDesc.DesktopCoordinates.right -
                                                        outDesc.DesktopCoordinates.left);
                info.height = static_cast<std::uint32_t>(outDesc.DesktopCoordinates.bottom -
                                                         outDesc.DesktopCoordinates.top);
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (::EnumDisplaySettingsExW(outDesc.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0U) !=
                        FALSE &&
                    dm.dmDisplayFrequency > 1U) {
                    info.refreshRateNum = dm.dmDisplayFrequency * 1000U;
                    info.refreshRateDen = 1000U;
                }
                info.isPrimary = (info.desktopLeft == 0 && info.desktopTop == 0);
                info.colorSpace = extractOutputColorSpace(output.Get());

                displays.push_back(std::move(info));
            }
        }

        return displays;
    }

    core::Status initializeForMonitor(std::uint32_t monitorIndex) override {
        ensurePerMonitorDpiAwareness();
        shutdown();

        auto displaysRes = enumerateDisplays();
        if (!displaysRes.has_value()) {
            return std::unexpected(std::move(displaysRes.error()));
        }

        const auto& displays = *displaysRes;
        if (monitorIndex >= displays.size()) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Requested monitorIndex " + std::to_string(monitorIndex) +
                                       " out of range (found " + std::to_string(displays.size()) +
                                       " displays)");
        }

        const DisplayOutputInfo target = displays[monitorIndex];
        return initializeOnAdapterInternal(target.adapterIndex, target);
    }

    core::Status initializeForAdapter(std::uint32_t adapterIndex) override {
        ensurePerMonitorDpiAwareness();
        shutdown();

        ComPtr<IDXGIFactory1> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return core::makeError(core::ErrorCode::CaptureFailed, "CreateDXGIFactory1 failed");
        }

        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(adapterIndex, &adapter))) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "DXGI adapterIndex " + std::to_string(adapterIndex) +
                                       " not found");
        }

        DXGI_ADAPTER_DESC1 adapterDesc{};
        if (FAILED(adapter->GetDesc1(&adapterDesc))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IDXGIAdapter1::GetDesc1 failed");
        }

        DisplayOutputInfo info{};
        info.adapterIndex = adapterIndex;
        info.adapterName = wideToUtf8(adapterDesc.Description);
        info.adapterVendorId = adapterDesc.VendorId;
        info.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

        return initializeOnAdapterInternal(adapterIndex, info);
    }

    core::Status initializeBestDecodeAdapter(std::uint32_t displayMonitorIndex) override {
        ensurePerMonitorDpiAwareness();
        shutdown();

        DisplayOutputInfo displayInfo{};
        displayInfo.width = 1920U;
        displayInfo.height = 1080U;
        displayInfo.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

        auto displaysRes = enumerateDisplays();
        if (displaysRes.has_value() && !displaysRes->empty()) {
            const std::size_t idx =
                (displayMonitorIndex < displaysRes->size()) ? displayMonitorIndex : 0U;
            displayInfo = (*displaysRes)[idx];
        }

        // On hybrid Optimus laptops (iGPU driving monitor 0 + discrete NVIDIA RTX GPU), bind
        // Guest decode/render to the discrete NVIDIA adapter so NVDEC 4:4:4 & Bit-Exact Lossless
        // hardware decode work automatically while preserving the real monitor's resolution/HDR10.
        ComPtr<IDXGIFactory1> factory;
        if (SUCCEEDED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory))) && factory) {
            for (UINT adapterIdx = 0U;; ++adapterIdx) {
                ComPtr<IDXGIAdapter1> adapter;
                if (factory->EnumAdapters1(adapterIdx, &adapter) == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                if (!adapter) {
                    continue;
                }
                DXGI_ADAPTER_DESC1 desc{};
                if (FAILED(adapter->GetDesc1(&desc))) {
                    continue;
                }
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
                    continue;
                }
                if (desc.VendorId == 0x10DEU) {
                    DisplayOutputInfo target = displayInfo;
                    target.adapterIndex = adapterIdx;
                    target.adapterName = wideToUtf8(desc.Description);
                    target.adapterVendorId = desc.VendorId;
                    if (auto st = initializeOnAdapterInternal(adapterIdx, target); st.has_value()) {
                        return {};
                    }
                    break;
                }
            }
        }

        return initializeForMonitor(displayMonitorIndex);
    }

    core::NativeGpuDeviceHandle nativeDevice() const noexcept override {
        if (!initialized_) {
            return {};
        }
        return core::NativeGpuDeviceHandle{
            .device = device_.Get(),
            .immediateContext = context_.Get(),
            .backend = core::GpuBackend::D3D11,
        };
    }

    const DisplayOutputInfo& activeDisplay() const noexcept override {
        return activeDisplay_;
    }

    bool isInitialized() const noexcept override {
        return initialized_;
    }

    bool isDeviceRemoved() const noexcept override {
        return !device_ || (device_->GetDeviceRemovedReason() != S_OK);
    }

    void shutdown() noexcept override {
        if (context_) {
            context_->ClearState();
            context_->Flush();
            context_.Reset();
        }
        device_.Reset();
        activeDisplay_ = {};
        initialized_ = false;
    }

private:
    core::Status initializeOnAdapterInternal(std::uint32_t adapterIndex,
                                             const DisplayOutputInfo& targetInfo) {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            return core::makeError(core::ErrorCode::CaptureFailed, "CreateDXGIFactory1 failed");
        }

        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(adapterIndex, &adapter))) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Failed to locate owning IDXGIAdapter1 for adapter " +
                                       std::to_string(adapterIndex));
        }

        constexpr D3D_FEATURE_LEVEL kFeatureLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };

        const UINT createFlags =
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        D3D_FEATURE_LEVEL selectedLevel = D3D_FEATURE_LEVEL_11_0;

        const HRESULT hrCreate =
            ::D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, createFlags,
                                kFeatureLevels, static_cast<UINT>(std::size(kFeatureLevels)),
                                D3D11_SDK_VERSION, &device_, &selectedLevel, &context_);
        if (FAILED(hrCreate)) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "D3D11CreateDevice failed on adapter '" +
                                       targetInfo.adapterName + "'");
        }

        // Enable ID3D11Multithread so Capture, GPU CSC, and Hardware Encode share one device
        // safely.
        ComPtr<ID3D11Multithread> multithread;
        if (SUCCEEDED(device_.As(&multithread))) {
            multithread->SetMultithreadProtected(TRUE);
        }

        // Request elevated GPU scheduling priority (best-effort; may require privilege on some OS
        // builds).
        ComPtr<IDXGIDevice> dxgiDevice;
        if (SUCCEEDED(device_.As(&dxgiDevice))) {
            (void)dxgiDevice->SetGPUThreadPriority(7);
        }

        activeDisplay_ = targetInfo;
        initialized_ = true;

        RP_LOG_INFO(core::LogCategory::Capture,
                    "Initialized Host D3D11 GpuContext (adapterIndex={}, adapter='{}', "
                    "monitor='{}' {}x{}, hdr={})",
                    activeDisplay_.adapterIndex, activeDisplay_.adapterName,
                    activeDisplay_.monitorName, activeDisplay_.width, activeDisplay_.height,
                    activeDisplay_.colorSpace.hdr.enabled);
        return {};
    }

    ComPtr<ID3D11Device> device_{};
    ComPtr<ID3D11DeviceContext> context_{};
    DisplayOutputInfo activeDisplay_{};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IGpuContext> createPlatformGpuContext() {
    return std::make_unique<DxgiGpuContext>();
}

} // namespace remoteplay::media
