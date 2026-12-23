#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/CaptureMetadataUtils.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <thread>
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

constexpr std::size_t kTextureRingSize = 3U;
constexpr std::size_t kInitialDirtyRectCapacity = 512U;
constexpr std::size_t kInitialMoveRectCapacity = 128U;
constexpr std::size_t kInitialCursorBufferBytes = 65536U; // 128x128 BGRA32 (zero steady allocs)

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

[[nodiscard]] core::CursorShapeType mapDxgiPointerType(UINT dxgiType) noexcept {
    switch (dxgiType) {
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME:
        return core::CursorShapeType::Monochrome;
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR:
        return core::CursorShapeType::ColorBgra;
    case DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR:
        return core::CursorShapeType::MaskedColorBgra;
    default:
        return core::CursorShapeType::None;
    }
}

struct OutputModeSnapshot {
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t refreshRateNum{60000};
    std::uint32_t refreshRateDen{1000};
    core::ColorSpaceInfo colorSpace{core::ColorSpaceInfo::sdrBt709Full444()};
};

[[nodiscard]] OutputModeSnapshot queryOutputModeSnapshot(IDXGIOutput* output) noexcept {
    OutputModeSnapshot snap{};
    if (output == nullptr) {
        return snap;
    }

    DXGI_OUTPUT_DESC desc{};
    if (SUCCEEDED(output->GetDesc(&desc))) {
        snap.width = static_cast<std::uint32_t>(
            std::max<LONG>(0, desc.DesktopCoordinates.right - desc.DesktopCoordinates.left));
        snap.height = static_cast<std::uint32_t>(
            std::max<LONG>(0, desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top));
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (::EnumDisplaySettingsExW(desc.DeviceName, ENUM_CURRENT_SETTINGS, &dm, 0U) != FALSE &&
            dm.dmDisplayFrequency > 1U) {
            snap.refreshRateNum = dm.dmDisplayFrequency * 1000U;
            snap.refreshRateDen = 1000U;
        }
    }

    ComPtr<IDXGIOutput6> output6;
    if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output6)))) {
        DXGI_OUTPUT_DESC1 desc1{};
        if (SUCCEEDED(output6->GetDesc1(&desc1))) {
            if (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                auto hdr = core::ColorSpaceInfo::hdr10Bt2020Full444();
                hdr.hdr.minLuminanceNits = desc1.MinLuminance;
                hdr.hdr.maxLuminanceNits = desc1.MaxLuminance > 0.0F ? desc1.MaxLuminance : 1000.0F;
                hdr.hdr.maxFrameAverageLightLevel = static_cast<std::uint16_t>(
                    desc1.MaxFullFrameLuminance > 0.0F ? desc1.MaxFullFrameLuminance : 400.0F);
                hdr.hdr.maxContentLightLevel = static_cast<std::uint16_t>(hdr.hdr.maxLuminanceNits);
                snap.colorSpace = hdr;
            } else {
                auto sdr = core::ColorSpaceInfo::sdrBt709Full444();
                if (desc1.BitsPerColor >= 10U) {
                    sdr.bitDepth = 10U;
                }
                snap.colorSpace = sdr;
            }
        }
    }
    return snap;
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

        if (auto st = createDuplicationForMonitor(); !st.has_value()) {
            shutdown();
            return st;
        }

        // Pre-allocate all metadata and cursor scratch buffers so steady-state acquireFrame()
        // performs zero dynamic heap allocations.
        dxgiDirtyScratch_.resize(kInitialDirtyRectCapacity);
        dxgiMoveScratch_.resize(kInitialMoveRectCapacity);
        dirtyRects_.reserve(kInitialDirtyRectCapacity);
        moveRects_.reserve(kInitialMoveRectCapacity);
        rawCursorScratch_.resize(kInitialCursorBufferBytes);
        normalizedCursorBgra_.resize(kInitialCursorBufferBytes);

        frameIndex_ = 0;
        ringWriteIdx_ = 0;
        lastPublishedRingIdx_ = 0;
        hasValidRingFrame_ = false;
        hasEmittedInitialFrame_ = false;
        lastFrameEmitUs_ = 0;
        ringWidth_ = 0;
        ringHeight_ = 0;
        ringFormat_ = DXGI_FORMAT_UNKNOWN;
        stats_ = {};
        latestCursor_ = {};
        latestCursorShape_.reset();
        initialized_ = true;

        RP_LOG_INFO(
            core::LogCategory::Capture,
            "DXGI Desktop Duplication initialized (monitor={}, {}x{}@{:.1f}Hz, "
            "ring_mode={}, skip_static={}, hdr={})",
            config_.monitorIndex, outputMode_.width, outputMode_.height,
            static_cast<double>(outputMode_.refreshRateNum) /
                static_cast<double>(std::max<std::uint32_t>(1U, outputMode_.refreshRateDen)),
            config_.useInternalTextureRing, config_.skipStaticFrames,
            outputMode_.colorSpace.hdr.enabled);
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

        // Bound kernel wait time by remaining VFR heartbeat budget when optional heartbeat is on.
        std::uint32_t effectiveTimeoutUs = timeoutUs;
        if (config_.vfrHeartbeatIntervalUs > 0U && hasValidRingFrame_ && lastFrameEmitUs_ > 0) {
            const std::int64_t elapsedUs =
                std::max<std::int64_t>(0, core::nowUs() - lastFrameEmitUs_);
            if (elapsedUs >= static_cast<std::int64_t>(config_.vfrHeartbeatIntervalUs)) {
                effectiveTimeoutUs = 0U;
            } else {
                const auto remainUs = static_cast<std::uint32_t>(
                    static_cast<std::int64_t>(config_.vfrHeartbeatIntervalUs) - elapsedUs);
                effectiveTimeoutUs = std::min(effectiveTimeoutUs, remainUs);
            }
        }

        const UINT timeoutMs =
            (effectiveTimeoutUs == 0U) ? 0U : ((effectiveTimeoutUs + 999U) / 1000U);
        DXGI_OUTDUPL_FRAME_INFO frameInfo{};
        ComPtr<IDXGIResource> desktopResource;

        const HRESULT hr = duplication_->AcquireNextFrame(timeoutMs, &frameInfo, &desktopResource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            return maybeEmitVfrHeartbeat();
        }
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED ||
            hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_INVALID_CALL) {
            return core::makeError(
                core::ErrorCode::CaptureAccessLost,
                "DXGI desktop duplication access lost (mode switch / UAC / TDR)");
        }
        if (FAILED(hr)) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IDXGIOutputDuplication::AcquireNextFrame failed");
        }

        frameAcquired_ = true;

        // Extract hardware cursor position, visibility, and pointer shape BEFORE skipping
        // cursor-only or static frames so Guest receives instant local cursor updates.
        if (config_.captureCursorMetadata) {
            extractCursorMetadata(frameInfo);
        }

        // Skip redundant video frames if only the hardware cursor moved or changed shape.
        if (frameInfo.AccumulatedFrames == 0U) {
            ++stats_.cursorOnlyUpdates;
            releaseFrame();
            return maybeEmitVfrHeartbeat();
        }

        // Extract DXGI_OUTDUPL_MOVE_RECT and dirty rectangles (zero-allocation steady state).
        extractMoveAndDirtyRects(frameInfo);

        // Skip redundant desktop encode when DWM presented with empty move & dirty rect lists.
        if (config_.skipStaticFrames && hasEmittedInitialFrame_ &&
            frameInfo.TotalMetadataBufferSize > 0U && dirtyRects_.empty() && moveRects_.empty()) {
            ++stats_.staticFramesSkipped;
            releaseFrame();
            return maybeEmitVfrHeartbeat();
        }

        ComPtr<ID3D11Texture2D> srcTexture;
        if (FAILED(desktopResource.As(&srcTexture))) {
            releaseFrame();
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query ID3D11Texture2D from DXGI desktop resource");
        }

        D3D11_TEXTURE2D_DESC srcDesc{};
        srcTexture->GetDesc(&srcDesc);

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

            const std::size_t writeSlot = ringWriteIdx_;
            ID3D11Texture2D* dstTex = ringTextures_[writeSlot].Get();
            context_->CopyResource(dstTex, srcTexture.Get());
            lastPublishedRingIdx_ = writeSlot;
            hasValidRingFrame_ = true;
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

        const core::CaptureRect boundingBox = computeDirtyBoundingBox(dirtyRects_, moveRects_);

        core::GpuVideoFrame frame{};
        frame.surface = core::NativeGpuTextureHandle{
            .texture = outputTexturePtr,
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = mapDxgiFormat(srcDesc.Format),
            .width = srcDesc.Width,
            .height = srcDesc.Height,
        };
        frame.colorSpace = outputMode_.colorSpace;
        frame.frameIndex = ++frameIndex_;
        frame.captureTimestampUs = captureTsUs;
        frame.dirtyRectCount = static_cast<std::uint32_t>(dirtyRects_.size());
        frame.moveRectCount = static_cast<std::uint32_t>(moveRects_.size());
        frame.dirtyBoundingBox = boundingBox;
        frame.isHeartbeatFrame = false;

        hasEmittedInitialFrame_ = true;
        lastFrameEmitUs_ = core::nowUs();
        ++stats_.framesCaptured;
        stats_.dirtyRectsTotal += dirtyRects_.size();
        stats_.moveRectsTotal += moveRects_.size();

        return std::optional<core::GpuVideoFrame>{frame};
    }

    void releaseFrame() noexcept override {
        acquiredTexture_.Reset();
        if (frameAcquired_ && duplication_) {
            (void)duplication_->ReleaseFrame();
        }
        frameAcquired_ = false;
    }

    core::Result<CaptureRecoveryResult> recover(std::uint32_t maxWaitMs) override {
        if (!initialized_ || !device_) {
            return core::makeError(core::ErrorCode::NotInitialized,
                                   "DxgiDesktopDuplication is not initialized");
        }

        const std::int64_t t0Us = core::nowUs();
        const OutputModeSnapshot prevMode = outputMode_;

        releaseFrame();
        duplication_.Reset();

        // Check for GPU TDR (device removed/reset) immediately before retrying duplication.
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

        const std::uint32_t budgetMs =
            (maxWaitMs > 0U) ? maxWaitMs : std::max<std::uint32_t>(config_.recoveryTimeoutMs, 20U);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(budgetMs);

        std::uint32_t backoffMs = 5U;
        core::Status lastErr = core::makeError(core::ErrorCode::CaptureAccessLost,
                                               "DXGI duplication recovery timed out");
        for (;;) {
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

            lastErr = createDuplicationForMonitor();
            if (lastErr.has_value()) {
                const double elapsedMs = static_cast<double>(core::nowUs() - t0Us) / 1000.0;
                const bool modeChanged =
                    (outputMode_.width != prevMode.width) ||
                    (outputMode_.height != prevMode.height) ||
                    (outputMode_.colorSpace.hdr.enabled != prevMode.colorSpace.hdr.enabled) ||
                    (outputMode_.colorSpace.bitDepth != prevMode.colorSpace.bitDepth);

                hasEmittedInitialFrame_ = false;
                hasValidRingFrame_ = false;
                if (modeChanged) {
                    for (auto& tex : ringTextures_) {
                        tex.Reset();
                    }
                    ringWidth_ = 0;
                    ringHeight_ = 0;
                    ringFormat_ = DXGI_FORMAT_UNKNOWN;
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

                RP_LOG_INFO(core::LogCategory::Capture,
                            "DXGI Desktop Duplication recovered in {:.2f} ms (mode_changed={}, "
                            "{}x{}, hdr={})",
                            elapsedMs, modeChanged, outputMode_.width, outputMode_.height,
                            outputMode_.colorSpace.hdr.enabled);
                return res;
            }

            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                break;
            }
            const auto remMs = static_cast<std::uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
            const std::uint32_t sleepMs = std::min(backoffMs, std::max<std::uint32_t>(1U, remMs));
            std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
            backoffMs = std::min<std::uint32_t>(backoffMs * 2U, 20U);
        }

        ++stats_.recoveryFailures;
        stats_.lastRecoveryMs = static_cast<double>(core::nowUs() - t0Us) / 1000.0;
        return std::unexpected(std::move(lastErr.error()));
    }

    core::CursorMetadata latestCursor() const noexcept override {
        return latestCursor_;
    }

    std::optional<core::CursorShapeView> latestCursorShape() const noexcept override {
        return latestCursorShape_;
    }

    std::span<const core::CaptureRect> latestDirtyRects() const noexcept override {
        return dirtyRects_;
    }

    std::span<const core::CaptureMoveRect> latestMoveRects() const noexcept override {
        return moveRects_;
    }

    CaptureRuntimeStats stats() const noexcept override {
        return stats_;
    }

    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return outputMode_.colorSpace;
    }

    void shutdown() noexcept override {
        releaseFrame();
        for (auto& tex : ringTextures_) {
            tex.Reset();
        }
        duplication_.Reset();
        context_.Reset();
        device_.Reset();
        dxgiDirtyScratch_.clear();
        dxgiMoveScratch_.clear();
        dirtyRects_.clear();
        moveRects_.clear();
        rawCursorScratch_.clear();
        normalizedCursorBgra_.clear();
        latestCursorShape_.reset();
        latestCursor_ = {};
        ringWidth_ = 0;
        ringHeight_ = 0;
        ringFormat_ = DXGI_FORMAT_UNKNOWN;
        ringWriteIdx_ = 0;
        lastPublishedRingIdx_ = 0;
        hasValidRingFrame_ = false;
        hasEmittedInitialFrame_ = false;
        lastFrameEmitUs_ = 0;
        frameIndex_ = 0;
        initialized_ = false;
    }

