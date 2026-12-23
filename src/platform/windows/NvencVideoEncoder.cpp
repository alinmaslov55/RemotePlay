#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/MpscQueue.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <ffnvcodec/nvEncodeAPI.h>
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kResourceCacheCapacity = 16;
constexpr std::size_t kSeiScratchInitialBytes = 4U * 1024U * 1024U;
constexpr std::uint64_t kD3D12BitstreamBufferBytes = 16ULL * 1024ULL * 1024ULL;

[[nodiscard]] bool guidEquals(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

[[nodiscard]] const char* nvStatusName(NVENCSTATUS status) noexcept {
    switch (status) {
    case NV_ENC_SUCCESS:
        return "NV_ENC_SUCCESS";
    case NV_ENC_ERR_NO_ENCODE_DEVICE:
        return "NV_ENC_ERR_NO_ENCODE_DEVICE";
    case NV_ENC_ERR_UNSUPPORTED_DEVICE:
        return "NV_ENC_ERR_UNSUPPORTED_DEVICE";
    case NV_ENC_ERR_INVALID_ENCODERDEVICE:
        return "NV_ENC_ERR_INVALID_ENCODERDEVICE";
    case NV_ENC_ERR_INVALID_DEVICE:
        return "NV_ENC_ERR_INVALID_DEVICE";
    case NV_ENC_ERR_DEVICE_NOT_EXIST:
        return "NV_ENC_ERR_DEVICE_NOT_EXIST";
    case NV_ENC_ERR_INVALID_PTR:
        return "NV_ENC_ERR_INVALID_PTR";
    case NV_ENC_ERR_INVALID_EVENT:
        return "NV_ENC_ERR_INVALID_EVENT";
    case NV_ENC_ERR_INVALID_PARAM:
        return "NV_ENC_ERR_INVALID_PARAM";
    case NV_ENC_ERR_INVALID_CALL:
        return "NV_ENC_ERR_INVALID_CALL";
    case NV_ENC_ERR_OUT_OF_MEMORY:
        return "NV_ENC_ERR_OUT_OF_MEMORY";
    case NV_ENC_ERR_ENCODER_NOT_INITIALIZED:
        return "NV_ENC_ERR_ENCODER_NOT_INITIALIZED";
    case NV_ENC_ERR_UNSUPPORTED_PARAM:
        return "NV_ENC_ERR_UNSUPPORTED_PARAM";
    case NV_ENC_ERR_LOCK_BUSY:
        return "NV_ENC_ERR_LOCK_BUSY";
    case NV_ENC_ERR_NOT_ENOUGH_BUFFER:
        return "NV_ENC_ERR_NOT_ENOUGH_BUFFER";
    case NV_ENC_ERR_INVALID_VERSION:
        return "NV_ENC_ERR_INVALID_VERSION";
    case NV_ENC_ERR_MAP_FAILED:
        return "NV_ENC_ERR_MAP_FAILED";
    case NV_ENC_ERR_NEED_MORE_INPUT:
        return "NV_ENC_ERR_NEED_MORE_INPUT";
    case NV_ENC_ERR_ENCODER_BUSY:
        return "NV_ENC_ERR_ENCODER_BUSY";
    case NV_ENC_ERR_EVENT_NOT_REGISTERD:
        return "NV_ENC_ERR_EVENT_NOT_REGISTERD";
    case NV_ENC_ERR_GENERIC:
        return "NV_ENC_ERR_GENERIC";
    case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY:
        return "NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY";
    case NV_ENC_ERR_UNIMPLEMENTED:
        return "NV_ENC_ERR_UNIMPLEMENTED";
    case NV_ENC_ERR_RESOURCE_REGISTER_FAILED:
        return "NV_ENC_ERR_RESOURCE_REGISTER_FAILED";
    case NV_ENC_ERR_RESOURCE_NOT_REGISTERED:
        return "NV_ENC_ERR_RESOURCE_NOT_REGISTERED";
    case NV_ENC_ERR_RESOURCE_NOT_MAPPED:
        return "NV_ENC_ERR_RESOURCE_NOT_MAPPED";
    case NV_ENC_ERR_NEED_MORE_OUTPUT:
        return "NV_ENC_ERR_NEED_MORE_OUTPUT";
    default:
        return "NV_ENC_ERR_UNKNOWN";
    }
}

[[nodiscard]] GUID codecToNvGuid(core::VideoCodec codec) noexcept {
    switch (codec) {
    case core::VideoCodec::H264:
        return NV_ENC_CODEC_H264_GUID;
    case core::VideoCodec::Hevc:
        return NV_ENC_CODEC_HEVC_GUID;
    case core::VideoCodec::Av1:
        return NV_ENC_CODEC_AV1_GUID;
    }
    return NV_ENC_CODEC_HEVC_GUID;
}

[[nodiscard]] NV_ENC_BUFFER_FORMAT pixelFormatToNvFormat(core::PixelFormat fmt) noexcept {
    switch (fmt) {
    case core::PixelFormat::Bgra8:
        return NV_ENC_BUFFER_FORMAT_ARGB;
    case core::PixelFormat::Rgb10A2:
        return NV_ENC_BUFFER_FORMAT_ABGR10;
    case core::PixelFormat::Ayuv:
        return NV_ENC_BUFFER_FORMAT_AYUV;
    case core::PixelFormat::Nv12:
        return NV_ENC_BUFFER_FORMAT_NV12;
    case core::PixelFormat::P010:
        return NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
    case core::PixelFormat::Yuv444P8:
        return NV_ENC_BUFFER_FORMAT_YUV444;
    case core::PixelFormat::Yuv444P10:
        return NV_ENC_BUFFER_FORMAT_YUV444_10BIT;
    case core::PixelFormat::Rgba16Float:
    case core::PixelFormat::Y410:
    case core::PixelFormat::Unknown:
    default:
        return NV_ENC_BUFFER_FORMAT_UNDEFINED;
    }
}

[[nodiscard]] NV_ENC_BIT_DEPTH bitDepthForNvBufferFormat(NV_ENC_BUFFER_FORMAT fmt) noexcept {
    switch (fmt) {
    case NV_ENC_BUFFER_FORMAT_ABGR10:
    case NV_ENC_BUFFER_FORMAT_ARGB10:
    case NV_ENC_BUFFER_FORMAT_YUV420_10BIT:
    case NV_ENC_BUFFER_FORMAT_YUV444_10BIT:
    case NV_ENC_BUFFER_FORMAT_P210:
        return NV_ENC_BIT_DEPTH_10;
    default:
        return NV_ENC_BIT_DEPTH_8;
    }
}

[[nodiscard]] NV_ENC_BUFFER_FORMAT defaultD3D12BufferFormat(const core::VideoProfile& profile,
                                                            bool isLossless) noexcept {
    if (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444 ||
        profile.colorSpace.chroma == core::ChromaSubsampling::Rgb) {
        if (profile.colorSpace.bitDepth >= 10U) {
            return NV_ENC_BUFFER_FORMAT_ABGR10;
        }
        return isLossless ? NV_ENC_BUFFER_FORMAT_AYUV : NV_ENC_BUFFER_FORMAT_ARGB;
    }
    if (profile.colorSpace.bitDepth >= 10U) {
        return NV_ENC_BUFFER_FORMAT_YUV420_10BIT;
    }
    return NV_ENC_BUFFER_FORMAT_NV12;
}

[[nodiscard]] bool isProfileLossless(const core::VideoProfile& profile) noexcept {
    return profile.bitrateKbps == 0U && profile.constQp == 0U;
}

[[nodiscard]] MASTERING_DISPLAY_INFO
buildNvMasteringDisplay(const core::HdrMetadata& hdr) noexcept {
    MASTERING_DISPLAY_INFO info{};
    // BT.2020 D65 primaries in 0.00002 chromaticity units
    info.g = {.x = 8500U, .y = 39850U};
    info.b = {.x = 6550U, .y = 2300U};
    info.r = {.x = 35400U, .y = 14600U};
    info.whitePoint = {.x = 15635U, .y = 16450U};
    const float maxNits = std::clamp(hdr.maxLuminanceNits, 100.0F, 10000.0F);
    const float minNits = std::clamp(hdr.minLuminanceNits, 0.0001F, 5.0F);
    info.maxLuma = static_cast<uint32_t>(std::lround(maxNits * 10000.0F));
    info.minLuma = static_cast<uint32_t>(std::lround(minNits * 10000.0F));
    return info;
}

[[nodiscard]] CONTENT_LIGHT_LEVEL buildNvContentLightLevel(const core::HdrMetadata& hdr) noexcept {
    CONTENT_LIGHT_LEVEL cll{};
    cll.maxContentLightLevel = hdr.maxContentLightLevel;
    cll.maxPicAverageLightLevel = hdr.maxFrameAverageLightLevel;
    return cll;
}

void populateVuiParameters(const core::ColorSpaceInfo& colorSpace,
                           NV_ENC_CONFIG_H264_VUI_PARAMETERS& vui) noexcept {
    const H273ColorInfo h273 = toH273ColorInfo(colorSpace);
    vui.videoSignalTypePresentFlag = 1U;
    vui.videoFormat = NV_ENC_VUI_VIDEO_FORMAT_UNSPECIFIED;
    vui.videoFullRangeFlag = h273.fullRange ? 1U : 0U;
    vui.colourDescriptionPresentFlag = 1U;
    vui.colourPrimaries = static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(h273.colourPrimaries);
    vui.transferCharacteristics =
        static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(h273.transferCharacteristics);
    vui.colourMatrix = static_cast<NV_ENC_VUI_MATRIX_COEFFS>(h273.matrixCoefficients);
}

class NvencLibrary {
public:
    NvencLibrary() = default;
    ~NvencLibrary() noexcept {
        unload();
    }

    NvencLibrary(const NvencLibrary&) = delete;
    NvencLibrary& operator=(const NvencLibrary&) = delete;

    [[nodiscard]] core::Status load() {
        if (module_ != nullptr) {
            return {};
        }

        module_ = ::LoadLibraryW(L"nvEncodeAPI64.dll");
        if (module_ == nullptr) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "nvEncodeAPI64.dll could not be loaded");
        }

        using GetMaxVerFn = NVENCSTATUS(NVENCAPI*)(uint32_t*);
        using CreateInstanceFn = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);

        const auto getMaxVer = reinterpret_cast<GetMaxVerFn>(
            ::GetProcAddress(module_, "NvEncodeAPIGetMaxSupportedVersion"));
        const auto createInstance = reinterpret_cast<CreateInstanceFn>(
            ::GetProcAddress(module_, "NvEncodeAPICreateInstance"));
        if (getMaxVer == nullptr || createInstance == nullptr) {
            unload();
            return core::makeError(core::ErrorCode::EncoderError,
                                   "nvEncodeAPI64.dll missing required entry points");
        }

        uint32_t driverMaxVer = 0;
        const NVENCSTATUS verStatus = getMaxVer(&driverMaxVer);
        if (verStatus != NV_ENC_SUCCESS) {
            unload();
            return core::makeError(core::ErrorCode::EncoderError,
                                   std::string("NvEncodeAPIGetMaxSupportedVersion failed: ") +
                                       nvStatusName(verStatus));
        }

        const uint32_t driverMajor = driverMaxVer >> 4U;
        const uint32_t driverMinor = driverMaxVer & 0xFU;
        negotiatedApiVersion_ = NVENCAPI_VERSION;
        if (driverMajor < NVENCAPI_MAJOR_VERSION ||
            (driverMajor == NVENCAPI_MAJOR_VERSION && driverMinor < NVENCAPI_MINOR_VERSION)) {
            negotiatedApiVersion_ = driverMajor | (driverMinor << 24U);
        }

        std::memset(&fnList_, 0, sizeof(fnList_));
        fnList_.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        const NVENCSTATUS createStatus = createInstance(&fnList_);
        if (createStatus != NV_ENC_SUCCESS || fnList_.nvEncOpenEncodeSessionEx == nullptr ||
            fnList_.nvEncInitializeEncoder == nullptr || fnList_.nvEncEncodePicture == nullptr ||
            fnList_.nvEncDestroyEncoder == nullptr) {
            unload();
            return core::makeError(core::ErrorCode::EncoderError,
                                   std::string("NvEncodeAPICreateInstance failed: ") +
                                       nvStatusName(createStatus));
        }

        return {};
    }

    void unload() noexcept {
        std::memset(&fnList_, 0, sizeof(fnList_));
        negotiatedApiVersion_ = 0;
        if (module_ != nullptr) {
            ::FreeLibrary(module_);
            module_ = nullptr;
        }
    }

    [[nodiscard]] const NV_ENCODE_API_FUNCTION_LIST& fn() const noexcept {
        return fnList_;
    }

    [[nodiscard]] uint32_t apiVersion() const noexcept {
        return negotiatedApiVersion_;
    }

