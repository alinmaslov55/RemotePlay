#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace remoteplay::media {

/// Startup hardware GPU capability registry enumerating real per-adapter video encoding
/// capabilities (H.264, HEVC, AV1, 4:4:4, 10-bit, lossless QP=0, direct BGRA, RPI, max res/FPS).
class EncoderCapabilityRegistry {
public:
    EncoderCapabilityRegistry() = default;

    /// Probes all physical hardware GPU adapters on the system and caches the results.
    /// Driver quirks on individual adapters are isolated and never crash the application.
    [[nodiscard]] core::Result<std::vector<AdapterEncoderProfile>> probeAllAdapters();

    [[nodiscard]] std::span<const AdapterEncoderProfile> adapters() const noexcept {
        return adapters_;
    }

    [[nodiscard]] const AdapterEncoderProfile*
    findByAdapterLuid(std::int32_t luidHigh, std::uint32_t luidLow) const noexcept;

    /// Selects the highest-fidelity hardware encoder adapter available (ranking lossless + 4:4:4
    /// + 10-bit + AV1/HEVC hardware silicon first). Returns nullptr if no hardware encoder exists.
    [[nodiscard]] const AdapterEncoderProfile* selectBestHardwareEncoder() const noexcept;

private:
    std::vector<AdapterEncoderProfile> adapters_{};
};

} // namespace remoteplay::media
