#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::protocol {

/// Explicit 7-state dual-mode session lifecycle state machine.
enum class SessionState : std::uint8_t {
    Idle = 0,
    DiscoveringOrSignaling = 1,
    Handshaking = 2,
    Negotiating = 3,
    Streaming = 4,
    Reconnecting = 5,
    Terminated = 6,
};

[[nodiscard]] std::string_view sessionStateName(SessionState state) noexcept;

/// Returns true iff transitioning directly from `from` to `to` is legal.
[[nodiscard]] bool isValidSessionTransition(SessionState from, SessionState to) noexcept;

/// Thread-safe session state machine enforcing valid transitions and invoking observers
/// strictly outside internal mutexes.
class SessionStateMachine final {
public:
    using StateChangedCallback =
        std::function<void(SessionState from, SessionState to, std::string_view reason)>;

    SessionStateMachine() = default;
    ~SessionStateMachine() = default;

    SessionStateMachine(const SessionStateMachine&) = delete;
    SessionStateMachine& operator=(const SessionStateMachine&) = delete;

    void setStateChangedCallback(StateChangedCallback callback);

    /// Validates and executes a transition to `next`. No-op (returns OK) if already in `next`.
    /// Rejects illegal state jumps with ErrorCode::InvalidArgument.
    [[nodiscard]] core::Status transitionTo(SessionState next, std::string_view reason = {});

    /// Resets from Terminated (or Idle) back to Idle for session reuse.
    [[nodiscard]] core::Status reset() noexcept;

    [[nodiscard]] SessionState currentState() const noexcept;
    [[nodiscard]] std::string lastReason() const;
    [[nodiscard]] std::uint64_t transitionCount() const noexcept;

private:
    mutable std::mutex mutex_{};
    SessionState state_{SessionState::Idle};
    std::string lastReason_{};
    std::uint64_t transitionCount_{0U};
    StateChangedCallback onStateChanged_{};
};

// ---------------------------------------------------------------------------
// Control DataChannel Session Negotiation Sub-Protocol
// Wrapped inside ControlMessageType::SessionCommand (8-byte DataChannel header
// with `flags = static_cast<uint8_t>(SessionCommandKind)`).
// ---------------------------------------------------------------------------

enum class SessionCommandKind : std::uint8_t {
    HostCapabilitiesOffer = 1,
    GuestCapabilitiesResponse = 2,
    NegotiatedConfigCommit = 3,
    NegotiatedConfigAck = 4,
    ReconfigureRequest = 5,
    KeyframeRequest = 6,
};

inline constexpr std::size_t kMaxSessionExplanationBytes = 1024U;
inline constexpr std::size_t kMaxSessionErrorDetailBytes = 512U;

/// Wire representation of per-codec hardware encoder capabilities.
struct CodecCapabilityWire {
    bool supported{false};
    bool supports444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    bool supportsDirectBgraInput{false};
    bool supportsReferenceInvalidation{false};
    bool supportsIntraRefresh{false};
    std::uint32_t maxWidth{0};
    std::uint32_t maxHeight{0};
    std::uint32_t maxFps{0};

    [[nodiscard]] constexpr bool operator==(const CodecCapabilityWire&) const noexcept = default;
};

/// Wire representation of Host/Guest audio pipeline capabilities.
struct AudioCapabilityWire {
    bool supportsRawPcm{true};
    bool supportsOpus{true};
    bool supports24Bit{true};
    bool supportsFloat32{true};
    std::uint8_t maxChannels{2U};
    std::uint32_t maxSampleRateHz{48000U};

    [[nodiscard]] constexpr bool operator==(const AudioCapabilityWire&) const noexcept = default;
};

/// Host -> Guest advertisement of display, hardware encoder, audio, and quality policy.
struct HostCapabilitiesOffer {
    core::SessionId sessionId{};
    core::DeviceId hostDeviceId{};
    std::uint32_t displayWidth{1920U};
    std::uint32_t displayHeight{1080U};
    std::uint32_t refreshRateNumerator{60U};
    std::uint32_t refreshRateDenominator{1U};
    core::ColorSpaceInfo displayColorSpace{core::ColorSpaceInfo::sdrBt709Full444()};
    CodecCapabilityWire h264{};
    CodecCapabilityWire hevc{};
    CodecCapabilityWire av1{};
    AudioCapabilityWire audio{};
    core::QualityPolicy policy{};
    std::uint32_t maxBandwidthKbps{0U}; ///< 0 = unconstrained LAN

    [[nodiscard]] constexpr bool operator==(const HostCapabilitiesOffer&) const noexcept = default;
};

