#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <functional>
#include <string_view>

namespace remoteplay::media {

/// Guest presentation scaling algorithm.
enum class VideoScalingMode : std::uint8_t {
    Native1to1 = 0,   ///< DPI-aware 1:1 physical pixels, exact Load() texel fetch (0 blur)
    IntegerScale = 1, ///< Largest centered integer multiple (1x/2x/3x), exact nearest Load()
    Lanczos = 2,      ///< High-quality 4x4 Lanczos-2 shader with anti-ringing clamp
    BilinearFit = 3,  ///< Aspect-preserving hardware bilinear fit
};

[[nodiscard]] constexpr std::string_view videoScalingModeName(VideoScalingMode m) noexcept {
    switch (m) {
    case VideoScalingMode::Native1to1:
        return "1:1 Native";
    case VideoScalingMode::IntegerScale:
        return "Integer";
    case VideoScalingMode::Lanczos:
        return "Lanczos-2";
    case VideoScalingMode::BilinearFit:
        return "Bilinear";
    }
    return "1:1 Native";
}

/// Guest presentation cadence strategy.
enum class FramePacingMode : std::uint8_t {
    ImmediateVrr = 0,       ///< Immediate DXGI_PRESENT_ALLOW_TEARING / G-Sync / FreeSync
    SmoothFixedRefresh = 1, ///< High-res waitable-timer pacing for fixed-refresh displays
};

struct VideoRendererConfig {
    std::uint32_t viewportWidth{1920};
    std::uint32_t viewportHeight{1080};
    bool allowTearingVrr{true};
    bool requireNative1to1{true};
    VideoScalingMode scalingMode{VideoScalingMode::Native1to1};
    FramePacingMode framePacingMode{FramePacingMode::ImmediateVrr};
    double targetRefreshHz{0.0}; ///< 0.0 = auto-detect from stream / display
    bool enableGpuCursorOverlay{true};
    bool enableHdr10{false};
    bool prefer10BitOutput{true};
    bool useFloat16Backbuffer{false};
};

struct PresentHints {
    bool allowTearing{true};
    bool renderOverlayHud{true};
};

/// Opaque handle bundle passed to same-pass UI/HUD overlay callbacks (e.g. Dear ImGui DX11)
/// right after video draw and right before DXGI Present() — zero extra compositor copies.
struct OverlayRenderTarget {
    void* nativeDevice{nullptr};
    void* nativeContext{nullptr};
    void* renderTargetView{nullptr};
    void* backBufferTexture{nullptr};
    std::uint32_t width{0};
    std::uint32_t height{0};
    bool hdr10Active{false};
};

using OverlayRenderCallback = std::function<void(const OverlayRenderTarget&)>;

/// Live presentation latency & swapchain telemetry exposed to the Guest HUD and tests.
struct RendererStats {
    double lastPresentSubmitMs{0.0};
    double lastGpuShaderMs{0.0};
    double lastFrameIntervalMs{0.0};
    double frameTimeJitterMs{0.0};
    std::uint64_t presentedFrames{0};
    std::uint64_t resizeCount{0};
    VideoScalingMode activeScalingMode{VideoScalingMode::Native1to1};
    FramePacingMode activeFramePacingMode{FramePacingMode::ImmediateVrr};
    bool exactPixelBypassActive{false};
    bool gpuCursorRendered{false};
    bool tearingActive{false};
    bool hdr10Active{false};
    bool exclusiveFullscreenActive{false};
    bool blanked{false};
    float contentX{0.0F};
    float contentY{0.0F};
    float contentWidth{0.0F};
    float contentHeight{0.0F};
};

/// Platform-independent zero-copy GPU video presenter (Direct3D 11/12 / Vulkan / Metal).
class IVideoRenderer {
public:
    virtual ~IVideoRenderer() = default;

    IVideoRenderer(const IVideoRenderer&) = delete;
    IVideoRenderer& operator=(const IVideoRenderer&) = delete;
    IVideoRenderer(IVideoRenderer&&) = delete;
    IVideoRenderer& operator=(IVideoRenderer&&) = delete;

    [[nodiscard]] virtual core::Status initialize(core::NativeWindowHandle window,
                                                  core::NativeGpuDeviceHandle gpuDevice,
                                                  const VideoRendererConfig& config) = 0;

    [[nodiscard]] virtual core::Status resize(std::uint32_t width, std::uint32_t height) = 0;

    [[nodiscard]] virtual core::Status present(const core::GpuVideoFrame& frame,
                                               const PresentHints& hints) = 0;

    /// Immediately clears the swapchain backbuffer to pure black and presents (used on disconnect
    /// or ViewScreen permission revocation so zero stale Host frames remain visible).
    [[nodiscard]] virtual core::Status presentBlank(const PresentHints& hints) {
        (void)hints;
        return {};
    }

    /// Toggles DXGI exclusive fullscreen state on the embedded swapchain.
    [[nodiscard]] virtual core::Status setExclusiveFullscreen(bool enabled) {
        (void)enabled;
        return {};
    }

    virtual void updateCursor(const core::CursorMetadata& cursor) noexcept = 0;

    /// Uploads a Host-captured BGRA32 cursor sprite into VRAM (deduplicated by shapeHash) for
    /// instant same-pass GPU hardware cursor overlay rendering.
    virtual void updateCursorShape(const core::CursorShapeData& shape) noexcept {
        (void)shape;
    }

    /// Live-switches scaling mode (1:1 Native / Integer / Lanczos-2 / Bilinear) with zero drop.
    virtual void setScalingMode(VideoScalingMode mode) noexcept {
        (void)mode;
    }

    /// Live-switches frame pacing mode (Immediate VRR vs Smooth Fixed-Refresh).
    virtual void setFramePacingMode(FramePacingMode mode, double targetRefreshHz = 0.0) noexcept {
        (void)mode;
        (void)targetRefreshHz;
    }

    /// Registers an optional overlay callback rendered into the active backbuffer before flip.
    virtual void setOverlayCallback(OverlayRenderCallback callback) {
        (void)callback;
    }

    [[nodiscard]] virtual RendererStats stats() const noexcept {
        return {};
    }

    virtual void shutdown() noexcept = 0;

protected:
    IVideoRenderer() = default;
};

} // namespace remoteplay::media
