#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/media/FidelityProfiles.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"

#include <cstdint>
#include <string>

namespace remoteplay::media {

/// Complete deterministically negotiated Host + Guest media pipeline configuration.
struct NegotiatedPipelineConfig {
    FidelityPreset activePreset{FidelityPreset::BitExactLossless};
    core::VideoProfile videoProfile{};
    core::AudioProfile audioProfile{};
    ColorProcessConfig hostColorProcessConfig{};
    VideoRendererConfig guestRendererConfig{};
    bool hdr10PassthroughActive{false};
    bool softwareDecodeActive{false};
    bool degradedFromPreferred{false};
    bool hardwareMismatchDetected{false};
    std::string explanation{};
};

/// Builds a wire HostCapabilitiesOffer from local Host display, probed hardware encoder,
/// audio capabilities, and active QualityPolicy.
[[nodiscard]] protocol::HostCapabilitiesOffer
buildHostCapabilitiesOffer(const core::SessionId& sessionId, const core::DeviceId& hostDeviceId,
                           const DisplayOutputInfo& display, const EncoderCapabilities& encoderCaps,
                           const protocol::AudioCapabilityWire& audioCaps,
                           const core::QualityPolicy& policy, std::uint32_t maxBandwidthKbps = 0U);

/// Builds a wire GuestCapabilitiesResponse from local Guest display, probed hardware decoder,
/// audio capabilities, and Guest QualityPolicy preference.
[[nodiscard]] protocol::GuestCapabilitiesResponse buildGuestCapabilitiesResponse(
    const core::SessionId& sessionId, const core::DeviceId& guestDeviceId,
    const DisplayOutputInfo& guestDisplay, const DecoderCapabilities& decoderCaps,
    const protocol::AudioCapabilityWire& audioCaps, const core::QualityPolicy& policy);

/// Deterministically intersects Host encoder/display capabilities with Guest decoder/display
/// capabilities and resolves the highest-fidelity zero-copy pipeline matching QualityPolicy.
///
/// Guarantees:
/// - Automatically selects BitExactLossless or VisuallyLossless_444_10bit whenever both sides
///   support it.
/// - Never silently degrades below the effective QualityPolicy minimumTier (returns
///   ErrorCode::Unsupported with a concrete explanation instead).
/// - Surfaces an explicit human-readable explanation whenever a hardware mismatch forces a
///   different codec, chroma subsampling, HDR->SDR fallback, or opt-in software decode.
[[nodiscard]] core::Result<NegotiatedPipelineConfig>
negotiateSessionFidelity(const protocol::HostCapabilitiesOffer& host,
                         const protocol::GuestCapabilitiesResponse& guest);

/// Populates a wire NegotiatedConfigCommit from a NegotiatedPipelineConfig.
[[nodiscard]] protocol::NegotiatedConfigCommit
toNegotiatedConfigCommit(const core::SessionId& sessionId, std::uint32_t reconfigureEpoch,
                         const NegotiatedPipelineConfig& config);

/// Reconstructs the Guest VideoRendererConfig from a received NegotiatedConfigCommit.
[[nodiscard]] VideoRendererConfig
buildGuestRendererConfig(const protocol::NegotiatedConfigCommit& commit,
                         const DisplayOutputInfo& guestDisplay,
                         const core::QualityPolicy& guestPolicy);

} // namespace remoteplay::media
