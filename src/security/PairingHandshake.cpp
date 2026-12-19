#include "remoteplay/security/PairingHandshake.hpp"

#include "remoteplay/security/CertificatePinning.hpp"

#include <array>
#include <cctype>
#include <cstring>
#include <ctime>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::security {

namespace {

constexpr std::string_view kInitKdfInfo = "RemotePlay.PairInitKey.v1";
constexpr std::string_view kInitSigDomain = "RemotePlay.PairInitSig.v1:";
constexpr std::string_view kSessionKdfInfo = "RemotePlay.PairSessionKey.v1";
constexpr std::string_view kHostConfirmDomain = "RemotePlay.HostConfirm.v1:";
constexpr std::string_view kHostSigDomain = "RemotePlay.PairHostSig.v1:";
constexpr std::string_view kReconnectDomain = "RemotePlay.TrustedReconnect.v1:";

void appendBytes(std::vector<std::byte>& dst, const void* src, std::size_t n) {
    if (n == 0U) {
        return;
    }
    const std::size_t old = dst.size();
    dst.resize(old + n);
    std::memcpy(dst.data() + old, src, n);
}

void appendString(std::vector<std::byte>& dst, std::string_view s) {
    appendBytes(dst, s.data(), s.size());
}

void appendUpperAscii(std::vector<std::byte>& dst, std::string_view s) {
    const std::size_t old = dst.size();
    dst.resize(old + s.size());
    for (std::size_t i = 0U; i < s.size(); ++i) {
        dst[old + i] = static_cast<std::byte>(std::toupper(static_cast<unsigned char>(s[i])));
    }
}

void appendI64Le(std::vector<std::byte>& dst, std::int64_t v) {
    const auto u = static_cast<std::uint64_t>(v);
    std::array<std::byte, 8> b{};
    for (std::size_t i = 0U; i < 8U; ++i) {
        b[i] = static_cast<std::byte>((u >> (i * 8U)) & 0xFFU);
    }
    appendBytes(dst, b.data(), b.size());
}

[[nodiscard]] bool hmacSha256(std::span<const std::byte> key, std::span<const std::byte> data,
                              std::array<std::uint8_t, 32>& outMac) noexcept {
    unsigned int outLen = 0U;
    unsigned char* res = HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
                              reinterpret_cast<const unsigned char*>(data.data()), data.size(),
                              outMac.data(), &outLen);
    return res != nullptr && outLen == outMac.size();
}

/// RFC 5869 HKDF-SHA256 producing a single 32-byte output key block (`L = 32`).
[[nodiscard]] bool hkdfSha256_32(std::span<const std::byte> ikm, std::span<const std::byte> salt,
                                 std::string_view info, SecureByteBuffer& outKey) {
    std::array<std::uint8_t, 32> prk{};
    if (!hmacSha256(salt, ikm, prk)) {
        return false;
    }

    std::vector<std::byte> expandInput;
    expandInput.reserve(info.size() + 1U);
    appendString(expandInput, info);
    expandInput.push_back(std::byte{0x01});

    std::array<std::uint8_t, 32> okm{};
    const bool ok = hmacSha256(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(prk.data()), prk.size()),
        expandInput, okm);
    secureZeroMemory(prk.data(), prk.size());
    if (!ok) {
        secureZeroMemory(okm.data(), okm.size());
        return false;
    }

    outKey.assign(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(okm.data()), okm.size()));
    secureZeroMemory(okm.data(), okm.size());
    return true;
}

[[nodiscard]] bool generateX25519Keypair(SecureByteBuffer& outPriv,
                                         std::array<std::uint8_t, kX25519KeyBytes>& outPub) {
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "X25519");
    if (pkey == nullptr) {
        return false;
    }
    outPriv.resize(kX25519KeyBytes);
    std::size_t privLen = outPriv.size();
    std::size_t pubLen = outPub.size();
    const bool okPriv =
        (EVP_PKEY_get_raw_private_key(pkey, reinterpret_cast<unsigned char*>(outPriv.data()),
                                      &privLen) == 1 &&
         privLen == kX25519KeyBytes);
    const bool okPub = (EVP_PKEY_get_raw_public_key(pkey, outPub.data(), &pubLen) == 1 &&
                        pubLen == kX25519KeyBytes);
    EVP_PKEY_free(pkey);
    if (!okPriv || !okPub) {
        outPriv.clear();
        return false;
    }
    return true;
}

