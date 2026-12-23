#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/BitstreamMetadata.hpp"
#include "remoteplay/media/QsvConfigBuilder.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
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
#include <vpl/mfx.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kVendorIntel = 0x8086U;
constexpr std::size_t kExternalSurfaceCacheSize = 16U;
constexpr std::size_t kInitialBitstreamBytes = 4U * 1024U * 1024U;
constexpr mfxU32 kSyncTimeoutMs = 500U;

[[nodiscard]] DXGI_FORMAT mapQsvFourccToDxgi(mfxU32 fourcc) noexcept {
    switch (fourcc) {
    case MFX_FOURCC_NV12:
        return DXGI_FORMAT_NV12;
    case MFX_FOURCC_P010:
        return DXGI_FORMAT_P010;
    case MFX_FOURCC_AYUV:
        return DXGI_FORMAT_AYUV;
    case MFX_FOURCC_Y410:
        return DXGI_FORMAT_Y410;
    case MFX_FOURCC_RGB4:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case MFX_FOURCC_A2RGB10:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

/// Zero-system-RAM D3D11 frame allocator for Intel oneVPL (`MFX_IOPATTERN_IN_VIDEO_MEMORY`).
/// - Internal surfaces requested by oneVPL (`MFX_MEMTYPE_INTERNAL_FRAME`) are allocated strictly in
///   GPU VRAM (`D3D11_USAGE_DEFAULT`, `CPUAccessFlags = 0`).
/// - Caller-owned external capture/CSC textures are wrapped directly via `mfxHDLPair` with zero
///   staging copies.
/// - `Lock()` and `Unlock()` unconditionally return `MFX_ERR_UNSUPPORTED` on VRAM surfaces so no
///   accidental CPU readback can ever occur on the encode hot path.
class D3D11ZeroCopyFrameAllocator {
public:
    struct Slot {
        ID3D11Texture2D* texture{nullptr};
        UINT subresourceIndex{0U};
        bool ownsTexture{false};
        bool inUse{false};
        ComPtr<ID3D11Texture2D> ownedRef{};
    };

    void attachDevice(ID3D11Device* device) noexcept {
        device_ = device;
    }

    void reset() noexcept {
        internalSlots_.clear();
        for (auto& s : externalSlots_) {
            s = Slot{};
        }
        externalNextEvict_ = 0U;
        device_ = nullptr;
    }

    [[nodiscard]] mfxFrameAllocator makeVtable() noexcept {
        mfxFrameAllocator alloc{};
        alloc.pthis = this;
        alloc.Alloc = &D3D11ZeroCopyFrameAllocator::allocThunk;
        alloc.Lock = &D3D11ZeroCopyFrameAllocator::lockThunk;
        alloc.Unlock = &D3D11ZeroCopyFrameAllocator::unlockThunk;
        alloc.GetHDL = &D3D11ZeroCopyFrameAllocator::getHdlThunk;
        alloc.Free = &D3D11ZeroCopyFrameAllocator::freeThunk;
        return alloc;
    }

    /// Returns a stable `mfxMemId` referencing a caller-owned `ID3D11Texture2D` without copying
    /// or taking ownership (zero steady-state heap allocations).
    [[nodiscard]] mfxMemId registerExternalTexture(ID3D11Texture2D* tex,
                                                   UINT subresourceIndex) noexcept {
        for (auto& slot : externalSlots_) {
            if (slot.inUse && slot.texture == tex && slot.subresourceIndex == subresourceIndex) {
                return &slot;
            }
        }
        for (auto& slot : externalSlots_) {
            if (!slot.inUse) {
                slot.texture = tex;
                slot.subresourceIndex = subresourceIndex;
                slot.ownsTexture = false;
                slot.inUse = true;
                return &slot;
            }
        }
        auto& victim = externalSlots_[externalNextEvict_ % externalSlots_.size()];
        externalNextEvict_ = (externalNextEvict_ + 1U) % externalSlots_.size();
        victim.texture = tex;
        victim.subresourceIndex = subresourceIndex;
        victim.ownsTexture = false;
        victim.inUse = true;
        return &victim;
    }

    [[nodiscard]] std::uint64_t cpuLockAttempts() const noexcept {
        return cpuLockAttempts_.load(std::memory_order_relaxed);
    }

private:
    static mfxStatus MFX_CDECL allocThunk(mfxHDL pthis, mfxFrameAllocRequest* request,
                                          mfxFrameAllocResponse* response) {
        return static_cast<D3D11ZeroCopyFrameAllocator*>(pthis)->allocFrames(request, response);
    }

    static mfxStatus MFX_CDECL lockThunk(mfxHDL pthis, mfxMemId, mfxFrameData*) {
        static_cast<D3D11ZeroCopyFrameAllocator*>(pthis)->cpuLockAttempts_.fetch_add(
            1U, std::memory_order_relaxed);
        return MFX_ERR_UNSUPPORTED;
    }

    static mfxStatus MFX_CDECL unlockThunk(mfxHDL, mfxMemId, mfxFrameData*) {
        return MFX_ERR_UNSUPPORTED;
    }

    static mfxStatus MFX_CDECL getHdlThunk(mfxHDL, mfxMemId mid, mfxHDL* handle) {
        if (mid == nullptr || handle == nullptr) {
            return MFX_ERR_NULL_PTR;
        }
        const auto* slot = static_cast<const Slot*>(mid);
        if (slot->texture == nullptr) {
            return MFX_ERR_INVALID_HANDLE;
        }
        auto* pair = static_cast<mfxHDLPair*>(*handle);
        if (pair == nullptr) {
            return MFX_ERR_NULL_PTR;
        }
        pair->first = slot->texture;
        pair->second =
            reinterpret_cast<mfxHDL>(static_cast<std::uintptr_t>(slot->subresourceIndex));
        return MFX_ERR_NONE;
    }

    static mfxStatus MFX_CDECL freeThunk(mfxHDL pthis, mfxFrameAllocResponse* response) {
        return static_cast<D3D11ZeroCopyFrameAllocator*>(pthis)->freeFrames(response);
    }

    mfxStatus allocFrames(mfxFrameAllocRequest* req, mfxFrameAllocResponse* resp) {
        if (device_ == nullptr || req == nullptr || resp == nullptr) {
            return MFX_ERR_NULL_PTR;
        }
        if ((req->Type & MFX_MEMTYPE_VIDEO_MEMORY_DECODER_TARGET) == 0 &&
            (req->Type & MFX_MEMTYPE_VIDEO_MEMORY_PROCESSOR_TARGET) == 0) {
            return MFX_ERR_UNSUPPORTED;
        }

        const DXGI_FORMAT dxgiFmt = mapQsvFourccToDxgi(req->Info.FourCC);
        if (dxgiFmt == DXGI_FORMAT_UNKNOWN) {
            return MFX_ERR_UNSUPPORTED;
        }

        const mfxU16 count = std::max<mfxU16>(1U, req->NumFrameSuggested);
        auto batch = std::make_unique<InternalBatch>();
        batch->slots.resize(count);
        batch->mids.resize(count);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = req->Info.Width;
        desc.Height = req->Info.Height;
        desc.MipLevels = 1U;
        desc.ArraySize = 1U;
        desc.Format = dxgiFmt;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.CPUAccessFlags = 0U;
        desc.BindFlags = D3D11_BIND_DECODER;
        if ((req->Type & MFX_MEMTYPE_VIDEO_MEMORY_PROCESSOR_TARGET) != 0) {
            desc.BindFlags |= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        }

        for (mfxU16 i = 0U; i < count; ++i) {
            ComPtr<ID3D11Texture2D> tex;
            HRESULT hr = device_->CreateTexture2D(&desc, nullptr, &tex);
            if (FAILED(hr)) {
                // Retry without D3D11_BIND_DECODER for packed 4:4:4 / RGB4 internal surfaces
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
                hr = device_->CreateTexture2D(&desc, nullptr, &tex);
            }
            if (FAILED(hr) || !tex) {
                return MFX_ERR_MEMORY_ALLOC;
            }
            batch->slots[i].texture = tex.Get();
            batch->slots[i].subresourceIndex = 0U;
            batch->slots[i].ownsTexture = true;
            batch->slots[i].inUse = true;
            batch->slots[i].ownedRef = std::move(tex);
            batch->mids[i] = &batch->slots[i];
        }

        resp->mids = batch->mids.data();
        resp->NumFrameActual = count;
        internalSlots_.push_back(std::move(batch));
        return MFX_ERR_NONE;
    }

    mfxStatus freeFrames(mfxFrameAllocResponse* resp) {
        if (resp == nullptr || resp->mids == nullptr) {
            return MFX_ERR_NONE;
        }
        for (auto it = internalSlots_.begin(); it != internalSlots_.end(); ++it) {
            if ((*it)->mids.data() == resp->mids) {
                internalSlots_.erase(it);
                break;
            }
        }
        resp->mids = nullptr;
        resp->NumFrameActual = 0U;
        return MFX_ERR_NONE;
    }

    struct InternalBatch {
        std::vector<Slot> slots{};
        std::vector<mfxMemId> mids{};
    };

    ID3D11Device* device_{nullptr};
    std::vector<std::unique_ptr<InternalBatch>> internalSlots_{};
    std::array<Slot, kExternalSurfaceCacheSize> externalSlots_{};
    std::size_t externalNextEvict_{0U};
    std::atomic<std::uint64_t> cpuLockAttempts_{0U};
};

/// Zero-copy Intel QuickSync / oneVPL 2.x D3D11 Hardware Video Encoder.
class QsvVideoEncoder final : public IVideoEncoder {
public:
    QsvVideoEncoder() = default;
    ~QsvVideoEncoder() noexcept override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                            const core::VideoProfile& profile) override {
        shutdown();

        if (gpuDevice.backend != core::GpuBackend::D3D11 || gpuDevice.device == nullptr) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "QsvVideoEncoder requires a valid D3D11 ID3D11Device handle");
        }

        auto* d3dDevice = static_cast<ID3D11Device*>(gpuDevice.device);
        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> dxgiAdapter;
        DXGI_ADAPTER_DESC adDesc{};
        if (FAILED(d3dDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
            FAILED(dxgiDevice->GetAdapter(&dxgiAdapter)) || FAILED(dxgiAdapter->GetDesc(&adDesc))) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "Failed to query DXGI adapter from D3D11 device for QSV");
        }
        if (adDesc.VendorId != kVendorIntel) {
            return core::makeError(
                core::ErrorCode::Unsupported,
                "QsvVideoEncoder requires an Intel GPU adapter (VendorId=0x8086)");
        }

        // Enforce D3D11 multithread safety for oneVPL shared device access.
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(d3dDevice->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
            mt->SetMultithreadProtected(TRUE);
        }

        ComPtr<ID3D11DeviceContext> d3dContext;
        if (gpuDevice.immediateContext != nullptr) {
            d3dContext = static_cast<ID3D11DeviceContext*>(gpuDevice.immediateContext);
        } else {
            d3dDevice->GetImmediateContext(&d3dContext);
        }

        if (auto openSt = openOneVplSessionForAdapter(adDesc); !openSt.has_value()) {
            shutdown();
            return openSt;
        }

        if (auto valSt = validateQsvProfile(profile, capabilities_); !valSt.has_value()) {
            shutdown();
            return valSt;
        }

        allocator_.attachDevice(d3dDevice);
        allocatorVtable_ = allocator_.makeVtable();

        mfxStatus st = ::MFXVideoCORE_SetHandle(session_, MFX_HANDLE_D3D11_DEVICE, d3dDevice);
        if (st != MFX_ERR_NONE) {
            shutdown();
            return core::makeError(core::ErrorCode::EncoderError,
                                   "MFXVideoCORE_SetHandle(D3D11_DEVICE) failed (status=" +
                                       std::to_string(static_cast<int>(st)) + ")");
        }

        st = ::MFXVideoCORE_SetFrameAllocator(session_, &allocatorVtable_);
        if (st != MFX_ERR_NONE) {
            shutdown();
            return core::makeError(core::ErrorCode::EncoderError,
                                   "MFXVideoCORE_SetFrameAllocator failed (status=" +
                                       std::to_string(static_cast<int>(st)) + ")");
        }

        d3dDevice_ = d3dDevice;
        d3dContext_ = std::move(d3dContext);
        profile_ = profile;
        activePixelFormat_ = defaultQsvPixelFormatForProfile(profile);
        bitstreamStorage_.resize(kInitialBitstreamBytes);
        rebuildHdrSeiCache();

        if (auto encSt = initEncodePipeline(activePixelFormat_); !encSt.has_value()) {
            shutdown();
            return encSt;
        }

        initialized_ = true;
        encodedFrameCounter_ = 0U;
        forceIdrPending_.store(false, std::memory_order_release);

        RP_LOG_INFO(core::LogCategory::Encode,
                    "Initialized Intel oneVPL QSV (D3D11 zero-copy, {}x{} @ {:.1f} Hz, "
                    "codec={}, 444={}, {}b, lowPower={}, kbps={}, qp={}, hdr={})",
                    profile_.width, profile_.height, profile_.refreshRateHz(),
                    static_cast<int>(profile_.codec),
                    profile_.colorSpace.chroma == core::ChromaSubsampling::Yuv444,
                    profile_.colorSpace.bitDepth, activeLowPower_, profile_.bitrateKbps,
                    profile_.constQp, profile_.colorSpace.hdr.enabled);
        return {};
    }

    core::Status
    encode(const core::GpuVideoFrame& frame, const EncodeHints& hints,
           core::FunctionRef<void(const core::EncodedVideoPacket&)> onEncodedPacket) override {
        if (!initialized_ || session_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "QsvVideoEncoder is not initialized");
        }
        if (frame.surface.texture == nullptr || frame.surface.backend != core::GpuBackend::D3D11) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "QsvVideoEncoder requires a valid D3D11 ID3D11Texture2D");
        }

        const QsvSurfaceFormatInfo fmtInfo = mapPixelFormatToQsv(frame.surface.pixelFormat);
        if (fmtInfo.fourcc == 0U) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported PixelFormat for Intel oneVPL zero-copy input");
        }

        // Re-initialize encoder cleanly if caller switches surface FourCC (e.g., NV12 <-> BGRA8).
        if (frame.surface.pixelFormat != activePixelFormat_) {
            if (auto reSt = initEncodePipeline(frame.surface.pixelFormat); !reSt.has_value()) {
                return reSt;
            }
            activePixelFormat_ = frame.surface.pixelFormat;
        }

        auto* srcTex = static_cast<ID3D11Texture2D*>(frame.surface.texture);
        UINT srcSubresource = frame.surface.subresourceIndex;

        // Guarantee 16-pixel aligned D3D11 backing surface in VRAM (0 bytes to system RAM).
        ID3D11Texture2D* submitTex = srcTex;
        UINT submitSub = srcSubresource;
        const mfxU16 reqW = activeParams_.params.mfx.FrameInfo.Width;
        const mfxU16 reqH = activeParams_.params.mfx.FrameInfo.Height;

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTex->GetDesc(&srcDesc);
        if (srcDesc.Width < reqW || srcDesc.Height < reqH) {
            if (auto alignSt = ensureAlignedVramSurface(srcDesc.Format, reqW, reqH);
                !alignSt.has_value()) {
                return alignSt;
            }
            D3D11_BOX copyBox{};
            copyBox.left = 0U;
            copyBox.top = 0U;
            copyBox.front = 0U;
            copyBox.right = std::min<UINT>(srcDesc.Width, profile_.width);
            copyBox.bottom = std::min<UINT>(srcDesc.Height, profile_.height);
            copyBox.back = 1U;
            d3dContext_->CopySubresourceRegion(alignedVramSurface_.Get(), 0U, 0U, 0U, 0U, srcTex,
                                               srcSubresource, &copyBox);
            submitTex = alignedVramSurface_.Get();
            submitSub = 0U;
        }

        mfxFrameSurface1 surface{};
        surface.Info = activeParams_.params.mfx.FrameInfo;
        surface.Data.MemId = allocator_.registerExternalTexture(submitTex, submitSub);
        surface.Data.MemType = MFX_MEMTYPE_EXTERNAL_FRAME | MFX_MEMTYPE_VIDEO_MEMORY_DECODER_TARGET;
        surface.Data.TimeStamp = static_cast<mfxU64>((frame.captureTimestampUs * 90LL) / 1000LL);

        const bool forceIdr = hints.forceIdr || hints.invalidateFrameIndex.has_value() ||
                              forceIdrPending_.exchange(false, std::memory_order_acq_rel) ||
                              (encodedFrameCounter_ == 0U);
        mfxEncodeCtrl encCtrl{};
        if (forceIdr) {
            encCtrl.FrameType =
                static_cast<mfxU16>(MFX_FRAMETYPE_I | MFX_FRAMETYPE_IDR | MFX_FRAMETYPE_REF);
        }

        mfxBitstream bs{};
        bs.Data = reinterpret_cast<mfxU8*>(bitstreamStorage_.data());
        bs.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());
        bs.DataOffset = 0U;
        bs.DataLength = 0U;

        mfxSyncPoint syncp = nullptr;
        mfxStatus st = ::MFXVideoENCODE_EncodeFrameAsync(session_, forceIdr ? &encCtrl : nullptr,
                                                         &surface, &bs, &syncp);
        while (st == MFX_WRN_DEVICE_BUSY) {
            ::Sleep(0);
            st = ::MFXVideoENCODE_EncodeFrameAsync(session_, forceIdr ? &encCtrl : nullptr,
                                                   &surface, &bs, &syncp);
        }
        if (st == MFX_ERR_NOT_ENOUGH_BUFFER) {
            bitstreamStorage_.resize(bitstreamStorage_.size() * 2U);
            bs.Data = reinterpret_cast<mfxU8*>(bitstreamStorage_.data());
            bs.MaxLength = static_cast<mfxU32>(bitstreamStorage_.size());
            bs.DataOffset = 0U;
            bs.DataLength = 0U;
            st = ::MFXVideoENCODE_EncodeFrameAsync(session_, forceIdr ? &encCtrl : nullptr,
                                                   &surface, &bs, &syncp);
        }
        if (st < MFX_ERR_NONE || syncp == nullptr) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "MFXVideoENCODE_EncodeFrameAsync failed (status=" +
                                       std::to_string(static_cast<int>(st)) + ")");
        }

        const mfxStatus syncSt = ::MFXVideoCORE_SyncOperation(session_, syncp, kSyncTimeoutMs);
        if (syncSt != MFX_ERR_NONE) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "MFXVideoCORE_SyncOperation failed (status=" +
                                       std::to_string(static_cast<int>(syncSt)) + ")");
        }

        if (bs.DataLength == 0U) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "Intel oneVPL returned an empty encoded bitstream");
        }

        const std::int64_t encodeDoneUs = core::nowUs();
        std::span<const std::byte> payload(
            reinterpret_cast<const std::byte*>(bs.Data + bs.DataOffset),
            static_cast<std::size_t>(bs.DataLength));

        bool isIdr =
            ((bs.FrameType & MFX_FRAMETYPE_IDR) != 0U) ||
            ((bs.FrameType & MFX_FRAMETYPE_I) != 0U && profile_.codec == core::VideoCodec::Av1);
        if (!isIdr && (profile_.codec == core::VideoCodec::H264 ||
                       profile_.codec == core::VideoCodec::Hevc)) {
            isIdr = inspectAnnexBNals(profile_.codec, payload).hasIdr;
        }

        // Guarantee HDR10 SEI Payload Types 137 & 144 on every HEVC HDR10 IDR keyframe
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
        if (!initialized_ || session_ == nullptr) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "QsvVideoEncoder is not initialized");
        }
        if (auto valSt = validateQsvProfile(newProfile, capabilities_); !valSt.has_value()) {
            return valSt;
        }

        const bool sameShape = (newProfile.codec == profile_.codec) &&
                               (newProfile.width == profile_.width) &&
                               (newProfile.height == profile_.height) &&
                               (newProfile.colorSpace == profile_.colorSpace) &&
                               ((newProfile.bitrateKbps == 0U) == (profile_.bitrateKbps == 0U));

        profile_ = newProfile;
        rebuildHdrSeiCache();

        if (sameShape) {
            auto built = buildQsvEncodeParams(profile_, activePixelFormat_, activeLowPower_);
            if (built.has_value()) {
                built->rebindExtPointers();
                const mfxStatus rst = ::MFXVideoENCODE_Reset(session_, &built->params);
                if (rst >= MFX_ERR_NONE) {
                    activeParams_ = *built;
                    activeParams_.rebindExtPointers();
                    forceIdrPending_.store(true, std::memory_order_release);
                    return {};
                }
            }
        }

        activePixelFormat_ = defaultQsvPixelFormatForProfile(profile_);
        if (auto reSt = initEncodePipeline(activePixelFormat_); !reSt.has_value()) {
            return reSt;
        }
        forceIdrPending_.store(true, std::memory_order_release);
        return {};
    }

    void requestIdr() noexcept override {
        forceIdrPending_.store(true, std::memory_order_release);
    }

    void invalidateReferenceFrame(std::uint64_t) noexcept override {
        // Intel QSV does not expose universal arbitrary-frame RPI; fall back to immediate IDR.
        forceIdrPending_.store(true, std::memory_order_release);
    }

    [[nodiscard]] EncoderCapabilities capabilities() const noexcept override {
        return capabilities_;
    }

    void shutdown() noexcept override {
        if (encodeOpen_ && session_ != nullptr) {
            (void)::MFXVideoENCODE_Close(session_);
            encodeOpen_ = false;
        }
        if (session_ != nullptr) {
            (void)::MFXClose(session_);
            session_ = nullptr;
        }
        if (loader_ != nullptr) {
            ::MFXUnload(loader_);
            loader_ = nullptr;
        }
        alignedVramSurface_.Reset();
        alignedFormat_ = DXGI_FORMAT_UNKNOWN;
        alignedW_ = 0U;
        alignedH_ = 0U;
        allocator_.reset();
        d3dContext_.Reset();
        d3dDevice_.Reset();
        cachedHevcHdr10Sei_.clear();
        seiScratchBuffer_.clear();
        encodedFrameCounter_ = 0U;
        initialized_ = false;
    }

