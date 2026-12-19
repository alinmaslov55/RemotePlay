#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace remoteplay::security {

/// Normalizes a SHA-256 certificate fingerprint to uppercase colon-separated hex (`AA:BB:...`).
/// Returns empty string if malformed (must decode to exactly 32 SHA-256 bytes).
[[nodiscard]] std::string normalizeSha256Fingerprint(std::string_view rawFingerprint);

/// Constant-time comparison of two SHA-256 certificate fingerprints (case-insensitive).
/// Returns false if either fingerprint is malformed or does not match.
[[nodiscard]] bool constantTimeFingerprintEquals(std::string_view expectedSha256,
                                                 std::string_view actualSha256) noexcept;

/// Thread-safe certificate pinning registry mapping trusted peer DeviceIds to their pinned
/// DTLS/TLS X.509 SHA-256 fingerprints. Enforces fail-closed MitM detection.
class CertificatePinStore final {
public:
    CertificatePinStore() = default;
    ~CertificatePinStore() = default;

    CertificatePinStore(const CertificatePinStore&) = delete;
    CertificatePinStore& operator=(const CertificatePinStore&) = delete;

    /// Pins a peer's DTLS/TLS SHA-256 fingerprint after verifying its format.
    [[nodiscard]] core::Status pinFingerprint(const core::DeviceId& peerDeviceId,
                                              std::string_view dtlsFingerprintSha256);

    /// Verifies the peer's Ed25519 DTLS certificate binding proof and pins its fingerprint.
    [[nodiscard]] core::Status pinVerifiedIdentity(const DevicePublicIdentity& peer);

    /// Removes a pinned peer entry (e.g. when user revokes trust for a device).
    void unpin(const core::DeviceId& peerDeviceId);

    [[nodiscard]] std::optional<std::string>
    pinnedFingerprint(const core::DeviceId& peerDeviceId) const;

    /// Verifies `observedFingerprintSha256` against the pinned entry for `peerDeviceId`.
    /// Fails closed with ErrorCode::AuthFailed on unknown peer or any fingerprint mismatch.
    [[nodiscard]] core::Status verifyPinned(const core::DeviceId& peerDeviceId,
                                            std::string_view observedFingerprintSha256) const;

private:
    mutable std::mutex mutex_{};
    std::unordered_map<core::DeviceId, std::string> pins_{};
};

} // namespace remoteplay::security
