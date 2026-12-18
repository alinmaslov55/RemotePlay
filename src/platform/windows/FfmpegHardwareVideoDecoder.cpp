#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/VideoDecoderFactory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// clang-format off
#if defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include <initguid.h>
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#define FFNV_LOG_FUNC(logctx, msg, ...) ((void)0)
#define FFNV_DEBUG_LOG_FUNC(logctx, msg, ...) ((void)0)
#include <ffnvcodec/dynlink_loader.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_cuda.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/pixfmt.h>
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kVendorNvidia = 0x10DEU;
constexpr std::size_t kCudaInteropRingSize = 3;
constexpr std::size_t kPacketScratchInitialBytes = 4U * 1024U * 1024U;
constexpr unsigned int kCuStreamNonBlocking = 1U;

[[nodiscard]] std::string avErrorToString(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE]{};
    ::av_strerror(errnum, buf, sizeof(buf));
    return std::string(buf);
}

[[nodiscard]] AVCodecID videoCodecToAvId(core::VideoCodec codec) noexcept {
    switch (codec) {
    case core::VideoCodec::H264:
        return AV_CODEC_ID_H264;
    case core::VideoCodec::Hevc:
        return AV_CODEC_ID_HEVC;
    case core::VideoCodec::Av1:
        return AV_CODEC_ID_AV1;
    }
    return AV_CODEC_ID_HEVC;
}

[[nodiscard]] const char* decoderBackendName(DecoderBackend backend) noexcept {
    switch (backend) {
    case DecoderBackend::Auto:
        return "Auto";
    case DecoderBackend::D3D11VA:
        return "D3D11VA";
    case DecoderBackend::D3D12VA:
        return "D3D12VA";
    case DecoderBackend::NvdecCuda:
        return "NvdecCuda";
    case DecoderBackend::SoftwareSimd:
        return "SoftwareSimd";
    }
    return "Unknown";
}

[[nodiscard]] core::PixelFormat avSwFormatToPixelFormat(AVPixelFormat swFmt) noexcept {
    switch (swFmt) {
    case AV_PIX_FMT_NV12:
        return core::PixelFormat::Nv12;
    case AV_PIX_FMT_P010LE:
    case AV_PIX_FMT_P016LE:
        return core::PixelFormat::P010;
    case AV_PIX_FMT_YUV444P:
    case AV_PIX_FMT_YUVJ444P:
        return core::PixelFormat::Yuv444P8;
    case AV_PIX_FMT_YUV444P10LE:
    case AV_PIX_FMT_YUV444P10MSBLE:
    case AV_PIX_FMT_YUV444P12LE:
    case AV_PIX_FMT_YUV444P12MSBLE:
    case AV_PIX_FMT_YUV444P16LE:
        return core::PixelFormat::Yuv444P10;
    case AV_PIX_FMT_AYUV:
    case AV_PIX_FMT_VUYX:
        return core::PixelFormat::Ayuv;
    case AV_PIX_FMT_XV30LE:
        return core::PixelFormat::Y410;
    default:
        return core::PixelFormat::Unknown;
    }
}

[[nodiscard]] std::uint32_t getD3D11AdapterVendorId(ID3D11Device* device,
                                                    ComPtr<IDXGIAdapter>& outAdapter) noexcept {
    outAdapter.Reset();
    if (device == nullptr) {
        return 0U;
    }
    ComPtr<IDXGIDevice> dxgiDev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev)))) {
        return 0U;
    }
    if (FAILED(dxgiDev->GetAdapter(&outAdapter)) || !outAdapter) {
        return 0U;
    }
    DXGI_ADAPTER_DESC desc{};
    if (FAILED(outAdapter->GetDesc(&desc))) {
        return 0U;
    }
    return desc.VendorId;
}

[[nodiscard]] core::ColorSpaceInfo extractColorSpace(const AVFrame* frame,
                                                     const core::ColorSpaceInfo& fallback,
                                                     core::PixelFormat pixelFmt) noexcept {
    core::ColorSpaceInfo info = fallback;
    if (frame == nullptr) {
        return info;
    }

    switch (frame->color_primaries) {
    case AVCOL_PRI_BT709:
        info.primaries = core::ColorPrimaries::Bt709;
        break;
    case AVCOL_PRI_BT2020:
        info.primaries = core::ColorPrimaries::Bt2020;
        break;
    case AVCOL_PRI_SMPTE432:
        info.primaries = core::ColorPrimaries::DisplayP3;
        break;
    default:
        break;
    }

    switch (frame->color_trc) {
    case AVCOL_TRC_BT709:
        info.transfer = core::TransferFunction::Bt709;
        break;
    case AVCOL_TRC_IEC61966_2_1:
        info.transfer = core::TransferFunction::Srgb;
        break;
    case AVCOL_TRC_SMPTE2084:
        info.transfer = core::TransferFunction::PqSt2084;
        info.hdr.enabled = true;
        break;
    case AVCOL_TRC_ARIB_STD_B67:
        info.transfer = core::TransferFunction::Hlg;
        info.hdr.enabled = true;
        break;
    case AVCOL_TRC_LINEAR:
        info.transfer = core::TransferFunction::Linear;
        break;
    default:
        break;
    }

    if (frame->color_range == AVCOL_RANGE_JPEG) {
        info.range = core::ColorRange::Full;
    } else if (frame->color_range == AVCOL_RANGE_MPEG) {
        info.range = core::ColorRange::Limited;
    }

    switch (pixelFmt) {
    case core::PixelFormat::Yuv444P8:
    case core::PixelFormat::Ayuv:
        info.chroma = core::ChromaSubsampling::Yuv444;
        info.bitDepth = 8U;
        break;
    case core::PixelFormat::Yuv444P10:
    case core::PixelFormat::Y410:
        info.chroma = core::ChromaSubsampling::Yuv444;
        info.bitDepth = 10U;
        break;
    case core::PixelFormat::Nv12:
        info.chroma = core::ChromaSubsampling::Yuv420;
        info.bitDepth = 8U;
        break;
    case core::PixelFormat::P010:
        info.chroma = core::ChromaSubsampling::Yuv420;
        info.bitDepth = 10U;
        break;
    default:
        break;
    }

    if (const AVFrameSideData* mdSd =
            ::av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA);
        mdSd != nullptr && mdSd->size >= sizeof(AVMasteringDisplayMetadata)) {
        const auto* md = reinterpret_cast<const AVMasteringDisplayMetadata*>(mdSd->data);
        if (md->has_luminance != 0) {
            info.hdr.enabled = true;
            if (md->min_luminance.den > 0) {
                info.hdr.minLuminanceNits = static_cast<float>(::av_q2d(md->min_luminance));
            }
            if (md->max_luminance.den > 0) {
                info.hdr.maxLuminanceNits = static_cast<float>(::av_q2d(md->max_luminance));
            }
        }
    }

    if (const AVFrameSideData* cllSd =
            ::av_frame_get_side_data(frame, AV_FRAME_DATA_CONTENT_LIGHT_LEVEL);
        cllSd != nullptr && cllSd->size >= sizeof(AVContentLightMetadata)) {
        const auto* cll = reinterpret_cast<const AVContentLightMetadata*>(cllSd->data);
        info.hdr.enabled = true;
        info.hdr.maxContentLightLevel = static_cast<std::uint16_t>(cll->MaxCLL);
        info.hdr.maxFrameAverageLightLevel = static_cast<std::uint16_t>(cll->MaxFALL);
    }

    return info;
}

