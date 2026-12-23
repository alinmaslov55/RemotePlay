#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace remoteplay::media {

/// Authoritative physical monitor & owning GPU adapter metadata.
struct DisplayOutputInfo {
    std::uint32_t monitorIndex{0};
    std::uint32_t adapterIndex{0};
    std::uint32_t outputIndexOnAdapter{0};
    std::string monitorName{};
    std::string adapterName{};
    std::uint32_t adapterVendorId{0};
    std::uint32_t width{0};
    std::uint32_t height{0};
    std::uint32_t refreshRateNum{60000};
    std::uint32_t refreshRateDen{1000};
    std::int32_t desktopLeft{0};
    std::int32_t desktopTop{0};
    core::ColorSpaceInfo colorSpace{core::ColorSpaceInfo::sdrBt709Full444()};
    bool isPrimary{false};
};

/// Single authoritative GPU context owning one hardware device bound to the exact adapter
/// driving a target monitor. Shared directly across Capture -> GPU CSC -> Hardware Encode
/// (or Decode -> Render) to eliminate cross-device IDXGIKeyedMutex stalls.
class IGpuContext {
public:
    virtual ~IGpuContext() = default;

    IGpuContext(const IGpuContext&) = delete;
    IGpuContext& operator=(const IGpuContext&) = delete;
    IGpuContext(IGpuContext&&) = delete;
    IGpuContext& operator=(IGpuContext&&) = delete;

    /// Enumerates all attached desktop monitors across all hardware GPU adapters.
    [[nodiscard]] virtual core::Result<std::vector<DisplayOutputInfo>>
    enumerateDisplays() const = 0;

    /// Initializes the authoritative GPU device bound to the adapter owning `monitorIndex`.
    [[nodiscard]] virtual core::Status initializeForMonitor(std::uint32_t monitorIndex) = 0;

    /// Initializes an authoritative GPU device directly on physical DXGI adapter `adapterIndex`
    /// (e.g., a discrete dGPU without an attached monitor on hybrid laptops).
    [[nodiscard]] virtual core::Status initializeForAdapter(std::uint32_t adapterIndex) = 0;

    /// Initializes the highest-capability hardware decode/render GPU adapter (preferring a
    /// discrete NVIDIA GPU with 4:4:4/lossless NVDEC on hybrid Optimus laptops) while retaining
    /// the real physical resolution & HDR10 color metadata of `displayMonitorIndex`.
    [[nodiscard]] virtual core::Status
    initializeBestDecodeAdapter(std::uint32_t displayMonitorIndex = 0U) {
        return initializeForMonitor(displayMonitorIndex);
    }

    [[nodiscard]] virtual core::NativeGpuDeviceHandle nativeDevice() const noexcept = 0;
    [[nodiscard]] virtual const DisplayOutputInfo& activeDisplay() const noexcept = 0;
    [[nodiscard]] virtual bool isInitialized() const noexcept = 0;
    [[nodiscard]] virtual bool isDeviceRemoved() const noexcept {
        return false;
    }

    virtual void shutdown() noexcept = 0;

protected:
    IGpuContext() = default;
};

/// Creates the platform-native GPU context (Direct3D 11 / DXGI 1.6 on Windows).
[[nodiscard]] std::unique_ptr<IGpuContext> createPlatformGpuContext();

} // namespace remoteplay::media
