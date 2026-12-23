#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <ffnvcodec/nvEncodeAPI.h>
#include <AMF/components/ComponentCaps.h>
#include <AMF/components/VideoEncoderAV1.h>
#include <AMF/components/VideoEncoderHEVC.h>
#include <AMF/components/VideoEncoderVCE.h>
#include <AMF/core/Context.h>
#include <AMF/core/Factory.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kVendorNvidia = 0x10DEU;
constexpr std::uint32_t kVendorAmd = 0x1002U;
constexpr std::uint32_t kVendorIntel = 0x8086U;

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

class ScopedLibrary {
public:
    explicit ScopedLibrary(const wchar_t* dllName) noexcept : mod_(::LoadLibraryW(dllName)) {}
    ~ScopedLibrary() noexcept {
        if (mod_ != nullptr) {
            ::FreeLibrary(mod_);
        }
    }

    ScopedLibrary(const ScopedLibrary&) = delete;
    ScopedLibrary& operator=(const ScopedLibrary&) = delete;

    [[nodiscard]] bool loaded() const noexcept {
        return mod_ != nullptr;
    }

    template <typename Fn> [[nodiscard]] Fn resolve(const char* procName) const noexcept {
        if (mod_ == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<Fn>(::GetProcAddress(mod_, procName));
    }

private:
    HMODULE mod_{nullptr};
};

[[nodiscard]] bool guidEquals(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

/// Probes real NVIDIA NVENC driver capabilities on a specific physical NVIDIA IDXGIAdapter1.
void probeNvidiaNvencAdapter(IDXGIAdapter1* adapter, AdapterEncoderProfile& profile) noexcept {
    profile.vendor = EncoderVendor::NvidiaNvenc;

    ScopedLibrary nvLib(L"nvEncodeAPI64.dll");
    if (!nvLib.loaded()) {
        RP_LOG_WARN(core::LogCategory::Encode,
                    "nvEncodeAPI64.dll not found while probing NVIDIA adapter '{}'",
                    profile.adapterName);
        return;
    }

    using GetMaxVerFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);
    using CreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

    const auto getMaxVer = nvLib.resolve<GetMaxVerFn>("NvEncodeAPIGetMaxSupportedVersion");
    const auto createInstance = nvLib.resolve<CreateInstanceFn>("NvEncodeAPICreateInstance");
    if (getMaxVer == nullptr || createInstance == nullptr) {
        RP_LOG_WARN(core::LogCategory::Encode, "nvEncodeAPI64.dll missing expected entry points");
        return;
    }

    uint32_t driverMaxVer = 0;
    if (getMaxVer(&driverMaxVer) != NV_ENC_SUCCESS) {
        RP_LOG_WARN(core::LogCategory::Encode, "NvEncodeAPIGetMaxSupportedVersion failed");
        return;
    }

    const uint32_t driverMajor = driverMaxVer >> 4U;
    const uint32_t driverMinor = driverMaxVer & 0xFU;
    uint32_t negotiatedApiVer = NVENCAPI_VERSION;
    if (driverMajor < NVENCAPI_MAJOR_VERSION ||
        (driverMajor == NVENCAPI_MAJOR_VERSION && driverMinor < NVENCAPI_MINOR_VERSION)) {
        negotiatedApiVer = driverMajor | (driverMinor << 24U);
    }

    NV_ENCODE_API_FUNCTION_LIST fnList{};
    fnList.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (createInstance(&fnList) != NV_ENC_SUCCESS || fnList.nvEncOpenEncodeSessionEx == nullptr ||
        fnList.nvEncDestroyEncoder == nullptr) {
        RP_LOG_WARN(core::LogCategory::Encode,
                    "NvEncodeAPICreateInstance failed (driver={}.{}, header={}.{})", driverMajor,
                    driverMinor, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
        return;
    }

    // Create a short-lived D3D11 device bound strictly to this NVIDIA adapter.
    constexpr D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    if (FAILED(::D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT, kLevels, 2, D3D11_SDK_VERSION,
                                   &d3dDevice, nullptr, &d3dContext))) {
        RP_LOG_WARN(core::LogCategory::Encode,
                    "Failed to create temporary D3D11 device for NVENC probe on '{}'",
                    profile.adapterName);
        return;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
    openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    openParams.device = d3dDevice.Get();
    openParams.apiVersion = negotiatedApiVer;

    void* encoderSession = nullptr;
    if (fnList.nvEncOpenEncodeSessionEx(&openParams, &encoderSession) != NV_ENC_SUCCESS ||
        encoderSession == nullptr) {
        RP_LOG_WARN(core::LogCategory::Encode,
                    "nvEncOpenEncodeSessionEx failed on '{}' (api={}.{})", profile.adapterName,
                    driverMajor, driverMinor);
        return;
    }

    // Enumerate supported codec GUIDs
    uint32_t guidCount = 0;
    std::vector<GUID> encodeGuids;
    if (fnList.nvEncGetEncodeGUIDCount != nullptr && fnList.nvEncGetEncodeGUIDs != nullptr &&
        fnList.nvEncGetEncodeGUIDCount(encoderSession, &guidCount) == NV_ENC_SUCCESS &&
        guidCount > 0U) {
        encodeGuids.resize(guidCount);
        uint32_t fetched = 0;
        if (fnList.nvEncGetEncodeGUIDs(encoderSession, encodeGuids.data(), guidCount, &fetched) ==
            NV_ENC_SUCCESS) {
            encodeGuids.resize(fetched);
        } else {
            encodeGuids.clear();
        }
    }

    auto queryCodec = [&](const GUID& codecGuid, CodecCapabilities& outCaps) noexcept {
        const bool hasGuid = std::ranges::any_of(
            encodeGuids, [&](const GUID& g) noexcept { return guidEquals(g, codecGuid); });
        if (!hasGuid) {
            return;
        }

        outCaps.supported = true;
        outCaps.maxWidth = 3840;
        outCaps.maxHeight = 2160;
        outCaps.maxFps = 240;

        auto getCap = [&](NV_ENC_CAPS cap) noexcept -> int {
            if (fnList.nvEncGetEncodeCaps == nullptr) {
                return 0;
            }
            NV_ENC_CAPS_PARAM param{};
            param.version = NV_ENC_CAPS_PARAM_VER;
            param.capsToQuery = cap;
            int val = 0;
            if (fnList.nvEncGetEncodeCaps(encoderSession, codecGuid, &param, &val) ==
                NV_ENC_SUCCESS) {
                return val;
            }
            return 0;
        };

        outCaps.supports444 = getCap(NV_ENC_CAPS_SUPPORT_YUV444_ENCODE) > 0;
        outCaps.supports10Bit = getCap(NV_ENC_CAPS_SUPPORT_10BIT_ENCODE) > 0;
        outCaps.supportsBitExactLossless = getCap(NV_ENC_CAPS_SUPPORT_LOSSLESS_ENCODE) > 0;
        outCaps.supportsReferenceInvalidation =
            getCap(NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) > 0;
        outCaps.supportsIntraRefresh = getCap(NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) > 0;

        const int wMax = getCap(NV_ENC_CAPS_WIDTH_MAX);
        const int hMax = getCap(NV_ENC_CAPS_HEIGHT_MAX);
        if (wMax > 0) {
            outCaps.maxWidth = static_cast<std::uint32_t>(wMax);
        }
        if (hMax > 0) {
            outCaps.maxHeight = static_cast<std::uint32_t>(hMax);
        }

        // Check direct BGRA8 (NV_ENC_BUFFER_FORMAT_ARGB) / ABGR10 input format support
        if (fnList.nvEncGetInputFormatCount != nullptr && fnList.nvEncGetInputFormats != nullptr) {
            uint32_t fmtCount = 0;
            if (fnList.nvEncGetInputFormatCount(encoderSession, codecGuid, &fmtCount) ==
                    NV_ENC_SUCCESS &&
                fmtCount > 0U) {
                std::vector<NV_ENC_BUFFER_FORMAT> formats(fmtCount);
                uint32_t fetched = 0;
                if (fnList.nvEncGetInputFormats(encoderSession, codecGuid, formats.data(), fmtCount,
                                                &fetched) == NV_ENC_SUCCESS) {
                    formats.resize(fetched);
                    for (const auto f : formats) {
                        if (f == NV_ENC_BUFFER_FORMAT_ARGB || f == NV_ENC_BUFFER_FORMAT_ABGR10) {
                            outCaps.supportsDirectBgraInput = true;
                            break;
                        }
                    }
                }
            }
        }
    };

    queryCodec(NV_ENC_CODEC_H264_GUID, profile.capabilities.h264);
    queryCodec(NV_ENC_CODEC_HEVC_GUID, profile.capabilities.hevc);
    queryCodec(NV_ENC_CODEC_AV1_GUID, profile.capabilities.av1);

    profile.capabilities.syncAggregatesFromCodecs();
    profile.isHardwareAccelerated = profile.capabilities.supportsH264 ||
                                    profile.capabilities.supportsHevc ||
                                    profile.capabilities.supportsAv1;

    (void)fnList.nvEncDestroyEncoder(encoderSession);
}

/// Probes real AMD VCN/AMF hardware encoder capabilities on a specific physical AMD IDXGIAdapter1.
void probeAmdAmfAdapter(IDXGIAdapter1* adapter, AdapterEncoderProfile& profile) noexcept {
    profile.vendor = EncoderVendor::AmdAmf;

    ScopedLibrary amfLib(L"amfrt64.dll");
    if (!amfLib.loaded()) {
        return;
    }

    const auto amfInit = amfLib.resolve<AMFInit_Fn>(AMF_INIT_FUNCTION_NAME);
    if (amfInit == nullptr) {
        return;
    }

    // Confirm D3D11 hardware video support on this exact AMD adapter.
    constexpr D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    if (FAILED(::D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT, kLevels, 2, D3D11_SDK_VERSION,
                                   &d3dDevice, nullptr, &d3dContext))) {
        return;
    }

    amf::AMFFactory* factory = nullptr;
    if (amfInit(AMF_FULL_VERSION, &factory) != AMF_OK || factory == nullptr) {
        return;
    }

    amf::AMFContextPtr context;
    if (factory->CreateContext(&context) != AMF_OK || !context) {
        return;
    }
    if (context->InitDX11(d3dDevice.Get(), amf::AMF_DX11_1) != AMF_OK &&
        context->InitDX11(d3dDevice.Get(), amf::AMF_DX11_0) != AMF_OK) {
        context->Terminate();
        return;
    }

    auto probeCodec = [&](const wchar_t* componentId, CodecCapabilities& outCaps) noexcept {
        amf::AMFComponentPtr comp;
        if (factory->CreateComponent(context, componentId, &comp) != AMF_OK || !comp) {
            return;
        }
        amf::AMFCapsPtr caps;
        if (comp->GetCaps(&caps) != AMF_OK || !caps) {
            comp->Terminate();
            return;
        }
        const amf::AMF_ACCELERATION_TYPE accel = caps->GetAccelerationType();
        if (accel != amf::AMF_ACCEL_HARDWARE && accel != amf::AMF_ACCEL_GPU) {
            comp->Terminate();
            return;
        }

        outCaps.supported = true;
        outCaps.supports444 = false; // AMD VCN hardware encoders are 4:2:0 output
        outCaps.supportsBitExactLossless = false;
        outCaps.supportsReferenceInvalidation = false;
        outCaps.supportsIntraRefresh = true;
        outCaps.maxWidth = 4096;
        outCaps.maxHeight = 2160;
        outCaps.maxFps = 120;

        amf::AMFIOCapsPtr inCaps;
        if (caps->GetInputCaps(&inCaps) == AMF_OK && inCaps) {
            amf_int32 minW = 0;
            amf_int32 maxW = 0;
            amf_int32 minH = 0;
            amf_int32 maxH = 0;
            inCaps->GetWidthRange(&minW, &maxW);
            inCaps->GetHeightRange(&minH, &maxH);
            if (maxW > 0) {
                outCaps.maxWidth = static_cast<std::uint32_t>(maxW);
            }
            if (maxH > 0) {
                outCaps.maxHeight = static_cast<std::uint32_t>(maxH);
            }
            const amf_int32 fmtCount = inCaps->GetNumOfFormats();
            for (amf_int32 i = 0; i < fmtCount; ++i) {
                amf::AMF_SURFACE_FORMAT fmt = amf::AMF_SURFACE_UNKNOWN;
                amf_bool native = false;
                if (inCaps->GetFormatAt(i, &fmt, &native) == AMF_OK) {
                    if (fmt == amf::AMF_SURFACE_P010 || fmt == amf::AMF_SURFACE_R10G10B10A2) {
                        outCaps.supports10Bit = true;
                    }
                    if (fmt == amf::AMF_SURFACE_BGRA || fmt == amf::AMF_SURFACE_RGBA ||
                        fmt == amf::AMF_SURFACE_R10G10B10A2) {
                        outCaps.supportsDirectBgraInput = true;
                    }
                }
            }
        }

        // H.264 VCN silicon is strictly 8-bit Main/High
        if (std::wcscmp(componentId, AMFVideoEncoderVCE_AVC) == 0) {
            outCaps.supports10Bit = false;
        }
        comp->Terminate();
    };

    probeCodec(AMFVideoEncoderVCE_AVC, profile.capabilities.h264);
    probeCodec(AMFVideoEncoder_HEVC, profile.capabilities.hevc);
    probeCodec(AMFVideoEncoder_AV1, profile.capabilities.av1);

    profile.capabilities.syncAggregatesFromCodecs();
    profile.isHardwareAccelerated = profile.capabilities.supportsH264 ||
                                    profile.capabilities.supportsHevc ||
                                    profile.capabilities.supportsAv1;

    context->Terminate();
}

/// Safely probes Intel QSV / oneVPL runtime availability.
void probeIntelQsvAdapter(IDXGIAdapter1* adapter, AdapterEncoderProfile& profile) noexcept {
    profile.vendor = EncoderVendor::IntelQsv;

    ScopedLibrary vplLib(L"libvpl.dll");
    if (!vplLib.loaded()) {
        return;
    }

    constexpr D3D_FEATURE_LEVEL kLevels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    ComPtr<ID3D11Device> d3dDevice;
    ComPtr<ID3D11DeviceContext> d3dContext;
    if (FAILED(::D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT, kLevels, 2, D3D11_SDK_VERSION,
                                   &d3dDevice, nullptr, &d3dContext))) {
        return;
    }