private:
    HMODULE module_{nullptr};
    NV_ENCODE_API_FUNCTION_LIST fnList_{};
    uint32_t negotiatedApiVersion_{0};
};

struct RegisteredResourceEntry {
    void* resourcePtr{nullptr};
    ComPtr<IUnknown> resourceRef{};
    std::uint32_t subresourceIndex{0};
    NV_ENC_BUFFER_FORMAT bufferFormat{NV_ENC_BUFFER_FORMAT_UNDEFINED};
    std::uint32_t width{0};
    std::uint32_t height{0};
    NV_ENC_REGISTERED_PTR registeredHandle{nullptr};
    std::uint64_t lastUsedSeq{0};
};

class NvencVideoEncoder final : public IVideoEncoder {
public:
    NvencVideoEncoder() = default;
    ~NvencVideoEncoder() override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                            const core::VideoProfile& profile) override {
        shutdown();

        if (!gpuDevice.valid()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "NvencVideoEncoder requires a valid GPU device handle");
        }
        if (gpuDevice.backend != core::GpuBackend::D3D11 &&
            gpuDevice.backend != core::GpuBackend::D3D12) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "NvencVideoEncoder supports D3D11 and D3D12 devices only");
        }
        if (profile.width == 0U || profile.height == 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "VideoProfile width and height must be non-zero");
        }

        if (auto status = nvLib_.load(); !status.has_value()) {
            return status;
        }

        gpuDevice_ = gpuDevice;
        profile_ = profile;

        if (gpuDevice.backend == core::GpuBackend::D3D11) {
            auto* d3d11Dev = static_cast<ID3D11Device*>(gpuDevice.device);
            ComPtr<IDXGIDevice> dxgiDev;
            ComPtr<IDXGIAdapter> adapter;
            DXGI_ADAPTER_DESC adapterDesc{};
            const bool isNvidia = SUCCEEDED(d3d11Dev->QueryInterface(IID_PPV_ARGS(&dxgiDev))) &&
                                  SUCCEEDED(dxgiDev->GetAdapter(&adapter)) &&
                                  SUCCEEDED(adapter->GetDesc(&adapterDesc)) &&
                                  (adapterDesc.VendorId == 0x10DEU);

            if (isNvidia) {
                d3d11Device_ = d3d11Dev;
                crossAdapterBridge_ = false;
            } else {
                // Hybrid Optimus laptop: DXGI capture lives on the iGPU driving monitor 0,
                // while NVENC silicon lives on the discrete NVIDIA adapter. Create a dedicated
                // NVIDIA D3D11 device and transfer surfaces GPU-to-GPU via shared DXGI textures.
                auto nvDevRes = createNvidiaD3D11Device();
                if (!nvDevRes.has_value()) {
                    shutdown();
                    return std::unexpected(std::move(nvDevRes.error()));
                }
                sourceD3d11Device_ = d3d11Dev;
                d3d11Dev->GetImmediateContext(&sourceD3d11Context_);
                d3d11Device_ = std::move(*nvDevRes);
                d3d11Device_->GetImmediateContext(&nvD3d11Context_);
                crossAdapterBridge_ = true;
                RP_LOG_INFO(core::LogCategory::Encode,
                            "Hybrid GPU detected (capture vendor=0x{:04X}); enabled zero-CPU-copy "
                            "cross-adapter DXGI shared-texture bridge to NVIDIA NVENC",
                            adapterDesc.VendorId);
            }
        } else {
            auto* d3d12Dev = static_cast<ID3D12Device*>(gpuDevice.device);
            d3d12Device_ = d3d12Dev;
        }

        if (auto status = openSessionAndQueryCapabilities(); !status.has_value()) {
            shutdown();
            return status;
        }

        if (auto status = validateProfileAgainstCapabilities(profile_); !status.has_value()) {
            shutdown();
            return status;
        }

        const bool lossless = isProfileLossless(profile_);
        const NV_ENC_BIT_DEPTH initialInputDepth =
            (profile_.colorSpace.bitDepth >= 10U) ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        const NV_ENC_BUFFER_FORMAT initialD3D12Fmt =
            (gpuDevice_.backend == core::GpuBackend::D3D12)
                ? defaultD3D12BufferFormat(profile_, lossless)
                : NV_ENC_BUFFER_FORMAT_UNDEFINED;

        if (auto status = initializeEncoderPipeline(initialInputDepth, initialD3D12Fmt);
            !status.has_value()) {
            shutdown();
            return status;
        }

        seiScratchBuffer_.reserve(kSeiScratchInitialBytes);
        rebuildCachedHdrMetadata();

        initialized_ = true;
        RP_LOG_INFO(core::LogCategory::Encode,
                    "Initialized NVENC ({}, {}x{} @ {:.1f} Hz, codec={}, 444={}, {}b, lossless={}, "
                    "qp={}, kbps={}, hdr={}, rpi={}, intraRefresh={})",
                    gpuDevice_.backend == core::GpuBackend::D3D12 ? "D3D12" : "D3D11",
                    profile_.width, profile_.height, profile_.refreshRateHz(),
                    static_cast<int>(profile_.codec),
                    profile_.colorSpace.chroma == core::ChromaSubsampling::Yuv444,
                    static_cast<unsigned>(profile_.colorSpace.bitDepth), lossless,
                    static_cast<unsigned>(profile_.constQp), profile_.bitrateKbps,
                    profile_.colorSpace.hdr.enabled, rpiEnabled_, intraRefreshActive_);
        return {};
    }

    EncoderCapabilities capabilities() const noexcept override {
        return capabilities_;
    }

    core::Status encode(const core::GpuVideoFrame& frame, const EncodeHints& hints,
                        EncodedPacketCallback onPacket) override {
        if (!initialized_ || session_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "NvencVideoEncoder is not initialized");
        }
        if (!frame.surface.valid()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "GpuVideoFrame surface handle is invalid");
        }
        if (frame.surface.backend != gpuDevice_.backend) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "GpuVideoFrame backend does not match initialized GPU device");
        }
        if (frame.surface.width != profile_.width || frame.surface.height != profile_.height) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "GpuVideoFrame dimensions do not match active VideoProfile");
        }

        const NV_ENC_BUFFER_FORMAT nvFmt = pixelFormatToNvFormat(frame.surface.pixelFormat);
        if (nvFmt == NV_ENC_BUFFER_FORMAT_UNDEFINED) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported GpuVideoFrame PixelFormat for NVENC DirectX input");
        }

        // Align session input bit depth (and D3D12 bufferFormat) if first frame uses a
        // different compatible input surface format (e.g. BGRA8 bypass into 10-bit encode or
        // D3D12 BGRA8 instead of default AYUV).
        const NV_ENC_BIT_DEPTH frameInputDepth = bitDepthForNvBufferFormat(nvFmt);
        const bool needInputDepthAlign = (frameInputDepth != activeInputBitDepth_);
        const bool needD3D12FmtAlign =
            (gpuDevice_.backend == core::GpuBackend::D3D12 && nvFmt != activeD3D12BufferFormat_);
        if (needInputDepthAlign || needD3D12FmtAlign) {
            if (auto status = recreateEncoderSession(frameInputDepth, nvFmt); !status.has_value()) {
                return status;
            }
        }

        // Drain any pending cross-thread Reference Picture Invalidation requests.
        drainReferenceInvalidations(hints);

        core::NativeGpuTextureHandle encodeSurface = frame.surface;
        if (crossAdapterBridge_) {
            auto bridged = bridgeCrossAdapterD3D11Surface(frame.surface);
            if (!bridged.has_value()) {
                return std::unexpected(std::move(bridged.error()));
            }
            encodeSurface = *bridged;
        }

        // Register (cached, zero steady-state allocations) and map the VRAM surface.
        auto regRes = acquireRegisteredResource(encodeSurface, nvFmt);
        if (!regRes.has_value()) {
            return std::unexpected(std::move(regRes.error()));
        }

        NV_ENC_MAP_INPUT_RESOURCE mapParams{};
        mapParams.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        mapParams.registeredResource = *regRes;
        const NVENCSTATUS mapStatus = nvLib_.fn().nvEncMapInputResource(session_, &mapParams);
        if (mapStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncMapInputResource", mapStatus);
        }

        struct ScopedUnmap {
            const NV_ENCODE_API_FUNCTION_LIST& fn;
            void* session;
            NV_ENC_INPUT_PTR mapped;
            ~ScopedUnmap() noexcept {
                if (mapped != nullptr) {
                    (void)fn.nvEncUnmapInputResource(session, mapped);
                }
            }
        } unmapGuard{nvLib_.fn(), session_, mapParams.mappedResource};

        const bool forceIdr = hints.forceIdr ||
                              forceIdrPending_.exchange(false, std::memory_order_acq_rel) ||
                              (encodedFrameCounter_ == 0U);

        NV_ENC_PIC_PARAMS picParams{};
        picParams.version = NV_ENC_PIC_PARAMS_VER;
        picParams.inputWidth = profile_.width;
        picParams.inputHeight = profile_.height;
        picParams.inputPitch = profile_.width;
        picParams.bufferFmt = mapParams.mappedBufferFmt;
        picParams.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        picParams.pictureType = NV_ENC_PIC_TYPE_UNKNOWN;
        picParams.frameIdx = static_cast<uint32_t>(encodedFrameCounter_);
        picParams.inputTimeStamp = frame.frameIndex;
        picParams.inputDuration = 1U;
        if (forceIdr) {
            picParams.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
        } else if (hints.startIntraRefresh && intraRefreshActive_) {
            const std::uint32_t waveFrames =
                (hints.intraRefreshFrames >= 2U) ? hints.intraRefreshFrames : 6U;
            if (profile_.codec == core::VideoCodec::H264) {
                picParams.codecPicParams.h264PicParams.forceIntraRefreshWithFrameCnt = waveFrames;
            } else if (profile_.codec == core::VideoCodec::Hevc) {
                picParams.codecPicParams.hevcPicParams.forceIntraRefreshWithFrameCnt = waveFrames;
            } else {
                picParams.codecPicParams.av1PicParams.forceIntraRefreshWithFrameCnt = waveFrames;
            }
        }

        if (profile_.colorSpace.hdr.enabled && forceIdr) {
            if (profile_.codec == core::VideoCodec::Hevc) {
                picParams.codecPicParams.hevcPicParams.pMasteringDisplay = &nvMasteringDisplay_;
                picParams.codecPicParams.hevcPicParams.pMaxCll = &nvContentLightLevel_;
            } else if (profile_.codec == core::VideoCodec::Av1) {
                picParams.codecPicParams.av1PicParams.pMasteringDisplay = &nvMasteringDisplay_;
                picParams.codecPicParams.av1PicParams.pMaxCll = &nvContentLightLevel_;
            }
        }

        NV_ENC_INPUT_RESOURCE_D3D12 d3d12Input{};
        NV_ENC_OUTPUT_RESOURCE_D3D12 d3d12Output{};
        void* lockOutputPtr = nullptr;

        if (gpuDevice_.backend == core::GpuBackend::D3D11) {
            picParams.inputBuffer = mapParams.mappedResource;
            picParams.outputBitstream = d3d11BitstreamBuffer_;
            picParams.completionEvent = d3d11AsyncEvent_;
            lockOutputPtr = d3d11BitstreamBuffer_;
        } else {
            d3d12Input.version = NV_ENC_INPUT_RESOURCE_D3D12_VER;
            d3d12Input.pInputBuffer = mapParams.mappedResource;
            if (frame.completionFence.valid()) {
                d3d12Input.inputFencePoint.version = NV_ENC_FENCE_POINT_D3D12_VER;
                d3d12Input.inputFencePoint.pFence = frame.completionFence.fence;
                d3d12Input.inputFencePoint.waitValue = frame.completionFence.value;
                d3d12Input.inputFencePoint.bWait = 1U;
            }

            ++d3d12FenceValue_;
            d3d12Output.version = NV_ENC_OUTPUT_RESOURCE_D3D12_VER;
            d3d12Output.pOutputBuffer = d3d12MappedBitstream_;
            d3d12Output.outputFencePoint.version = NV_ENC_FENCE_POINT_D3D12_VER;
            d3d12Output.outputFencePoint.pFence = d3d12OutputFence_.Get();
            d3d12Output.outputFencePoint.signalValue = d3d12FenceValue_;
            d3d12Output.outputFencePoint.bSignal = 1U;

            picParams.inputBuffer = &d3d12Input;
            picParams.outputBitstream = &d3d12Output;
            lockOutputPtr = &d3d12Output;
        }

        const NVENCSTATUS encStatus = nvLib_.fn().nvEncEncodePicture(session_, &picParams);
        if (encStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncEncodePicture", encStatus);
        }

        if (d3d11AsyncEvent_ != nullptr) {
            const DWORD waitRes = ::WaitForSingleObject(d3d11AsyncEvent_, 2000U);
            if (waitRes != WAIT_OBJECT_0) {
                return core::makeError(core::ErrorCode::Timeout,
                                       "Timed out waiting for NVENC async encode completion event");
            }
        }

        NV_ENC_LOCK_BITSTREAM lockParams{};
        lockParams.version = NV_ENC_LOCK_BITSTREAM_VER;
        lockParams.outputBitstream = lockOutputPtr;
        const NVENCSTATUS lockStatus = nvLib_.fn().nvEncLockBitstream(session_, &lockParams);
        if (lockStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncLockBitstream", lockStatus);
        }

        struct ScopedUnlock {
            const NV_ENCODE_API_FUNCTION_LIST& fn;
            void* session;
            void* outputPtr;
            ~ScopedUnlock() noexcept {
                if (outputPtr != nullptr) {
                    (void)fn.nvEncUnlockBitstream(session, outputPtr);
                }
            }
        } unlockGuard{nvLib_.fn(), session_, lockOutputPtr};

        const std::int64_t completeTsUs = core::nowUs();
        const bool isIdr = (lockParams.pictureType == NV_ENC_PIC_TYPE_IDR) ||
                           (lockParams.pictureType == NV_ENC_PIC_TYPE_I && forceIdr);

        std::span<const std::byte> payload{
            static_cast<const std::byte*>(lockParams.bitstreamBufferPtr),
            static_cast<std::size_t>(lockParams.bitstreamSizeInBytes),
        };

        // Guarantee HDR10 SEI 137/144 presence on HEVC IDRs even on older drivers that ignore
        // pMasteringDisplay/pMaxCll, using pre-reserved scratch memory (zero steady-state allocs).
        if (isIdr && profile_.codec == core::VideoCodec::Hevc && !cachedHevcHdr10Sei_.empty()) {
            const AnnexBNalSummary summary = inspectAnnexBNals(core::VideoCodec::Hevc, payload);
            if (!summary.hasSei) {
                auto injectStatus = injectMetadataBeforeIdrSlice(
                    core::VideoCodec::Hevc, payload, cachedHevcHdr10Sei_, seiScratchBuffer_);
                if (injectStatus.has_value()) {
                    payload = seiScratchBuffer_;
                }
            }
        }

        ++encodedFrameCounter_;

        const core::EncodedVideoPacket packet{
            .payload = payload,
            .codec = profile_.codec,
            .colorSpace = profile_.colorSpace,
            .frameIndex = frame.frameIndex,
            .captureTimestampUs = frame.captureTimestampUs,
            .encodeCompleteTimestampUs = completeTsUs,
            .isIdr = isIdr,
        };
        onPacket(packet);

        return {};
    }

    core::Status reconfigure(const core::VideoProfile& newProfile) override {
        if (!initialized_ || session_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "NvencVideoEncoder is not initialized");
        }
        if (newProfile.width == 0U || newProfile.height == 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "VideoProfile width and height must be non-zero");
        }

        if (auto status = validateProfileAgainstCapabilities(newProfile); !status.has_value()) {
            return status;
        }

        const bool sameCodec = (newProfile.codec == profile_.codec);
        const bool sameLossless = (isProfileLossless(newProfile) == isProfileLossless(profile_));
        const bool sameChroma = (newProfile.colorSpace.chroma == profile_.colorSpace.chroma);
        const bool sameBitDepth = (newProfile.colorSpace.bitDepth == profile_.colorSpace.bitDepth);
        const bool sameIntraRefresh =
            (newProfile.intraRefreshEnabled == profile_.intraRefreshEnabled);
        const bool fitsMaxDims =
            (newProfile.width <= maxEncodeWidth_ && newProfile.height <= maxEncodeHeight_);

        if (sameCodec && sameLossless && sameChroma && sameBitDepth && sameIntraRefresh &&
            fitsMaxDims) {
            NV_ENC_CONFIG nextConfig{};
            NV_ENC_INITIALIZE_PARAMS nextInit{};
            if (auto cfgStatus = buildEncoderConfig(newProfile, activeInputBitDepth_,
                                                    activeD3D12BufferFormat_, nextConfig, nextInit);
                cfgStatus.has_value()) {
                NV_ENC_RECONFIGURE_PARAMS reconf{};
                reconf.version = NV_ENC_RECONFIGURE_PARAMS_VER;
                reconf.reInitEncodeParams = nextInit;
                reconf.reInitEncodeParams.encodeConfig = &nextConfig;
                reconf.resetEncoder = 1U;
                reconf.forceIDR = 1U;

                const NVENCSTATUS status = nvLib_.fn().nvEncReconfigureEncoder(session_, &reconf);
                if (status == NV_ENC_SUCCESS) {
                    if (newProfile.width != profile_.width ||
                        newProfile.height != profile_.height) {
                        unregisterAllCachedResources();
                    }
                    profile_ = newProfile;
                    encodeConfig_ = nextConfig;
                    initParams_ = nextInit;
                    initParams_.encodeConfig = &encodeConfig_;
                    rebuildCachedHdrMetadata();
                    forceIdrPending_.store(true, std::memory_order_release);
                    return {};
                }

                RP_LOG_WARN(core::LogCategory::Encode,
                            "nvEncReconfigureEncoder returned {}, falling back to session recreate",
                            nvStatusName(status));
            }
        }

        const core::VideoProfile previousProfile = profile_;
        profile_ = newProfile;
        const NV_ENC_BIT_DEPTH nextInputDepth =
            (profile_.colorSpace.bitDepth >= 10U) ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;
        const NV_ENC_BUFFER_FORMAT nextD3D12Fmt =
            (gpuDevice_.backend == core::GpuBackend::D3D12)
                ? defaultD3D12BufferFormat(profile_, isProfileLossless(profile_))
                : NV_ENC_BUFFER_FORMAT_UNDEFINED;

        if (auto status = recreateEncoderSession(nextInputDepth, nextD3D12Fmt);
            !status.has_value()) {
            profile_ = previousProfile;
            return status;
        }

        rebuildCachedHdrMetadata();
        forceIdrPending_.store(true, std::memory_order_release);
        return {};
    }

    void requestIdr() noexcept override {
        forceIdrPending_.store(true, std::memory_order_release);
    }

    void invalidateReferenceFrame(std::uint64_t frameIndex) noexcept override {
        (void)pendingInvalidations_.tryPush(frameIndex);
    }

    void shutdown() noexcept override {
        destroySessionResources();

        if (d3d12FenceEvent_ != nullptr) {
            ::CloseHandle(d3d12FenceEvent_);
            d3d12FenceEvent_ = nullptr;
        }
        d3d12OutputFence_.Reset();
        d3d12BitstreamResource_.Reset();
        d3d12Device_.Reset();
        d3d11Device_.Reset();
        nvD3d11Context_.Reset();
        nvSharedTex_.Reset();
        srcSharedTex_.Reset();
        srcStagingTex_.Reset();
        srcKeyedMutex_.Reset();
        nvKeyedMutex_.Reset();
        sourceD3d11Context_.Reset();
        sourceD3d11Device_.Reset();
        sharedWidth_ = 0U;
        sharedHeight_ = 0U;
        sharedFormat_ = DXGI_FORMAT_UNKNOWN;
        bridgeMode_ = CrossAdapterBridgeMode::None;
        crossAdapterBridge_ = false;

        nvLib_.unload();

        std::uint64_t discarded = 0;
        while (pendingInvalidations_.tryPop(discarded)) {
        }
        forceIdrPending_.store(false, std::memory_order_relaxed);
        cachedHevcHdr10Sei_.clear();
        seiScratchBuffer_.clear();

        gpuDevice_ = {};
        capabilities_ = {};
        encodedFrameCounter_ = 0;
        resourceUseCounter_ = 0;
        d3d12FenceValue_ = 0;
        maxEncodeWidth_ = 0;
        maxEncodeHeight_ = 0;
        rpiEnabled_ = false;
        intraRefreshActive_ = false;
        initialized_ = false;
    }