void probeNvidiaCuvidCaps(IDXGIAdapter* adapter, DecoderCapabilities& outCaps) noexcept {
    CudaFunctions* cudaFn = nullptr;
    CuvidFunctions* cuvidFn = nullptr;
    if (cuda_load_functions(&cudaFn, nullptr) != 0 || cudaFn == nullptr) {
        return;
    }
    if (cuvid_load_functions(&cuvidFn, nullptr) != 0 || cuvidFn == nullptr ||
        cuvidFn->cuvidGetDecoderCaps == nullptr) {
        cuda_free_functions(&cudaFn);
        return;
    }

    struct ScopedLibs {
        CudaFunctions* cuda;
        CuvidFunctions* cuvid;
        CUdevice dev{0};
        CUcontext ctx{nullptr};
        ~ScopedLibs() noexcept {
            if (ctx != nullptr && cuda != nullptr && cuda->cuDevicePrimaryCtxRelease != nullptr) {
                (void)cuda->cuDevicePrimaryCtxRelease(dev);
            }
            cuvid_free_functions(&cuvid);
            cuda_free_functions(&cuda);
        }
    } guard{cudaFn, cuvidFn};

    if (cudaFn->cuInit == nullptr || cudaFn->cuInit(0U) != CUDA_SUCCESS) {
        return;
    }

    CUdevice cuDev = 0;
    if (adapter != nullptr && cudaFn->cuD3D11GetDevice != nullptr) {
        if (cudaFn->cuD3D11GetDevice(&cuDev, adapter) != CUDA_SUCCESS) {
            return;
        }
    } else if (cudaFn->cuDeviceGet == nullptr || cudaFn->cuDeviceGet(&cuDev, 0) != CUDA_SUCCESS) {
        return;
    }

    CUcontext cuCtx = nullptr;
    if (cudaFn->cuDevicePrimaryCtxRetain == nullptr ||
        cudaFn->cuDevicePrimaryCtxRetain(&cuCtx, cuDev) != CUDA_SUCCESS || cuCtx == nullptr) {
        return;
    }
    guard.dev = cuDev;
    guard.ctx = cuCtx;

    if (cudaFn->cuCtxPushCurrent(cuCtx) != CUDA_SUCCESS) {
        return;
    }

    auto query = [&](cudaVideoCodec codec, cudaVideoChromaFormat chroma,
                     unsigned int bitDepthMinus8) noexcept -> CUVIDDECODECAPS {
        CUVIDDECODECAPS caps{};
        caps.eCodecType = codec;
        caps.eChromaFormat = chroma;
        caps.nBitDepthMinus8 = bitDepthMinus8;
        (void)cuvidFn->cuvidGetDecoderCaps(&caps);
        return caps;
    };

    const auto h264_420 = query(cudaVideoCodec_H264, cudaVideoChromaFormat_420, 0U);
    const auto h264_444 = query(cudaVideoCodec_H264, cudaVideoChromaFormat_444, 0U);
    const auto hevc_420_8 = query(cudaVideoCodec_HEVC, cudaVideoChromaFormat_420, 0U);
    const auto hevc_420_10 = query(cudaVideoCodec_HEVC, cudaVideoChromaFormat_420, 2U);
    const auto hevc_444_8 = query(cudaVideoCodec_HEVC, cudaVideoChromaFormat_444, 0U);
    const auto hevc_444_10 = query(cudaVideoCodec_HEVC, cudaVideoChromaFormat_444, 2U);
    const auto av1_420_8 = query(cudaVideoCodec_AV1, cudaVideoChromaFormat_420, 0U);
    const auto av1_420_10 = query(cudaVideoCodec_AV1, cudaVideoChromaFormat_420, 2U);
    const auto av1_444_8 = query(cudaVideoCodec_AV1, cudaVideoChromaFormat_444, 0U);
    const auto av1_444_10 = query(cudaVideoCodec_AV1, cudaVideoChromaFormat_444, 2U);

    if (h264_420.bIsSupported != 0U || h264_444.bIsSupported != 0U) {
        outCaps.supportsH264 = true;
    }
    if (hevc_420_8.bIsSupported != 0U || hevc_444_8.bIsSupported != 0U) {
        outCaps.supportsHevc = true;
    }
    if (av1_420_8.bIsSupported != 0U || av1_420_10.bIsSupported != 0U ||
        av1_444_8.bIsSupported != 0U || av1_444_10.bIsSupported != 0U) {
        outCaps.supportsAv1 = true;
    }
    if (h264_444.bIsSupported != 0U) {
        outCaps.supportsH264_444 = true;
    }
    if (hevc_444_8.bIsSupported != 0U || hevc_444_10.bIsSupported != 0U) {
        outCaps.supportsHevc_444 = true;
    }
    if (av1_444_8.bIsSupported != 0U || av1_444_10.bIsSupported != 0U) {
        outCaps.supportsAv1_444 = true;
    }
    if (outCaps.supportsH264_444 || outCaps.supportsHevc_444 || outCaps.supportsAv1_444) {
        outCaps.supports444 = true;
        outCaps.supportsBitExactLossless = true;
    }
    if (hevc_420_10.bIsSupported != 0U || hevc_444_10.bIsSupported != 0U ||
        av1_420_10.bIsSupported != 0U || av1_444_10.bIsSupported != 0U) {
        outCaps.supports10Bit = true;
    }

    const std::array<CUVIDDECODECAPS, 4> maxCandidates = {h264_420, hevc_420_10, hevc_444_10,
                                                          av1_420_10};
    for (const auto& c : maxCandidates) {
        if (c.bIsSupported != 0U) {
            outCaps.maxWidth = std::max(outCaps.maxWidth, static_cast<std::uint32_t>(c.nMaxWidth));
            outCaps.maxHeight =
                std::max(outCaps.maxHeight, static_cast<std::uint32_t>(c.nMaxHeight));
        }
    }

    if (outCaps.supportsH264 || outCaps.supportsHevc || outCaps.supportsAv1) {
        outCaps.isHardwareAccelerated = true;
    }

    CUcontext popped = nullptr;
    (void)cudaFn->cuCtxPopCurrent(&popped);
}

void probeD3D11VideoCaps(ID3D11Device* device, DecoderCapabilities& outCaps) noexcept {
    if (device == nullptr) {
        return;
    }
    ComPtr<ID3D11VideoDevice> videoDev;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&videoDev))) || !videoDev) {
        return;
    }

    const UINT profileCount = videoDev->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < profileCount; ++i) {
        GUID profile{};
        if (FAILED(videoDev->GetVideoDecoderProfile(i, &profile))) {
            continue;
        }
        BOOL supported = FALSE;
        if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_H264_VLD_NOFGT) &&
            SUCCEEDED(videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_NV12, &supported)) &&
            supported == TRUE) {
            outCaps.supportsH264 = true;
            outCaps.isHardwareAccelerated = true;
        } else if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_HEVC_VLD_MAIN) &&
                   SUCCEEDED(
                       videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_NV12, &supported)) &&
                   supported == TRUE) {
            outCaps.supportsHevc = true;
            outCaps.isHardwareAccelerated = true;
        } else if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10) &&
                   SUCCEEDED(
                       videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_P010, &supported)) &&
                   supported == TRUE) {
            outCaps.supportsHevc = true;
            outCaps.supports10Bit = true;
            outCaps.isHardwareAccelerated = true;
        } else if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0) &&
                   SUCCEEDED(
                       videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_NV12, &supported)) &&
                   supported == TRUE) {
            outCaps.supportsAv1 = true;
            outCaps.isHardwareAccelerated = true;
            BOOL p010Supported = FALSE;
            if (SUCCEEDED(videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_P010,
                                                            &p010Supported)) &&
                p010Supported == TRUE) {
                outCaps.supports10Bit = true;
            }
        } else if (IsEqualGUID(profile, D3D11_DECODER_PROFILE_AV1_VLD_PROFILE1)) {
            BOOL ayuvOk = FALSE;
            BOOL y410Ok = FALSE;
            (void)videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_AYUV, &ayuvOk);
            (void)videoDev->CheckVideoDecoderFormat(&profile, DXGI_FORMAT_Y410, &y410Ok);
            if (ayuvOk == TRUE || y410Ok == TRUE) {
                outCaps.supportsAv1 = true;
                outCaps.supportsAv1_444 = true;
                outCaps.supports444 = true;
                outCaps.isHardwareAccelerated = true;
                if (y410Ok == TRUE) {
                    outCaps.supports10Bit = true;
                }
            }
        }
    }
}

struct CudaDeviceCleanupState {
    CudaFunctions* cudaFn{nullptr};
    CUdevice cuDevice{0};
    CUcontext cuContext{nullptr};
    CUstream cuStream{nullptr};
};