    profile.capabilities.h264 = {.supported = true,
                                 .supportsIntraRefresh = true,
                                 .maxWidth = 4096,
                                 .maxHeight = 2160,
                                 .maxFps = 120};
    profile.capabilities.hevc = {.supported = true,
                                 .supports10Bit = true,
                                 .supportsIntraRefresh = true,
                                 .maxWidth = 4096,
                                 .maxHeight = 2160,
                                 .maxFps = 120};
    profile.capabilities.syncAggregatesFromCodecs();
    profile.isHardwareAccelerated = true;
}

[[nodiscard]] int scoreAdapter(const AdapterEncoderProfile& p) noexcept {
    if (!p.isHardwareAccelerated) {
        return 0;
    }
    int score = 10;
    if (p.capabilities.supportsBitExactLossless) {
        score += 100;
    }
    if (p.capabilities.supports444) {
        score += 50;
    }
    if (p.capabilities.supports10Bit) {
        score += 25;
    }
    if (p.capabilities.supportsAv1) {
        score += 20;
    }
    if (p.capabilities.supportsHevc) {
        score += 15;
    }
    if (p.capabilities.supportsDirectBgraInput) {
        score += 10;
    }
    if (p.capabilities.supportsReferenceInvalidation) {
        score += 10;
    }
    return score;
}

} // namespace

