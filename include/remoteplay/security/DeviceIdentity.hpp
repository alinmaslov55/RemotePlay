#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/security/SecureKeystore.hpp"
#include "remoteplay/security/SecureMemory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::security {

inline constexpr std::size_t kEd25519PrivateKeyBytes = 32U;
inline constexpr std::size_t kEd25519PublicKeyBytes = 32U;
inline constexpr std::size_t kEd25519SignatureBytes = 64U;
inline constexpr std::string_view kDefaultIdentityKeySlot = "device_identity";

/// Public, shareable cryptographic identity safe to advertise, display in UI, or log.
struct DevicePublicIdentity {
    core::DeviceId deviceId{};           ///< Raw 32-byte Ed25519 public key
    std::string dtlsCertificatePem{};    ///< Persistent self-signed X.509 v3 PEM certificate
    std::string dtlsFingerprintSha256{}; ///< Uppercase colon-separated SHA-256 fingerprint
    std::string visualFingerprint{}; ///< Human-verifiable Crockford Base32 (XXXX-XXXX-XXXX-XXXX)
    std::array<std::uint8_t, kEd25519SignatureBytes>
        dtlsBindingSignature{}; ///< Ed25519 signature binding DTLS cert to DeviceId

    [[nodiscard]] bool operator==(const DevicePublicIdentity&) const noexcept = default;
};

/// Move-only persistent per-device cryptographic identity owning an Ed25519 keypair and a
/// persistent self-signed X.509 v3 DTLS/TLS certificate. All private key material lives strictly
/// in wiped RAM buffers and is persisted exclusively through ISecureKeystore (Windows DPAPI).
class DeviceIdentity final {
public:
    DeviceIdentity() = default;
    ~DeviceIdentity() = default;

    DeviceIdentity(const DeviceIdentity&) = delete;
    DeviceIdentity& operator=(const DeviceIdentity&) = delete;
    DeviceIdentity(DeviceIdentity&&) noexcept = default;
    DeviceIdentity& operator=(DeviceIdentity&&) noexcept = default;

    /// Loads an existing identity from `keystore` or generates & persists a new Ed25519 + X.509
    /// identity atomically on first launch. Auto-rotates an expiring X.509 cert while keeping the
    /// persistent Ed25519 DeviceId intact.
    [[nodiscard]] static core::Result<DeviceIdentity>
    loadOrCreate(ISecureKeystore& keystore, std::string_view keySlot = kDefaultIdentityKeySlot);

    /// Generates an ephemeral in-memory identity (never persisted). Useful for unit tests.
    [[nodiscard]] static core::Result<DeviceIdentity> generateEphemeral();

    /// Signs `message` with this device's Ed25519 private key.
    [[nodiscard]] core::Result<std::array<std::uint8_t, kEd25519SignatureBytes>>
    sign(std::span<const std::byte> message) const;

    /// Verifies an Ed25519 signature against `signerDeviceId` (raw 32-byte Ed25519 public key).
    [[nodiscard]] static bool
    verifySignature(const core::DeviceId& signerDeviceId, std::span<const std::byte> message,
                    std::span<const std::uint8_t, kEd25519SignatureBytes> signature) noexcept;

    /// Verifies that `peer.dtlsFingerprintSha256` matches `peer.dtlsCertificatePem` AND that
    /// `peer.dtlsBindingSignature` is a valid Ed25519 signature by `peer.deviceId`.
    [[nodiscard]] static bool
    verifyDtlsCertificateBinding(const DevicePublicIdentity& peer) noexcept;

    /// Computes deterministic human-verifiable visual fingerprint (`XXXX-XXXX-XXXX-XXXX`).
    [[nodiscard]] static std::string
    computeVisualFingerprint(const core::DeviceId& deviceId,
                             std::string_view dtlsFingerprintSha256);

    /// Computes colon-separated uppercase SHA-256 fingerprint of an X.509 PEM certificate.
    [[nodiscard]] static core::Result<std::string>
    computeX509Sha256Fingerprint(std::string_view certPem);

    [[nodiscard]] const DevicePublicIdentity& publicIdentity() const noexcept {
        return public_;
    }
    [[nodiscard]] const core::DeviceId& deviceId() const noexcept {
        return public_.deviceId;
    }
    [[nodiscard]] const std::string& dtlsCertificatePem() const noexcept {
        return public_.dtlsCertificatePem;
    }
    [[nodiscard]] const std::string& dtlsFingerprintSha256() const noexcept {
        return public_.dtlsFingerprintSha256;
    }
    [[nodiscard]] const std::string& visualFingerprint() const noexcept {
        return public_.visualFingerprint;
    }

    /// In-memory private key PEM strictly for loading into libdatachannel / OpenSSL SSL_CTX.
    /// NEVER write to disk or log.
    [[nodiscard]] std::string_view dtlsPrivateKeyPemForInMemoryUse() const noexcept {
        return dtlsPrivateKeyPem_.view();
    }

    [[nodiscard]] bool isValid() const noexcept {
        return !public_.deviceId.isZero() && !public_.dtlsCertificatePem.empty() &&
               !dtlsPrivateKeyPem_.empty() && ed25519PrivateKey_.size() == kEd25519PrivateKeyBytes;
    }

private:
    DevicePublicIdentity public_{};
    SecureByteBuffer ed25519PrivateKey_{};
    SecureString dtlsPrivateKeyPem_{};
};

} // namespace remoteplay::security
