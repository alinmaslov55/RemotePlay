#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"

#include <array>
#include <cstring>

// clang-format off
#include <windows.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "CscTo420_1to1_cs.h"
#include "CscTo420_Scaled_cs.h"
#include "CscToPacked444_1to1_cs.h"
#include "CscToPacked444_Scaled_cs.h"
#include "CscToPlanar444_1to1_cs.h"
#include "CscToPlanar444_Scaled_cs.h"
// clang-format on

namespace remoteplay::media {

namespace {

using Microsoft::WRL::ComPtr;

constexpr std::size_t kSrvCacheCapacity = 8;
constexpr std::size_t kTimestampRingSize = 3;

struct alignas(16) CscConstantBuffer {
    std::uint32_t srcWidth{0};
    std::uint32_t srcHeight{0};
    std::uint32_t dstWidth{0};
    std::uint32_t dstHeight{0};
    std::uint32_t inputIsScRgbLinear{0};
    std::uint32_t useBt2020{0};
    std::uint32_t fullRange{1};
    std::uint32_t scalingMode{0};
    std::uint32_t outputMode{0};
    std::uint32_t pad0{0};
    std::uint32_t pad1{0};
    std::uint32_t pad2{0};
};
static_assert(sizeof(CscConstantBuffer) == 48);

[[nodiscard]] bool isFormatSupportedForOutput(core::PixelFormat fmt) noexcept {
    switch (fmt) {
    case core::PixelFormat::Bgra8:
    case core::PixelFormat::Rgb10A2:
    case core::PixelFormat::Ayuv:
    case core::PixelFormat::Y410:
    case core::PixelFormat::Yuv444P8:
    case core::PixelFormat::Yuv444P10:
    case core::PixelFormat::Nv12:
    case core::PixelFormat::P010:
        return true;
    default:
        return false;
    }
}

class D3D11GpuColorProcessor final : public IGpuColorProcessor {
public:
    D3D11GpuColorProcessor() = default;
    ~D3D11GpuColorProcessor() override {
        shutdown();
    }

    core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                            const ColorProcessConfig& config) override {
        shutdown();

        if (!gpuDevice.valid() || gpuDevice.backend != core::GpuBackend::D3D11 ||
            gpuDevice.immediateContext == nullptr) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "D3D11GpuColorProcessor requires a valid D3D11 "
                                   "NativeGpuDeviceHandle with immediateContext");
        }