[[nodiscard]] bool computeX25519SharedSecret(std::span<const std::byte> localPriv,
                                             std::span<const std::uint8_t, kX25519KeyBytes> peerPub,
                                             SecureByteBuffer& outShared) {
    if (localPriv.size() != kX25519KeyBytes) {
        return false;
    }
    EVP_PKEY* privKey = EVP_PKEY_new_raw_private_key(
        EVP_PKEY_X25519, nullptr, reinterpret_cast<const unsigned char*>(localPriv.data()),
        localPriv.size());
    EVP_PKEY* pubKey =
        EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peerPub.data(), peerPub.size());
    if (privKey == nullptr || pubKey == nullptr) {
        if (privKey != nullptr)
            EVP_PKEY_free(privKey);
        if (pubKey != nullptr)
            EVP_PKEY_free(pubKey);
        return false;
    }

    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(privKey, nullptr);
    bool ok = false;
    if (ctx != nullptr) {
        std::size_t secretLen = kX25519KeyBytes;
        outShared.resize(kX25519KeyBytes);
        ok = (EVP_PKEY_derive_init(ctx) == 1) && (EVP_PKEY_derive_set_peer(ctx, pubKey) == 1) &&
             (EVP_PKEY_derive(ctx, reinterpret_cast<unsigned char*>(outShared.data()),
                              &secretLen) == 1) &&
             (secretLen == kX25519KeyBytes);
        EVP_PKEY_CTX_free(ctx);
    }

    EVP_PKEY_free(pubKey);
    EVP_PKEY_free(privKey);

    if (!ok) {
        outShared.clear();
    }
    return ok;
}

[[nodiscard]] bool
computeGuestCodeCommitment(std::string_view normalizedCode, const core::DeviceId& guestDeviceId,
                           std::string_view guestDtlsFp,
                           std::span<const std::uint8_t, kX25519KeyBytes> guestEphPub,
                           std::span<const std::uint8_t, kPairingNonceBytes> guestNonce,
                           std::array<std::uint8_t, kPairingMacBytes>& outMac) {
    SecureByteBuffer initKey;
    const auto codeSpan = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(normalizedCode.data()), normalizedCode.size());
    const auto nonceSpan = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(guestNonce.data()), guestNonce.size());
    if (!hkdfSha256_32(codeSpan, nonceSpan, kInitKdfInfo, initKey)) {
        return false;
    }

    std::vector<std::byte> transcript;
    appendBytes(transcript, guestDeviceId.bytes().data(), guestDeviceId.bytes().size());
    appendUpperAscii(transcript, guestDtlsFp);
    appendBytes(transcript, guestEphPub.data(), guestEphPub.size());
    appendBytes(transcript, guestNonce.data(), guestNonce.size());
    return hmacSha256(initKey.span(), transcript, outMac);
}

[[nodiscard]] std::vector<std::byte> buildGuestInitSigPayload(const PairInitMessage& msg) {
    std::vector<std::byte> out;
    appendString(out, kInitSigDomain);
    appendBytes(out, msg.guestIdentity.deviceId.bytes().data(),
                msg.guestIdentity.deviceId.bytes().size());
    appendUpperAscii(out, msg.guestIdentity.dtlsFingerprintSha256);
    appendBytes(out, msg.guestEphemeralX25519Pub.data(), msg.guestEphemeralX25519Pub.size());
    appendBytes(out, msg.guestNonce.data(), msg.guestNonce.size());
    appendBytes(out, msg.codeCommitment.data(), msg.codeCommitment.size());
    return out;
}

