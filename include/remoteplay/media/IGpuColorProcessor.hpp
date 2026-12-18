#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <memory>

namespace remoteplay::media {

/// GPU resampling filter applied only when outputWidth/outputHeight differ from input resolution.
enum class ScalingFilter : std::uint8_t {
    None = 0,     ///< Native 1:1 exact pixel pass-through
    Bicubic = 1,  ///< Catmull-Rom bicubic GPU filter
    Lanczos3 = 2, ///< High-precision 6-tap Lanczos-3 GPU filter
};

/// Configuration for zero-copy VRAM color-space conversion and scaling.
struct ColorProcessConfig {
    std::uint32_t outputWidth{0};  ///< 0 = native 1:1 input width
    std::uint32_t outputHeight{0}; ///< 0 = native 1:1 input height
    core::PixelFormat outputFormat{core::PixelFormat::Yuv444P8};
    core::ColorSpaceInfo outputColorSpace{core::ColorSpaceInfo::sdrBt709Full444()};
    ScalingFilter scalingFilter{ScalingFilter::Lanczos3};
    bool allowDirectNvencBypass{true}; ///< 0.0 ms bypass when input BGRA8/RGB10A2 matches target

    [[nodiscard]] constexpr bool operator==(const ColorProcessConfig&) const noexcept = default;
};

/// Zero-copy VRAM result of GPU pre-processing (1, 2, or 3 GPU plane surfaces).
struct ProcessedGpuFrame {
    core::GpuVideoFrame frame{};           ///< Packed output or planar Y surface
    core::NativeGpuTextureHandle plane1{}; ///< UV (NV12/P010) or U (YUV444P8/10)
    core::NativeGpuTextureHandle plane2{}; ///< V (YUV444P8/10)
    bool bypassedShader{false};            ///< True when Direct NVENC BGRA8/ABGR10 bypass ran
};

/// Platform-independent zero-copy GPU color-space converter & scaler operating strictly in VRAM.
class IGpuColorProcessor {
public:
    virtual ~IGpuColorProcessor() = default;

    IGpuColorProcessor(const IGpuColorProcessor&) = delete;
    IGpuColorProcessor& operator=(const IGpuColorProcessor&) = delete;
    IGpuColorProcessor(IGpuColorProcessor&&) = delete;
    IGpuColorProcessor& operator=(IGpuColorProcessor&&) = delete;

    [[nodiscard]] virtual core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                                                  const ColorProcessConfig& config) = 0;

    [[nodiscard]] virtual core::Result<ProcessedGpuFrame>
    process(const core::GpuVideoFrame& input) = 0;

    [[nodiscard]] virtual core::Status reconfigure(const ColorProcessConfig& config) = 0;

    /// Returns the most recent measured GPU compute execution time in microseconds (0.0 on bypass).
    [[nodiscard]] virtual double lastGpuExecutionTimeUs() const noexcept = 0;

    virtual void shutdown() noexcept = 0;

protected:
    IGpuColorProcessor() = default;
};

/// Creates the platform-native zero-copy GPU color processor (D3D11 HLSL compute on Windows).
[[nodiscard]] std::unique_ptr<IGpuColorProcessor> createPlatformGpuColorProcessor();

} // namespace remoteplay::media