        if (!isFormatSupportedForOutput(config.outputFormat)) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported output PixelFormat for D3D11GpuColorProcessor");
        }

        device_ = static_cast<ID3D11Device*>(gpuDevice.device);
        context_ = static_cast<ID3D11DeviceContext*>(gpuDevice.immediateContext);
        config_ = config;

        if (FAILED(device_->CreateComputeShader(g_csRgbToPacked444_1to1,
                                                sizeof(g_csRgbToPacked444_1to1), nullptr,
                                                &csPacked444_1to1_)) ||
            FAILED(device_->CreateComputeShader(g_csRgbToPacked444_Scaled,
                                                sizeof(g_csRgbToPacked444_Scaled), nullptr,
                                                &csPacked444_Scaled_)) ||
            FAILED(device_->CreateComputeShader(g_csRgbToPlanar444_1to1,
                                                sizeof(g_csRgbToPlanar444_1to1), nullptr,
                                                &csPlanar444_1to1_)) ||
            FAILED(device_->CreateComputeShader(g_csRgbToPlanar444_Scaled,
                                                sizeof(g_csRgbToPlanar444_Scaled), nullptr,
                                                &csPlanar444_Scaled_)) ||
            FAILED(device_->CreateComputeShader(g_csRgbToSemiPlanar420_1to1,
                                                sizeof(g_csRgbToSemiPlanar420_1to1), nullptr,
                                                &csSemiPlanar420_1to1_)) ||
            FAILED(device_->CreateComputeShader(g_csRgbToSemiPlanar420_Scaled,
                                                sizeof(g_csRgbToSemiPlanar420_Scaled), nullptr,
                                                &csSemiPlanar420_Scaled_))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to create D3D11 CSC compute shaders");
        }

        D3D11_BUFFER_DESC cbDesc{};
        cbDesc.ByteWidth = sizeof(CscConstantBuffer);
        cbDesc.Usage = D3D11_USAGE_DYNAMIC;
        cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cbDesc, nullptr, &constantBuffer_))) {
            shutdown();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to create CSC constant buffer");
        }

        // Create non-blocking 3-slot hardware GPU timestamp queries for profiling.
        D3D11_QUERY_DESC disjointDesc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC tsDesc{D3D11_QUERY_TIMESTAMP, 0};
        for (std::size_t i = 0; i < kTimestampRingSize; ++i) {
            (void)device_->CreateQuery(&disjointDesc, &tsRing_[i].disjoint);
            (void)device_->CreateQuery(&tsDesc, &tsRing_[i].start);
            (void)device_->CreateQuery(&tsDesc, &tsRing_[i].end);
            tsRing_[i].issued = false;
        }

        initialized_ = true;
        RP_LOG_INFO(core::LogCategory::Capture,
                    "D3D11GpuColorProcessor initialized (out_fmt={}, bypass={}, out={}x{})",
                    static_cast<int>(config_.outputFormat), config_.allowDirectNvencBypass,
                    config_.outputWidth, config_.outputHeight);
        return {};
    }

    core::Status reconfigure(const ColorProcessConfig& config) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "D3D11GpuColorProcessor is not initialized");
        }
        if (!isFormatSupportedForOutput(config.outputFormat)) {
            return core::makeError(core::ErrorCode::Unsupported,
                                   "Unsupported output PixelFormat in reconfigure");
        }
        config_ = config;
        releaseOutputTargets();
        return {};
    }

    core::Result<ProcessedGpuFrame> process(const core::GpuVideoFrame& input) override {
        if (!initialized_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "D3D11GpuColorProcessor is not initialized");
        }
        if (!input.surface.valid() || input.surface.backend != core::GpuBackend::D3D11) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Input GpuVideoFrame must be a valid D3D11 surface");
        }

        const std::uint32_t srcW = input.surface.width;
        const std::uint32_t srcH = input.surface.height;
        const std::uint32_t dstW = (config_.outputWidth > 0U) ? config_.outputWidth : srcW;
        const std::uint32_t dstH = (config_.outputHeight > 0U) ? config_.outputHeight : srcH;
        const bool isNative1to1 = (dstW == srcW && dstH == srcH);

        // Fast path: Direct NVENC BGRA8 / ABGR10 zero-cost bypass (0.0 ms shader dispatch).
        const bool canDirectBypass = config_.allowDirectNvencBypass && isNative1to1 &&
                                     input.surface.pixelFormat == config_.outputFormat &&
                                     (config_.outputFormat == core::PixelFormat::Bgra8 ||
                                      config_.outputFormat == core::PixelFormat::Rgb10A2);

        if (canDirectBypass) {
            lastGpuTimeUs_ = 0.0;
            ProcessedGpuFrame out{};
            out.frame = input;
            out.bypassedShader = true;
            return out;
        }

        if (config_.outputFormat == core::PixelFormat::Bgra8) {
            return core::makeError(
                core::ErrorCode::Unsupported,
                "BGRA8 output requires Direct NVENC bypass at native 1:1 resolution; use AYUV / "
                "Y410 / YUV444P8 / YUV444P10 / RGB10A2 for shader conversion or scaling");
        }

        auto targetSt = ensureOutputTargets(dstW, dstH, config_.outputFormat);
        if (!targetSt.has_value()) {
            return std::unexpected(std::move(targetSt.error()));
        }

        auto* srcTex = static_cast<ID3D11Texture2D*>(input.surface.texture);
        auto srvRes = getOrCreateSrv(srcTex);
        if (!srvRes.has_value()) {
            return std::unexpected(std::move(srvRes.error()));
        }
        ID3D11ShaderResourceView* srcSrv = *srvRes;

        // Populate constant buffer (MAP_WRITE_DISCARD -> zero GPU stall)
        CscConstantBuffer params{};
        params.srcWidth = srcW;
        params.srcHeight = srcH;
        params.dstWidth = dstW;
        params.dstHeight = dstH;
        params.inputIsScRgbLinear =
            (input.surface.pixelFormat == core::PixelFormat::Rgba16Float) ? 1U : 0U;
        params.useBt2020 =
            (config_.outputColorSpace.primaries == core::ColorPrimaries::Bt2020) ? 1U : 0U;
        params.fullRange = (config_.outputColorSpace.range == core::ColorRange::Full) ? 1U : 0U;
        params.scalingMode = isNative1to1 ? 0U : static_cast<std::uint32_t>(config_.scalingFilter);

        ID3D11ComputeShader* activeShader = nullptr;
        std::array<ID3D11UnorderedAccessView*, 3> uavs{nullptr, nullptr, nullptr};
        UINT uavCount = 0;
        UINT dispatchX = (dstW + 15U) / 16U;
        UINT dispatchY = (dstH + 15U) / 16U;

        switch (config_.outputFormat) {
        case core::PixelFormat::Ayuv:
            params.outputMode = 0U;
            activeShader = isNative1to1 ? csPacked444_1to1_.Get() : csPacked444_Scaled_.Get();
            uavs[0] = outUavs_[0].Get();
            uavCount = 1;
            break;
        case core::PixelFormat::Y410:
            params.outputMode = 1U;
            activeShader = isNative1to1 ? csPacked444_1to1_.Get() : csPacked444_Scaled_.Get();
            uavs[0] = outUavs_[0].Get();
            uavCount = 1;
            break;
        case core::PixelFormat::Rgb10A2:
            params.outputMode = 2U;
            activeShader = isNative1to1 ? csPacked444_1to1_.Get() : csPacked444_Scaled_.Get();
            uavs[0] = outUavs_[0].Get();
            uavCount = 1;
            break;
        case core::PixelFormat::Yuv444P8:
            params.outputMode = 0U;
            activeShader = isNative1to1 ? csPlanar444_1to1_.Get() : csPlanar444_Scaled_.Get();
            uavs = {outUavs_[0].Get(), outUavs_[1].Get(), outUavs_[2].Get()};
            uavCount = 3;
            break;
        case core::PixelFormat::Yuv444P10:
            params.outputMode = 1U;
            activeShader = isNative1to1 ? csPlanar444_1to1_.Get() : csPlanar444_Scaled_.Get();
            uavs = {outUavs_[0].Get(), outUavs_[1].Get(), outUavs_[2].Get()};
            uavCount = 3;
            break;
        case core::PixelFormat::Nv12:
            params.outputMode = 0U;
            activeShader =
                isNative1to1 ? csSemiPlanar420_1to1_.Get() : csSemiPlanar420_Scaled_.Get();
            uavs[0] = outUavs_[0].Get();
            uavs[1] = outUavs_[1].Get();
            uavCount = 2;
            dispatchX = (((dstW + 1U) / 2U) + 15U) / 16U;
            dispatchY = (((dstH + 1U) / 2U) + 15U) / 16U;
            break;
        case core::PixelFormat::P010:
            params.outputMode = 1U;
            activeShader =
                isNative1to1 ? csSemiPlanar420_1to1_.Get() : csSemiPlanar420_Scaled_.Get();
            uavs[0] = outUavs_[0].Get();
            uavs[1] = outUavs_[1].Get();
            uavCount = 2;
            dispatchX = (((dstW + 1U) / 2U) + 15U) / 16U;
            dispatchY = (((dstH + 1U) / 2U) + 15U) / 16U;
            break;
        default:
            return core::makeError(core::ErrorCode::Unsupported, "Unsupported output format");
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(constantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to map CSC constant buffer");
        }
        std::memcpy(mapped.pData, &params, sizeof(params));
        context_->Unmap(constantBuffer_.Get(), 0);

        // Harvest oldest timestamp query without stalling the GPU.
        pollOldestTimestampQuery();

        auto& tsSlot = tsRing_[tsWriteIdx_];
        // Never overwrite an in-flight timestamp query slot; wait until GPU retires it.
        const bool canTime = (!tsSlot.issued && tsSlot.disjoint && tsSlot.start && tsSlot.end);
        if (canTime) {
            context_->Begin(tsSlot.disjoint.Get());
            context_->End(tsSlot.start.Get());
        }

        ID3D11Buffer* cb = constantBuffer_.Get();
        context_->CSSetShader(activeShader, nullptr, 0);
        context_->CSSetConstantBuffers(0, 1, &cb);
        context_->CSSetShaderResources(0, 1, &srcSrv);
        context_->CSSetUnorderedAccessViews(0, uavCount, uavs.data(), nullptr);

        context_->Dispatch(dispatchX, dispatchY, 1);

        if (canTime) {
            context_->End(tsSlot.end.Get());
            context_->End(tsSlot.disjoint.Get());
            tsSlot.issued = true;
            tsWriteIdx_ = (tsWriteIdx_ + 1U) % kTimestampRingSize;
        }

        // Unbind SRV and UAVs immediately to prevent D3D11 read/write hazards downstream.
        ID3D11ShaderResourceView* nullSrv = nullptr;
        std::array<ID3D11UnorderedAccessView*, 3> nullUavs{nullptr, nullptr, nullptr};
        context_->CSSetShaderResources(0, 1, &nullSrv);
        context_->CSSetUnorderedAccessViews(0, uavCount, nullUavs.data(), nullptr);
        context_->CSSetShader(nullptr, nullptr, 0);

        ProcessedGpuFrame result{};
        result.bypassedShader = false;
        result.frame = input;
        result.frame.colorSpace = config_.outputColorSpace;
        result.frame.surface = core::NativeGpuTextureHandle{
            .texture = outTextures_[0].Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = config_.outputFormat,
            .width = dstW,
            .height = dstH,
        };

        if (outTextures_[1]) {
            const bool is420 = (config_.outputFormat == core::PixelFormat::Nv12 ||
                                config_.outputFormat == core::PixelFormat::P010);
            result.plane1 = core::NativeGpuTextureHandle{
                .texture = outTextures_[1].Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = config_.outputFormat,
                .width = is420 ? ((dstW + 1U) / 2U) : dstW,
                .height = is420 ? ((dstH + 1U) / 2U) : dstH,
            };
        }
        if (outTextures_[2]) {
            result.plane2 = core::NativeGpuTextureHandle{
                .texture = outTextures_[2].Get(),
                .subresourceIndex = 0U,
                .backend = core::GpuBackend::D3D11,
                .pixelFormat = config_.outputFormat,
                .width = dstW,
                .height = dstH,
            };
        }

        return result;
    }

    double lastGpuExecutionTimeUs() const noexcept override {
        return lastGpuTimeUs_;
    }

    void shutdown() noexcept override {
        releaseOutputTargets();
        for (auto& entry : srvCache_) {
            entry.texture = nullptr;
            entry.srv.Reset();
        }
        srvCacheNextEvict_ = 0;

        for (auto& q : tsRing_) {
            q.disjoint.Reset();
            q.start.Reset();
            q.end.Reset();
            q.issued = false;
        }
        tsWriteIdx_ = 0;
        lastGpuTimeUs_ = 0.0;

        constantBuffer_.Reset();
        csPacked444_1to1_.Reset();
        csPacked444_Scaled_.Reset();
        csPlanar444_1to1_.Reset();
        csPlanar444_Scaled_.Reset();
        csSemiPlanar420_1to1_.Reset();
        csSemiPlanar420_Scaled_.Reset();
        context_.Reset();
        device_.Reset();
        initialized_ = false;
    }

