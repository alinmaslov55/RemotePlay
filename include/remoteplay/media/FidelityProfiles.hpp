#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"

#include <cstdint>
#include <string>
#include <string_view>

namespace remoteplay::media {

/// The 3 canonical RemotePlay fidelity tiers balancing zero quality loss and hardware support.
enum class FidelityPreset : std::uint8_t {
    BitExactLossless = 0,           ///< QP=0, YUV 4:4:4 / RGB hardware lossless (LAN / fiber)
    VisuallyLossless_444_10bit = 1, ///< 10-bit 4:4:4 HEVC/AV1 low-QP CQP (default high-fidelity)
    ConstrainedHighFidelity = 2,    ///< Explicit WAN high-fidelity fallback under bandwidth cap
};

[[nodiscard]] std::string_view fidelityPresetName(FidelityPreset preset) noexcept;
[[nodiscard]] FidelityPreset fidelityPresetFromQualityTier(core::QualityTier tier) noexcept;
[[nodiscard]] core::QualityTier qualityTierFromFidelityPreset(FidelityPreset preset) noexcept;

/// Resolved Host encoding + GPU pre-processing configuration returned by the profile resolver.
struct ResolvedEncoderProfile {
    FidelityPreset activePreset{FidelityPreset::BitExactLossless};
    core::VideoProfile videoProfile{};
    ColorProcessConfig colorProcessConfig{};
    bool degradedFromPreferred{false};
    std::string degradationReason{};
};

/// Deterministically resolves the highest-fidelity VideoProfile and ColorProcessConfig supported
/// by `caps` while strictly enforcing `policy.minimumTier` (No Silent Degradation guarantee).
[[nodiscard]] core::Result<ResolvedEncoderProfile>
resolveVideoProfile(FidelityPreset preferred, const DisplayOutputInfo& display,
                    const EncoderCapabilities& caps, const core::QualityPolicy& policy,
                    std::uint32_t maxBandwidthKbps = 0);

} // namespace remoteplay::media