private:
    core::Status createDuplicationForMonitor() {
        ComPtr<IDXGIDevice> dxgiDevice;
        if (FAILED(device_.As(&dxgiDevice))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query IDXGIDevice from provided ID3D11Device");
        }

        ComPtr<IDXGIAdapter> deviceAdapter;
        if (FAILED(dxgiDevice->GetAdapter(&deviceAdapter))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to query owning IDXGIAdapter from ID3D11Device");
        }

        DXGI_ADAPTER_DESC deviceAdapterDesc{};
        if (FAILED(deviceAdapter->GetDesc(&deviceAdapterDesc))) {
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "Failed to read owning IDXGIAdapter description");
        }

        // Fresh DXGI factory so post-mode-switch / HDR-toggle output descriptors are up to date.
        ComPtr<IDXGIFactory1> factory;
        if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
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

                if (currentMonitor == config_.monitorIndex) {
                    const bool sameLuid =
                        (aDesc.AdapterLuid.HighPart == deviceAdapterDesc.AdapterLuid.HighPart &&
                         aDesc.AdapterLuid.LowPart == deviceAdapterDesc.AdapterLuid.LowPart);
                    if (!sameLuid) {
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
            return core::makeError(core::ErrorCode::DeviceNotFound,
                                   "Monitor index " + std::to_string(config_.monitorIndex) +
                                       " not found");
        }

        outputMode_ = queryOutputModeSnapshot(targetOutput.Get());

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
            if (hrDup == E_ACCESSDENIED || hrDup == DXGI_ERROR_UNSUPPORTED ||
                hrDup == DXGI_ERROR_SESSION_DISCONNECTED ||
                hrDup == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
                return core::makeError(
                    core::ErrorCode::CaptureAccessLost,
                    "DXGI Desktop Duplication unavailable (secure desktop or mode transition)");
            }
            return core::makeError(core::ErrorCode::CaptureFailed,
                                   "IDXGIOutput5::DuplicateOutput1 failed");
        }

        return {};
    }

    void extractCursorMetadata(const DXGI_OUTDUPL_FRAME_INFO& frameInfo) noexcept {
        if (frameInfo.LastMouseUpdateTime.QuadPart != 0) {
            latestCursor_.visible = (frameInfo.PointerPosition.Visible != FALSE);
            latestCursor_.x = frameInfo.PointerPosition.Position.x;
            latestCursor_.y = frameInfo.PointerPosition.Position.y;
            latestCursor_.positionUpdated = true;
            latestCursor_.lastUpdateTimestampUs =
                qpcTicksToUs(frameInfo.LastMouseUpdateTime.QuadPart);
        } else {
            latestCursor_.positionUpdated = false;
        }

        if (frameInfo.PointerShapeBufferSize == 0U || !duplication_) {
            return;
        }

        if (frameInfo.PointerShapeBufferSize > rawCursorScratch_.size()) {
            // Rare grow-once for abnormally large HiDPI cursor bitmaps.
            rawCursorScratch_.resize(frameInfo.PointerShapeBufferSize);
        }

        UINT requiredBytes = 0U;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
        const HRESULT hrShape = duplication_->GetFramePointerShape(
            static_cast<UINT>(rawCursorScratch_.size()), rawCursorScratch_.data(), &requiredBytes,
            &shapeInfo);
        if (hrShape == DXGI_ERROR_MORE_DATA && requiredBytes > rawCursorScratch_.size()) {
            rawCursorScratch_.resize(requiredBytes);
            if (FAILED(duplication_->GetFramePointerShape(
                    static_cast<UINT>(rawCursorScratch_.size()), rawCursorScratch_.data(),
                    &requiredBytes, &shapeInfo))) {
                return;
            }
        } else if (FAILED(hrShape)) {
            return;
        }

        const core::CursorShapeType shapeType = mapDxgiPointerType(shapeInfo.Type);
        const std::uint32_t normalizedHeight = (shapeType == core::CursorShapeType::Monochrome)
                                                   ? (shapeInfo.Height / 2U)
                                                   : shapeInfo.Height;
        const std::size_t neededOutBytes = static_cast<std::size_t>(shapeInfo.Width) *
                                           static_cast<std::size_t>(normalizedHeight) * 4U;
        if (neededOutBytes > normalizedCursorBgra_.size() &&
            shapeInfo.Width <= kMaxCursorDimension && normalizedHeight <= kMaxCursorDimension) {
            normalizedCursorBgra_.resize(neededOutBytes);
        }

        core::CursorShapeView view{};
        if (normalizePointerShapeToBgra(
                shapeType, shapeInfo.Width, shapeInfo.Height, shapeInfo.Pitch, shapeInfo.HotSpot.x,
                shapeInfo.HotSpot.y,
                std::span<const std::byte>(rawCursorScratch_.data(), requiredBytes),
                normalizedCursorBgra_, view)) {
            latestCursor_.width = view.width;
            latestCursor_.height = view.height;
            latestCursor_.hotspotX = view.hotspotX;
            latestCursor_.hotspotY = view.hotspotY;
            latestCursor_.shapeType = view.type;
            latestCursor_.shapeHash = view.shapeHash;
            latestCursorShape_ = view;
        }
    }

    void extractMoveAndDirtyRects(const DXGI_OUTDUPL_FRAME_INFO& frameInfo) noexcept {
        dirtyRects_.clear();
        moveRects_.clear();
        if (frameInfo.TotalMetadataBufferSize == 0U || !duplication_) {
            return;
        }

        // 1. Move rects
        UINT moveBytes = 0U;
        HRESULT hrMove = duplication_->GetFrameMoveRects(
            static_cast<UINT>(dxgiMoveScratch_.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)),
            dxgiMoveScratch_.data(), &moveBytes);
        if (hrMove == DXGI_ERROR_MORE_DATA && moveBytes > 0U) {
            const std::size_t needed =
                (static_cast<std::size_t>(moveBytes) + sizeof(DXGI_OUTDUPL_MOVE_RECT) - 1U) /
                sizeof(DXGI_OUTDUPL_MOVE_RECT);
            dxgiMoveScratch_.resize(needed);
            moveRects_.reserve(needed);
            hrMove = duplication_->GetFrameMoveRects(
                static_cast<UINT>(dxgiMoveScratch_.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)),
                dxgiMoveScratch_.data(), &moveBytes);
        }
        if (SUCCEEDED(hrMove) && moveBytes >= sizeof(DXGI_OUTDUPL_MOVE_RECT)) {
            const std::size_t count =
                static_cast<std::size_t>(moveBytes) / sizeof(DXGI_OUTDUPL_MOVE_RECT);
            for (std::size_t i = 0U; i < count; ++i) {
                const auto& m = dxgiMoveScratch_[i];
                moveRects_.push_back(core::CaptureMoveRect{
                    .srcX = m.SourcePoint.x,
                    .srcY = m.SourcePoint.y,
                    .dst = core::CaptureRect{m.DestinationRect.left, m.DestinationRect.top,
                                             m.DestinationRect.right, m.DestinationRect.bottom},
                });
            }
        }

        // 2. Dirty rects
        UINT dirtyBytes = 0U;
        HRESULT hrDirty = duplication_->GetFrameDirtyRects(
            static_cast<UINT>(dxgiDirtyScratch_.size() * sizeof(RECT)), dxgiDirtyScratch_.data(),
            &dirtyBytes);
        if (hrDirty == DXGI_ERROR_MORE_DATA && dirtyBytes > 0U) {
            const std::size_t needed =
                (static_cast<std::size_t>(dirtyBytes) + sizeof(RECT) - 1U) / sizeof(RECT);
            dxgiDirtyScratch_.resize(needed);
            dirtyRects_.reserve(needed);
            hrDirty = duplication_->GetFrameDirtyRects(
                static_cast<UINT>(dxgiDirtyScratch_.size() * sizeof(RECT)),
                dxgiDirtyScratch_.data(), &dirtyBytes);
        }
        if (SUCCEEDED(hrDirty) && dirtyBytes >= sizeof(RECT)) {
            const std::size_t count = static_cast<std::size_t>(dirtyBytes) / sizeof(RECT);
            for (std::size_t i = 0U; i < count; ++i) {
                const RECT& r = dxgiDirtyScratch_[i];
                dirtyRects_.push_back(core::CaptureRect{r.left, r.top, r.right, r.bottom});
            }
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

        core::GpuVideoFrame frame{};
        frame.surface = core::NativeGpuTextureHandle{
            .texture = ringTextures_[lastPublishedRingIdx_].Get(),
            .subresourceIndex = 0U,
            .backend = core::GpuBackend::D3D11,
            .pixelFormat = mapDxgiFormat(ringFormat_),
            .width = ringWidth_,
            .height = ringHeight_,
        };
        frame.colorSpace = outputMode_.colorSpace;
        frame.frameIndex = ++frameIndex_;
        frame.captureTimestampUs = nowUs;
        frame.dirtyRectCount = 0U;
        frame.moveRectCount = 0U;
        frame.isHeartbeatFrame = true;

        lastFrameEmitUs_ = nowUs;
        ++stats_.heartbeatFramesEmitted;
        return std::optional<core::GpuVideoFrame>{frame};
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
        lastPublishedRingIdx_ = 0;
        hasValidRingFrame_ = false;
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
    std::size_t lastPublishedRingIdx_{0};
    bool hasValidRingFrame_{false};
    bool hasEmittedInitialFrame_{false};
    std::int64_t lastFrameEmitUs_{0};

    std::vector<RECT> dxgiDirtyScratch_{};
    std::vector<DXGI_OUTDUPL_MOVE_RECT> dxgiMoveScratch_{};
    std::vector<core::CaptureRect> dirtyRects_{};
    std::vector<core::CaptureMoveRect> moveRects_{};
    std::vector<std::byte> rawCursorScratch_{};
    std::vector<std::byte> normalizedCursorBgra_{};

    OutputModeSnapshot outputMode_{};
    core::CursorMetadata latestCursor_{};
    std::optional<core::CursorShapeView> latestCursorShape_{};
    CaptureRuntimeStats stats_{};
    std::uint64_t frameIndex_{0};
    bool frameAcquired_{false};
    bool initialized_{false};
};

} // namespace

std::unique_ptr<IVideoCapture> createPlatformVideoCapture() {
    return std::make_unique<DxgiDesktopDuplication>();
}

std::unique_ptr<IVideoCapture> createPlatformVideoCapture(VideoCaptureBackend backend) {
    if (backend == VideoCaptureBackend::WindowsGraphicsCapture) {
        return createWgcVideoCapture();
    }
    return std::make_unique<DxgiDesktopDuplication>();
}

} // namespace remoteplay::media