/// Guest -> Host advertisement of display, hardware decoder, audio, and quality preference.
struct GuestCapabilitiesResponse {
    core::SessionId sessionId{};
    core::DeviceId guestDeviceId{};
    std::uint32_t displayWidth{1920U};
    std::uint32_t displayHeight{1080U};
    std::uint32_t refreshRateNumerator{60U};
    std::uint32_t refreshRateDenominator{1U};
    bool displaySupportsHdr10{false};
    bool displaySupports10Bit{false};
    bool displaySupportsVrrTearing{true};
    bool supportsH264{false};
    bool supportsHevc{false};
    bool supportsAv1{false};
    bool supportsH264_444{false};
    bool supportsHevc_444{false};
    bool supportsAv1_444{false};
    bool supports10Bit{false};
    bool supportsBitExactLossless{false};
    bool allowSoftwareFallback{false};
    std::uint32_t maxDecodeWidth{3840U};
    std::uint32_t maxDecodeHeight{2160U};
    AudioCapabilityWire audio{};
    core::QualityPolicy policy{};

    [[nodiscard]] constexpr bool
    operator==(const GuestCapabilitiesResponse&) const noexcept = default;
};

/// Host -> Guest deterministic negotiation outcome & active stream profile commit.
struct NegotiatedConfigCommit {
    core::SessionId sessionId{};
    std::uint32_t reconfigureEpoch{1U};
    bool accepted{false};
    core::QualityTier activeTier{core::QualityTier::BitExactLossless};
    core::VideoProfile videoProfile{};
    core::AudioProfile audioProfile{};
    bool hdr10PassthroughActive{false};
    bool softwareDecodeActive{false};
    bool degradedFromPreferred{false};
    bool hardwareMismatchDetected{false};
    std::string explanation{};

    [[nodiscard]] bool operator==(const NegotiatedConfigCommit&) const noexcept = default;
};

/// Guest -> Host acknowledgement that decoder/renderer initialized for `reconfigureEpoch`.
struct NegotiatedConfigAck {
    core::SessionId sessionId{};
    std::uint32_t reconfigureEpoch{1U};
    bool ready{false};
    std::string errorDetail{};

    [[nodiscard]] bool operator==(const NegotiatedConfigAck&) const noexcept = default;
};

/// Guest/Host -> Host request to re-negotiate policy or trigger immediate IDR recovery.
struct ReconfigureRequest {
    core::SessionId sessionId{};
    std::uint32_t requestedEpoch{0U};
    bool requestIdrOnly{false};
    core::QualityPolicy requestedPolicy{};

    [[nodiscard]] constexpr bool operator==(const ReconfigureRequest&) const noexcept = default;
};

/// Peeks a SessionCommand control message and extracts its SessionCommandKind.
[[nodiscard]] bool peekSessionCommandKind(std::span<const std::byte> in,
                                          SessionCommandKind& outKind) noexcept;

[[nodiscard]] std::size_t serializeHostCapabilitiesOffer(std::span<std::byte> out,
                                                         const HostCapabilitiesOffer& msg) noexcept;
[[nodiscard]] bool parseHostCapabilitiesOffer(std::span<const std::byte> in,
                                              HostCapabilitiesOffer& out) noexcept;

[[nodiscard]] std::size_t
serializeGuestCapabilitiesResponse(std::span<std::byte> out,
                                   const GuestCapabilitiesResponse& msg) noexcept;
[[nodiscard]] bool parseGuestCapabilitiesResponse(std::span<const std::byte> in,
                                                  GuestCapabilitiesResponse& out) noexcept;

[[nodiscard]] std::size_t
serializeNegotiatedConfigCommit(std::span<std::byte> out,
                                const NegotiatedConfigCommit& msg) noexcept;
[[nodiscard]] bool parseNegotiatedConfigCommit(std::span<const std::byte> in,
                                               NegotiatedConfigCommit& out);

[[nodiscard]] std::size_t serializeNegotiatedConfigAck(std::span<std::byte> out,
                                                       const NegotiatedConfigAck& msg) noexcept;
[[nodiscard]] bool parseNegotiatedConfigAck(std::span<const std::byte> in,
                                            NegotiatedConfigAck& out);

[[nodiscard]] std::size_t serializeReconfigureRequest(std::span<std::byte> out,
                                                      const ReconfigureRequest& msg) noexcept;
[[nodiscard]] bool parseReconfigureRequest(std::span<const std::byte> in,
                                           ReconfigureRequest& out) noexcept;

} // namespace remoteplay::protocol