void freeCudaHwDeviceContext(AVHWDeviceContext* ctx) noexcept {
    if (ctx == nullptr || ctx->user_opaque == nullptr) {
        return;
    }
    auto* state = static_cast<CudaDeviceCleanupState*>(ctx->user_opaque);
    if (state->cudaFn != nullptr) {
        if (state->cuContext != nullptr && state->cudaFn->cuCtxPushCurrent != nullptr) {
            if (state->cudaFn->cuCtxPushCurrent(state->cuContext) == CUDA_SUCCESS) {
                if (state->cuStream != nullptr && state->cudaFn->cuStreamDestroy != nullptr) {
                    (void)state->cudaFn->cuStreamDestroy(state->cuStream);
                }
                CUcontext popped = nullptr;
                (void)state->cudaFn->cuCtxPopCurrent(&popped);
            }
        }
        if (state->cuContext != nullptr && state->cudaFn->cuDevicePrimaryCtxRelease != nullptr) {
            (void)state->cudaFn->cuDevicePrimaryCtxRelease(state->cuDevice);
        }
        cuda_free_functions(&state->cudaFn);
    }
    delete state;
    ctx->user_opaque = nullptr;
}

class FfmpegHardwareVideoDecoder final : public IVideoDecoder {
public:
    explicit FfmpegHardwareVideoDecoder(const DecoderOptions& options) : options_(options) {}

