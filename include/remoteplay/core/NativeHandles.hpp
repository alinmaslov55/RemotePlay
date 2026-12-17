#pragma once

#include "remoteplay/core/MediaTypes.hpp"

#include <cstdint>

namespace remoteplay::core {

enum class WindowBackend : std::uint8_t {
    None = 0,
    Win32Hwnd,
    WaylandSurface,
    X11Window,
    CocoaNSView,
};

enum class GpuBackend : std::uint8_t {
    None = 0,
    D3D11,
    D3D12,
    Vulkan,
    Metal,
};

/// Opaque native window handle (isolates HWND / wl_surface / NSView from public headers).
struct NativeWindowHandle {
    void* ptr{nullptr};
    WindowBackend backend{WindowBackend::None};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return ptr != nullptr && backend != WindowBackend::None;
    }
};

/// Opaque native GPU device handle shared across capture/encode or decode/render.
struct NativeGpuDeviceHandle {
    void* device{nullptr};
    void* immediateContext{nullptr};
    GpuBackend backend{GpuBackend::None};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return device != nullptr && backend != GpuBackend::None;
    }
};

/// Opaque GPU-resident texture surface for zero-copy VRAM pipeline handoffs.
struct NativeGpuTextureHandle {
    void* texture{nullptr};
    std::uint32_t subresourceIndex{0};
    GpuBackend backend{GpuBackend::None};
    PixelFormat pixelFormat{PixelFormat::Unknown};
    std::uint32_t width{0};
    std::uint32_t height{0};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return texture != nullptr && backend != GpuBackend::None && width > 0 && height > 0;
    }
};

/// Opaque GPU timeline fence handle for asynchronous GPU synchronization.
struct NativeFenceHandle {
    void* fence{nullptr};
    std::uint64_t value{0};

    [[nodiscard]] constexpr bool valid() const noexcept {
        return fence != nullptr;
    }
};

} // namespace remoteplay::core
