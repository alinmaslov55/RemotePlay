#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <functional>

namespace remoteplay::media {

struct VideoRendererConfig {
    std::uint32_t viewportWidth{1920};
    std::uint32_t viewportHeight{1080};
    bool allowTearingVrr{true};
    bool requireNative1to1{true};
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
    std::uint64_t presentedFrames{0};
    std::uint64_t resizeCount{0};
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