private:
    core::Status openOneVplSessionForAdapter(const DXGI_ADAPTER_DESC& adDesc) {
        loader_ = ::MFXLoad();
        if (loader_ == nullptr) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Intel oneVPL MFXLoad() failed to initialize dispatcher");
        }

        mfxConfig cfg = ::MFXCreateConfig(loader_);
        if (cfg != nullptr) {
            mfxVariant implVal{};
            implVal.Type = MFX_VARIANT_TYPE_U32;
            implVal.Data.U32 = MFX_IMPL_TYPE_HARDWARE;
            (void)::MFXSetConfigFilterProperty(
                cfg, reinterpret_cast<const mfxU8*>("mfxImplDescription.Impl"), implVal);

            mfxVariant accelVal{};
            accelVal.Type = MFX_VARIANT_TYPE_U32;
            accelVal.Data.U32 = MFX_ACCEL_MODE_VIA_D3D11;
            (void)::MFXSetConfigFilterProperty(
                cfg, reinterpret_cast<const mfxU8*>("mfxImplDescription.AccelerationMode"),
                accelVal);
        }

        std::uint8_t targetLuid[8]{};
        std::memcpy(targetLuid, &adDesc.AdapterLuid, sizeof(targetLuid));

        mfxU32 matchedIdx = UINT32_MAX;
        capabilities_ = {};

        for (mfxU32 idx = 0U;; ++idx) {
            mfxHDL descHdl = nullptr;
            const mfxStatus st =
                ::MFXEnumImplementations(loader_, idx, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, &descHdl);
            if (st == MFX_ERR_NOT_FOUND) {
                break;
            }
            if (st != MFX_ERR_NONE || descHdl == nullptr) {
                continue;
            }

            const auto* idesc = static_cast<const mfxImplDescription*>(descHdl);
            bool matched = false;

            mfxHDL devExtHdl = nullptr;
            if (::MFXEnumImplementations(loader_, idx, MFX_IMPLCAPS_DEVICE_ID_EXTENDED,
                                         &devExtHdl) == MFX_ERR_NONE &&
                devExtHdl != nullptr) {
                const auto* extDev = static_cast<const mfxExtendedDeviceId*>(devExtHdl);
                if (extDev->LUIDValid != 0U) {
                    matched =
                        (std::memcmp(extDev->DeviceLUID, targetLuid, sizeof(targetLuid)) == 0);
                } else {
                    matched =
                        (extDev->VendorID == kVendorIntel && extDev->DeviceID == adDesc.DeviceId);
                }
                (void)::MFXDispReleaseImplDescription(loader_, devExtHdl);
            } else if (idesc->VendorID == kVendorIntel) {
                matched = true;
            }

            if (matched) {
                matchedIdx = idx;
                extractCapabilitiesFromImplDesc(*idesc, capabilities_);
                (void)::MFXDispReleaseImplDescription(loader_, descHdl);
                break;
            }
            (void)::MFXDispReleaseImplDescription(loader_, descHdl);
        }

        if (matchedIdx == UINT32_MAX) {
            return core::makeError(
                core::ErrorCode::Unsupported,
                "No Intel oneVPL D3D11 hardware implementation matched the supplied adapter");
        }

        const mfxStatus createSt = ::MFXCreateSession(loader_, matchedIdx, &session_);
        if (createSt != MFX_ERR_NONE || session_ == nullptr) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "MFXCreateSession failed (status=" +
                                       std::to_string(static_cast<int>(createSt)) + ")");
        }
        return {};
    }

    static void extractCapabilitiesFromImplDesc(const mfxImplDescription& idesc,
                                                EncoderCapabilities& out) noexcept {
        out = {};
        const auto& enc = idesc.Enc;
        for (mfxU16 c = 0U; c < enc.NumCodecs; ++c) {
            const auto& codec = enc.Codecs[c];
            CodecCapabilities* target = nullptr;
            if (codec.CodecID == MFX_CODEC_AVC) {
                target = &out.h264;
            } else if (codec.CodecID == MFX_CODEC_HEVC) {
                target = &out.hevc;
            } else if (codec.CodecID == MFX_CODEC_AV1) {
                target = &out.av1;
            }
            if (target == nullptr) {
                continue;
            }

            target->supported = true;
            target->supportsBitExactLossless = false;
            target->supportsReferenceInvalidation = false;
            target->supportsIntraRefresh = true;
            target->maxWidth = std::max(target->maxWidth, 3840U);
            target->maxHeight = std::max(target->maxHeight, 2160U);
            target->maxFps = 120U;

            for (mfxU16 p = 0U; p < codec.NumProfiles; ++p) {
                const auto& prof = codec.Profiles[p];
                if (codec.CodecID == MFX_CODEC_HEVC) {
                    if (prof.Profile == MFX_PROFILE_HEVC_MAIN10) {
                        target->supports10Bit = true;
                    }
                    if (prof.Profile == MFX_PROFILE_HEVC_REXT) {
                        for (mfxU16 m = 0U; m < prof.NumMemTypes; ++m) {
                            const auto& mem = prof.MemDesc[m];
                            for (mfxU16 f = 0U; f < mem.NumColorFormats; ++f) {
                                const mfxU32 fourcc = mem.ColorFormats[f];
                                if (fourcc == MFX_FOURCC_AYUV || fourcc == MFX_FOURCC_Y410) {
                                    target->supports444 = true;
                                }
                                if (fourcc == MFX_FOURCC_Y410 || fourcc == MFX_FOURCC_P010) {
                                    target->supports10Bit = true;
                                }
                            }
                        }
                    }
                }
                for (mfxU16 m = 0U; m < prof.NumMemTypes; ++m) {
                    const auto& mem = prof.MemDesc[m];
                    if (mem.Width.Max > target->maxWidth) {
                        target->maxWidth = mem.Width.Max;
                    }
                    if (mem.Height.Max > target->maxHeight) {
                        target->maxHeight = mem.Height.Max;
                    }
                    for (mfxU16 f = 0U; f < mem.NumColorFormats; ++f) {
                        const mfxU32 fourcc = mem.ColorFormats[f];
                        if ((fourcc == MFX_FOURCC_P010 || fourcc == MFX_FOURCC_Y410 ||
                             fourcc == MFX_FOURCC_A2RGB10) &&
                            codec.CodecID != MFX_CODEC_AVC) {
                            target->supports10Bit = true;
                        }
                        if (fourcc == MFX_FOURCC_RGB4 || fourcc == MFX_FOURCC_A2RGB10) {
                            target->supportsDirectBgraInput = true;
                        }
                    }
                }
            }
        }
        out.syncAggregatesFromCodecs();
    }

    core::Status initEncodePipeline(core::PixelFormat pixelFmt) {
        if (encodeOpen_) {
            (void)::MFXVideoENCODE_Close(session_);
            encodeOpen_ = false;
        }

        // Prefer VDENC fixed-function LowPower=ON for lowest latency; fall back to LowPower=OFF
        // if driver Query rejects LowPower on a specific 4:4:4 / Gen11 profile.
        for (const bool tryLowPower : {true, false}) {
            auto built = buildQsvEncodeParams(profile_, pixelFmt, tryLowPower);
            if (!built.has_value()) {
                return std::unexpected(built.error());
            }
            built->rebindExtPointers();

            mfxVideoParam queried = built->params;
            const mfxStatus qSt = ::MFXVideoENCODE_Query(session_, &built->params, &queried);
            if (qSt < MFX_ERR_NONE) {
                if (tryLowPower) {
                    continue;
                }
                return core::makeError(core::ErrorCode::Unsupported,
                                       "MFXVideoENCODE_Query rejected encode configuration "
                                       "(status=" +
                                           std::to_string(static_cast<int>(qSt)) + ")");
            }

            built->params = queried;
            built->rebindExtPointers();

            const mfxStatus initSt = ::MFXVideoENCODE_Init(session_, &built->params);
            if (initSt >= MFX_ERR_NONE) {
                activeParams_ = *built;
                activeParams_.rebindExtPointers();
                activeLowPower_ = tryLowPower;
                encodeOpen_ = true;
                return {};
            }
            if (!tryLowPower) {
                return core::makeError(core::ErrorCode::EncoderError,
                                       "MFXVideoENCODE_Init failed (status=" +
                                           std::to_string(static_cast<int>(initSt)) + ")");
            }
        }
        return core::makeError(core::ErrorCode::EncoderError,
                               "Intel oneVPL encoder initialization failed");
    }

    core::Status ensureAlignedVramSurface(DXGI_FORMAT fmt, mfxU16 reqW, mfxU16 reqH) {
        if (alignedVramSurface_ && alignedFormat_ == fmt && alignedW_ == reqW &&
            alignedH_ == reqH) {
            return {};
        }
        alignedVramSurface_.Reset();

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = reqW;
        desc.Height = reqH;
        desc.MipLevels = 1U;
        desc.ArraySize = 1U;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1U;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        desc.CPUAccessFlags = 0U;

        const HRESULT hr = d3dDevice_->CreateTexture2D(&desc, nullptr, &alignedVramSurface_);
        if (FAILED(hr) || !alignedVramSurface_) {
            return core::makeError(core::ErrorCode::EncoderError,
                                   "Failed to allocate 16px-aligned VRAM texture for QSV");
        }
        alignedFormat_ = fmt;
        alignedW_ = reqW;
        alignedH_ = reqH;
        return {};
    }

    void rebuildHdrSeiCache() {
        cachedHevcHdr10Sei_.clear();
        if (profile_.codec == core::VideoCodec::Hevc && profile_.colorSpace.hdr.enabled) {
            cachedHevcHdr10Sei_ = buildHevcHdr10SeiNalUnits(profile_.colorSpace.hdr);
            seiScratchBuffer_.reserve(512U * 1024U);
        }
    }

    mfxLoader loader_{nullptr};
    mfxSession session_{nullptr};
    bool encodeOpen_{false};
    bool activeLowPower_{true};

    ComPtr<ID3D11Device> d3dDevice_{};
    ComPtr<ID3D11DeviceContext> d3dContext_{};
    D3D11ZeroCopyFrameAllocator allocator_{};
    mfxFrameAllocator allocatorVtable_{};

    ComPtr<ID3D11Texture2D> alignedVramSurface_{};
    DXGI_FORMAT alignedFormat_{DXGI_FORMAT_UNKNOWN};
    mfxU16 alignedW_{0U};
    mfxU16 alignedH_{0U};

    core::VideoProfile profile_{};
    core::PixelFormat activePixelFormat_{core::PixelFormat::Nv12};
    EncoderCapabilities capabilities_{};
    QsvEncodeParamBundle activeParams_{};

    std::vector<std::byte> bitstreamStorage_{};
    std::vector<std::byte> cachedHevcHdr10Sei_{};
    std::vector<std::byte> seiScratchBuffer_{};
    std::uint64_t encodedFrameCounter_{0U};
    std::atomic<bool> forceIdrPending_{false};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoEncoder> createQsvVideoEncoder() {
    return std::make_unique<QsvVideoEncoder>();
}

} // namespace remoteplay::media