private:
    struct SrvCacheEntry {
        ID3D11Texture2D* texture{nullptr};
        ComPtr<ID3D11ShaderResourceView> srv{};
    };

    struct TimestampSlot {
        ComPtr<ID3D11Query> disjoint{};
        ComPtr<ID3D11Query> start{};
        ComPtr<ID3D11Query> end{};
        bool issued{false};
    };

    void releaseOutputTargets() noexcept {
        for (auto& uav : outUavs_) {
            uav.Reset();
        }
        for (auto& tex : outTextures_) {
            tex.Reset();
        }
        outWidth_ = 0;
        outHeight_ = 0;
        outFormat_ = core::PixelFormat::Unknown;
    }

    core::Status createPlane(std::size_t idx, UINT width, UINT height, DXGI_FORMAT fmt) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT; // Strictly VRAM-only
        desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;

        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &outTextures_[idx]))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to create VRAM CSC output texture");
        }
        if (FAILED(device_->CreateUnorderedAccessView(outTextures_[idx].Get(), nullptr,
                                                      &outUavs_[idx]))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to create CSC output UAV");
        }
        return {};
    }

    core::Status ensureOutputTargets(std::uint32_t width, std::uint32_t height,
                                     core::PixelFormat fmt) {
        if (outWidth_ == width && outHeight_ == height && outFormat_ == fmt &&
            outTextures_[0] != nullptr) {
            return {};
        }

        releaseOutputTargets();

        core::Status st;
        switch (fmt) {
        case core::PixelFormat::Ayuv:
            st = createPlane(0, width, height, DXGI_FORMAT_R8G8B8A8_UNORM);
            break;
        case core::PixelFormat::Y410:
        case core::PixelFormat::Rgb10A2:
            st = createPlane(0, width, height, DXGI_FORMAT_R10G10B10A2_UNORM);
            break;
        case core::PixelFormat::Yuv444P8:
            st = createPlane(0, width, height, DXGI_FORMAT_R8_UNORM);
            if (st.has_value()) {
                st = createPlane(1, width, height, DXGI_FORMAT_R8_UNORM);
            }
            if (st.has_value()) {
                st = createPlane(2, width, height, DXGI_FORMAT_R8_UNORM);
            }
            break;
        case core::PixelFormat::Yuv444P10:
            st = createPlane(0, width, height, DXGI_FORMAT_R16_UNORM);
            if (st.has_value()) {
                st = createPlane(1, width, height, DXGI_FORMAT_R16_UNORM);
            }
            if (st.has_value()) {
                st = createPlane(2, width, height, DXGI_FORMAT_R16_UNORM);
            }
            break;
        case core::PixelFormat::Nv12:
            st = createPlane(0, width, height, DXGI_FORMAT_R8_UNORM);
            if (st.has_value()) {
                st = createPlane(1, (width + 1U) / 2U, (height + 1U) / 2U, DXGI_FORMAT_R8G8_UNORM);
            }
            break;
        case core::PixelFormat::P010:
            st = createPlane(0, width, height, DXGI_FORMAT_R16_UNORM);
            if (st.has_value()) {
                st =
                    createPlane(1, (width + 1U) / 2U, (height + 1U) / 2U, DXGI_FORMAT_R16G16_UNORM);
            }
            break;
        default:
            return core::makeError(core::ErrorCode::Unsupported, "Unsupported output format");
        }

        if (!st.has_value()) {
            releaseOutputTargets();
            return st;
        }

        outWidth_ = width;
        outHeight_ = height;
        outFormat_ = fmt;
        return {};
    }

    core::Result<ID3D11ShaderResourceView*> getOrCreateSrv(ID3D11Texture2D* tex) {
        for (auto& entry : srvCache_) {
            if (entry.texture == tex && entry.srv != nullptr) {
                return entry.srv.Get();
            }
        }

        ComPtr<ID3D11ShaderResourceView> srv;
        if (FAILED(device_->CreateShaderResourceView(tex, nullptr, &srv))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to create SRV for captured GPU texture");
        }

        auto& slot = srvCache_[srvCacheNextEvict_];
        slot.texture = tex;
        slot.srv = srv;
        srvCacheNextEvict_ = (srvCacheNextEvict_ + 1U) % kSrvCacheCapacity;
        return slot.srv.Get();
    }

    void pollOldestTimestampQuery() noexcept {
        for (std::size_t offset = 0; offset < kTimestampRingSize; ++offset) {
            auto& slot = tsRing_[(tsWriteIdx_ + offset) % kTimestampRingSize];
            if (!slot.issued || !slot.disjoint || !slot.start || !slot.end) {
                continue;
            }

            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjointData{};
            if (context_->GetData(slot.disjoint.Get(), &disjointData, sizeof(disjointData),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                continue;
            }

            UINT64 startTick = 0;
            UINT64 endTick = 0;
            if (context_->GetData(slot.start.Get(), &startTick, sizeof(startTick),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                context_->GetData(slot.end.Get(), &endTick, sizeof(endTick),
                                  D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK) {
                if (disjointData.Disjoint == FALSE && disjointData.Frequency > 0 &&
                    endTick >= startTick) {
                    lastGpuTimeUs_ = (static_cast<double>(endTick - startTick) * 1000000.0) /
                                     static_cast<double>(disjointData.Frequency);
                }
                slot.issued = false;
            }
        }
    }

    ColorProcessConfig config_{};
    ComPtr<ID3D11Device> device_{};
    ComPtr<ID3D11DeviceContext> context_{};
    ComPtr<ID3D11ComputeShader> csPacked444_1to1_{};
    ComPtr<ID3D11ComputeShader> csPacked444_Scaled_{};
    ComPtr<ID3D11ComputeShader> csPlanar444_1to1_{};
    ComPtr<ID3D11ComputeShader> csPlanar444_Scaled_{};
    ComPtr<ID3D11ComputeShader> csSemiPlanar420_1to1_{};
    ComPtr<ID3D11ComputeShader> csSemiPlanar420_Scaled_{};
    ComPtr<ID3D11Buffer> constantBuffer_{};

    std::array<ComPtr<ID3D11Texture2D>, 3> outTextures_{};
    std::array<ComPtr<ID3D11UnorderedAccessView>, 3> outUavs_{};
    std::uint32_t outWidth_{0};
    std::uint32_t outHeight_{0};
    core::PixelFormat outFormat_{core::PixelFormat::Unknown};

    std::array<SrvCacheEntry, kSrvCacheCapacity> srvCache_{};
    std::size_t srvCacheNextEvict_{0};

    std::array<TimestampSlot, kTimestampRingSize> tsRing_{};
    std::size_t tsWriteIdx_{0};
    double lastGpuTimeUs_{0.0};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IGpuColorProcessor> createPlatformGpuColorProcessor() {
    return std::make_unique<D3D11GpuColorProcessor>();
}

} // namespace remoteplay::media