private:
    [[nodiscard]] std::unexpected<core::Error> makeNvError(const char* apiName,
                                                           NVENCSTATUS status) const {
        std::string msg = std::string(apiName) + " failed (" + nvStatusName(status) + ", code " +
                          std::to_string(static_cast<int>(status)) + ")";
        if (session_ != nullptr && nvLib_.fn().nvEncGetLastErrorString != nullptr) {
            const char* detail = nvLib_.fn().nvEncGetLastErrorString(session_);
            if (detail != nullptr && *detail != '\0') {
                msg += ": ";
                msg += detail;
            }
        }
        return core::makeError(core::ErrorCode::EncoderError, std::move(msg));
    }

    [[nodiscard]] core::Status openSessionAndQueryCapabilities() {
        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS openParams{};
        openParams.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        openParams.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        openParams.device = (gpuDevice_.backend == core::GpuBackend::D3D11)
                                ? static_cast<void*>(d3d11Device_.Get())
                                : static_cast<void*>(d3d12Device_.Get());
        openParams.apiVersion = nvLib_.apiVersion();

        const NVENCSTATUS openStatus = nvLib_.fn().nvEncOpenEncodeSessionEx(&openParams, &session_);
        if (openStatus != NV_ENC_SUCCESS || session_ == nullptr) {
            return makeNvError("nvEncOpenEncodeSessionEx", openStatus);
        }

        capabilities_ = {};

        uint32_t guidCount = 0;
        std::vector<GUID> encodeGuids;
        if (nvLib_.fn().nvEncGetEncodeGUIDCount != nullptr &&
            nvLib_.fn().nvEncGetEncodeGUIDs != nullptr &&
            nvLib_.fn().nvEncGetEncodeGUIDCount(session_, &guidCount) == NV_ENC_SUCCESS &&
            guidCount > 0U) {
            encodeGuids.resize(guidCount);
            uint32_t fetched = 0;
            if (nvLib_.fn().nvEncGetEncodeGUIDs(session_, encodeGuids.data(), guidCount,
                                                &fetched) == NV_ENC_SUCCESS) {
                encodeGuids.resize(fetched);
            } else {
                encodeGuids.clear();
            }
        }

        auto queryCodec = [&](const GUID& codecGuid, CodecCapabilities& outCaps) noexcept {
            const bool found = std::ranges::any_of(
                encodeGuids, [&](const GUID& g) noexcept { return guidEquals(g, codecGuid); });
            if (!found) {
                return;
            }

            outCaps.supported = true;
            outCaps.maxWidth = 3840;
            outCaps.maxHeight = 2160;
            outCaps.maxFps = 240;

            auto getCap = [&](NV_ENC_CAPS cap) noexcept -> int {
                if (nvLib_.fn().nvEncGetEncodeCaps == nullptr) {
                    return 0;
                }
                NV_ENC_CAPS_PARAM param{};
                param.version = NV_ENC_CAPS_PARAM_VER;
                param.capsToQuery = cap;
                int val = 0;
                if (nvLib_.fn().nvEncGetEncodeCaps(session_, codecGuid, &param, &val) ==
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

            if (nvLib_.fn().nvEncGetInputFormatCount != nullptr &&
                nvLib_.fn().nvEncGetInputFormats != nullptr) {
                uint32_t fmtCount = 0;
                if (nvLib_.fn().nvEncGetInputFormatCount(session_, codecGuid, &fmtCount) ==
                        NV_ENC_SUCCESS &&
                    fmtCount > 0U) {
                    std::vector<NV_ENC_BUFFER_FORMAT> formats(fmtCount);
                    uint32_t fetched = 0;
                    if (nvLib_.fn().nvEncGetInputFormats(session_, codecGuid, formats.data(),
                                                         fmtCount, &fetched) == NV_ENC_SUCCESS) {
                        formats.resize(fetched);
                        for (const auto f : formats) {
                            if (f == NV_ENC_BUFFER_FORMAT_ARGB ||
                                f == NV_ENC_BUFFER_FORMAT_ABGR10) {
                                outCaps.supportsDirectBgraInput = true;
                                break;
                            }
                        }
                    }
                }
            }
        };

        queryCodec(NV_ENC_CODEC_H264_GUID, capabilities_.h264);
        queryCodec(NV_ENC_CODEC_HEVC_GUID, capabilities_.hevc);
        queryCodec(NV_ENC_CODEC_AV1_GUID, capabilities_.av1);
        capabilities_.syncAggregatesFromCodecs();
        return {};
    }

    [[nodiscard]] core::Status
    validateProfileAgainstCapabilities(const core::VideoProfile& profile) const {
        const CodecCapabilities& codecCaps = capabilities_.forCodec(profile.codec);
        if (!codecCaps.supported) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Requested VideoCodec is not supported by this NVENC GPU");
        }
        if (profile.width > codecCaps.maxWidth || profile.height > codecCaps.maxHeight) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Requested resolution exceeds NVENC hardware limit");
        }

        const bool want444 = (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444 ||
                              profile.colorSpace.chroma == core::ChromaSubsampling::Rgb);
        if (want444 && !codecCaps.supports444) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Requested 4:4:4 chroma is not supported for this NVENC codec");
        }

        if (profile.colorSpace.bitDepth >= 10U && !codecCaps.supports10Bit) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Requested 10-bit encode is not supported for this NVENC codec");
        }

        if (isProfileLossless(profile) && !codecCaps.supportsBitExactLossless) {
            return core::makeError(
                core::ErrorCode::Unsupported,
                "Requested Bit-Exact Lossless mode is not supported for this NVENC codec");
        }

        return {};
    }

    [[nodiscard]] int querySingleCap(const GUID& codecGuid, NV_ENC_CAPS cap) const noexcept {
        if (session_ == nullptr || nvLib_.fn().nvEncGetEncodeCaps == nullptr) {
            return 0;
        }
        NV_ENC_CAPS_PARAM param{};
        param.version = NV_ENC_CAPS_PARAM_VER;
        param.capsToQuery = cap;
        int val = 0;
        if (nvLib_.fn().nvEncGetEncodeCaps(session_, codecGuid, &param, &val) == NV_ENC_SUCCESS) {
            return val;
        }
        return 0;
    }

    [[nodiscard]] core::Status buildEncoderConfig(const core::VideoProfile& profile,
                                                  NV_ENC_BIT_DEPTH inputBitDepth,
                                                  NV_ENC_BUFFER_FORMAT d3d12BufferFmt,
                                                  NV_ENC_CONFIG& outConfig,
                                                  NV_ENC_INITIALIZE_PARAMS& outInit) {
        const GUID codecGuid = codecToNvGuid(profile.codec);
        const bool lossless = isProfileLossless(profile);
        const bool want444 = (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444 ||
                              profile.colorSpace.chroma == core::ChromaSubsampling::Rgb);
        const bool want10Bit = (profile.colorSpace.bitDepth >= 10U);
        const NV_ENC_BIT_DEPTH outputBitDepth =
            want10Bit ? NV_ENC_BIT_DEPTH_10 : NV_ENC_BIT_DEPTH_8;

        // NVENC allows 8->10 bit promotion, never 10->8 bit demotion.
        const NV_ENC_BIT_DEPTH effectiveInputDepth =
            (outputBitDepth == NV_ENC_BIT_DEPTH_8) ? NV_ENC_BIT_DEPTH_8 : inputBitDepth;

        const NV_ENC_TUNING_INFO tuningInfo =
            lossless ? NV_ENC_TUNING_INFO_LOSSLESS : NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

        // P1 delivers minimum hardware encode latency across both Lossless and Ultra-Low-Latency
        // streaming modes while low-QP CQP / high-bitrate CBR preserves full visual fidelity.
        const GUID presetGuid = NV_ENC_PRESET_P1_GUID;

        NV_ENC_PRESET_CONFIG presetConfig{};
        presetConfig.version = NV_ENC_PRESET_CONFIG_VER;
        presetConfig.presetCfg.version = NV_ENC_CONFIG_VER;

        if (nvLib_.fn().nvEncGetEncodePresetConfigEx == nullptr) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "nvEncGetEncodePresetConfigEx is unavailable");
        }
        const NVENCSTATUS presetStatus = nvLib_.fn().nvEncGetEncodePresetConfigEx(
            session_, codecGuid, presetGuid, tuningInfo, &presetConfig);
        if (presetStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncGetEncodePresetConfigEx", presetStatus);
        }

        outConfig = presetConfig.presetCfg;
        outConfig.version = NV_ENC_CONFIG_VER;

        // Enforce strict zero-reorder-delay IPP structure (B=0) across all modes.
        outConfig.gopLength = NVENC_INFINITE_GOPLENGTH;
        outConfig.frameIntervalP = 1;
        outConfig.frameFieldMode = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

        auto& rc = outConfig.rcParams;
        rc.version = NV_ENC_RC_PARAMS_VER;
        rc.enableLookahead = 0U;
        rc.lookaheadDepth = 0U;
        rc.zeroReorderDelay = 1U;
        rc.multiPass = NV_ENC_MULTI_PASS_DISABLED;
        rc.enableMinQP = 0U;
        rc.enableMaxQP = 0U;
        rc.enableInitialRCQP = 0U;

        const std::uint32_t fpsNum =
            profile.refreshRateNumerator > 0U ? profile.refreshRateNumerator : 60U;
        const std::uint32_t fpsDen =
            profile.refreshRateDenominator > 0U ? profile.refreshRateDenominator : 1U;
        const std::uint32_t approxFps = std::max(1U, fpsNum / fpsDen);

        if (lossless) {
            rc.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
            rc.constQP = {.qpInterP = 0U, .qpInterB = 0U, .qpIntra = 0U};
            rc.averageBitRate = 0U;
            rc.maxBitRate = 0U;
            rc.vbvBufferSize = 0U;
            rc.vbvInitialDelay = 0U;
            rc.enableAQ = 0U;
            rc.enableTemporalAQ = 0U;
        } else if (profile.bitrateKbps == 0U) {
            rc.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
            const std::uint32_t qp =
                (profile.codec == core::VideoCodec::Av1)
                    ? std::min(255U, static_cast<std::uint32_t>(profile.constQp) * 4U)
                    : static_cast<std::uint32_t>(profile.constQp);
            rc.constQP = {.qpInterP = qp, .qpInterB = qp, .qpIntra = qp};
            rc.averageBitRate = 0U;
            rc.maxBitRate = 0U;
            rc.vbvBufferSize = 0U;
            rc.vbvInitialDelay = 0U;
        } else {
            rc.rateControlMode = NV_ENC_PARAMS_RC_CBR;
            const std::uint64_t bps64 = static_cast<std::uint64_t>(profile.bitrateKbps) * 1000ULL;
            const std::uint32_t bps =
                static_cast<std::uint32_t>(std::min<std::uint64_t>(bps64, 0xFFFFFFFFULL));
            rc.averageBitRate = bps;
            rc.maxBitRate = bps;
            // Single-frame VBV for deterministic ultra-low-latency streaming
            const std::uint32_t singleFrameBits = std::max(bps / approxFps, 65536U);
            rc.vbvBufferSize = singleFrameBits;
            rc.vbvInitialDelay = singleFrameBits;
            rc.lowDelayKeyFrameScale = 1U;
        }

        const CodecCapabilities& codecCaps = capabilities_.forCodec(profile.codec);
        const bool enableRpi = codecCaps.supportsReferenceInvalidation;
        const bool enableIntraRefresh =
            profile.intraRefreshEnabled && !lossless && codecCaps.supportsIntraRefresh;
        const bool singleSliceIr =
            querySingleCap(codecGuid, NV_ENC_CAPS_SINGLE_SLICE_INTRA_REFRESH) > 0;
        const std::uint32_t irPeriod = std::max(approxFps * 2U, 30U);
        const std::uint32_t irCount = std::clamp(approxFps / 10U, 4U, std::min(10U, irPeriod - 1U));

        if (profile.codec == core::VideoCodec::H264) {
            auto& h264 = outConfig.encodeCodecConfig.h264Config;
            outConfig.profileGUID = (want444 || lossless) ? NV_ENC_H264_PROFILE_HIGH_444_GUID
                                                          : NV_ENC_H264_PROFILE_HIGH_GUID;
            h264.level = NV_ENC_LEVEL_AUTOSELECT;
            h264.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            h264.chromaFormatIDC = want444 ? 3U : 1U;
            h264.inputBitDepth = effectiveInputDepth;
            h264.outputBitDepth = outputBitDepth;
            h264.repeatSPSPPS = 1U;
            h264.disableSPSPPS = 0U;
            h264.qpPrimeYZeroTransformBypassFlag = lossless ? 1U : 0U;
            h264.maxNumRefFrames = enableRpi ? 8U : 1U;
            h264.numRefL0 = NV_ENC_NUM_REF_FRAMES_1;
            h264.enableIntraRefresh = enableIntraRefresh ? 1U : 0U;
            h264.singleSliceIntraRefresh = (enableIntraRefresh && singleSliceIr) ? 1U : 0U;
            h264.intraRefreshPeriod = enableIntraRefresh ? irPeriod : 0U;
            h264.intraRefreshCnt = enableIntraRefresh ? irCount : 0U;
            populateVuiParameters(profile.colorSpace, h264.h264VUIParameters);
        } else if (profile.codec == core::VideoCodec::Hevc) {
            auto& hevc = outConfig.encodeCodecConfig.hevcConfig;
            if (want444) {
                outConfig.profileGUID = NV_ENC_HEVC_PROFILE_FREXT_GUID;
            } else if (want10Bit) {
                outConfig.profileGUID = NV_ENC_HEVC_PROFILE_MAIN10_GUID;
            } else {
                outConfig.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
            }
            hevc.level = NV_ENC_LEVEL_AUTOSELECT;
            hevc.tier = NV_ENC_TIER_HEVC_HIGH;
            hevc.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            hevc.chromaFormatIDC = want444 ? 3U : 1U;
            hevc.inputBitDepth = effectiveInputDepth;
            hevc.outputBitDepth = outputBitDepth;
            hevc.repeatSPSPPS = 1U;
            hevc.disableSPSPPS = 0U;
            hevc.maxNumRefFramesInDPB = enableRpi ? 8U : 1U;
            hevc.numRefL0 = NV_ENC_NUM_REF_FRAMES_1;
            hevc.enableIntraRefresh = enableIntraRefresh ? 1U : 0U;
            hevc.singleSliceIntraRefresh = (enableIntraRefresh && singleSliceIr) ? 1U : 0U;
            hevc.intraRefreshPeriod = enableIntraRefresh ? irPeriod : 0U;
            hevc.intraRefreshCnt = enableIntraRefresh ? irCount : 0U;
            hevc.outputMasteringDisplay = profile.colorSpace.hdr.enabled ? 1U : 0U;
            hevc.outputMaxCll = profile.colorSpace.hdr.enabled ? 1U : 0U;
            populateVuiParameters(profile.colorSpace, hevc.hevcVUIParameters);
        } else {
            auto& av1 = outConfig.encodeCodecConfig.av1Config;
            outConfig.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
            av1.level = NV_ENC_LEVEL_AV1_AUTOSELECT;
            av1.tier = NV_ENC_TIER_AV1_0;
            av1.idrPeriod = NVENC_INFINITE_GOPLENGTH;
            av1.chromaFormatIDC = 1U;
            av1.inputBitDepth = effectiveInputDepth;
            av1.outputBitDepth = outputBitDepth;
            av1.repeatSeqHdr = 1U;
            av1.disableSeqHdr = 0U;
            av1.maxNumRefFramesInDPB = enableRpi ? 8U : 1U;
            av1.numFwdRefs = NV_ENC_NUM_REF_FRAMES_1;
            av1.enableIntraRefresh = enableIntraRefresh ? 1U : 0U;
            av1.intraRefreshPeriod = enableIntraRefresh ? irPeriod : 0U;
            av1.intraRefreshCnt = enableIntraRefresh ? irCount : 0U;
            av1.outputMasteringDisplay = profile.colorSpace.hdr.enabled ? 1U : 0U;
            av1.outputMaxCll = profile.colorSpace.hdr.enabled ? 1U : 0U;

            const H273ColorInfo h273 = toH273ColorInfo(profile.colorSpace);
            av1.colorPrimaries = static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(h273.colourPrimaries);
            av1.transferCharacteristics =
                static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(h273.transferCharacteristics);
            av1.matrixCoefficients = static_cast<NV_ENC_VUI_MATRIX_COEFFS>(h273.matrixCoefficients);
            av1.colorRange = h273.fullRange ? 1U : 0U;
        }

        std::memset(&outInit, 0, sizeof(outInit));
        outInit.version = NV_ENC_INITIALIZE_PARAMS_VER;
        outInit.encodeGUID = codecGuid;
        outInit.presetGUID = presetGuid;
        outInit.tuningInfo = tuningInfo;
        outInit.encodeWidth = profile.width;
        outInit.encodeHeight = profile.height;
        outInit.darWidth = profile.width;
        outInit.darHeight = profile.height;
        outInit.maxEncodeWidth = std::max(profile.width, maxEncodeWidth_);
        outInit.maxEncodeHeight = std::max(profile.height, maxEncodeHeight_);
        outInit.frameRateNum = fpsNum;
        outInit.frameRateDen = fpsDen;
        const bool useAsyncD3D11 =
            (gpuDevice_.backend == core::GpuBackend::D3D11) &&
            (querySingleCap(codecGuid, NV_ENC_CAPS_ASYNC_ENCODE_SUPPORT) > 0);
        outInit.enableEncodeAsync = useAsyncD3D11 ? 1U : 0U;
        outInit.enablePTD = 1U;
        outInit.enableWeightedPrediction = 0U;
        if (profile.codec != core::VideoCodec::H264) {
            outInit.splitEncodeMode = NV_ENC_SPLIT_AUTO_MODE;
        }
        outInit.encodeConfig = &outConfig;
        if (gpuDevice_.backend == core::GpuBackend::D3D12) {
            outInit.bufferFormat = d3d12BufferFmt;
        }

        rpiEnabled_ = enableRpi;
        intraRefreshActive_ = enableIntraRefresh;
        return {};
    }

    [[nodiscard]] core::Status initializeEncoderPipeline(NV_ENC_BIT_DEPTH inputBitDepth,
                                                         NV_ENC_BUFFER_FORMAT d3d12BufferFmt) {
        maxEncodeWidth_ = std::max(profile_.width, maxEncodeWidth_);
        maxEncodeHeight_ = std::max(profile_.height, maxEncodeHeight_);

        if (auto status = buildEncoderConfig(profile_, inputBitDepth, d3d12BufferFmt, encodeConfig_,
                                             initParams_);
            !status.has_value()) {
            return status;
        }

        const NVENCSTATUS initStatus = nvLib_.fn().nvEncInitializeEncoder(session_, &initParams_);
        if (initStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncInitializeEncoder", initStatus);
        }

        activeInputBitDepth_ = inputBitDepth;
        activeD3D12BufferFormat_ = d3d12BufferFmt;

        if (gpuDevice_.backend == core::GpuBackend::D3D11) {
            NV_ENC_CREATE_BITSTREAM_BUFFER createBs{};
            createBs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
            const NVENCSTATUS bsStatus =
                nvLib_.fn().nvEncCreateBitstreamBuffer(session_, &createBs);
            if (bsStatus != NV_ENC_SUCCESS || createBs.bitstreamBuffer == nullptr) {
                return makeNvError("nvEncCreateBitstreamBuffer", bsStatus);
            }
            d3d11BitstreamBuffer_ = createBs.bitstreamBuffer;

            if (initParams_.enableEncodeAsync != 0U) {
                d3d11AsyncEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (d3d11AsyncEvent_ == nullptr) {
                    return core::makeError(core::ErrorCode::EncoderError,
                                           "CreateEventW failed for NVENC async completion event");
                }
                NV_ENC_EVENT_PARAMS evParams{};
                evParams.version = NV_ENC_EVENT_PARAMS_VER;
                evParams.completionEvent = d3d11AsyncEvent_;
                const NVENCSTATUS evStatus =
                    nvLib_.fn().nvEncRegisterAsyncEvent(session_, &evParams);
                if (evStatus != NV_ENC_SUCCESS) {
                    ::CloseHandle(d3d11AsyncEvent_);
                    d3d11AsyncEvent_ = nullptr;
                    return makeNvError("nvEncRegisterAsyncEvent", evStatus);
                }
            }
        } else {
            if (auto status = createD3D12OutputResources(); !status.has_value()) {
                return status;
            }
        }

        encodedFrameCounter_ = 0;
        return {};
    }

    [[nodiscard]] core::Status createD3D12OutputResources() {
        if (!d3d12Device_) {
            return core::makeError(core::ErrorCode::InvalidArgument, "D3D12 device is null");
        }

        if (!d3d12BitstreamResource_) {
            D3D12_HEAP_PROPERTIES heapProps{};
            heapProps.Type = D3D12_HEAP_TYPE_READBACK;
            heapProps.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
            heapProps.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
            heapProps.CreationNodeMask = 1U;
            heapProps.VisibleNodeMask = 1U;

            D3D12_RESOURCE_DESC bufDesc{};
            bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bufDesc.Alignment = 0U;
            bufDesc.Width = kD3D12BitstreamBufferBytes;
            bufDesc.Height = 1U;
            bufDesc.DepthOrArraySize = 1U;
            bufDesc.MipLevels = 1U;
            bufDesc.Format = DXGI_FORMAT_UNKNOWN;
            bufDesc.SampleDesc.Count = 1U;
            bufDesc.SampleDesc.Quality = 0U;
            bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bufDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

            const HRESULT hr = d3d12Device_->CreateCommittedResource(
                &heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&d3d12BitstreamResource_));
            if (FAILED(hr)) {
                return core::makeError(core::ErrorCode::EncoderError,
                                       "ID3D12Device::CreateCommittedResource failed for NVENC "
                                       "readback bitstream buffer");
            }
        }

        if (!d3d12OutputFence_) {
            if (FAILED(d3d12Device_->CreateFence(0ULL, D3D12_FENCE_FLAG_NONE,
                                                 IID_PPV_ARGS(&d3d12OutputFence_)))) {
                return core::makeError(core::ErrorCode::EncoderError,
                                       "ID3D12Device::CreateFence failed for NVENC output fence");
            }
            d3d12FenceValue_ = 0ULL;
        }

        if (d3d12FenceEvent_ == nullptr) {
            d3d12FenceEvent_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }

        NV_ENC_REGISTER_RESOURCE regOut{};
        regOut.version = NV_ENC_REGISTER_RESOURCE_VER;
        regOut.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        regOut.width = static_cast<uint32_t>(kD3D12BitstreamBufferBytes);
        regOut.height = 1U;
        regOut.pitch = 0U;
        regOut.resourceToRegister = d3d12BitstreamResource_.Get();
        regOut.bufferFormat = NV_ENC_BUFFER_FORMAT_U8;
        regOut.bufferUsage = NV_ENC_OUTPUT_BITSTREAM;

        const NVENCSTATUS regStatus = nvLib_.fn().nvEncRegisterResource(session_, &regOut);
        if (regStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncRegisterResource(D3D12 output)", regStatus);
        }
        d3d12RegisteredBitstream_ = regOut.registeredResource;

        NV_ENC_MAP_INPUT_RESOURCE mapOut{};
        mapOut.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        mapOut.registeredResource = d3d12RegisteredBitstream_;
        const NVENCSTATUS mapStatus = nvLib_.fn().nvEncMapInputResource(session_, &mapOut);
        if (mapStatus != NV_ENC_SUCCESS) {
            (void)nvLib_.fn().nvEncUnregisterResource(session_, d3d12RegisteredBitstream_);
            d3d12RegisteredBitstream_ = nullptr;
            return makeNvError("nvEncMapInputResource(D3D12 output)", mapStatus);
        }
        d3d12MappedBitstream_ = mapOut.mappedResource;
        return {};
    }

    [[nodiscard]] core::Status recreateEncoderSession(NV_ENC_BIT_DEPTH inputBitDepth,
                                                      NV_ENC_BUFFER_FORMAT d3d12BufferFmt) {
        destroySessionResources();
        if (auto status = openSessionAndQueryCapabilities(); !status.has_value()) {
            return status;
        }
        return initializeEncoderPipeline(inputBitDepth, d3d12BufferFmt);
    }

    void destroySessionResources() noexcept {
        if (session_ == nullptr) {
            return;
        }

        unregisterAllCachedResources();

        if (d3d11AsyncEvent_ != nullptr) {
            if (nvLib_.fn().nvEncUnregisterAsyncEvent != nullptr) {
                NV_ENC_EVENT_PARAMS evParams{};
                evParams.version = NV_ENC_EVENT_PARAMS_VER;
                evParams.completionEvent = d3d11AsyncEvent_;
                (void)nvLib_.fn().nvEncUnregisterAsyncEvent(session_, &evParams);
            }
            ::CloseHandle(d3d11AsyncEvent_);
            d3d11AsyncEvent_ = nullptr;
        }
        if (d3d11BitstreamBuffer_ != nullptr &&
            nvLib_.fn().nvEncDestroyBitstreamBuffer != nullptr) {
            (void)nvLib_.fn().nvEncDestroyBitstreamBuffer(session_, d3d11BitstreamBuffer_);
            d3d11BitstreamBuffer_ = nullptr;
        }
        if (d3d12MappedBitstream_ != nullptr && nvLib_.fn().nvEncUnmapInputResource != nullptr) {
            (void)nvLib_.fn().nvEncUnmapInputResource(session_, d3d12MappedBitstream_);
            d3d12MappedBitstream_ = nullptr;
        }
        if (d3d12RegisteredBitstream_ != nullptr &&
            nvLib_.fn().nvEncUnregisterResource != nullptr) {
            (void)nvLib_.fn().nvEncUnregisterResource(session_, d3d12RegisteredBitstream_);
            d3d12RegisteredBitstream_ = nullptr;
        }

        if (nvLib_.fn().nvEncDestroyEncoder != nullptr) {
            (void)nvLib_.fn().nvEncDestroyEncoder(session_);
        }
        session_ = nullptr;
    }

    void unregisterAllCachedResources() noexcept {
        for (auto& entry : resourceCache_) {
            if (entry.registeredHandle != nullptr && session_ != nullptr &&
                nvLib_.fn().nvEncUnregisterResource != nullptr) {
                (void)nvLib_.fn().nvEncUnregisterResource(session_, entry.registeredHandle);
            }
            entry = {};
        }
    }

    [[nodiscard]] core::Result<NV_ENC_REGISTERED_PTR>
    acquireRegisteredResource(const core::NativeGpuTextureHandle& surface,
                              NV_ENC_BUFFER_FORMAT nvFmt) {
        ++resourceUseCounter_;

        std::size_t freeIdx = kResourceCacheCapacity;
        std::size_t lruIdx = 0;
        std::uint64_t oldestUse = UINT64_MAX;

        for (std::size_t i = 0; i < kResourceCacheCapacity; ++i) {
            auto& entry = resourceCache_[i];
            if (entry.registeredHandle != nullptr) {
                if (entry.resourcePtr == surface.texture &&
                    entry.subresourceIndex == surface.subresourceIndex &&
                    entry.bufferFormat == nvFmt && entry.width == surface.width &&
                    entry.height == surface.height) {
                    entry.lastUsedSeq = resourceUseCounter_;
                    return entry.registeredHandle;
                }
                if (entry.lastUsedSeq < oldestUse) {
                    oldestUse = entry.lastUsedSeq;
                    lruIdx = i;
                }
            } else if (freeIdx == kResourceCacheCapacity) {
                freeIdx = i;
            }
        }

        const std::size_t targetIdx = (freeIdx < kResourceCacheCapacity) ? freeIdx : lruIdx;
        auto& slot = resourceCache_[targetIdx];
        if (slot.registeredHandle != nullptr) {
            (void)nvLib_.fn().nvEncUnregisterResource(session_, slot.registeredHandle);
            slot = {};
        }

        NV_ENC_REGISTER_RESOURCE regParams{};
        regParams.version = NV_ENC_REGISTER_RESOURCE_VER;
        regParams.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        regParams.width = surface.width;
        regParams.height = surface.height;
        regParams.pitch = 0U;
        regParams.subResourceIndex = surface.subresourceIndex;
        regParams.resourceToRegister = surface.texture;
        regParams.bufferFormat = nvFmt;
        regParams.bufferUsage = NV_ENC_INPUT_IMAGE;

        const NVENCSTATUS regStatus = nvLib_.fn().nvEncRegisterResource(session_, &regParams);
        if (regStatus != NV_ENC_SUCCESS) {
            return makeNvError("nvEncRegisterResource", regStatus);
        }

        slot.resourcePtr = surface.texture;
        slot.resourceRef = static_cast<IUnknown*>(surface.texture);
        slot.subresourceIndex = surface.subresourceIndex;
        slot.bufferFormat = nvFmt;
        slot.width = surface.width;
        slot.height = surface.height;
        slot.registeredHandle = regParams.registeredResource;
        slot.lastUsedSeq = resourceUseCounter_;
        return slot.registeredHandle;
    }

    void drainReferenceInvalidations(const EncodeHints& hints) noexcept {
        if (!rpiEnabled_ || nvLib_.fn().nvEncInvalidateRefFrames == nullptr) {
            std::uint64_t discarded = 0;
            while (pendingInvalidations_.tryPop(discarded)) {
            }
            return;
        }

        std::uint64_t badFrameIdx = 0;
        while (pendingInvalidations_.tryPop(badFrameIdx)) {
            const NVENCSTATUS st = nvLib_.fn().nvEncInvalidateRefFrames(session_, badFrameIdx);
            if (st != NV_ENC_SUCCESS) {
                RP_LOG_WARN(core::LogCategory::Encode,
                            "nvEncInvalidateRefFrames(frame={}) returned {}", badFrameIdx,
                            nvStatusName(st));
            }
        }
        if (hints.invalidateFrameIndex.has_value()) {
            const NVENCSTATUS st =
                nvLib_.fn().nvEncInvalidateRefFrames(session_, *hints.invalidateFrameIndex);
            if (st != NV_ENC_SUCCESS) {
                RP_LOG_WARN(core::LogCategory::Encode,
                            "nvEncInvalidateRefFrames(hint frame={}) returned {}",
                            *hints.invalidateFrameIndex, nvStatusName(st));
            }
        }
    }

    void rebuildCachedHdrMetadata() {
        cachedHevcHdr10Sei_.clear();
        if (profile_.colorSpace.hdr.enabled) {
            nvMasteringDisplay_ = buildNvMasteringDisplay(profile_.colorSpace.hdr);
            nvContentLightLevel_ = buildNvContentLightLevel(profile_.colorSpace.hdr);
            if (profile_.codec == core::VideoCodec::Hevc) {
                cachedHevcHdr10Sei_ = buildHevcHdr10SeiNalUnits(profile_.colorSpace.hdr);
            }
        }
    }

    [[nodiscard]] static core::Result<ComPtr<ID3D11Device>> createNvidiaD3D11Device() {
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "CreateDXGIFactory1 failed while locating NVIDIA adapter");
        }
        for (UINT idx = 0U;; ++idx) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(idx, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc))) {
                continue;
            }
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U || desc.VendorId != 0x10DEU) {
                continue;
            }
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                           D3D11_CREATE_DEVICE_VIDEO_SUPPORT |
                                               D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                           levels, 2U, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
            if (SUCCEEDED(hr) && dev) {
                ComPtr<ID3D11Multithread> mt;
                if (SUCCEEDED(dev.As(&mt)) && mt) {
                    mt->SetMultithreadProtected(TRUE);
                }
                return dev;
            }
        }
        return core::makeError(core::ErrorCode::EncoderError,
                               "No NVIDIA GPU adapter found for hybrid cross-adapter NVENC");
    }

    [[nodiscard]] core::Result<core::NativeGpuTextureHandle>
    bridgeCrossAdapterD3D11Surface(const core::NativeGpuTextureHandle& srcSurface) {
        if (!sourceD3d11Device_ || !sourceD3d11Context_ || !d3d11Device_ || !nvD3d11Context_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "Hybrid NVENC cross-adapter bridge is not initialized");
        }
        auto* srcTex = static_cast<ID3D11Texture2D*>(srcSurface.texture);
        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);

        if (bridgeMode_ == CrossAdapterBridgeMode::None || sharedWidth_ != srcDesc.Width ||
            sharedHeight_ != srcDesc.Height || sharedFormat_ != srcDesc.Format) {
            srcSharedTex_.Reset();
            nvSharedTex_.Reset();
            srcStagingTex_.Reset();
            srcKeyedMutex_.Reset();
            nvKeyedMutex_.Reset();
            bridgeMode_ = CrossAdapterBridgeMode::None;

            // Path A (preferred): WDDM NT Handle GPU-to-GPU cross-adapter texture sharing.
            // Works directly across adapters without CPU involvement when both KMDs allow it.
            ComPtr<ID3D11Device1> nvDev1;
            if (SUCCEEDED(d3d11Device_.As(&nvDev1)) && nvDev1) {
                for (UINT miscFlags : {static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                                                         D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX),
                                       static_cast<UINT>(D3D11_RESOURCE_MISC_SHARED_NTHANDLE)}) {
                    D3D11_TEXTURE2D_DESC sharedDesc{};
                    sharedDesc.Width = srcDesc.Width;
                    sharedDesc.Height = srcDesc.Height;
                    sharedDesc.MipLevels = 1U;
                    sharedDesc.ArraySize = 1U;
                    sharedDesc.Format = srcDesc.Format;
                    sharedDesc.SampleDesc.Count = 1U;
                    sharedDesc.Usage = D3D11_USAGE_DEFAULT;
                    sharedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    sharedDesc.MiscFlags = miscFlags;

                    ComPtr<ID3D11Texture2D> candidateSrc;
                    if (FAILED(sourceD3d11Device_->CreateTexture2D(&sharedDesc, nullptr,
                                                                   &candidateSrc)) ||
                        !candidateSrc) {
                        continue;
                    }
                    ComPtr<IDXGIResource1> dxgiRes1;
                    HANDLE ntHandle = nullptr;
                    if (FAILED(candidateSrc.As(&dxgiRes1)) ||
                        FAILED(dxgiRes1->CreateSharedHandle(
                            nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                            nullptr, &ntHandle)) ||
                        ntHandle == nullptr) {
                        continue;
                    }
                    ComPtr<ID3D11Texture2D> candidateNv;
                    const HRESULT hrOpen =
                        nvDev1->OpenSharedResource1(ntHandle, IID_PPV_ARGS(&candidateNv));
                    ::CloseHandle(ntHandle);
                    if (SUCCEEDED(hrOpen) && candidateNv) {
                        srcSharedTex_ = std::move(candidateSrc);
                        nvSharedTex_ = std::move(candidateNv);
                        if ((miscFlags & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) != 0U) {
                            (void)srcSharedTex_.As(&srcKeyedMutex_);
                            (void)nvSharedTex_.As(&nvKeyedMutex_);
                            bridgeMode_ = CrossAdapterBridgeMode::NtSharedKeyedMutex;
                        } else {
                            bridgeMode_ = CrossAdapterBridgeMode::NtSharedDirect;
                        }
                        RP_LOG_INFO(core::LogCategory::Encode,
                                    "Cross-adapter NVENC using GPU-to-GPU NT shared texture "
                                    "(keyedMutex={})",
                                    bridgeMode_ == CrossAdapterBridgeMode::NtSharedKeyedMutex);
                        break;
                    }
                }
            }

            // Path B (guaranteed fallback): If vendor KMDs reject D3D11 cross-adapter NT handles
            // (common on some AMD iGPU <-> NVIDIA dGPU drivers), transfer cleanly through a single
            // pre-allocated staging texture -> UpdateSubresource onto a reusable NVIDIA texture.
            if (bridgeMode_ == CrossAdapterBridgeMode::None) {
                D3D11_TEXTURE2D_DESC stgDesc{};
                stgDesc.Width = srcDesc.Width;
                stgDesc.Height = srcDesc.Height;
                stgDesc.MipLevels = 1U;
                stgDesc.ArraySize = 1U;
                stgDesc.Format = srcDesc.Format;
                stgDesc.SampleDesc.Count = 1U;
                stgDesc.Usage = D3D11_USAGE_STAGING;
                stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

                D3D11_TEXTURE2D_DESC nvDesc{};
                nvDesc.Width = srcDesc.Width;
                nvDesc.Height = srcDesc.Height;
                nvDesc.MipLevels = 1U;
                nvDesc.ArraySize = 1U;
                nvDesc.Format = srcDesc.Format;
                nvDesc.SampleDesc.Count = 1U;
                nvDesc.Usage = D3D11_USAGE_DEFAULT;
                nvDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

                if (FAILED(
                        sourceD3d11Device_->CreateTexture2D(&stgDesc, nullptr, &srcStagingTex_)) ||
                    !srcStagingTex_ ||
                    FAILED(d3d11Device_->CreateTexture2D(&nvDesc, nullptr, &nvSharedTex_)) ||
                    !nvSharedTex_) {
                    srcStagingTex_.Reset();
                    nvSharedTex_.Reset();
                    return core::makeError(
                        core::ErrorCode::EncoderError,
                        "Failed to allocate cross-adapter fallback bridge textures");
                }
                bridgeMode_ = CrossAdapterBridgeMode::StagingCopyFallback;
                RP_LOG_INFO(core::LogCategory::Encode,
                            "Cross-adapter D3D11 NT sharing unavailable between iGPU/dGPU; using "
                            "pre-allocated staging PCIe transfer bridge ({}x{})",
                            srcDesc.Width, srcDesc.Height);
            }

            sharedWidth_ = srcDesc.Width;
            sharedHeight_ = srcDesc.Height;
            sharedFormat_ = srcDesc.Format;
        }

        if (bridgeMode_ == CrossAdapterBridgeMode::StagingCopyFallback) {
            if (srcDesc.ArraySize > 1U) {
                sourceD3d11Context_->CopySubresourceRegion(srcStagingTex_.Get(), 0U, 0U, 0U, 0U,
                                                           srcTex, srcSurface.subresourceIndex,
                                                           nullptr);
            } else {
                sourceD3d11Context_->CopyResource(srcStagingTex_.Get(), srcTex);
            }
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (FAILED(sourceD3d11Context_->Map(srcStagingTex_.Get(), 0U, D3D11_MAP_READ, 0U,
                                                &mapped))) {
                return core::makeError(core::ErrorCode::EncoderError,
                                       "Failed to Map source capture staging surface");
            }
            nvD3d11Context_->UpdateSubresource(nvSharedTex_.Get(), 0U, nullptr, mapped.pData,
                                               mapped.RowPitch, 0U);
            sourceD3d11Context_->Unmap(srcStagingTex_.Get(), 0U);
            nvD3d11Context_->Flush();
        } else {
            if (bridgeMode_ == CrossAdapterBridgeMode::NtSharedKeyedMutex && srcKeyedMutex_) {
                (void)srcKeyedMutex_->AcquireSync(0ULL, 1000U);
            }
            if (srcDesc.ArraySize > 1U) {
                sourceD3d11Context_->CopySubresourceRegion(srcSharedTex_.Get(), 0U, 0U, 0U, 0U,
                                                           srcTex, srcSurface.subresourceIndex,
                                                           nullptr);
            } else {
                sourceD3d11Context_->CopyResource(srcSharedTex_.Get(), srcTex);
            }
            sourceD3d11Context_->Flush();
            if (bridgeMode_ == CrossAdapterBridgeMode::NtSharedKeyedMutex && srcKeyedMutex_) {
                (void)srcKeyedMutex_->ReleaseSync(1ULL);
                if (nvKeyedMutex_) {
                    (void)nvKeyedMutex_->AcquireSync(1ULL, 1000U);
                    // Re-emit immediately onto key 0 after NVENC reads (NVENC reads synchronously
                    // during Map/Encode before next frame).
                    (void)nvKeyedMutex_->ReleaseSync(0ULL);
                }
            }
        }

        core::NativeGpuTextureHandle out = srcSurface;
        out.texture = nvSharedTex_.Get();
        out.subresourceIndex = 0U;
        return out;
    }

    enum class CrossAdapterBridgeMode : std::uint8_t {
        None = 0,
        NtSharedDirect,
        NtSharedKeyedMutex,
        StagingCopyFallback,
    };

    NvencLibrary nvLib_{};
    core::NativeGpuDeviceHandle gpuDevice_{};
    ComPtr<ID3D11Device> d3d11Device_{};
    ComPtr<ID3D11DeviceContext> nvD3d11Context_{};
    ComPtr<ID3D12Device> d3d12Device_{};
    ComPtr<ID3D11Device> sourceD3d11Device_{};
    ComPtr<ID3D11DeviceContext> sourceD3d11Context_{};
    ComPtr<ID3D11Texture2D> srcSharedTex_{};
    ComPtr<ID3D11Texture2D> nvSharedTex_{};
    ComPtr<ID3D11Texture2D> srcStagingTex_{};
    ComPtr<IDXGIKeyedMutex> srcKeyedMutex_{};
    ComPtr<IDXGIKeyedMutex> nvKeyedMutex_{};
    UINT sharedWidth_{0U};
    UINT sharedHeight_{0U};
    DXGI_FORMAT sharedFormat_{DXGI_FORMAT_UNKNOWN};
    CrossAdapterBridgeMode bridgeMode_{CrossAdapterBridgeMode::None};
    bool crossAdapterBridge_{false};

    void* session_{nullptr};
    NV_ENC_OUTPUT_PTR d3d11BitstreamBuffer_{nullptr};
    HANDLE d3d11AsyncEvent_{nullptr};

    ComPtr<ID3D12Resource> d3d12BitstreamResource_{};
    ComPtr<ID3D12Fence> d3d12OutputFence_{};
    HANDLE d3d12FenceEvent_{nullptr};
    std::uint64_t d3d12FenceValue_{0};
    NV_ENC_REGISTERED_PTR d3d12RegisteredBitstream_{nullptr};
    NV_ENC_INPUT_PTR d3d12MappedBitstream_{nullptr};

    core::VideoProfile profile_{};
    EncoderCapabilities capabilities_{};
    NV_ENC_CONFIG encodeConfig_{};
    NV_ENC_INITIALIZE_PARAMS initParams_{};
    NV_ENC_BIT_DEPTH activeInputBitDepth_{NV_ENC_BIT_DEPTH_8};
    NV_ENC_BUFFER_FORMAT activeD3D12BufferFormat_{NV_ENC_BUFFER_FORMAT_UNDEFINED};
    std::uint32_t maxEncodeWidth_{0};
    std::uint32_t maxEncodeHeight_{0};

    std::array<RegisteredResourceEntry, kResourceCacheCapacity> resourceCache_{};
    std::uint64_t resourceUseCounter_{0};
    std::uint64_t encodedFrameCounter_{0};

    MASTERING_DISPLAY_INFO nvMasteringDisplay_{};
    CONTENT_LIGHT_LEVEL nvContentLightLevel_{};
    std::vector<std::byte> cachedHevcHdr10Sei_{};
    std::vector<std::byte> seiScratchBuffer_{};

    std::atomic<bool> forceIdrPending_{false};
    core::MpscQueue<std::uint64_t, 64> pendingInvalidations_{};

    bool rpiEnabled_{false};
    bool intraRefreshActive_{false};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoEncoder> createNvencVideoEncoder() {
    return std::make_unique<NvencVideoEncoder>();
}

std::unique_ptr<IVideoEncoder> createPlatformVideoEncoder(EncoderVendor vendor) {
    if (vendor == EncoderVendor::NvidiaNvenc) {
        return createNvencVideoEncoder();
    }
    if (vendor == EncoderVendor::AmdAmf) {
        return createAmfVideoEncoder();
    }
    if (vendor == EncoderVendor::IntelQsv) {
        return createQsvVideoEncoder();
    }
    return nullptr;
}

} // namespace remoteplay::media
