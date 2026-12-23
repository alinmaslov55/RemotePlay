#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <optional>
#include <span>

namespace remoteplay::media {

/// Screen capture backend strategy.
enum class VideoCaptureBackend : std::uint8_t {
    Auto = 0,                   ///< DXGI on single-GPU monitors; WGC on Optimus dGPU / windows
    DxgiDesktopDuplication = 1, ///< DXGI Desktop Duplication (monitor only, dirty/move rects)
    WindowsGraphicsCapture = 2, ///< Windows.Graphics.Capture (Optimus dGPU + single-window)
};

struct VideoCaptureConfig {
    VideoCaptureBackend backend{VideoCaptureBackend::Auto};
    std::uint32_t monitorIndex{0};
    core::NativeWindowHandle targetWindow{}; ///< When valid, captures this single window via WGC
    bool captureCursorMetadata{true};
    bool disableCaptureBorder{true}; ///< WGC IsBorderRequired(false) where OS supports it
    bool excludeSelfWindows{true};
    bool useInternalTextureRing{
        true}; ///< True: GPU-only copy to 3-slot VRAM ring & release DWM immediately
    bool skipStaticFrames{
        true}; ///< True: skip redundant frames when DXGI dirty+move rects are empty
    std::uint32_t vfrHeartbeatIntervalUs{
        0U}; ///< Optional VFR heartbeat (0 = pure event-driven VFR; >0 = keepalive republish)
    std::uint32_t recoveryTimeoutMs{180U}; ///< Bounded retry budget for DXGI_ERROR_ACCESS_LOST
};

/// Result of automatic DXGI_ERROR_ACCESS_LOST / display mode / GPU TDR recovery.
struct CaptureRecoveryResult {
    bool recovered{false};
    bool displayModeChanged{false}; ///< True if resolution or SDR/HDR10 color space changed
    bool deviceRemoved{false};      ///< True if GPU TDR occurred (ID3D11Device must be recreated)
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t refreshRateNum{60000};
    std::uint32_t refreshRateDen{1000};
    core::ColorSpaceInfo colorSpace{core::ColorSpaceInfo::sdrBt709Full444()};
    double recoveryMs{0.0};
};

/// Real-time capture cadence, dirty-rect, cursor, and recovery telemetry counters.
struct CaptureRuntimeStats {
    std::uint64_t framesCaptured{0};
    std::uint64_t staticFramesSkipped{0};
    std::uint64_t cursorOnlyUpdates{0};
    std::uint64_t heartbeatFramesEmitted{0};
    std::uint64_t dirtyRectsTotal{0};
    std::uint64_t moveRectsTotal{0};
    std::uint64_t recoveryCount{0};
    std::uint64_t recoveryFailures{0};
    double lastRecoveryMs{0.0};
};

/// Platform-independent zero-copy screen capture interface (DXGI / WGC / PipeWire / SCK).
class IVideoCapture {
public:
    virtual ~IVideoCapture() = default;

    IVideoCapture(const IVideoCapture&) = delete;
    IVideoCapture& operator=(const IVideoCapture&) = delete;
    IVideoCapture(IVideoCapture&&) = delete;
    IVideoCapture& operator=(IVideoCapture&&) = delete;

    [[nodiscard]] virtual core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                                                  const VideoCaptureConfig& config) = 0;

    /// Waits up to timeoutUs for the next GPU desktop surface without copying to system RAM.
    /// Returns std::nullopt on normal idle timeout, cursor-only update, or static-frame skip
    /// (zero heap allocations); Error on failure (CaptureAccessLost on mode switch / UAC / TDR).
    [[nodiscard]] virtual core::Result<std::optional<core::GpuVideoFrame>>
    acquireFrame(std::uint32_t timeoutUs) = 0;

    /// Releases the currently acquired frame back to the OS compositor.
    virtual void releaseFrame() noexcept = 0;

    /// Attempts fast (< 200 ms) in-place recovery after `CaptureAccessLost` (Alt-Tab, UAC,
    /// resolution switch, HDR toggle) and reports whether resolution/HDR or GPU TDR changed.
    [[nodiscard]] virtual core::Result<CaptureRecoveryResult>
    recover(std::uint32_t maxWaitMs = 180U) {
        (void)maxWaitMs;
        return core::makeError(core::ErrorCode::Unsupported,
                               "Capture backend does not implement in-place recover()");
    }

    [[nodiscard]] virtual core::CursorMetadata latestCursor() const noexcept = 0;
    [[nodiscard]] virtual std::optional<core::CursorShapeView> latestCursorShape() const noexcept {
        return std::nullopt;
    }
    [[nodiscard]] virtual std::span<const core::CaptureRect> latestDirtyRects() const noexcept {
        return {};
    }
    [[nodiscard]] virtual std::span<const core::CaptureMoveRect> latestMoveRects() const noexcept {
        return {};
    }
    [[nodiscard]] virtual CaptureRuntimeStats stats() const noexcept {
        return {};
    }
    [[nodiscard]] virtual core::ColorSpaceInfo outputColorSpace() const noexcept = 0;

    virtual void shutdown() noexcept = 0;

protected:
    IVideoCapture() = default;
};

} // namespace remoteplay::media