[[nodiscard]] bool
deriveSessionAuthKey(std::span<const std::byte> sharedX25519, std::string_view normalizedCode,
                     std::span<const std::uint8_t, kPairingNonceBytes> guestNonce,
                     std::span<const std::uint8_t, kPairingNonceBytes> hostNonce,
                     SecureByteBuffer& outKey) {
    SecureByteBuffer ikm(sharedX25519.size() + normalizedCode.size());
    std::memcpy(ikm.data(), sharedX25519.data(), sharedX25519.size());
    std::memcpy(ikm.data() + sharedX25519.size(), normalizedCode.data(), normalizedCode.size());

    std::array<std::byte, kPairingNonceBytes * 2U> salt{};
    std::memcpy(salt.data(), guestNonce.data(), kPairingNonceBytes);
    std::memcpy(salt.data() + kPairingNonceBytes, hostNonce.data(), kPairingNonceBytes);
    return hkdfSha256_32(ikm.span(), salt, kSessionKdfInfo, outKey);
}

[[nodiscard]] bool
computeHostConfirmMac(std::span<const std::byte> sessionKey, const DevicePublicIdentity& hostPub,
                      const DevicePublicIdentity& guestPub,
                      std::span<const std::uint8_t, kX25519KeyBytes> hostEphPub,
                      std::span<const std::uint8_t, kX25519KeyBytes> guestEphPub,
                      std::span<const std::uint8_t, kPairingNonceBytes> hostNonce,
                      std::span<const std::uint8_t, kPairingNonceBytes> guestNonce,
                      std::array<std::uint8_t, kPairingMacBytes>& outMac) {
    std::vector<std::byte> transcript;
    appendString(transcript, kHostConfirmDomain);
    appendBytes(transcript, hostPub.deviceId.bytes().data(), hostPub.deviceId.bytes().size());
    appendUpperAscii(transcript, hostPub.dtlsFingerprintSha256);
    appendBytes(transcript, guestPub.deviceId.bytes().data(), guestPub.deviceId.bytes().size());
    appendUpperAscii(transcript, guestPub.dtlsFingerprintSha256);
    appendBytes(transcript, hostEphPub.data(), hostEphPub.size());
    appendBytes(transcript, guestEphPub.data(), guestEphPub.size());
    appendBytes(transcript, hostNonce.data(), hostNonce.size());
    appendBytes(transcript, guestNonce.data(), guestNonce.size());
    return hmacSha256(sessionKey, transcript, outMac);
}

[[nodiscard]] std::vector<std::byte>
buildHostResponseSigPayload(const PairResponseMessage& resp, const DevicePublicIdentity& guestPub,
                            std::span<const std::uint8_t, kX25519KeyBytes> guestEphPub,
                            std::span<const std::uint8_t, kPairingNonceBytes> guestNonce) {
    std::vector<std::byte> out;
    appendString(out, kHostSigDomain);
    appendBytes(out, resp.hostIdentity.deviceId.bytes().data(),
                resp.hostIdentity.deviceId.bytes().size());
    appendUpperAscii(out, resp.hostIdentity.dtlsFingerprintSha256);
    appendBytes(out, guestPub.deviceId.bytes().data(), guestPub.deviceId.bytes().size());
    appendUpperAscii(out, guestPub.dtlsFingerprintSha256);
    appendBytes(out, resp.hostEphemeralX25519Pub.data(), resp.hostEphemeralX25519Pub.size());
    appendBytes(out, guestEphPub.data(), guestEphPub.size());
    appendBytes(out, resp.hostNonce.data(), resp.hostNonce.size());
    appendBytes(out, guestNonce.data(), guestNonce.size());
    appendBytes(out, resp.hostConfirmationMac.data(), resp.hostConfirmationMac.size());
    return out;
}

[[nodiscard]] std::vector<std::byte> buildReconnectSigPayload(const TrustedReconnectProof& proof) {
    std::vector<std::byte> out;
    appendString(out, kReconnectDomain);
    appendBytes(out, proof.hostDeviceId.bytes().data(), proof.hostDeviceId.bytes().size());
    appendBytes(out, proof.guestDeviceId.bytes().data(), proof.guestDeviceId.bytes().size());
    appendUpperAscii(out, proof.guestDtlsFingerprintSha256);
    appendI64Le(out, proof.timestampUnixSec);
    appendBytes(out, proof.nonce.data(), proof.nonce.size());
    return out;
}

} // namespace

