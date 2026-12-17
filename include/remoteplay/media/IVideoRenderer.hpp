#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>

namespace remoteplay::media {

struct VideoRendererConfig {
    std::uint32_t viewportWidth{1920};
    std::uint32_t viewportHeight{1080};
    bool allowTearingVrr{true};
    bool requireNative1to1{true};
    bool enableHdr10{false};
};

struct PresentHints {
    bool allowTearing{true};
    bool renderOverlayHud{true};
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

    virtual void updateCursor(const core::CursorMetadata& cursor) noexcept = 0;
    virtual void shutdown() noexcept = 0;

protected:
    IVideoRenderer() = default;
};

} // namespace remoteplay::media