core::Result<std::vector<AdapterEncoderProfile>> EncoderCapabilityRegistry::probeAllAdapters() {
    adapters_.clear();

    ComPtr<IDXGIFactory1> factory;
    if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return core::makeError(core::ErrorCode::EncoderError,
                               "CreateDXGIFactory1 failed during encoder capability probe");
    }

    for (UINT idx = 0;; ++idx) {
        ComPtr<IDXGIAdapter1> adapter;
        const HRESULT hr = factory->EnumAdapters1(idx, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr)) {
            continue;
        }

        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
            continue;
        }

        AdapterEncoderProfile profile{};
        profile.adapterIndex = idx;
        profile.adapterName = wideToUtf8(desc.Description);
        profile.vendorId = desc.VendorId;
        profile.deviceId = desc.DeviceId;
        profile.adapterLuidHigh = desc.AdapterLuid.HighPart;
        profile.adapterLuidLow = desc.AdapterLuid.LowPart;

        try {
            if (desc.VendorId == kVendorNvidia) {
                probeNvidiaNvencAdapter(adapter.Get(), profile);
            } else if (desc.VendorId == kVendorAmd) {
                probeAmdAmfAdapter(adapter.Get(), profile);
            } else if (desc.VendorId == kVendorIntel) {
                probeIntelQsvAdapter(adapter.Get(), profile);
            }
        } catch (...) {
            RP_LOG_WARN(core::LogCategory::Encode,
                        "Caught unexpected exception while probing adapter '{}'",
                        profile.adapterName);
        }

        RP_LOG_INFO(core::LogCategory::Encode,
                    "Probed GPU '{}' (hw={}, h264={}, hevc={}, av1={}, 444={}, 10bit={}, "
                    "lossless={}, direct_bgra={}, rpi={}, max={}x{})",
                    profile.adapterName, profile.isHardwareAccelerated,
                    profile.capabilities.supportsH264, profile.capabilities.supportsHevc,
                    profile.capabilities.supportsAv1, profile.capabilities.supports444,
                    profile.capabilities.supports10Bit,
                    profile.capabilities.supportsBitExactLossless,
                    profile.capabilities.supportsDirectBgraInput,
                    profile.capabilities.supportsReferenceInvalidation,
                    profile.capabilities.maxWidth, profile.capabilities.maxHeight);

        adapters_.push_back(std::move(profile));
    }

    return adapters_;
}

const AdapterEncoderProfile*
EncoderCapabilityRegistry::findByAdapterLuid(std::int32_t luidHigh,
                                             std::uint32_t luidLow) const noexcept {
    for (const auto& a : adapters_) {
        if (a.adapterLuidHigh == luidHigh && a.adapterLuidLow == luidLow) {
            return &a;
        }
    }
    return nullptr;
}

const AdapterEncoderProfile* EncoderCapabilityRegistry::selectBestHardwareEncoder() const noexcept {
    const AdapterEncoderProfile* best = nullptr;
    int bestScore = 0;
    for (const auto& a : adapters_) {
        const int s = scoreAdapter(a);
        if (s > bestScore) {
            bestScore = s;
            best = &a;
        }
    }
    return best;
}

} // namespace remoteplay::media
