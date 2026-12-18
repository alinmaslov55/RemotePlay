#include "remoteplay/ui/SdlDxgiOverlayHost.hpp"

#include "remoteplay/core/Logging.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <windows.h>
#include <d3d11.h>

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_sdl3.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {

core::Result<core::NativeWindowHandle> extractNativeWindowHandle(SDL_Window* window) {
    if (window == nullptr) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "SDL_Window pointer must not be null");
    }

    const SDL_PropertiesID props = SDL_GetWindowProperties(window);
    if (props == 0U) {
        return core::makeError(core::ErrorCode::RendererError,
                               "SDL_GetWindowProperties returned 0");
    }

    void* hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    if (hwnd == nullptr) {
        return core::makeError(core::ErrorCode::RendererError,
                               "Failed to extract Win32 HWND from SDL3 window properties");
    }

    return core::NativeWindowHandle{hwnd, core::WindowBackend::Win32Hwnd};
}

ImGuiD3D11Overlay::~ImGuiD3D11Overlay() {
    shutdown();
}

core::Status ImGuiD3D11Overlay::initialize(SDL_Window* window,
                                           core::NativeGpuDeviceHandle gpuDevice) {
    shutdown();

    if (window == nullptr) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "ImGuiD3D11Overlay requires a valid SDL_Window");
    }
    if (!gpuDevice.valid() || gpuDevice.backend != core::GpuBackend::D3D11) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "ImGuiD3D11Overlay requires a valid D3D11 GPU device handle");
    }

    auto* d3dDevice = static_cast<ID3D11Device*>(gpuDevice.device);
    auto* d3dContext = static_cast<ID3D11DeviceContext*>(gpuDevice.immediateContext);
    if (d3dContext == nullptr) {
        d3dDevice->GetImmediateContext(&d3dContext);
        ownedContext_ = d3dContext;
    }
    if (d3dContext == nullptr) {
        return core::makeError(core::ErrorCode::RendererError,
                               "Failed to acquire ID3D11DeviceContext for ImGuiD3D11Overlay");
    }

    IMGUI_CHECKVERSION();
    context_ = ImGui::CreateContext();
    if (context_ == nullptr) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError, "ImGui::CreateContext failed");
    }
    ImGui::SetCurrentContext(context_);

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    ImGui::StyleColorsDark();

    if (!ImGui_ImplSDL3_InitForD3D(window)) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError, "ImGui_ImplSDL3_InitForD3D failed");
    }
    sdl3Initialized_ = true;

    if (!ImGui_ImplDX11_Init(d3dDevice, d3dContext)) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError, "ImGui_ImplDX11_Init failed");
    }
    dx11Initialized_ = true;

    initialized_ = true;
    renderedFrames_ = 0;

    RP_LOG_INFO(core::LogCategory::Ui,
                "ImGuiD3D11Overlay initialized (same-pass DX11 + SDL3, ImGui {})",
                ImGui::GetVersion());
    return {};
}

bool ImGuiD3D11Overlay::processEvent(const SDL_Event* event) noexcept {
    if (!initialized_ || event == nullptr || context_ == nullptr) {
        return false;
    }
    ImGui::SetCurrentContext(context_);
    return ImGui_ImplSDL3_ProcessEvent(event);
}

void ImGuiD3D11Overlay::beginFrame() {
    if (!initialized_ || context_ == nullptr) {
        return;
    }
    ImGui::SetCurrentContext(context_);
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    frameBegun_ = true;
}

void ImGuiD3D11Overlay::renderInActivePass(const media::OverlayRenderTarget& target) {
    if (!initialized_ || context_ == nullptr) {
        return;
    }
    if (!frameBegun_) {
        return;
    }

    ImGui::SetCurrentContext(context_);
    ImGui::Render();
    frameBegun_ = false;

    if (target.nativeContext != nullptr && target.renderTargetView != nullptr) {
        auto* ctx = static_cast<ID3D11DeviceContext*>(target.nativeContext);
        auto* rtv = static_cast<ID3D11RenderTargetView*>(target.renderTargetView);
        ctx->OMSetRenderTargets(1U, &rtv, nullptr);
    }

    if (ImDrawData* drawData = ImGui::GetDrawData(); drawData != nullptr) {
        ImGui_ImplDX11_RenderDrawData(drawData);
        ++renderedFrames_;
    }
}

void ImGuiD3D11Overlay::shutdown() noexcept {
    if (context_ != nullptr) {
        ImGui::SetCurrentContext(context_);
        if (frameBegun_) {
            ImGui::EndFrame();
            frameBegun_ = false;
        }
        if (dx11Initialized_) {
            ImGui_ImplDX11_Shutdown();
            dx11Initialized_ = false;
        }
        if (sdl3Initialized_) {
            ImGui_ImplSDL3_Shutdown();
            sdl3Initialized_ = false;
        }
        ImGui::DestroyContext(context_);
        context_ = nullptr;
    }

    if (ownedContext_ != nullptr) {
        static_cast<ID3D11DeviceContext*>(ownedContext_)->Release();
        ownedContext_ = nullptr;
    }

    initialized_ = false;
    frameBegun_ = false;
}

} // namespace remoteplay::ui