core::Result<GuestPairingState>
PairingHandshake::beginGuestPairing(const DeviceIdentity& guestIdentity,
                                    std::string_view guestDeviceName,
                                    std::string_view pairingCode) {
    if (!guestIdentity.isValid()) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "Guest DeviceIdentity is not initialized");
    }

    std::string normCode = PairingCodeManager::normalizeCode(pairingCode);
    if (normCode.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Malformed pairing code (must be 8 unambiguous characters)");
    }

    GuestPairingState state{};
    state.normalizedCode.assign(normCode);
    secureZeroMemory(normCode.data(), normCode.size());

    if (!generateX25519Keypair(state.guestEphemeralX25519Priv,
                               state.initMessage.guestEphemeralX25519Pub)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to generate ephemeral X25519 keypair for pairing");
    }

    if (RAND_bytes(state.initMessage.guestNonce.data(),
                   static_cast<int>(state.initMessage.guestNonce.size())) != 1) {
        return core::makeError(core::ErrorCode::InternalError,
                               "RAND_bytes failed generating Guest pairing nonce");
    }

    state.initMessage.guestIdentity = guestIdentity.publicIdentity();
    state.initMessage.guestDeviceName = std::string(guestDeviceName);

    if (!computeGuestCodeCommitment(
            state.normalizedCode.view(), guestIdentity.deviceId(),
            guestIdentity.dtlsFingerprintSha256(), state.initMessage.guestEphemeralX25519Pub,
            state.initMessage.guestNonce, state.initMessage.codeCommitment)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to compute pairing code HMAC commitment");
    }

    const auto sigPayload = buildGuestInitSigPayload(state.initMessage);
    auto sigRes = guestIdentity.sign(sigPayload);
    if (!sigRes.has_value()) {
        return std::unexpected(std::move(sigRes.error()));
    }
    state.initMessage.guestSignature = *sigRes;
    return state;
}