    ~FfmpegHardwareVideoDecoder() override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice, core::VideoCodec codec,
                            const core::ColorSpaceInfo& colorSpace) override {
        shutdown();

        if (!gpuDevice.valid()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "FfmpegHardwareVideoDecoder requires a valid GPU device handle");
        }
        if (gpuDevice.backend != core::GpuBackend::D3D11 &&
            gpuDevice.backend != core::GpuBackend::D3D12) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "FfmpegHardwareVideoDecoder supports D3D11 and D3D12 only");
        }

        gpuDevice_ = gpuDevice;
        codec_ = codec;
        colorSpace_ = colorSpace;
        latchedColorSpace_ = colorSpace;

        auto capsRes = probeDecoderCapabilities(gpuDevice_);
        if (capsRes.has_value()) {
            capabilities_ = *capsRes;
        }

        // Resolve active hardware decode backend
        ComPtr<IDXGIAdapter> d3d11Adapter;
        std::uint32_t vendorId = 0U;
        if (gpuDevice_.backend == core::GpuBackend::D3D11) {
            d3d11Device_ = static_cast<ID3D11Device*>(gpuDevice_.device);
            if (gpuDevice_.immediateContext != nullptr) {
                d3d11Context_ = static_cast<ID3D11DeviceContext*>(gpuDevice_.immediateContext);
            } else {
                d3d11Device_->GetImmediateContext(&d3d11Context_);
            }
            ComPtr<ID3D11Multithread> mt;
            if (SUCCEEDED(d3d11Device_.As(&mt)) && mt) {
                mt->SetMultithreadProtected(TRUE);
            }
            vendorId = getD3D11AdapterVendorId(d3d11Device_.Get(), d3d11Adapter);
        } else {
            d3d12Device_ = static_cast<ID3D12Device*>(gpuDevice_.device);
        }

        const bool wants444 = (colorSpace_.chroma == core::ChromaSubsampling::Yuv444 ||
                               colorSpace_.chroma == core::ChromaSubsampling::Rgb);

        const auto codecSupportsHw444 = [&]() noexcept -> bool {
            switch (codec_) {
            case core::VideoCodec::H264:
                return capabilities_.supportsH264_444;
            case core::VideoCodec::Hevc:
                return capabilities_.supportsHevc_444;
            case core::VideoCodec::Av1:
                return capabilities_.supportsAv1_444;
            }
            return false;
        };

        std::string fallbackReason;
        if (options_.preferredBackend == DecoderBackend::SoftwareSimd) {
            if (!options_.allowSoftwareFallback) {
                shutdown();
                return core::makeError(
                    core::ErrorCode::Unsupported,
                    "SoftwareSimd backend requires DecoderOptions::allowSoftwareFallback = true");
            }
            activeBackend_ = DecoderBackend::SoftwareSimd;
            fallbackReason = "Explicitly configured for multi-threaded SIMD software decode";
        } else if (options_.preferredBackend == DecoderBackend::Auto) {
            if (gpuDevice_.backend == core::GpuBackend::D3D12) {
                activeBackend_ = DecoderBackend::D3D12VA;
            } else if (wants444) {
                if (vendorId == kVendorNvidia && codecSupportsHw444()) {
                    activeBackend_ = DecoderBackend::NvdecCuda;
                } else if (codecSupportsHw444()) {
                    activeBackend_ = DecoderBackend::D3D11VA;
                } else if (options_.allowSoftwareFallback) {
                    activeBackend_ = DecoderBackend::SoftwareSimd;
                    fallbackReason =
                        "4:4:4 hardware decode is unavailable for this codec on the Guest GPU; "
                        "using explicit opt-in multi-threaded SIMD software fallback (higher CPU "
                        "usage and decode latency)";
                } else {
                    shutdown();
                    return core::makeError(
                        core::ErrorCode::Unsupported,
                        "Guest GPU lacks 4:4:4 hardware decode for requested codec "
                        "(enable allowSoftwareFallback to use multi-threaded SIMD CPU decode)");
                }
            } else {
                activeBackend_ = DecoderBackend::D3D11VA;
            }
        } else {
            activeBackend_ = options_.preferredBackend;
        }

        if (activeBackend_ == DecoderBackend::D3D12VA &&
            gpuDevice_.backend != core::GpuBackend::D3D12) {
            shutdown();
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "D3D12VA backend requires a D3D12 GPU device");
        }
        if ((activeBackend_ == DecoderBackend::D3D11VA ||
             activeBackend_ == DecoderBackend::NvdecCuda ||
             activeBackend_ == DecoderBackend::SoftwareSimd) &&
            gpuDevice_.backend != core::GpuBackend::D3D11) {
            shutdown();
            return core::makeError(
                core::ErrorCode::InvalidArgument,
                "D3D11VA/NvdecCuda/SoftwareSimd backends require a D3D11 GPU device");
        }
        if (activeBackend_ == DecoderBackend::NvdecCuda && vendorId != kVendorNvidia) {
            shutdown();
            return core::makeError(core::ErrorCode::Unsupported,
                                   "NvdecCuda backend requires an NVIDIA GPU adapter");
        }

        // Fail fast if NVIDIA NVDEC silicon does not support the exact (codec, chroma, bitDepth)
        // profile (or fall back to SoftwareSimd if explicitly opted in).
        if (activeBackend_ == DecoderBackend::NvdecCuda) {
            if (auto capCheck = verifyNvidiaCuvidProfileSupported(d3d11Adapter.Get());
                !capCheck.has_value()) {
                if (options_.allowSoftwareFallback) {
                    activeBackend_ = DecoderBackend::SoftwareSimd;
                    fallbackReason =
                        "NVDEC silicon lacks hardware decode for this codec/chroma profile; "
                        "using explicit opt-in multi-threaded SIMD software fallback";
                } else {
                    shutdown();
                    return capCheck;
                }
            }
        }

        // Build authoritative hardware device context (skipped for explicit SoftwareSimd)
        if (activeBackend_ != DecoderBackend::SoftwareSimd) {
            core::Status hwStatus;
            if (activeBackend_ == DecoderBackend::D3D11VA) {
                hwStatus = initD3D11VaContext();
                expectedHwPixFmt_ = AV_PIX_FMT_D3D11;
            } else if (activeBackend_ == DecoderBackend::D3D12VA) {
                hwStatus = initD3D12VaContext();
                expectedHwPixFmt_ = AV_PIX_FMT_D3D12;
            } else {
                hwStatus = initCudaNvdecContext(d3d11Adapter.Get());
                expectedHwPixFmt_ = AV_PIX_FMT_CUDA;
            }
            if (!hwStatus.has_value()) {
                shutdown();
                return hwStatus;
            }
        } else {
            expectedHwPixFmt_ = AV_PIX_FMT_NONE;
        }

        const AVCodec* avCodec = ::avcodec_find_decoder(videoCodecToAvId(codec_));
        if (avCodec == nullptr) {
            shutdown();
            return core::makeError(core::ErrorCode::DecoderError,
                                   "FFmpeg decoder not available for requested VideoCodec");
        }

        codecCtx_ = ::avcodec_alloc_context3(avCodec);
        if (codecCtx_ == nullptr) {
            shutdown();
            return core::makeError(core::ErrorCode::OutOfMemory, "avcodec_alloc_context3 failed");
        }

        // Strict zero-reorder-delay / zero-buffering configuration
        codecCtx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (activeBackend_ != DecoderBackend::D3D12VA) {
            codecCtx_->flags2 |= AV_CODEC_FLAG2_FAST;
        }
        codecCtx_->has_b_frames = 0;
        codecCtx_->delay = 0;
        codecCtx_->opaque = this;

        if (activeBackend_ == DecoderBackend::SoftwareSimd) {
            // Slice-level multi-threading preserves strictly 0-frame buffering lag while utilizing
            // AVX2/SSE4.2 SIMD across multiple cores. Never use FF_THREAD_FRAME.
            const std::uint32_t hwThreads =
                std::max<std::uint32_t>(2U, std::thread::hardware_concurrency());
            const std::uint32_t requestedThreads =
                (options_.softwareThreadCount > 0U) ? options_.softwareThreadCount
                                                    : std::clamp<std::uint32_t>(hwThreads, 2U, 8U);
            codecCtx_->thread_count = static_cast<int>(requestedThreads);
            codecCtx_->thread_type = FF_THREAD_SLICE;
        } else {
            codecCtx_->thread_count = 1;
            codecCtx_->thread_type = 0;
            codecCtx_->extra_hw_frames = 4;
            codecCtx_->get_format = &FfmpegHardwareVideoDecoder::selectHwPixelFormat;
            codecCtx_->hw_device_ctx = ::av_buffer_ref(hwDeviceCtx_);
            if (codecCtx_->hw_device_ctx == nullptr) {
                shutdown();
                return core::makeError(core::ErrorCode::OutOfMemory,
                                       "av_buffer_ref(hwDeviceCtx_) failed");
            }
        }

        const int openErr = ::avcodec_open2(codecCtx_, avCodec, nullptr);
        if (openErr < 0) {
            const std::string errStr = avErrorToString(openErr);
            shutdown();
            return core::makeError(core::ErrorCode::DecoderError,
                                   "avcodec_open2 failed: " + errStr);
        }

        avPacket_ = ::av_packet_alloc();
        avFrame_ = ::av_frame_alloc();
        if (avPacket_ == nullptr || avFrame_ == nullptr) {
            shutdown();
            return core::makeError(core::ErrorCode::OutOfMemory,
                                   "Failed to allocate AVPacket / AVFrame");
        }

        packetScratch_.reserve(kPacketScratchInitialBytes + AV_INPUT_BUFFER_PADDING_SIZE);
        capabilities_.activeBackend = activeBackend_;
        if (activeBackend_ == DecoderBackend::SoftwareSimd) {
            capabilities_.isHardwareAccelerated = false;
            capabilities_.softwareFallbackActive = true;
            capabilities_.telemetryWarning = fallbackReason;
            RP_LOG_WARN(core::LogCategory::Decode,
                        "DEC-002 SoftwareSimd fallback active ({} "
                        "slice threads): {}",
                        codecCtx_->thread_count, capabilities_.telemetryWarning);
        } else {
            capabilities_.isHardwareAccelerated = true;
            capabilities_.softwareFallbackActive = false;
            capabilities_.telemetryWarning.clear();
            RP_LOG_INFO(core::LogCategory::Decode,
                        "Initialized hardware video decoder (backend={}, codec={}, chroma={}, {}b)",
                        decoderBackendName(activeBackend_), static_cast<int>(codec_),
                        static_cast<int>(colorSpace_.chroma),
                        static_cast<unsigned>(colorSpace_.bitDepth));
        }
        initialized_ = true;
        return {};
    }

    DecoderCapabilities capabilities() const noexcept override {
        return capabilities_;
    }

    core::Status decode(const core::EncodedVideoPacket& packet,
                        DecodedFrameCallback onDecodedFrame) override {
        if (!initialized_ || codecCtx_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "FfmpegHardwareVideoDecoder is not initialized");
        }
        if (packet.payload.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "EncodedVideoPacket payload is empty");
        }

        // Parse Annex-B SPS/VUI and HDR10 SEI (137/144) metadata with zero heap allocations and
        // latch it across subsequent P-frames so HDR10 luminance/colorimetry never drops mid-GOP.
        const ParsedBitstreamColorMetadata parsedMeta =
            parseBitstreamColorMetadata(codec_, packet.payload);
        if (parsedMeta.hasVuiColor || parsedMeta.hasFullRangeFlag ||
            parsedMeta.hasMasteringDisplay || parsedMeta.hasContentLightLevel ||
            parsedMeta.chroma.has_value() || parsedMeta.bitDepth.has_value()) {
            latchedColorSpace_ = applyParsedBitstreamColorMetadata(parsedMeta, latchedColorSpace_);
        }

        // Copy packet into pre-reserved scratch buffer with AV_INPUT_BUFFER_PADDING_SIZE zeroed
        // tail bytes so FFmpeg's SIMD bitstream readers are 100% ASan-safe with zero steady-state
        // heap allocations.
        const std::size_t payloadSize = packet.payload.size();
        packetScratch_.resize(payloadSize + AV_INPUT_BUFFER_PADDING_SIZE);
        std::memcpy(packetScratch_.data(), packet.payload.data(), payloadSize);
        std::memset(packetScratch_.data() + payloadSize, 0, AV_INPUT_BUFFER_PADDING_SIZE);

        ::av_packet_unref(avPacket_);
        avPacket_->data = packetScratch_.data();
        avPacket_->size = static_cast<int>(payloadSize);
        avPacket_->pts = static_cast<int64_t>(packet.frameIndex);
        avPacket_->dts = packet.captureTimestampUs;

        const int sendErr = ::avcodec_send_packet(codecCtx_, avPacket_);
        if (sendErr < 0) {
            return core::makeError(core::ErrorCode::DecoderError,
                                   "avcodec_send_packet failed: " + avErrorToString(sendErr));
        }

        for (;;) {
            ::av_frame_unref(avFrame_);
            const int recvErr = ::avcodec_receive_frame(codecCtx_, avFrame_);
            if (recvErr == AVERROR(EAGAIN) || recvErr == AVERROR_EOF) {
                break;
            }
            if (recvErr < 0) {
                return core::makeError(core::ErrorCode::DecoderError,
                                       "avcodec_receive_frame failed: " + avErrorToString(recvErr));
            }

            auto emitStatus = emitDecodedFrame(packet, onDecodedFrame);
            if (!emitStatus.has_value()) {
                return emitStatus;
            }
        }

        return {};
    }

    void reset() noexcept override {
        if (codecCtx_ != nullptr) {
            ::avcodec_flush_buffers(codecCtx_);
        }
    }

    void shutdown() noexcept override {
        releaseCudaInteropRing();
        releaseSoftwareUploadRing();

        if (avFrame_ != nullptr) {
            ::av_frame_free(&avFrame_);
        }
        if (avPacket_ != nullptr) {
            ::av_packet_free(&avPacket_);
        }
        if (codecCtx_ != nullptr) {
            ::avcodec_free_context(&codecCtx_);
        }

        // Release FFmpeg hwDeviceCtx_ (triggers freeCudaHwDeviceContext for CUDA backend).
        if (hwDeviceCtx_ != nullptr) {
            ::av_buffer_unref(&hwDeviceCtx_);
        }

        cudaFn_ = nullptr;
        cuContext_ = nullptr;
        cuStream_ = nullptr;
        d3d11Context_.Reset();
        d3d11Device_.Reset();
        d3d12Device_.Reset();

        packetScratch_.clear();
        swPlaneScratch_.clear();
        gpuDevice_ = {};
        latchedColorSpace_ = {};
        capabilities_ = {};
        activeBackend_ = DecoderBackend::Auto;
        expectedHwPixFmt_ = AV_PIX_FMT_NONE;
        initialized_ = false;
    }

