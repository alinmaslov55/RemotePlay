#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/SecureMemory.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace remoteplay::security {

inline constexpr std::size_t kX25519KeyBytes = 32U;
inline constexpr std::size_t kPairingNonceBytes = 32U;
inline constexpr std::size_t kPairingMacBytes = 32U;
inline constexpr std::size_t kReconnectNonceBytes = 16U;

/// Message 1 (Guest -> Host): Ephemeral X25519 key + pairing-code-bound HMAC commitment +
/// Ed25519 signature. The plaintext pairing code is NEVER transmitted on the wire.
struct PairInitMessage {
    DevicePublicIdentity guestIdentity{};
    std::string guestDeviceName{};
    std::array<std::uint8_t, kX25519KeyBytes> guestEphemeralX25519Pub{};
    std::array<std::uint8_t, kPairingNonceBytes> guestNonce{};
    std::array<std::uint8_t, kPairingMacBytes> codeCommitment{};
    std::array<std::uint8_t, kEd25519SignatureBytes> guestSignature{};
};

/// Message 2 (Host -> Guest): Ephemeral X25519 key + mutual key-confirmation MAC + Ed25519 sig.
struct PairResponseMessage {
    bool accepted{false};
    core::ErrorCode errorCode{core::ErrorCode::Ok};
    std::string rejectReason{};
    DevicePublicIdentity hostIdentity{};
    std::string hostDeviceName{};
    std::array<std::uint8_t, kX25519KeyBytes> hostEphemeralX25519Pub{};
    std::array<std::uint8_t, kPairingNonceBytes> hostNonce{};
    std::array<std::uint8_t, kPairingMacBytes> hostConfirmationMac{};
    std::array<std::uint8_t, kEd25519SignatureBytes> hostSignature{};
};

/// Move-only Guest pairing session holding ephemeral X25519 private key & normalized code in RAM.
struct GuestPairingState {
    PairInitMessage initMessage{};
    SecureByteBuffer guestEphemeralX25519Priv{};
    SecureString normalizedCode{};
};

/// Result returned on Host side after verifying a Guest PairInitMessage.
struct HostPairingOutcome {
    PairResponseMessage response{};
    std::optional<DevicePublicIdentity> pairedGuest{};
    std::string pairedGuestName{};
};

/// Fresh timestamped Ed25519 proof enabling one-click reconnect for a previously trusted Guest
/// without requiring a new pairing code (replay-protected via nonce + timestamp skew window).
struct TrustedReconnectProof {
    core::DeviceId guestDeviceId{};
    core::DeviceId hostDeviceId{};
    std::string guestDtlsFingerprintSha256{};
    std::int64_t timestampUnixSec{0};
    std::array<std::uint8_t, kReconnectNonceBytes> nonce{};
    std::array<std::uint8_t, kEd25519SignatureBytes> signature{};

    [[nodiscard]] bool operator==(const TrustedReconnectProof&) const noexcept = default;
};

/// Authenticated key exchange bound to an expiring single-use pairing code (X25519 + HKDF-SHA256
/// + HMAC-SHA256 + Ed25519), immune to active MitM by a compromised signaling server.
class PairingHandshake final {
public:
    /// Guest Step 1: Creates PairInitMessage and ephemeral X25519 state for the entered code.
    [[nodiscard]] static core::Result<GuestPairingState>
    beginGuestPairing(const DeviceIdentity& guestIdentity, std::string_view guestDeviceName,
                      std::string_view pairingCode);

    /// Host Step 2: Verifies Guest's Ed25519 DTLS binding, signature, and active single-use
    /// pairing code commitment; atomically consumes the code on success and builds PairResponse.
    [[nodiscard]] static HostPairingOutcome
    processHostPairing(const DeviceIdentity& hostIdentity, std::string_view hostDeviceName,
                       PairingCodeManager& codeManager, const PairInitMessage& init,
                       std::optional<std::int64_t> nowUsOverride = std::nullopt);

    /// Guest Step 3: Verifies Host's Ed25519 DTLS binding, signature, and X25519+code key
    /// confirmation MAC, returning the authenticated Host public identity (and wiping secrets).
    [[nodiscard]] static core::Result<DevicePublicIdentity>
    completeGuestPairing(GuestPairingState& state, const PairResponseMessage& response);

    /// Builds a fresh Ed25519-signed TrustedReconnectProof for one-click trusted reconnect.
    [[nodiscard]] static core::Result<TrustedReconnectProof>
    createTrustedReconnectProof(const DeviceIdentity& guestIdentity,
                                const core::DeviceId& hostDeviceId,
                                std::optional<std::int64_t> nowUnixSecOverride = std::nullopt);

    /// Verifies a TrustedReconnectProof's timestamp skew, DTLS fingerprint pin, and Ed25519 sig.
    [[nodiscard]] static core::Status
    verifyTrustedReconnectProof(const TrustedReconnectProof& proof,
                                const core::DeviceId& expectedHostDeviceId,
                                std::string_view expectedGuestDtlsFingerprintSha256,
                                std::optional<std::int64_t> nowUnixSecOverride = std::nullopt,
                                std::int64_t maxSkewSec = 60);
};

} // namespace remoteplay::security