HostPairingOutcome PairingHandshake::processHostPairing(const DeviceIdentity& hostIdentity,
                                                        std::string_view hostDeviceName,
                                                        PairingCodeManager& codeManager,
                                                        const PairInitMessage& init,
                                                        std::optional<std::int64_t> nowUsOverride) {
    HostPairingOutcome outcome{};
    outcome.response.accepted = false;

    auto reject = [&](core::ErrorCode code, std::string reason) -> HostPairingOutcome {
        outcome.response.accepted = false;
        outcome.response.errorCode = code;
        outcome.response.rejectReason = std::move(reason);
        return outcome;
    };

    if (!hostIdentity.isValid()) {
        return reject(core::ErrorCode::NotInitialized, "Host DeviceIdentity is not initialized");
    }

    // 1. Verify Guest's Ed25519 DTLS certificate binding & PairInit signature BEFORE touching code
    if (!DeviceIdentity::verifyDtlsCertificateBinding(init.guestIdentity)) {
        return reject(core::ErrorCode::AuthFailed,
                      "Guest Ed25519 DTLS certificate binding verification failed");
    }
    const auto guestSigPayload = buildGuestInitSigPayload(init);
    if (!DeviceIdentity::verifySignature(init.guestIdentity.deviceId, guestSigPayload,
                                         init.guestSignature)) {
        return reject(core::ErrorCode::AuthFailed, "Guest PairInit Ed25519 signature invalid");
    }

    // 2. Verify pairing-code commitment & atomically consume single-use code on match
    SecureString matchedCodeCopy{};
    auto codeStatus = codeManager.verifyAndConsume(
        [&](std::string_view activeCode) {
            std::array<std::uint8_t, kPairingMacBytes> expectedCommit{};
            if (!computeGuestCodeCommitment(activeCode, init.guestIdentity.deviceId,
                                            init.guestIdentity.dtlsFingerprintSha256,
                                            init.guestEphemeralX25519Pub, init.guestNonce,
                                            expectedCommit)) {
                return false;
            }
            const bool eq = (CRYPTO_memcmp(expectedCommit.data(), init.codeCommitment.data(),
                                           kPairingMacBytes) == 0);
            if (eq) {
                matchedCodeCopy.assign(activeCode);
            }
            return eq;
        },
        nowUsOverride);

    if (!codeStatus.has_value()) {
        return reject(codeStatus.error().code, codeStatus.error().message);
    }

    // 3. Generate Host ephemeral X25519 keypair + nonce and derive authenticated session key
    SecureByteBuffer hostEphPriv{};
    if (!generateX25519Keypair(hostEphPriv, outcome.response.hostEphemeralX25519Pub)) {
        return reject(core::ErrorCode::InternalError,
                      "Host X25519 ephemeral key generation failed");
    }
    if (RAND_bytes(outcome.response.hostNonce.data(),
                   static_cast<int>(outcome.response.hostNonce.size())) != 1) {
        return reject(core::ErrorCode::InternalError, "Host pairing nonce generation failed");
    }

    SecureByteBuffer sharedSecret{};
    if (!computeX25519SharedSecret(hostEphPriv.span(), init.guestEphemeralX25519Pub,
                                   sharedSecret)) {
        return reject(core::ErrorCode::AuthFailed, "Invalid Guest X25519 ephemeral public key");
    }

    SecureByteBuffer sessionAuthKey{};
    if (!deriveSessionAuthKey(sharedSecret.span(), matchedCodeCopy.view(), init.guestNonce,
                              outcome.response.hostNonce, sessionAuthKey)) {
        return reject(core::ErrorCode::InternalError, "HKDF session key derivation failed");
    }

    outcome.response.hostIdentity = hostIdentity.publicIdentity();
    outcome.response.hostDeviceName = std::string(hostDeviceName);

    if (!computeHostConfirmMac(sessionAuthKey.span(), outcome.response.hostIdentity,
                               init.guestIdentity, outcome.response.hostEphemeralX25519Pub,
                               init.guestEphemeralX25519Pub, outcome.response.hostNonce,
                               init.guestNonce, outcome.response.hostConfirmationMac)) {
        return reject(core::ErrorCode::InternalError, "Failed to compute Host confirmation MAC");
    }

    const auto hostSigPayload = buildHostResponseSigPayload(
        outcome.response, init.guestIdentity, init.guestEphemeralX25519Pub, init.guestNonce);
    auto sigRes = hostIdentity.sign(hostSigPayload);
    if (!sigRes.has_value()) {
        return reject(sigRes.error().code, sigRes.error().message);
    }
    outcome.response.hostSignature = *sigRes;
    outcome.response.accepted = true;
    outcome.response.errorCode = core::ErrorCode::Ok;
    outcome.pairedGuest = init.guestIdentity;
    outcome.pairedGuestName = init.guestDeviceName;
    return outcome;
}

core::Result<DevicePublicIdentity>
PairingHandshake::completeGuestPairing(GuestPairingState& state,
                                       const PairResponseMessage& response) {
    struct WipeGuard {
        GuestPairingState& s;
        ~WipeGuard() noexcept {
            s.guestEphemeralX25519Priv.clear();
            s.normalizedCode.clear();
        }
    } wipeGuard{state};

    if (!response.accepted) {
        const core::ErrorCode err = (response.errorCode != core::ErrorCode::Ok)
                                        ? response.errorCode
                                        : core::ErrorCode::AuthFailed;
        return core::makeError(err, response.rejectReason.empty() ? "Host rejected pairing"
                                                                  : response.rejectReason);
    }

    // 1. Verify Host's Ed25519 DTLS certificate binding & PairResponse signature
    if (!DeviceIdentity::verifyDtlsCertificateBinding(response.hostIdentity)) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "Host Ed25519 DTLS certificate binding verification failed");
    }
    const auto hostSigPayload = buildHostResponseSigPayload(
        response, state.initMessage.guestIdentity, state.initMessage.guestEphemeralX25519Pub,
        state.initMessage.guestNonce);
    if (!DeviceIdentity::verifySignature(response.hostIdentity.deviceId, hostSigPayload,
                                         response.hostSignature)) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "Host PairResponse Ed25519 signature invalid");
    }

    // 2. Compute X25519 shared secret + pairing-code HKDF session key and verify MAC in CT
    SecureByteBuffer sharedSecret{};
    if (!computeX25519SharedSecret(state.guestEphemeralX25519Priv.span(),
                                   response.hostEphemeralX25519Pub, sharedSecret)) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "Invalid Host X25519 ephemeral public key");
    }

    SecureByteBuffer sessionAuthKey{};
    if (!deriveSessionAuthKey(sharedSecret.span(), state.normalizedCode.view(),
                              state.initMessage.guestNonce, response.hostNonce, sessionAuthKey)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "HKDF session key derivation failed");
    }

    std::array<std::uint8_t, kPairingMacBytes> expectedMac{};
    if (!computeHostConfirmMac(sessionAuthKey.span(), response.hostIdentity,
                               state.initMessage.guestIdentity, response.hostEphemeralX25519Pub,
                               state.initMessage.guestEphemeralX25519Pub, response.hostNonce,
                               state.initMessage.guestNonce, expectedMac)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to recompute Host confirmation MAC");
    }

    if (CRYPTO_memcmp(expectedMac.data(), response.hostConfirmationMac.data(), kPairingMacBytes) !=
        0) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "Host pairing key confirmation MAC mismatch (MitM detected)");
    }

    return response.hostIdentity;
}