private:
    static AVPixelFormat selectHwPixelFormat(AVCodecContext* ctx,
                                             const AVPixelFormat* pixFmts) noexcept {
        const auto* self = static_cast<const FfmpegHardwareVideoDecoder*>(ctx->opaque);
        const AVPixelFormat target = (self != nullptr) ? self->expectedHwPixFmt_ : AV_PIX_FMT_D3D11;
        for (const AVPixelFormat* p = pixFmts; p != nullptr && *p != AV_PIX_FMT_NONE; ++p) {
            if (*p == target) {
                return *p;
            }
        }
        return AV_PIX_FMT_NONE;
    }

    [[nodiscard]] core::Status verifyNvidiaCuvidProfileSupported(IDXGIAdapter* adapter) const {
        CudaFunctions* cudaFn = nullptr;
        CuvidFunctions* cuvidFn = nullptr;
        if (cuda_load_functions(&cudaFn, nullptr) != 0 || cudaFn == nullptr) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Failed to dynamically load nvcuda.dll");
        }
        if (cuvid_load_functions(&cuvidFn, nullptr) != 0 || cuvidFn == nullptr ||
            cuvidFn->cuvidGetDecoderCaps == nullptr) {
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Failed to dynamically load nvcuvid.dll");
        }

        struct ScopedProbe {
            CudaFunctions* cuda;
            CuvidFunctions* cuvid;
            CUdevice dev{0};
            CUcontext ctx{nullptr};
            ~ScopedProbe() noexcept {
                if (ctx != nullptr && cuda != nullptr &&
                    cuda->cuDevicePrimaryCtxRelease != nullptr) {
                    (void)cuda->cuDevicePrimaryCtxRelease(dev);
                }
                cuvid_free_functions(&cuvid);
                cuda_free_functions(&cuda);
            }
        } guard{cudaFn, cuvidFn};

        if (cudaFn->cuInit == nullptr || cudaFn->cuInit(0U) != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError, "cuInit failed");
        }
        CUdevice cuDev = 0;
        if (cudaFn->cuD3D11GetDevice == nullptr ||
            cudaFn->cuD3D11GetDevice(&cuDev, adapter) != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError, "cuD3D11GetDevice failed");
        }
        CUcontext cuCtx = nullptr;
        if (cudaFn->cuDevicePrimaryCtxRetain == nullptr ||
            cudaFn->cuDevicePrimaryCtxRetain(&cuCtx, cuDev) != CUDA_SUCCESS || cuCtx == nullptr) {
            return core::makeError(core::ErrorCode::DecoderError,
                                   "cuDevicePrimaryCtxRetain failed");
        }
        guard.dev = cuDev;
        guard.ctx = cuCtx;
        if (cudaFn->cuCtxPushCurrent(cuCtx) != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError, "cuCtxPushCurrent failed");
        }

        CUVIDDECODECAPS caps{};
        if (codec_ == core::VideoCodec::H264) {
            caps.eCodecType = cudaVideoCodec_H264;
        } else if (codec_ == core::VideoCodec::Hevc) {
            caps.eCodecType = cudaVideoCodec_HEVC;
        } else {
            caps.eCodecType = cudaVideoCodec_AV1;
        }
        caps.eChromaFormat = (colorSpace_.chroma == core::ChromaSubsampling::Yuv444 ||
                              colorSpace_.chroma == core::ChromaSubsampling::Rgb)
                                 ? cudaVideoChromaFormat_444
                                 : cudaVideoChromaFormat_420;
        caps.nBitDepthMinus8 = (colorSpace_.bitDepth >= 10U) ? 2U : 0U;

        const CUresult st = cuvidFn->cuvidGetDecoderCaps(&caps);
        CUcontext popped = nullptr;
        (void)cudaFn->cuCtxPopCurrent(&popped);

        if (st != CUDA_SUCCESS || caps.bIsSupported == 0U) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "NVDEC hardware does not support requested codec/chroma/bit "
                                   "depth profile on this GPU");
        }
        return {};
    }

    [[nodiscard]] core::Status initD3D11VaContext() {
        hwDeviceCtx_ = ::av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (hwDeviceCtx_ == nullptr) {
            return core::makeError(core::ErrorCode::OutOfMemory,
                                   "av_hwdevice_ctx_alloc(D3D11VA) failed");
        }

        auto* devCtx = reinterpret_cast<AVHWDeviceContext*>(hwDeviceCtx_->data);
        auto* d3d11Hw = static_cast<AVD3D11VADeviceContext*>(devCtx->hwctx);

        // FFmpeg releases device and device_context upon hwDeviceCtx_ teardown.
        d3d11Device_->AddRef();
        d3d11Hw->device = d3d11Device_.Get();
        if (d3d11Context_) {
            d3d11Context_->AddRef();
            d3d11Hw->device_context = d3d11Context_.Get();
        }
        d3d11Hw->BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;

        const int initErr = ::av_hwdevice_ctx_init(hwDeviceCtx_);
        if (initErr < 0) {
            ::av_buffer_unref(&hwDeviceCtx_);
            return core::makeError(core::ErrorCode::DecoderError,
                                   "av_hwdevice_ctx_init(D3D11VA) failed: " +
                                       avErrorToString(initErr));
        }
        return {};
    }

    [[nodiscard]] core::Status initD3D12VaContext() {
        hwDeviceCtx_ = ::av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D12VA);
        if (hwDeviceCtx_ == nullptr) {
            return core::makeError(core::ErrorCode::OutOfMemory,
                                   "av_hwdevice_ctx_alloc(D3D12VA) failed");
        }

        auto* devCtx = reinterpret_cast<AVHWDeviceContext*>(hwDeviceCtx_->data);
        auto* d3d12Hw = static_cast<AVD3D12VADeviceContext*>(devCtx->hwctx);

        d3d12Device_->AddRef();
        d3d12Hw->device = d3d12Device_.Get();

        const int initErr = ::av_hwdevice_ctx_init(hwDeviceCtx_);
        if (initErr < 0) {
            ::av_buffer_unref(&hwDeviceCtx_);
            return core::makeError(core::ErrorCode::DecoderError,
                                   "av_hwdevice_ctx_init(D3D12VA) failed: " +
                                       avErrorToString(initErr));
        }
        return {};
    }

    [[nodiscard]] core::Status initCudaNvdecContext(IDXGIAdapter* adapter) {
        CudaFunctions* cudaFn = nullptr;
        if (cuda_load_functions(&cudaFn, nullptr) != 0 || cudaFn == nullptr) {
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Failed to dynamically load nvcuda.dll for NVDEC");
        }

        if (cudaFn->cuInit == nullptr || cudaFn->cuD3D11GetDevice == nullptr ||
            cudaFn->cuDevicePrimaryCtxRetain == nullptr ||
            cudaFn->cuGraphicsD3D11RegisterResource == nullptr ||
            cudaFn->cuGraphicsMapResources == nullptr ||
            cudaFn->cuGraphicsUnmapResources == nullptr ||
            cudaFn->cuGraphicsSubResourceGetMappedArray == nullptr ||
            cudaFn->cuMemcpy2DAsync == nullptr) {
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::DecoderError,
                                   "nvcuda.dll missing required CUDA/D3D11 interop entry points");
        }

        if (cudaFn->cuInit(0U) != CUDA_SUCCESS) {
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::DecoderError, "cuInit(0) failed");
        }

        CUdevice cuDev = 0;
        if (cudaFn->cuD3D11GetDevice(&cuDev, adapter) != CUDA_SUCCESS) {
            cuda_free_functions(&cudaFn);
            return core::makeError(
                core::ErrorCode::DecoderError,
                "cuD3D11GetDevice failed to bind CUDA to Guest D3D11 NVIDIA adapter");
        }

        CUcontext cuCtx = nullptr;
        if (cudaFn->cuDevicePrimaryCtxRetain(&cuCtx, cuDev) != CUDA_SUCCESS || cuCtx == nullptr) {
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::DecoderError,
                                   "cuDevicePrimaryCtxRetain failed");
        }

        CUstream cuStream = nullptr;
        if (cudaFn->cuCtxPushCurrent(cuCtx) != CUDA_SUCCESS) {
            (void)cudaFn->cuDevicePrimaryCtxRelease(cuDev);
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::DecoderError, "cuCtxPushCurrent failed");
        }
        const CUresult streamRes = cudaFn->cuStreamCreate(&cuStream, kCuStreamNonBlocking);
        CUcontext popped = nullptr;
        (void)cudaFn->cuCtxPopCurrent(&popped);
        if (streamRes != CUDA_SUCCESS || cuStream == nullptr) {
            (void)cudaFn->cuDevicePrimaryCtxRelease(cuDev);
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::DecoderError, "cuStreamCreate failed");
        }

        hwDeviceCtx_ = ::av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_CUDA);
        if (hwDeviceCtx_ == nullptr) {
            if (cudaFn->cuCtxPushCurrent(cuCtx) == CUDA_SUCCESS) {
                (void)cudaFn->cuStreamDestroy(cuStream);
                (void)cudaFn->cuCtxPopCurrent(&popped);
            }
            (void)cudaFn->cuDevicePrimaryCtxRelease(cuDev);
            cuda_free_functions(&cudaFn);
            return core::makeError(core::ErrorCode::OutOfMemory,
                                   "av_hwdevice_ctx_alloc(CUDA) failed");
        }

        auto* cleanup = new CudaDeviceCleanupState{
            .cudaFn = cudaFn,
            .cuDevice = cuDev,
            .cuContext = cuCtx,
            .cuStream = cuStream,
        };

        auto* devCtx = reinterpret_cast<AVHWDeviceContext*>(hwDeviceCtx_->data);
        devCtx->user_opaque = cleanup;
        devCtx->free = &freeCudaHwDeviceContext;

        auto* cudaHw = static_cast<AVCUDADeviceContext*>(devCtx->hwctx);
        cudaHw->cuda_ctx = cuCtx;
        cudaHw->stream = cuStream;

        const int initErr = ::av_hwdevice_ctx_init(hwDeviceCtx_);
        if (initErr < 0) {
            ::av_buffer_unref(&hwDeviceCtx_);
            return core::makeError(core::ErrorCode::DecoderError,
                                   "av_hwdevice_ctx_init(CUDA) failed: " +
                                       avErrorToString(initErr));
        }

        cudaFn_ = cudaFn;
        cuContext_ = cuCtx;
        cuStream_ = cuStream;
        return {};
    }

    [[nodiscard]] core::Status emitDecodedFrame(const core::EncodedVideoPacket& inputPacket,
                                                DecodedFrameCallback onDecodedFrame) {
        const auto width = static_cast<std::uint32_t>(avFrame_->width);
        const auto height = static_cast<std::uint32_t>(avFrame_->height);

        AVPixelFormat swFmt = AV_PIX_FMT_NONE;
        if (avFrame_->hw_frames_ctx != nullptr) {
            const auto* framesCtx =
                reinterpret_cast<const AVHWFramesContext*>(avFrame_->hw_frames_ctx->data);
            swFmt = framesCtx->sw_format;
        }

        const std::uint64_t frameIndex = (avFrame_->pts != AV_NOPTS_VALUE)
                                             ? static_cast<std::uint64_t>(avFrame_->pts)
                                             : inputPacket.frameIndex;
        const std::int64_t captureTsUs = (avFrame_->pkt_dts != AV_NOPTS_VALUE)
                                             ? avFrame_->pkt_dts
                                             : inputPacket.captureTimestampUs;

        if (avFrame_->format == AV_PIX_FMT_D3D11) {
            auto* texture = reinterpret_cast<ID3D11Texture2D*>(avFrame_->data[0]);
            const auto sliceIndex =
                static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(avFrame_->data[1]));
            const core::PixelFormat pixFmt = avSwFormatToPixelFormat(swFmt);

            core::GpuVideoFrame outFrame{};
            outFrame.surface = {
                .texture = texture,
                .subresourceIndex = sliceIndex,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = pixFmt,
                .width = width,
                .height = height,
            };
            outFrame.colorSpace = extractColorSpace(avFrame_, latchedColorSpace_, pixFmt);
            outFrame.frameIndex = frameIndex;
            outFrame.captureTimestampUs = captureTsUs;
            onDecodedFrame(outFrame);
            return {};
        }

        if (avFrame_->format == AV_PIX_FMT_D3D12) {
            const auto* d3d12Frame = reinterpret_cast<const AVD3D12VAFrame*>(avFrame_->data[0]);
            if (d3d12Frame == nullptr || d3d12Frame->texture == nullptr) {
                return core::makeError(core::ErrorCode::DecoderError,
                                       "D3D12VA produced a null AVD3D12VAFrame texture");
            }
            const core::PixelFormat pixFmt = avSwFormatToPixelFormat(swFmt);

            core::GpuVideoFrame outFrame{};
            outFrame.surface = {
                .texture = d3d12Frame->texture,
                .subresourceIndex = static_cast<std::uint32_t>(d3d12Frame->subresource_index),
                .backend = core::GpuBackend::D3D12,
                .pixelFormat = pixFmt,
                .width = width,
                .height = height,
            };
            outFrame.completionFence = {
                .fence = d3d12Frame->sync_ctx.fence,
                .value = d3d12Frame->sync_ctx.fence_value,
            };
            outFrame.colorSpace = extractColorSpace(avFrame_, latchedColorSpace_, pixFmt);
            outFrame.frameIndex = frameIndex;
            outFrame.captureTimestampUs = captureTsUs;
            onDecodedFrame(outFrame);
            return {};
        }

        if (avFrame_->format == AV_PIX_FMT_CUDA) {
            return emitCudaInteropFrame(width, height, swFmt, frameIndex, captureTsUs,
                                        onDecodedFrame);
        }

        if (activeBackend_ == DecoderBackend::SoftwareSimd) {
            return emitSoftwareUploadFrame(width, height,
                                           static_cast<AVPixelFormat>(avFrame_->format), frameIndex,
                                           captureTsUs, onDecodedFrame);
        }

        return core::makeError(core::ErrorCode::DecoderError,
                               "Hardware decoder emitted unexpected non-hardware AVPixelFormat " +
                                   std::to_string(avFrame_->format));
    }

    [[nodiscard]] core::Status ensureCudaInteropRing(std::uint32_t width, std::uint32_t height,
                                                     AVPixelFormat swFmt) {
        if (interopWidth_ == width && interopHeight_ == height && interopSwFmt_ == swFmt &&
            interopRing_[0].texture != nullptr) {
            return {};
        }

        releaseCudaInteropRing();

        DXGI_FORMAT dxgiFmt = DXGI_FORMAT_UNKNOWN;
        UINT arraySize = 1U;
        core::PixelFormat rpFmt = core::PixelFormat::Unknown;

        if (swFmt == AV_PIX_FMT_YUV444P || swFmt == AV_PIX_FMT_YUVJ444P) {
            dxgiFmt = DXGI_FORMAT_R8_UNORM;
            arraySize = 3U;
            rpFmt = core::PixelFormat::Yuv444P8;
        } else if (swFmt == AV_PIX_FMT_YUV444P16LE || swFmt == AV_PIX_FMT_YUV444P10LE ||
                   swFmt == AV_PIX_FMT_YUV444P10MSBLE || swFmt == AV_PIX_FMT_YUV444P12LE ||
                   swFmt == AV_PIX_FMT_YUV444P12MSBLE) {
            dxgiFmt = DXGI_FORMAT_R16_UNORM;
            arraySize = 3U;
            rpFmt = core::PixelFormat::Yuv444P10;
        } else if (swFmt == AV_PIX_FMT_NV12) {
            dxgiFmt = DXGI_FORMAT_NV12;
            arraySize = 1U;
            rpFmt = core::PixelFormat::Nv12;
        } else if (swFmt == AV_PIX_FMT_P010LE || swFmt == AV_PIX_FMT_P016LE) {
            dxgiFmt = DXGI_FORMAT_P010;
            arraySize = 1U;
            rpFmt = core::PixelFormat::P010;
        } else {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported CUDA decoded sw_format: " +
                                       std::to_string(static_cast<int>(swFmt)));
        }

        if (cudaFn_->cuCtxPushCurrent(cuContext_) != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError,
                                   "cuCtxPushCurrent failed during CUDA/D3D11 ring setup");
        }
        struct PopGuard {
            CudaFunctions* fn;
            ~PopGuard() noexcept {
                CUcontext popped = nullptr;
                (void)fn->cuCtxPopCurrent(&popped);
            }
        } popGuard{cudaFn_};

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1U;
        desc.ArraySize = arraySize;
        desc.Format = dxgiFmt;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_DEFAULT; // Strictly VRAM-only
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0U;

        for (auto& slot : interopRing_) {
            if (FAILED(d3d11Device_->CreateTexture2D(&desc, nullptr, &slot.texture))) {
                releaseCudaInteropRingLocked();
                return core::makeError(core::ErrorCode::DecoderError,
                                       "Failed to allocate VRAM D3D11 interop texture for NVDEC");
            }
            const CUresult regRes = cudaFn_->cuGraphicsD3D11RegisterResource(
                &slot.cuResource, slot.texture.Get(), CU_GRAPHICS_REGISTER_FLAGS_NONE);
            if (regRes != CUDA_SUCCESS || slot.cuResource == nullptr) {
                releaseCudaInteropRingLocked();
                return core::makeError(core::ErrorCode::DecoderError,
                                       "cuGraphicsD3D11RegisterResource failed (code " +
                                           std::to_string(regRes) + ")");
            }
        }

        interopWidth_ = width;
        interopHeight_ = height;
        interopSwFmt_ = swFmt;
        interopPixelFormat_ = rpFmt;
        interopPlaneCount_ = (arraySize == 3U) ? 3U : 2U;
        interopRingWriteIdx_ = 0U;
        return {};
    }

    [[nodiscard]] core::Status emitCudaInteropFrame(std::uint32_t width, std::uint32_t height,
                                                    AVPixelFormat swFmt, std::uint64_t frameIndex,
                                                    std::int64_t captureTsUs,
                                                    DecodedFrameCallback onDecodedFrame) {
        if (auto ringStatus = ensureCudaInteropRing(width, height, swFmt);
            !ringStatus.has_value()) {
            return ringStatus;
        }

        auto& slot = interopRing_[interopRingWriteIdx_];
        interopRingWriteIdx_ = (interopRingWriteIdx_ + 1U) % kCudaInteropRingSize;

        if (cudaFn_->cuCtxPushCurrent(cuContext_) != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError,
                                   "cuCtxPushCurrent failed in emitCudaInteropFrame");
        }
        struct PopGuard {
            CudaFunctions* fn;
            ~PopGuard() noexcept {
                CUcontext popped = nullptr;
                (void)fn->cuCtxPopCurrent(&popped);
            }
        } popGuard{cudaFn_};

        if (cudaFn_->cuGraphicsMapResources(1U, &slot.cuResource, cuStream_) != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError,
                                   "cuGraphicsMapResources failed on NVDEC output texture");
        }

        CUresult copyErr = CUDA_SUCCESS;
        const bool is16Bit = (interopPixelFormat_ == core::PixelFormat::Yuv444P10 ||
                              interopPixelFormat_ == core::PixelFormat::P010);
        const std::size_t bytesPerComponent = is16Bit ? 2U : 1U;

        for (std::uint32_t plane = 0; plane < interopPlaneCount_; ++plane) {
            CUarray dstArray = nullptr;
            copyErr =
                cudaFn_->cuGraphicsSubResourceGetMappedArray(&dstArray, slot.cuResource, plane, 0U);
            if (copyErr != CUDA_SUCCESS || dstArray == nullptr) {
                break;
            }

            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = reinterpret_cast<CUdeviceptr>(avFrame_->data[plane]);
            copy.srcPitch = static_cast<size_t>(avFrame_->linesize[plane]);
            copy.dstMemoryType = CU_MEMORYTYPE_ARRAY;
            copy.dstArray = dstArray;
            copy.WidthInBytes = static_cast<size_t>(width) * bytesPerComponent;
            copy.Height = (interopPlaneCount_ == 2U && plane == 1U) ? (height / 2U) : height;

            copyErr = cudaFn_->cuMemcpy2DAsync(&copy, cuStream_);
            if (copyErr != CUDA_SUCCESS) {
                break;
            }
        }

        const CUresult unmapErr =
            cudaFn_->cuGraphicsUnmapResources(1U, &slot.cuResource, cuStream_);

        if (copyErr != CUDA_SUCCESS || unmapErr != CUDA_SUCCESS) {
            return core::makeError(core::ErrorCode::DecoderError,
                                   "CUDA->D3D11 VRAM interop transfer failed");
        }

        core::GpuVideoFrame outFrame{};
        outFrame.surface = {
            .texture = slot.texture.Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = interopPixelFormat_,
            .width = width,
            .height = height,
        };
        outFrame.colorSpace = extractColorSpace(avFrame_, latchedColorSpace_, interopPixelFormat_);
        outFrame.frameIndex = frameIndex;
        outFrame.captureTimestampUs = captureTsUs;
        onDecodedFrame(outFrame);
        return {};
    }

    [[nodiscard]] core::Status ensureSoftwareUploadRing(std::uint32_t width, std::uint32_t height,
                                                        AVPixelFormat pixFmt) {
        if (swRingWidth_ == width && swRingHeight_ == height && swRingAvFmt_ == pixFmt &&
            swUploadRing_[0] != nullptr) {
            return {};
        }

        releaseSoftwareUploadRing();

        DXGI_FORMAT dxgiFmt = DXGI_FORMAT_UNKNOWN;
        UINT arraySize = 1U;
        core::PixelFormat rpFmt = core::PixelFormat::Unknown;

        if (pixFmt == AV_PIX_FMT_YUV444P || pixFmt == AV_PIX_FMT_YUVJ444P) {
            dxgiFmt = DXGI_FORMAT_R8_UNORM;
            arraySize = 3U;
            rpFmt = core::PixelFormat::Yuv444P8;
        } else if (pixFmt == AV_PIX_FMT_YUV444P10LE || pixFmt == AV_PIX_FMT_YUV444P10MSBLE ||
                   pixFmt == AV_PIX_FMT_YUV444P12LE || pixFmt == AV_PIX_FMT_YUV444P12MSBLE ||
                   pixFmt == AV_PIX_FMT_YUV444P16LE) {
            dxgiFmt = DXGI_FORMAT_R16_UNORM;
            arraySize = 3U;
            rpFmt = core::PixelFormat::Yuv444P10;
        } else if (pixFmt == AV_PIX_FMT_NV12) {
            dxgiFmt = DXGI_FORMAT_NV12;
            arraySize = 1U;
            rpFmt = core::PixelFormat::Nv12;
        } else if (pixFmt == AV_PIX_FMT_P010LE || pixFmt == AV_PIX_FMT_P016LE) {
            dxgiFmt = DXGI_FORMAT_P010;
            arraySize = 1U;
            rpFmt = core::PixelFormat::P010;
        } else {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported SoftwareSimd decoded AVPixelFormat " +
                                       std::to_string(static_cast<int>(pixFmt)));
        }

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1U;
        desc.ArraySize = arraySize;
        desc.Format = dxgiFmt;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0U;

        for (auto& tex : swUploadRing_) {
            if (FAILED(d3d11Device_->CreateTexture2D(&desc, nullptr, &tex))) {
                releaseSoftwareUploadRing();
                return core::makeError(core::ErrorCode::DecoderError,
                                       "Failed to create D3D11 VRAM texture for SoftwareSimd");
            }
        }

        swRingWidth_ = width;
        swRingHeight_ = height;
        swRingAvFmt_ = pixFmt;
        swRingPixelFormat_ = rpFmt;
        swRingWriteIdx_ = 0U;
        return {};
    }

    [[nodiscard]] core::Status emitSoftwareUploadFrame(std::uint32_t width, std::uint32_t height,
                                                       AVPixelFormat pixFmt,
                                                       std::uint64_t frameIndex,
                                                       std::int64_t captureTsUs,
                                                       DecodedFrameCallback onDecodedFrame) {
        if (auto ringStatus = ensureSoftwareUploadRing(width, height, pixFmt);
            !ringStatus.has_value()) {
            return ringStatus;
        }

        ID3D11Texture2D* dstTex = swUploadRing_[swRingWriteIdx_].Get();
        swRingWriteIdx_ = (swRingWriteIdx_ + 1U) % kCudaInteropRingSize;

        if (swRingPixelFormat_ == core::PixelFormat::Yuv444P8) {
            for (UINT plane = 0; plane < 3U; ++plane) {
                d3d11Context_->UpdateSubresource(dstTex, plane, nullptr, avFrame_->data[plane],
                                                 static_cast<UINT>(avFrame_->linesize[plane]), 0U);
            }
        } else if (swRingPixelFormat_ == core::PixelFormat::Yuv444P10) {
            const bool needLsbToMsbShift =
                (pixFmt == AV_PIX_FMT_YUV444P10LE || pixFmt == AV_PIX_FMT_YUV444P12LE);
            const unsigned int shiftBits = (pixFmt == AV_PIX_FMT_YUV444P12LE) ? 4U : 6U;
            if (needLsbToMsbShift) {
                const std::size_t planeBytes = static_cast<std::size_t>(width) * height * 2U;
                swPlaneScratch_.resize(planeBytes);
                auto* dst16 = reinterpret_cast<std::uint16_t*>(swPlaneScratch_.data());
                for (UINT plane = 0; plane < 3U; ++plane) {
                    const auto* srcBase = avFrame_->data[plane];
                    const std::size_t srcPitch =
                        static_cast<std::size_t>(avFrame_->linesize[plane]);
                    for (std::uint32_t y = 0; y < height; ++y) {
                        const auto* srcRow =
                            reinterpret_cast<const std::uint16_t*>(srcBase + y * srcPitch);
                        std::uint16_t* dstRow = dst16 + static_cast<std::size_t>(y) * width;
                        for (std::uint32_t x = 0; x < width; ++x) {
                            dstRow[x] = static_cast<std::uint16_t>(srcRow[x] << shiftBits);
                        }
                    }
                    d3d11Context_->UpdateSubresource(dstTex, plane, nullptr, dst16, width * 2U, 0U);
                }
            } else {
                for (UINT plane = 0; plane < 3U; ++plane) {
                    d3d11Context_->UpdateSubresource(dstTex, plane, nullptr, avFrame_->data[plane],
                                                     static_cast<UINT>(avFrame_->linesize[plane]),
                                                     0U);
                }
            }
        } else {
            // Semi-planar NV12 / P010 packed upload
            const std::size_t rowBytes =
                (swRingPixelFormat_ == core::PixelFormat::P010) ? (width * 2U) : width;
            const std::size_t yRows = height;
            const std::size_t uvRows = height / 2U;
            swPlaneScratch_.resize((yRows + uvRows) * rowBytes);
            for (std::size_t y = 0; y < yRows; ++y) {
                std::memcpy(swPlaneScratch_.data() + y * rowBytes,
                            avFrame_->data[0] + y * static_cast<std::size_t>(avFrame_->linesize[0]),
                            rowBytes);
            }
            for (std::size_t y = 0; y < uvRows; ++y) {
                std::memcpy(swPlaneScratch_.data() + (yRows + y) * rowBytes,
                            avFrame_->data[1] + y * static_cast<std::size_t>(avFrame_->linesize[1]),
                            rowBytes);
            }
            d3d11Context_->UpdateSubresource(dstTex, 0U, nullptr, swPlaneScratch_.data(),
                                             static_cast<UINT>(rowBytes), 0U);
        }

        core::GpuVideoFrame outFrame{};
        outFrame.surface = {
            .texture = dstTex,
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = swRingPixelFormat_,
            .width = width,
            .height = height,
        };
        outFrame.colorSpace = extractColorSpace(avFrame_, latchedColorSpace_, swRingPixelFormat_);
        outFrame.frameIndex = frameIndex;
        outFrame.captureTimestampUs = captureTsUs;
        onDecodedFrame(outFrame);
        return {};
    }

    void releaseSoftwareUploadRing() noexcept {
        for (auto& tex : swUploadRing_) {
            tex.Reset();
        }
        swRingWidth_ = 0U;
        swRingHeight_ = 0U;
        swRingAvFmt_ = AV_PIX_FMT_NONE;
        swRingPixelFormat_ = core::PixelFormat::Unknown;
        swRingWriteIdx_ = 0U;
    }

    void releaseCudaInteropRingLocked() noexcept {
        for (auto& slot : interopRing_) {
            if (slot.cuResource != nullptr && cudaFn_ != nullptr &&
                cudaFn_->cuGraphicsUnregisterResource != nullptr) {
                (void)cudaFn_->cuGraphicsUnregisterResource(slot.cuResource);
            }
            slot.cuResource = nullptr;
            slot.texture.Reset();
        }
        interopWidth_ = 0U;
        interopHeight_ = 0U;
        interopSwFmt_ = AV_PIX_FMT_NONE;
        interopPixelFormat_ = core::PixelFormat::Unknown;
        interopPlaneCount_ = 0U;
        interopRingWriteIdx_ = 0U;
    }

    void releaseCudaInteropRing() noexcept {
        if (cudaFn_ != nullptr && cuContext_ != nullptr && cudaFn_->cuCtxPushCurrent != nullptr) {
            if (cudaFn_->cuCtxPushCurrent(cuContext_) == CUDA_SUCCESS) {
                releaseCudaInteropRingLocked();
                CUcontext popped = nullptr;
                (void)cudaFn_->cuCtxPopCurrent(&popped);
                return;
            }
        }
        releaseCudaInteropRingLocked();
    }

    struct CudaInteropSlot {
        ComPtr<ID3D11Texture2D> texture{};
        CUgraphicsResource cuResource{nullptr};
    };

    DecoderOptions options_{};
    DecoderBackend activeBackend_{DecoderBackend::Auto};
    core::NativeGpuDeviceHandle gpuDevice_{};
    ComPtr<ID3D11Device> d3d11Device_{};
    ComPtr<ID3D11DeviceContext> d3d11Context_{};
    ComPtr<ID3D12Device> d3d12Device_{};

    core::VideoCodec codec_{core::VideoCodec::Hevc};
    core::ColorSpaceInfo colorSpace_{};
    core::ColorSpaceInfo latchedColorSpace_{};
    DecoderCapabilities capabilities_{};

    AVBufferRef* hwDeviceCtx_{nullptr};
    AVCodecContext* codecCtx_{nullptr};
    AVPacket* avPacket_{nullptr};
    AVFrame* avFrame_{nullptr};
    AVPixelFormat expectedHwPixFmt_{AV_PIX_FMT_NONE};

    // Non-owning views into cleanup state owned by hwDeviceCtx_
    CudaFunctions* cudaFn_{nullptr};
    CUcontext cuContext_{nullptr};
    CUstream cuStream_{nullptr};

    std::array<CudaInteropSlot, kCudaInteropRingSize> interopRing_{};
    std::uint32_t interopWidth_{0};
    std::uint32_t interopHeight_{0};
    AVPixelFormat interopSwFmt_{AV_PIX_FMT_NONE};
    core::PixelFormat interopPixelFormat_{core::PixelFormat::Unknown};
    std::uint32_t interopPlaneCount_{0};
    std::size_t interopRingWriteIdx_{0};

    std::array<ComPtr<ID3D11Texture2D>, kCudaInteropRingSize> swUploadRing_{};
    std::uint32_t swRingWidth_{0};
    std::uint32_t swRingHeight_{0};
    AVPixelFormat swRingAvFmt_{AV_PIX_FMT_NONE};
    core::PixelFormat swRingPixelFormat_{core::PixelFormat::Unknown};
    std::size_t swRingWriteIdx_{0};
    std::vector<std::uint8_t> swPlaneScratch_{};

    std::vector<std::uint8_t> packetScratch_{};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoDecoder> createPlatformVideoDecoder(const DecoderOptions& options) {
    return std::make_unique<FfmpegHardwareVideoDecoder>(options);
}

