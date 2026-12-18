#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/NativeHandles.hpp"

#include <cstdint>
#include <optional>

namespace remoteplay::media {

struct EncoderCapabilities {
    bool supportsH264{false};
    bool supportsHevc{false};
    bool supportsAv1{false};
    bool supports444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    bool supportsDirectBgraInput{false};
    bool supportsReferenceInvalidation{false};
    std::uint32_t maxWidth{3840};
    std::uint32_t maxHeight{2160};
};

struct EncodeHints {
    bool forceIdr{false};
    std::optional<std::uint64_t> invalidateFrameIndex{};
};

using EncodedPacketCallback = core::FunctionRef<void(const core::EncodedVideoPacket&)>;

/// Platform-independent zero-copy hardware video encoder interface (NVENC / AMF / QSV / VA-API).
class IVideoEncoder {
public:
    virtual ~IVideoEncoder() = default;

    IVideoEncoder(const IVideoEncoder&) = delete;
    IVideoEncoder& operator=(const IVideoEncoder&) = delete;
    IVideoEncoder(IVideoEncoder&&) = delete;
    IVideoEncoder& operator=(IVideoEncoder&&) = delete;

    [[nodiscard]] virtual core::Status initialize(core::NativeGpuDeviceHandle gpuDevice,
                                                  const core::VideoProfile& profile) = 0;

    [[nodiscard]] virtual EncoderCapabilities capabilities() const noexcept = 0;

    [[nodiscard]] virtual core::Status encode(const core::GpuVideoFrame& frame,
                                              const EncodeHints& hints,
                                              EncodedPacketCallback onPacket) = 0;

    [[nodiscard]] virtual core::Status reconfigure(const core::VideoProfile& profile) = 0;
    virtual void requestIdr() noexcept = 0;
    virtual void invalidateReferenceFrame(std::uint64_t frameIndex) noexcept = 0;
    virtual void shutdown() noexcept = 0;

protected:
    IVideoEncoder() = default;
};

} // namespace remoteplay::media