core::Result<TrustedReconnectProof>
PairingHandshake::createTrustedReconnectProof(const DeviceIdentity& guestIdentity,
                                              const core::DeviceId& hostDeviceId,
                                              std::optional<std::int64_t> nowUnixSecOverride) {
    if (!guestIdentity.isValid() || hostDeviceId.isZero()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "TrustedReconnectProof requires valid Guest identity & Host ID");
    }

    TrustedReconnectProof proof{};
    proof.guestDeviceId = guestIdentity.deviceId();
    proof.hostDeviceId = hostDeviceId;
    proof.guestDtlsFingerprintSha256 = guestIdentity.dtlsFingerprintSha256();
    proof.timestampUnixSec =
        nowUnixSecOverride.value_or(static_cast<std::int64_t>(std::time(nullptr)));
    if (RAND_bytes(proof.nonce.data(), static_cast<int>(proof.nonce.size())) != 1) {
        return core::makeError(core::ErrorCode::InternalError,
                               "RAND_bytes failed generating TrustedReconnectProof nonce");
    }

    const auto payload = buildReconnectSigPayload(proof);
    auto sigRes = guestIdentity.sign(payload);
    if (!sigRes.has_value()) {
        return std::unexpected(std::move(sigRes.error()));
    }
    proof.signature = *sigRes;
    return proof;
}

core::Status PairingHandshake::verifyTrustedReconnectProof(
    const TrustedReconnectProof& proof, const core::DeviceId& expectedHostDeviceId,
    std::string_view expectedGuestDtlsFingerprintSha256,
    std::optional<std::int64_t> nowUnixSecOverride, std::int64_t maxSkewSec) {
    if (proof.guestDeviceId.isZero() || proof.hostDeviceId != expectedHostDeviceId) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "TrustedReconnectProof host/guest DeviceId mismatch");
    }
    if (!constantTimeFingerprintEquals(expectedGuestDtlsFingerprintSha256,
                                       proof.guestDtlsFingerprintSha256)) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "TrustedReconnectProof DTLS fingerprint does not match trusted "
                               "device");
    }

    const std::int64_t nowSec =
        nowUnixSecOverride.value_or(static_cast<std::int64_t>(std::time(nullptr)));
    const std::int64_t skew = nowSec >= proof.timestampUnixSec ? (nowSec - proof.timestampUnixSec)
                                                               : (proof.timestampUnixSec - nowSec);
    if (skew > maxSkewSec) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "TrustedReconnectProof timestamp outside allowed clock skew");
    }

    const auto payload = buildReconnectSigPayload(proof);
    if (!DeviceIdentity::verifySignature(proof.guestDeviceId, payload, proof.signature)) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "TrustedReconnectProof Ed25519 signature invalid");
    }
    return {};
}

} // namespace remoteplay::security
