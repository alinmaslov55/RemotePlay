#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/NativeHandles.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"

#include <cstdint>

struct SDL_Window;
union SDL_Event;
struct ImGuiContext;

namespace remoteplay::ui {

/// Extracts the native OS window handle (Win32 HWND) from an SDL3 window so D3D11VideoRenderer
/// can drive a native Flip-Model DXGI swapchain directly inside the SDL3 window with zero extra
/// copies.
[[nodiscard]] core::Result<core::NativeWindowHandle> extractNativeWindowHandle(SDL_Window* window);

/// Same-pass Dear ImGui Direct3D 11 overlay host rendered directly into the active Flip-Model
/// backbuffer right after the video shader pass and right before IDXGISwapChain::Present().
class ImGuiD3D11Overlay final {
public:
    ImGuiD3D11Overlay() = default;
    ~ImGuiD3D11Overlay();

    ImGuiD3D11Overlay(const ImGuiD3D11Overlay&) = delete;
    ImGuiD3D11Overlay& operator=(const ImGuiD3D11Overlay&) = delete;
    ImGuiD3D11Overlay(ImGuiD3D11Overlay&&) = delete;
    ImGuiD3D11Overlay& operator=(ImGuiD3D11Overlay&&) = delete;

    [[nodiscard]] core::Status initialize(SDL_Window* window,
                                          core::NativeGpuDeviceHandle gpuDevice);

    bool processEvent(const SDL_Event* event) noexcept;

    /// Begins a new Dear ImGui frame; callers emit ImGui widgets between beginFrame() and
    /// present().
    void beginFrame();

    /// Renders ImGui draw data into the active backbuffer bound by D3D11VideoRenderer before flip.
    void renderInActivePass(const media::OverlayRenderTarget& target);

    void shutdown() noexcept;

    [[nodiscard]] bool isInitialized() const noexcept {
        return initialized_;
    }

    [[nodiscard]] std::uint64_t renderedOverlayFrames() const noexcept {
        return renderedFrames_;
    }

private:
    ImGuiContext* context_{nullptr};
    void* ownedContext_{nullptr};
    bool sdl3Initialized_{false};
    bool dx11Initialized_{false};
    bool frameBegun_{false};
    bool initialized_{false};
    std::uint64_t renderedFrames_{0};
};

} // namespace remoteplay::ui
