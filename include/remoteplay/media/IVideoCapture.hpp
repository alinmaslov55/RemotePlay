#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <optional>

namespace remoteplay::media {

struct VideoCaptureConfig {
    std::uint32_t monitorIndex{0};
    bool captureCursorMetadata{true};
    bool excludeSelfWindows{true};
    bool useInternalTextureRing{
        true
    }; ///< True: GPU-only copy to 3-slot VRAM ring & release DWM immediately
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
    /// Returns std::nullopt on normal idle timeout (zero heap allocations); Error on failure.
    [[nodiscard]] virtual core::Result<std::optional<core::GpuVideoFrame>>
    acquireFrame(std::uint32_t timeoutUs) = 0;

    /// Releases the currently acquired frame back to the OS compositor.
    virtual void releaseFrame() noexcept = 0;

    [[nodiscard]] virtual core::CursorMetadata latestCursor() const noexcept = 0;
    [[nodiscard]] virtual core::ColorSpaceInfo outputColorSpace() const noexcept = 0;

    virtual void shutdown() noexcept = 0;

protected:
    IVideoCapture() = default;
};

} // namespace remoteplay::media
