#include "remoteplay/security/CertificatePinning.hpp"

#include "remoteplay/core/Logging.hpp"

#include <array>
#include <cctype>
#include <cstdint>

namespace remoteplay::security {

namespace {

[[nodiscard]] int hexNibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    return -1;
}

[[nodiscard]] bool decodeSha256Bytes(std::string_view raw,
                                     std::array<std::uint8_t, 32>& out) noexcept {
    std::size_t byteIdx = 0U;
    int highNibble = -1;
    for (const char ch : raw) {
        if (ch == ':' || ch == ' ' || ch == '-') {
            if (highNibble != -1) {
                return false; // odd nibble before separator
            }
            continue;
        }
        const int nib = hexNibble(ch);
        if (nib < 0) {
            return false;
        }
        if (highNibble < 0) {
            highNibble = nib;
        } else {
            if (byteIdx >= out.size()) {
                return false;
            }
            out[byteIdx++] = static_cast<std::uint8_t>((highNibble << 4) | nib);
            highNibble = -1;
        }
    }
    return highNibble == -1 && byteIdx == out.size();
}

} // namespace

std::string normalizeSha256Fingerprint(std::string_view rawFingerprint) {
    std::array<std::uint8_t, 32> bytes{};
    if (!decodeSha256Bytes(rawFingerprint, bytes)) {
        return {};
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(95U);
    for (std::size_t i = 0U; i < bytes.size(); ++i) {
        if (i > 0U) {
            out.push_back(':');
        }
        out.push_back(kHex[(bytes[i] >> 4U) & 0x0FU]);
        out.push_back(kHex[bytes[i] & 0x0FU]);
    }
    return out;
}

bool constantTimeFingerprintEquals(std::string_view expectedSha256,
                                   std::string_view actualSha256) noexcept {
    std::array<std::uint8_t, 32> a{};
    std::array<std::uint8_t, 32> b{};
    if (!decodeSha256Bytes(expectedSha256, a) || !decodeSha256Bytes(actualSha256, b)) {
        return false;
    }

    volatile std::uint8_t diff = 0U;
    for (std::size_t i = 0U; i < a.size(); ++i) {
        diff = static_cast<std::uint8_t>(diff | static_cast<std::uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0U;
}

core::Status CertificatePinStore::pinFingerprint(const core::DeviceId& peerDeviceId,
                                                 std::string_view dtlsFingerprintSha256) {
    if (peerDeviceId.isZero()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Cannot pin fingerprint for zero DeviceId");
    }
    std::string normalized = normalizeSha256Fingerprint(dtlsFingerprintSha256);
    if (normalized.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Malformed SHA-256 certificate fingerprint");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pins_[peerDeviceId] = std::move(normalized);
    return {};
}

core::Status CertificatePinStore::pinVerifiedIdentity(const DevicePublicIdentity& peer) {
    if (!DeviceIdentity::verifyDtlsCertificateBinding(peer)) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "Ed25519 DTLS certificate binding signature verification failed");
    }
    return pinFingerprint(peer.deviceId, peer.dtlsFingerprintSha256);
}

void CertificatePinStore::unpin(const core::DeviceId& peerDeviceId) {
    std::lock_guard<std::mutex> lock(mutex_);
    pins_.erase(peerDeviceId);
}

std::optional<std::string>
CertificatePinStore::pinnedFingerprint(const core::DeviceId& peerDeviceId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = pins_.find(peerDeviceId); it != pins_.end()) {
        return it->second;
    }
    return std::nullopt;
}

core::Status CertificatePinStore::verifyPinned(const core::DeviceId& peerDeviceId,
                                               std::string_view observedFingerprintSha256) const {
    std::string expected;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = pins_.find(peerDeviceId);
        if (it == pins_.end()) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Peer DeviceId has no pinned DTLS certificate fingerprint");
        }
        expected = it->second;
    }

    if (!constantTimeFingerprintEquals(expected, observedFingerprintSha256)) {
        RP_LOG_ERROR(core::LogCategory::Security,
                     "DTLS/TLS certificate pin mismatch detected (potential MitM) — rejecting!");
        return core::makeError(core::ErrorCode::AuthFailed,
                               "DTLS/TLS certificate fingerprint mismatch against pinned peer "
                               "(MitM detected)");
    }
    return {};
}

} // namespace remoteplay::security
