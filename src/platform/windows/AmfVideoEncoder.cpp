#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <AMF/components/ColorSpace.h>
#include <AMF/components/Component.h>
#include <AMF/components/ComponentCaps.h>
#include <AMF/components/VideoEncoderAV1.h>
#include <AMF/components/VideoEncoderHEVC.h>
#include <AMF/components/VideoEncoderVCE.h>
#include <AMF/core/Buffer.h>
#include <AMF/core/Context.h>
#include <AMF/core/Factory.h>
#include <AMF/core/Surface.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::media {

namespace {

[[nodiscard]] const wchar_t* codecToAmfComponentId(core::VideoCodec codec) noexcept {
    switch (codec) {
    case core::VideoCodec::H264:
        return AMFVideoEncoderVCE_AVC;
    case core::VideoCodec::Hevc:
        return AMFVideoEncoder_HEVC;
    case core::VideoCodec::Av1:
        return AMFVideoEncoder_AV1;
    }
    return AMFVideoEncoder_HEVC;
}

[[nodiscard]] amf::AMF_SURFACE_FORMAT mapPixelFormatToAmf(core::PixelFormat fmt) noexcept {
    switch (fmt) {
    case core::PixelFormat::Nv12:
        return amf::AMF_SURFACE_NV12;
    case core::PixelFormat::P010:
        return amf::AMF_SURFACE_P010;
    case core::PixelFormat::Bgra8:
        return amf::AMF_SURFACE_BGRA;
    case core::PixelFormat::Rgb10A2:
        return amf::AMF_SURFACE_R10G10B10A2;
    case core::PixelFormat::Rgba16Float:
        return amf::AMF_SURFACE_RGBA_F16;
    default:
        return amf::AMF_SURFACE_UNKNOWN;
    }
}

[[nodiscard]] amf_int64 mapColorProfileToAmf(const core::ColorSpaceInfo& cs) noexcept {
    const bool full = (cs.range == core::ColorRange::Full);
    if (cs.primaries == core::ColorPrimaries::Bt2020 || cs.hdr.enabled) {
        return full ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_2020
                    : AMF_VIDEO_CONVERTER_COLOR_PROFILE_2020;
    }
    return full ? AMF_VIDEO_CONVERTER_COLOR_PROFILE_FULL_709
                : AMF_VIDEO_CONVERTER_COLOR_PROFILE_709;
}

[[nodiscard]] amf_int64 mapColorPrimariesToAmf(const core::ColorSpaceInfo& cs) noexcept {
    if (cs.primaries == core::ColorPrimaries::Bt2020 || cs.hdr.enabled) {
        return AMF_COLOR_PRIMARIES_BT2020;
    }
    if (cs.primaries == core::ColorPrimaries::DisplayP3) {
        return AMF_COLOR_PRIMARIES_SMPTE432;
    }
    return AMF_COLOR_PRIMARIES_BT709;
}

[[nodiscard]] amf_int64 mapTransferToAmf(const core::ColorSpaceInfo& cs) noexcept {
    if (cs.hdr.enabled || cs.transfer == core::TransferFunction::PqSt2084) {
        return AMF_COLOR_TRANSFER_CHARACTERISTIC_SMPTE2084;
    }
    if (cs.transfer == core::TransferFunction::Hlg) {
        return AMF_COLOR_TRANSFER_CHARACTERISTIC_ARIB_STD_B67;
    }
    if (cs.transfer == core::TransferFunction::Linear) {
        return AMF_COLOR_TRANSFER_CHARACTERISTIC_LINEAR;
    }
    return AMF_COLOR_TRANSFER_CHARACTERISTIC_BT709;
}

[[nodiscard]] AMFHDRMetadata buildAmfHdr10Metadata(const core::HdrMetadata& hdr) noexcept {
    AMFHDRMetadata meta{};
    // Standard ITU-R BT.2020 D65 mastering display primaries (normalized to 50000)
    meta.redPrimary[0] = 35400U;   // 0.708
    meta.redPrimary[1] = 14600U;   // 0.292
    meta.greenPrimary[0] = 8500U;  // 0.170
    meta.greenPrimary[1] = 39850U; // 0.797
    meta.bluePrimary[0] = 6550U;   // 0.131
    meta.bluePrimary[1] = 2300U;   // 0.046
    meta.whitePoint[0] = 15635U;   // 0.3127
    meta.whitePoint[1] = 16450U;   // 0.3290

    const float maxNits = (hdr.maxLuminanceNits > 0.0F) ? hdr.maxLuminanceNits : 1000.0F;
    const float minNits = (hdr.minLuminanceNits >= 0.0F) ? hdr.minLuminanceNits : 0.005F;
    meta.maxMasteringLuminance = static_cast<amf_uint32>(std::llround(maxNits * 10000.0));
    meta.minMasteringLuminance = static_cast<amf_uint32>(std::llround(minNits * 10000.0));
    meta.maxContentLightLevel = (hdr.maxContentLightLevel > 0U) ? hdr.maxContentLightLevel
                                                                : static_cast<amf_uint16>(maxNits);
    meta.maxFrameAverageLightLevel =
        (hdr.maxFrameAverageLightLevel > 0U) ? hdr.maxFrameAverageLightLevel : 400U;
    return meta;
}

class AmfVideoEncoder final : public IVideoEncoder {
public:
    AmfVideoEncoder() = default;
    ~AmfVideoEncoder() override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                            const core::VideoProfile& profile) override {
        shutdown();

        if (!gpuDevice.valid() || (gpuDevice.backend != core::GpuBackend::D3D11 &&
                                   gpuDevice.backend != core::GpuBackend::D3D12)) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "AmfVideoEncoder requires a valid D3D11 or D3D12 "
                                   "NativeGpuDeviceHandle");
        }
        if (profile.width == 0U || profile.height == 0U) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "VideoProfile width and height must be non-zero");
        }

        // AMD VCN hardware encoders are strictly 4:2:0 output; fail fast with a clear message if
        // 4:4:4 or bit-exact lossless was requested directly.
        if (profile.colorSpace.chroma == core::ChromaSubsampling::Yuv444) {
            return core::makeError(
                core::ErrorCode::Unsupported,
                "AMD AMF VCN hardware encoders do not support YUV 4:4:4 chroma (4:2:0 only)");
        }
        if (profile.bitrateKbps == 0U && profile.constQp == 0U) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "AMD AMF VCN hardware encoders do not support QP=0 bit-exact "
                                   "lossless mode");
        }

        amfDll_ = ::LoadLibraryW(L"amfrt64.dll");
        if (amfDll_ == nullptr) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "AMD AMF runtime (amfrt64.dll) not found on this system");
        }

        const auto amfInit =
            reinterpret_cast<AMFInit_Fn>(::GetProcAddress(amfDll_, AMF_INIT_FUNCTION_NAME));
        if (amfInit == nullptr) {
            shutdown();
            return core::makeError(core::ErrorCode::EncoderError,
                                   "amfrt64.dll missing AMFInit entry point");
        }

        if (amfInit(AMF_FULL_VERSION, &factory_) != AMF_OK || factory_ == nullptr) {
            shutdown();
            return core::makeError(core::ErrorCode::EncoderError, "AMFInit failed");
        }

        if (factory_->CreateContext(&context_) != AMF_OK || !context_) {
            shutdown();
            return core::makeError(core::ErrorCode::EncoderError,
                                   "AMFFactory::CreateContext failed");
        }

        gpuDevice_ = gpuDevice;
        if (gpuDevice.backend == core::GpuBackend::D3D11) {
            if (context_->InitDX11(gpuDevice.device, amf::AMF_DX11_1) != AMF_OK &&
                context_->InitDX11(gpuDevice.device, amf::AMF_DX11_0) != AMF_OK) {
                shutdown();
                return core::makeError(core::ErrorCode::EncoderError,
                                       "AMFContext::InitDX11 failed on provided ID3D11Device");
            }
        } else {
            context2_ = amf::AMFContext2Ptr(context_);
            if (!context2_ || context2_->InitDX12(gpuDevice.device, amf::AMF_DX12) != AMF_OK) {
                shutdown();
                return core::makeError(core::ErrorCode::EncoderError,
                                       "AMFContext2::InitDX12 failed on provided ID3D12Device");
            }
        }

        probeCapabilitiesOnContext();
        if (auto capSt = validateProfile(profile); !capSt.has_value()) {
            shutdown();
            return capSt;
        }

        profile_ = profile;
        activeInputFormat_ = defaultSurfaceFormatForProfile(profile_);
        if (auto encSt = createAndInitEncoderComponent(activeInputFormat_); !encSt.has_value()) {
            shutdown();
            return encSt;
        }

        rebuildHdrSeiCache();
        encodedFrameCounter_ = 0U;
        forceIdrPending_.store(true, std::memory_order_release);
        initialized_ = true;

        RP_LOG_INFO(
            core::LogCategory::Encode,
            "Initialized AMD AMF ({}, {}x{} @ {:.1f} Hz, codec={}, {}b, hdr={}, kbps={}, "
            "qp={})",
            gpuDevice_.backend == core::GpuBackend::D3D12 ? "D3D12" : "D3D11", profile_.width,
            profile_.height, profile_.refreshRateHz(), static_cast<unsigned>(profile_.codec),
            static_cast<unsigned>(profile_.colorSpace.bitDepth), profile_.colorSpace.hdr.enabled,
            profile_.bitrateKbps, static_cast<unsigned>(profile_.constQp));
        return {};
    }

    EncoderCapabilities capabilities() const noexcept override {
        return capabilities_;
    }

    core::Status encode(const core::GpuVideoFrame& frame, const EncodeHints& hints,
                        EncodedPacketCallback onEncodedPacket) override {
        if (!initialized_ || !encoder_ || !context_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "AmfVideoEncoder is not initialized");
        }
        if (!frame.surface.valid() || frame.surface.backend != gpuDevice_.backend) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "GpuVideoFrame surface invalid or GPU backend mismatch");
        }

        const amf::AMF_SURFACE_FORMAT frameFmt = mapPixelFormatToAmf(frame.surface.pixelFormat);
        if (frameFmt == amf::AMF_SURFACE_UNKNOWN) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported PixelFormat for AMD AMF zero-copy input");
        }

        // If caller switched between NV12/P010 and BGRA8/RGB10A2 surfaces, re-init encoder format
        if (frameFmt != activeInputFormat_) {
            surfaceCache_.clear();
            if (auto reSt = createAndInitEncoderComponent(frameFmt); !reSt.has_value()) {
                return reSt;
            }
            activeInputFormat_ = frameFmt;
        }

        amf::AMFSurfacePtr amfSurface = acquireOrWrapSurface(frame.surface);
        if (!amfSurface) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "AMF zero-copy CreateSurfaceFromDXNative failed");
        }

        // Attach capture timestamp (100 ns AMF ticks)
        amfSurface->SetPts(static_cast<amf_pts>(frame.captureTimestampUs) * 10LL);

        const bool forceIdr = hints.forceIdr || hints.invalidateFrameIndex.has_value() ||
                              forceIdrPending_.exchange(false, std::memory_order_acq_rel) ||
                              (encodedFrameCounter_ == 0U);
        applyPerFramePictureFlags(amfSurface, forceIdr);

        // Submit input (retry briefly on AMF_INPUT_FULL)
        AMF_RESULT submitRes = AMF_OK;
        for (int attempt = 0; attempt < 100; ++attempt) {
            submitRes = encoder_->SubmitInput(amfSurface);
            if (submitRes != AMF_INPUT_FULL) {
                break;
            }
            std::this_thread::yield();
        }
        if (submitRes != AMF_OK) {
            return core::makeError(
                core::ErrorCode::EncoderError,
                "AMF SubmitInput failed (res=" + std::to_string(static_cast<int>(submitRes)) + ")");
        }

        // Drain encoded output synchronously (0-frame reorder delay in ULTRA_LOW_LATENCY mode)
        amf::AMFDataPtr outData;
        AMF_RESULT queryRes = AMF_REPEAT;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (queryRes == AMF_REPEAT) {
            queryRes = encoder_->QueryOutput(&outData);
            if (queryRes == AMF_OK && outData) {
                break;
            }
            if (queryRes != AMF_REPEAT) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return core::makeError(core::ErrorCode::Timeout,
                                       "Timed out waiting for AMF QueryOutput");
            }
            std::this_thread::yield();
        }
        if (queryRes != AMF_OK || !outData) {
            return core::makeError(
                core::ErrorCode::EncoderError,
                "AMF QueryOutput failed (res=" + std::to_string(static_cast<int>(queryRes)) + ")");
        }

        amf::AMFBufferPtr buffer(outData);
        if (!buffer || buffer->GetNative() == nullptr || buffer->GetSize() == 0U) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "AMF returned empty bitstream buffer");
        }

        const std::int64_t encodeDoneUs = core::nowUs();
        std::span<const std::byte> payload(static_cast<const std::byte*>(buffer->GetNative()),
                                           static_cast<std::size_t>(buffer->GetSize()));

        bool isIdr = detectOutputIsKeyFrame(outData, payload);

        // Guarantee HDR10 SEI Payload Types 137 & 144 are embedded in every HEVC HDR10 IDR
        if (profile_.codec == core::VideoCodec::Hevc && profile_.colorSpace.hdr.enabled && isIdr &&
            !cachedHevcHdr10Sei_.empty()) {
            const auto parsed = parseBitstreamColorMetadata(core::VideoCodec::Hevc, payload);
            if (!parsed.hasMasteringDisplay || !parsed.hasContentLightLevel) {
                if (injectMetadataBeforeIdrSlice(core::VideoCodec::Hevc, payload,
                                                 cachedHevcHdr10Sei_, seiScratchBuffer_)
                        .has_value()) {
                    payload = seiScratchBuffer_;
                }
            }
        }

        ++encodedFrameCounter_;

        core::EncodedVideoPacket pkt{};
        pkt.payload = payload;
        pkt.codec = profile_.codec;
        pkt.colorSpace = profile_.colorSpace;
        pkt.frameIndex = (frame.frameIndex > 0U) ? frame.frameIndex : encodedFrameCounter_;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = encodeDoneUs;
        pkt.isIdr = isIdr;

        if (onEncodedPacket) {
            onEncodedPacket(pkt);
        }
        return {};
    }

    core::Status reconfigure(const core::VideoProfile& newProfile) override {
        if (!initialized_ || !encoder_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "AmfVideoEncoder is not initialized");
        }
        if (auto capSt = validateProfile(newProfile); !capSt.has_value()) {
            return capSt;
        }

        const bool sameCoreShape =
            (newProfile.codec == profile_.codec) && (newProfile.width == profile_.width) &&
            (newProfile.height == profile_.height) &&
            (newProfile.colorSpace.bitDepth == profile_.colorSpace.bitDepth) &&
            (newProfile.colorSpace.hdr.enabled == profile_.colorSpace.hdr.enabled) &&
            ((newProfile.bitrateKbps == 0U) == (profile_.bitrateKbps == 0U));

        profile_ = newProfile;
        rebuildHdrSeiCache();

        if (sameCoreShape) {
            applyDynamicRateControl();
            forceIdrPending_.store(true, std::memory_order_release);
            return {};
        }

        activeInputFormat_ = defaultSurfaceFormatForProfile(profile_);
        if (auto st = createAndInitEncoderComponent(activeInputFormat_); !st.has_value()) {
            return st;
        }
        forceIdrPending_.store(true, std::memory_order_release);
        return {};
    }

    void requestIdr() noexcept override {
        forceIdrPending_.store(true, std::memory_order_release);
    }

    void invalidateReferenceFrame(std::uint64_t) noexcept override {
        // AMD VCN uses instant IDR fallback when reference invalidation is requested.
        forceIdrPending_.store(true, std::memory_order_release);
    }

    void shutdown() noexcept override {
        surfaceCache_.clear();
        if (encoder_) {
            (void)encoder_->Drain();
            (void)encoder_->Terminate();
            encoder_ = nullptr;
        }
        hdrMetaBuffer_ = nullptr;
        context2_ = nullptr;
        if (context_) {
            (void)context_->Terminate();
            context_ = nullptr;
        }
        factory_ = nullptr;
        if (amfDll_ != nullptr) {
            ::FreeLibrary(amfDll_);
            amfDll_ = nullptr;
        }
        cachedHevcHdr10Sei_.clear();
        seiScratchBuffer_.clear();
        encodedFrameCounter_ = 0U;
        initialized_ = false;
    }