std::unique_ptr<IVideoDecoder> createPlatformVideoDecoder(DecoderBackend preferredBackend) {
    DecoderOptions opts{};
    opts.preferredBackend = preferredBackend;
    return createPlatformVideoDecoder(opts);
}

core::Result<DecoderCapabilities> probeDecoderCapabilities(core::NativeGpuDeviceHandle gpuDevice) {
    if (!gpuDevice.valid()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "probeDecoderCapabilities requires a valid GPU device handle");
    }

    DecoderCapabilities caps{};
    if (gpuDevice.backend == core::GpuBackend::D3D11) {
        auto* d3d11Dev = static_cast<ID3D11Device*>(gpuDevice.device);
        probeD3D11VideoCaps(d3d11Dev, caps);
        caps.activeBackend = DecoderBackend::D3D11VA;

        ComPtr<IDXGIAdapter> adapter;
        if (getD3D11AdapterVendorId(d3d11Dev, adapter) == kVendorNvidia) {
            probeNvidiaCuvidCaps(adapter.Get(), caps);
        }
        return caps;
    }

    if (gpuDevice.backend == core::GpuBackend::D3D12) {
        caps.activeBackend = DecoderBackend::D3D12VA;
        caps.isHardwareAccelerated = true;
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports10Bit = true;
        caps.supportsAv1 = true;
        return caps;
    }

    return core::makeError(core::ErrorCode::Unsupported,
                           "probeDecoderCapabilities supports D3D11 and D3D12 on Windows");
}

} // namespace remoteplay::media