private:
    void probeCapabilitiesOnContext() noexcept {
        capabilities_ = {};
        auto probeOne = [&](const wchar_t* compId, CodecCapabilities& out) noexcept {
            amf::AMFComponentPtr comp;
            if (factory_->CreateComponent(context_, compId, &comp) != AMF_OK || !comp) {
                return;
            }
            amf::AMFCapsPtr caps;
            if (comp->GetCaps(&caps) == AMF_OK && caps) {
                const auto accel = caps->GetAccelerationType();
                if (accel == amf::AMF_ACCEL_HARDWARE || accel == amf::AMF_ACCEL_GPU) {
                    out.supported = true;
                    out.supports444 = false;
                    out.supportsBitExactLossless = false;
                    out.supportsReferenceInvalidation = false;
                    out.supportsIntraRefresh = true;
                    out.maxWidth = 4096U;
                    out.maxHeight = 2160U;
                    out.maxFps = 120U;

                    amf::AMFIOCapsPtr inCaps;
                    if (caps->GetInputCaps(&inCaps) == AMF_OK && inCaps) {
                        amf_int32 minW = 0;
                        amf_int32 maxW = 0;
                        amf_int32 minH = 0;
                        amf_int32 maxH = 0;
                        inCaps->GetWidthRange(&minW, &maxW);
                        inCaps->GetHeightRange(&minH, &maxH);
                        if (maxW > 0) {
                            out.maxWidth = static_cast<std::uint32_t>(maxW);
                        }
                        if (maxH > 0) {
                            out.maxHeight = static_cast<std::uint32_t>(maxH);
                        }
                        const amf_int32 cnt = inCaps->GetNumOfFormats();
                        for (amf_int32 i = 0; i < cnt; ++i) {
                            amf::AMF_SURFACE_FORMAT f = amf::AMF_SURFACE_UNKNOWN;
                            amf_bool native = false;
                            if (inCaps->GetFormatAt(i, &f, &native) == AMF_OK) {
                                if (f == amf::AMF_SURFACE_P010 ||
                                    f == amf::AMF_SURFACE_R10G10B10A2) {
                                    out.supports10Bit = true;
                                }
                                if (f == amf::AMF_SURFACE_BGRA || f == amf::AMF_SURFACE_RGBA ||
                                    f == amf::AMF_SURFACE_R10G10B10A2) {
                                    out.supportsDirectBgraInput = true;
                                }
                            }
                        }
                    }
                    if (std::wcscmp(compId, AMFVideoEncoderVCE_AVC) == 0) {
                        out.supports10Bit = false;
                    }
                }
            }
            (void)comp->Terminate();
        };

        probeOne(AMFVideoEncoderVCE_AVC, capabilities_.h264);
        probeOne(AMFVideoEncoder_HEVC, capabilities_.hevc);
        probeOne(AMFVideoEncoder_AV1, capabilities_.av1);
        capabilities_.syncAggregatesFromCodecs();
    }

    [[nodiscard]] core::Status validateProfile(const core::VideoProfile& p) const {
        if (p.colorSpace.chroma == core::ChromaSubsampling::Yuv444) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "AMD AMF VCN hardware encoders support 4:2:0 only (no 4:4:4)");
        }
        if (p.bitrateKbps == 0U && p.constQp == 0U) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "AMD AMF VCN hardware encoders do not support QP=0 lossless");
        }
        const auto& cc = capabilities_.forCodec(p.codec);
        if (!cc.supported) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Requested codec is not supported by this AMD GPU's VCN engine");
        }
        if (p.colorSpace.bitDepth >= 10U && !cc.supports10Bit) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "10-bit encode is not supported for the selected AMD AMF codec");
        }
        if (p.width > cc.maxWidth || p.height > cc.maxHeight) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Requested resolution exceeds AMD AMF hardware max dimensions");
        }
        return {};
    }

    [[nodiscard]] static amf::AMF_SURFACE_FORMAT
    defaultSurfaceFormatForProfile(const core::VideoProfile& p) noexcept {
        return (p.colorSpace.bitDepth >= 10U) ? amf::AMF_SURFACE_P010 : amf::AMF_SURFACE_NV12;
    }

    void rebuildHdrSeiCache() {
        cachedHevcHdr10Sei_.clear();
        if (profile_.codec == core::VideoCodec::Hevc && profile_.colorSpace.hdr.enabled) {
            cachedHevcHdr10Sei_ = buildHevcHdr10SeiNalUnits(profile_.colorSpace.hdr);
            seiScratchBuffer_.reserve(512U * 1024U);
        }
    }

    void prepareHdrMetaBuffer() {
        hdrMetaBuffer_ = nullptr;
        if (!profile_.colorSpace.hdr.enabled || !context_) {
            return;
        }
        AMFHDRMetadata meta = buildAmfHdr10Metadata(profile_.colorSpace.hdr);
        if (context_->AllocBuffer(amf::AMF_MEMORY_HOST, sizeof(meta), &hdrMetaBuffer_) == AMF_OK &&
            hdrMetaBuffer_ && hdrMetaBuffer_->GetNative() != nullptr) {
            std::memcpy(hdrMetaBuffer_->GetNative(), &meta, sizeof(meta));
        }
    }

    core::Status createAndInitEncoderComponent(amf::AMF_SURFACE_FORMAT initFmt) {
        surfaceCache_.clear();
        if (encoder_) {
            (void)encoder_->Drain();
            (void)encoder_->Terminate();
            encoder_ = nullptr;
        }

        const wchar_t* compId = codecToAmfComponentId(profile_.codec);
        if (factory_->CreateComponent(context_, compId, &encoder_) != AMF_OK || !encoder_) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "AMFFactory::CreateComponent failed for requested codec");
        }

        prepareHdrMetaBuffer();

        const AMFSize frameSize = AMFConstructSize(static_cast<amf_int32>(profile_.width),
                                                   static_cast<amf_int32>(profile_.height));
        const AMFRate frameRate =
            AMFConstructRate(std::max<amf_uint32>(1U, profile_.refreshRateNumerator),
                             std::max<amf_uint32>(1U, profile_.refreshRateDenominator));
        const double fps = std::max(1.0, profile_.refreshRateHz());
        const bool isCqp = (profile_.bitrateKbps == 0U);
        const amf_int64 targetBps =
            std::max<amf_int64>(1'000'000LL, static_cast<amf_int64>(profile_.bitrateKbps) * 1000LL);
        const amf_int64 peakBps = static_cast<amf_int64>(static_cast<double>(targetBps) * 1.25);
        const amf_int64 vbvBits = std::max<amf_int64>(
            256'000LL, static_cast<amf_int64>((static_cast<double>(targetBps) / fps) * 2.0));
        const bool fullRange = (profile_.colorSpace.range == core::ColorRange::Full);
        const amf_int64 colorProf = mapColorProfileToAmf(profile_.colorSpace);
        const amf_int64 primaries = mapColorPrimariesToAmf(profile_.colorSpace);
        const amf_int64 transfer = mapTransferToAmf(profile_.colorSpace);

        if (profile_.codec == core::VideoCodec::H264) {
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_USAGE,
                                        AMF_VIDEO_ENCODER_USAGE_ULTRA_LOW_LATENCY);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_QUALITY_PRESET,
                                        AMF_VIDEO_ENCODER_QUALITY_PRESET_SPEED);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_FRAMESIZE, frameSize);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, frameRate);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_B_PIC_PATTERN, static_cast<amf_int64>(0));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_LOWLATENCY_MODE, true);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_QUERY_TIMEOUT,
                                        static_cast<amf_int64>(100));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_IDR_PERIOD, static_cast<amf_int64>(0));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_ENABLE_VBAQ, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HIGH_MOTION_QUALITY_BOOST_ENABLE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_FILLER_DATA_ENABLE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEADER_INSERTION_SPACING,
                                        static_cast<amf_int64>(0));
            if (profile_.intraRefreshEnabled) {
                const amf_int64 mbsPerFrame = static_cast<amf_int64>(
                    ((profile_.width + 15U) / 16U) * ((profile_.height + 15U) / 16U));
                const amf_int64 mbsPerSlot = std::max<amf_int64>(1LL, (mbsPerFrame + 5LL) / 6LL);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_INTRA_REFRESH_NUM_MBS_PER_SLOT,
                                            mbsPerSlot);
            }
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_INPUT_FULL_RANGE_COLOR, fullRange);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_FULL_RANGE_COLOR, fullRange);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PROFILE, colorProf);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_COLOR_PRIMARIES, primaries);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_OUTPUT_TRANSFER_CHARACTERISTIC, transfer);

            if (isCqp) {
                const amf_int64 qp = std::clamp<amf_int64>(profile_.constQp, 12, 32);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                                            AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CONSTANT_QP);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_QP_I, qp);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_QP_P, qp);
            } else {
                (void)encoder_->SetProperty(
                    AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD,
                    AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, targetBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, peakBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_VBV_BUFFER_SIZE, vbvBits);
            }
        } else if (profile_.codec == core::VideoCodec::Hevc) {
            const bool is10Bit = (profile_.colorSpace.bitDepth >= 10U);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_USAGE,
                                        AMF_VIDEO_ENCODER_HEVC_USAGE_ULTRA_LOW_LATENCY);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET,
                                        AMF_VIDEO_ENCODER_HEVC_QUALITY_PRESET_SPEED);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMESIZE, frameSize);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, frameRate);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_LOWLATENCY_MODE, true);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT,
                                        static_cast<amf_int64>(100));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_GOP_SIZE, static_cast<amf_int64>(0));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_NUM_REFRAMES,
                                        static_cast<amf_int64>(1));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PRE_ANALYSIS_ENABLE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PREENCODE_ENABLE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_ENABLE_VBAQ, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_HIGH_MOTION_QUALITY_BOOST_ENABLE,
                                        false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FILLER_DATA_ENABLE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_COLOR_BIT_DEPTH,
                                        is10Bit ? AMF_COLOR_BIT_DEPTH_10 : AMF_COLOR_BIT_DEPTH_8);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PROFILE,
                                        is10Bit ? AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN_10
                                                : AMF_VIDEO_ENCODER_HEVC_PROFILE_MAIN);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_TIER,
                                        AMF_VIDEO_ENCODER_HEVC_TIER_HIGH);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE,
                                        AMF_VIDEO_ENCODER_HEVC_HEADER_INSERTION_MODE_IDR_ALIGNED);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_NUM_GOPS_PER_IDR,
                                        static_cast<amf_int64>(1));
            if (profile_.intraRefreshEnabled) {
                const amf_int64 ctbsPerFrame = static_cast<amf_int64>(
                    ((profile_.width + 63U) / 64U) * ((profile_.height + 63U) / 64U));
                const amf_int64 ctbsPerSlot = std::max<amf_int64>(1LL, (ctbsPerFrame + 5LL) / 6LL);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INTRA_REFRESH_NUM_CTBS_PER_SLOT,
                                            ctbsPerSlot);
            }
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_FULL_RANGE_COLOR, fullRange);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_FULL_RANGE_COLOR, fullRange);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PROFILE, colorProf);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_COLOR_PRIMARIES, primaries);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_TRANSFER_CHARACTERISTIC,
                                        transfer);
            if (hdrMetaBuffer_) {
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_INPUT_HDR_METADATA,
                                            hdrMetaBuffer_);
            }

            if (isCqp) {
                const amf_int64 qp = std::clamp<amf_int64>(profile_.constQp, 12, 32);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                                            AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_CONSTANT_QP);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_QP_I, qp);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_QP_P, qp);
            } else {
                (void)encoder_->SetProperty(
                    AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD,
                    AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, targetBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, peakBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_VBV_BUFFER_SIZE, vbvBits);
            }
        } else {
            // AV1 (RDNA 3 / RX 7000 / Radeon 860M+)
            const bool is10Bit = (profile_.colorSpace.bitDepth >= 10U);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_USAGE,
                                        AMF_VIDEO_ENCODER_AV1_USAGE_ULTRA_LOW_LATENCY);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET,
                                        AMF_VIDEO_ENCODER_AV1_QUALITY_PRESET_SPEED);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_ENCODING_LATENCY_MODE,
                                        AMF_VIDEO_ENCODER_AV1_ENCODING_LATENCY_MODE_REAL_TIME);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT,
                                        static_cast<amf_int64>(100));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_GOP_SIZE, static_cast<amf_int64>(0));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_MAX_NUM_REFRAMES,
                                        static_cast<amf_int64>(1));
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_PRE_ANALYSIS_ENABLE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_PREENCODE, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_HIGH_MOTION_QUALITY_BOOST, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_FILLER_DATA, false);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMESIZE, frameSize);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMERATE, frameRate);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_COLOR_BIT_DEPTH,
                                        is10Bit ? AMF_COLOR_BIT_DEPTH_10 : AMF_COLOR_BIT_DEPTH_8);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE,
                                        AMF_VIDEO_ENCODER_AV1_ALIGNMENT_MODE_NO_RESTRICTIONS);
            (void)encoder_->SetProperty(
                AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE,
                AMF_VIDEO_ENCODER_AV1_HEADER_INSERTION_MODE_KEY_FRAME_ALIGNED);
            if (profile_.intraRefreshEnabled) {
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_INTRA_REFRESH_MODE,
                                            AMF_VIDEO_ENCODER_AV1_INTRA_REFRESH_MODE__CONTINUOUS);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_INTRAREFRESH_STRIPES,
                                            static_cast<amf_int64>(6));
            }
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_FULL_RANGE_COLOR, fullRange);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PROFILE, colorProf);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_COLOR_PRIMARIES, primaries);
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_TRANSFER_CHARACTERISTIC,
                                        transfer);
            if (hdrMetaBuffer_) {
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_INPUT_HDR_METADATA,
                                            hdrMetaBuffer_);
            }

            if (isCqp) {
                const amf_int64 qIdx =
                    std::clamp<amf_int64>(static_cast<amf_int64>(profile_.constQp) * 4LL, 20, 140);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD,
                                            AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_CONSTANT_QP);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_Q_INDEX_INTRA, qIdx);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_Q_INDEX_INTER, qIdx);
            } else {
                (void)encoder_->SetProperty(
                    AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD,
                    AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, targetBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE, peakBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_VBV_BUFFER_SIZE, vbvBits);
            }
        }

        const AMF_RESULT initRes = encoder_->Init(initFmt, static_cast<amf_int32>(profile_.width),
                                                  static_cast<amf_int32>(profile_.height));
        if (initRes != AMF_OK) {
            (void)encoder_->Terminate();
            encoder_ = nullptr;
            return core::makeError(core::ErrorCode::EncoderError,
                                   "AMFComponent::Init failed (res=" +
                                       std::to_string(static_cast<int>(initRes)) + ")");
        }
        return {};
    }

    void applyDynamicRateControl() noexcept {
        if (!encoder_) {
            return;
        }
        const AMFRate frameRate =
            AMFConstructRate(std::max<amf_uint32>(1U, profile_.refreshRateNumerator),
                             std::max<amf_uint32>(1U, profile_.refreshRateDenominator));
        const amf_int64 targetBps =
            std::max<amf_int64>(1'000'000LL, static_cast<amf_int64>(profile_.bitrateKbps) * 1000LL);
        const amf_int64 peakBps = static_cast<amf_int64>(static_cast<double>(targetBps) * 1.25);

        if (profile_.codec == core::VideoCodec::H264) {
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_FRAMERATE, frameRate);
            if (profile_.bitrateKbps > 0U) {
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_TARGET_BITRATE, targetBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_PEAK_BITRATE, peakBps);
            }
        } else if (profile_.codec == core::VideoCodec::Hevc) {
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_FRAMERATE, frameRate);
            if (profile_.bitrateKbps > 0U) {
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_TARGET_BITRATE, targetBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE, peakBps);
            }
        } else {
            (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_FRAMERATE, frameRate);
            if (profile_.bitrateKbps > 0U) {
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_TARGET_BITRATE, targetBps);
                (void)encoder_->SetProperty(AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE, peakBps);
            }
        }
    }

    struct CachedSurface {
        void* nativeTexture{nullptr};
        std::uint32_t width{0};
        std::uint32_t height{0};
        core::PixelFormat pixelFormat{core::PixelFormat::Unknown};
        amf::AMFSurfacePtr surface{};
    };

    static constexpr std::size_t kMaxCachedSurfaces = 8U;

    [[nodiscard]] amf::AMFSurfacePtr
    acquireOrWrapSurface(const core::NativeGpuTextureHandle& handle) noexcept {
        for (auto& entry : surfaceCache_) {
            if (entry.nativeTexture == handle.texture && entry.width == handle.width &&
                entry.height == handle.height && entry.pixelFormat == handle.pixelFormat &&
                entry.surface) {
                return entry.surface;
            }
        }

        amf::AMFSurfacePtr wrapped;
        AMF_RESULT wrapRes = AMF_FAIL;
        if (gpuDevice_.backend == core::GpuBackend::D3D11) {
            wrapRes = context_->CreateSurfaceFromDX11Native(handle.texture, &wrapped, nullptr);
        } else if (context2_) {
            wrapRes = context2_->CreateSurfaceFromDX12Native(handle.texture, &wrapped, nullptr);
        }
        if (wrapRes != AMF_OK || !wrapped) {
            return {};
        }

        if (surfaceCache_.size() >= kMaxCachedSurfaces) {
            surfaceCache_.erase(surfaceCache_.begin());
        }
        surfaceCache_.push_back(CachedSurface{
            .nativeTexture = handle.texture,
            .width = handle.width,
            .height = handle.height,
            .pixelFormat = handle.pixelFormat,
            .surface = wrapped,
        });
        return wrapped;
    }

    void applyPerFramePictureFlags(amf::AMFSurfacePtr& surface, bool forceIdr) const noexcept {
        if (profile_.codec == core::VideoCodec::H264) {
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_FORCE_PICTURE_TYPE,
                                       forceIdr ? AMF_VIDEO_ENCODER_PICTURE_TYPE_IDR
                                                : AMF_VIDEO_ENCODER_PICTURE_TYPE_NONE);
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_SPS, forceIdr);
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_INSERT_PPS, forceIdr);
        } else if (profile_.codec == core::VideoCodec::Hevc) {
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_PICTURE_TYPE,
                                       forceIdr ? AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_IDR
                                                : AMF_VIDEO_ENCODER_HEVC_PICTURE_TYPE_NONE);
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_HEVC_INSERT_HEADER, forceIdr);
        } else {
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE,
                                       forceIdr ? AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_KEY
                                                : AMF_VIDEO_ENCODER_AV1_FORCE_FRAME_TYPE_NONE);
            (void)surface->SetProperty(AMF_VIDEO_ENCODER_AV1_FORCE_INSERT_SEQUENCE_HEADER,
                                       forceIdr);
        }
    }

    [[nodiscard]] bool detectOutputIsKeyFrame(const amf::AMFDataPtr& outData,
                                              std::span<const std::byte> payload) const noexcept {
        amf_int64 dataType = -1;
        if (profile_.codec == core::VideoCodec::H264) {
            if (outData->GetProperty(AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE, &dataType) == AMF_OK) {
                return dataType == AMF_VIDEO_ENCODER_OUTPUT_DATA_TYPE_IDR;
            }
            return inspectAnnexBNals(core::VideoCodec::H264, payload).hasIdr;
        }
        if (profile_.codec == core::VideoCodec::Hevc) {
            if (outData->GetProperty(AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE, &dataType) ==
                AMF_OK) {
                return dataType == AMF_VIDEO_ENCODER_HEVC_OUTPUT_DATA_TYPE_IDR;
            }
            return inspectAnnexBNals(core::VideoCodec::Hevc, payload).hasIdr;
        }
        if (outData->GetProperty(AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE, &dataType) == AMF_OK) {
            return dataType == AMF_VIDEO_ENCODER_AV1_OUTPUT_FRAME_TYPE_KEY;
        }
        return encodedFrameCounter_ == 0U;
    }

    HMODULE amfDll_{nullptr};
    amf::AMFFactory* factory_{nullptr};
    amf::AMFContextPtr context_{};
    amf::AMFContext2Ptr context2_{};
    amf::AMFComponentPtr encoder_{};
    amf::AMFBufferPtr hdrMetaBuffer_{};
    std::vector<CachedSurface> surfaceCache_{};

    core::NativeGpuDeviceHandle gpuDevice_{};
    core::VideoProfile profile_{};
    EncoderCapabilities capabilities_{};
    amf::AMF_SURFACE_FORMAT activeInputFormat_{amf::AMF_SURFACE_NV12};

    std::vector<std::byte> cachedHevcHdr10Sei_{};
    std::vector<std::byte> seiScratchBuffer_{};
    std::uint64_t encodedFrameCounter_{0U};
    std::atomic<bool> forceIdrPending_{false};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoEncoder> createAmfVideoEncoder() {
    return std::make_unique<AmfVideoEncoder>();
}

} // namespace remoteplay::media
