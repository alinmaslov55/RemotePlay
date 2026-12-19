#include "remoteplay/security/DeviceIdentity.hpp"

#include "remoteplay/core/Logging.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::security {

namespace {

constexpr std::array<std::uint8_t, 4> kIdentityEnvelopeMagic = {'R', 'P', 'I', 'D'};
constexpr std::uint8_t kIdentityEnvelopeVersion = 1U;
constexpr std::string_view kDtlsBindingDomain = "RemotePlay.DtlsCertBinding.v1:";
constexpr std::string_view kVisualFingerprintDomain = "RemotePlay.VisualFingerprint.v1:";
constexpr long kCertValiditySeconds = 60L * 60L * 24L * 365L * 5L; // 5 years
constexpr long kCertRenewThresholdSeconds = 60L * 60L * 24L * 30L; // 30 days

void writeU32Le(std::byte* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<std::byte>(v & 0xFFU);
    dst[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
    dst[2] = static_cast<std::byte>((v >> 16U) & 0xFFU);
    dst[3] = static_cast<std::byte>((v >> 24U) & 0xFFU);
}

[[nodiscard]] std::uint32_t readU32Le(const std::byte* src) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[0])) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[1])) << 8U) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[2])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(src[3])) << 24U);
}

[[nodiscard]] std::string formatSha256ColonHex(const unsigned char* digest, unsigned int len) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(len * 3U);
    for (unsigned int i = 0U; i < len; ++i) {
        if (i > 0U) {
            out.push_back(':');
        }
        out.push_back(kHex[(digest[i] >> 4U) & 0x0FU]);
        out.push_back(kHex[digest[i] & 0x0FU]);
    }
    return out;
}

[[nodiscard]] std::string computeX509Sha256(const X509* cert) {
    if (cert == nullptr) {
        return {};
    }
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int len = 0U;
    if (X509_digest(cert, EVP_sha256(), digest, &len) != 1 || len == 0U) {
        return {};
    }
    return formatSha256ColonHex(digest, len);
}

[[nodiscard]] bool isCertValidWithMargin(std::string_view certPem) noexcept {
    BIO* bio = BIO_new_mem_buf(certPem.data(), static_cast<int>(certPem.size()));
    if (bio == nullptr) {
        return false;
    }
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (cert == nullptr) {
        return false;
    }

    std::time_t now = std::time(nullptr);
    std::time_t checkFuture = now + kCertRenewThresholdSeconds;
    const bool notYetValid = (X509_cmp_time(X509_get0_notBefore(cert), &now) > 0);
    const bool expiringSoon = (X509_cmp_time(X509_get0_notAfter(cert), &checkFuture) < 0);
    X509_free(cert);
    return !notYetValid && !expiringSoon;
}

[[nodiscard]] bool generateSelfSignedDtlsCert(const core::DeviceId& deviceId,
                                              std::string& outCertPem,
                                              SecureString& outPrivateKeyPem,
                                              std::string& outFingerprintSha256) {
    EVP_PKEY* pkey = EVP_EC_gen("P-256");
    if (pkey == nullptr) {
        return false;
    }

    X509* cert = X509_new();
    if (cert == nullptr) {
        EVP_PKEY_free(pkey);
        return false;
    }

    bool ok = false;
    do {
        X509_set_version(cert, 2L); // X.509 v3

        std::uint64_t serial = 1U;
        if (RAND_bytes(reinterpret_cast<unsigned char*>(&serial), sizeof(serial)) != 1) {
            break;
        }
        serial &= 0x7FFFFFFFFFFFFFFFULL;
        if (serial == 0U) {
            serial = 1U;
        }
        if (ASN1_INTEGER_set_uint64(X509_get_serialNumber(cert), serial) != 1) {
            break;
        }

        X509_gmtime_adj(X509_getm_notBefore(cert), -300L);
        X509_gmtime_adj(X509_getm_notAfter(cert), kCertValiditySeconds);
        X509_set_pubkey(cert, pkey);

        const std::string cn = "RemotePlay-" + deviceId.toHex().substr(0U, 12U);
        X509_NAME* name = X509_get_subject_name(cert);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0);
        X509_set_issuer_name(cert, name);

        if (X509_sign(cert, pkey, EVP_sha256()) <= 0) {
            break;
        }

        outFingerprintSha256 = computeX509Sha256(cert);
        if (outFingerprintSha256.empty()) {
            break;
        }

        // Export public certificate PEM
        BIO* certBio = BIO_new(BIO_s_mem());
        if (certBio == nullptr) {
            break;
        }
        const bool certWritten = (PEM_write_bio_X509(certBio, cert) == 1);
        char* certPtr = nullptr;
        const long certLen = BIO_get_mem_data(certBio, &certPtr);
        if (certWritten && certPtr != nullptr && certLen > 0L) {
            outCertPem.assign(certPtr, static_cast<std::size_t>(certLen));
        }
        BIO_free(certBio);
        if (outCertPem.empty()) {
            break;
        }

        // Export PKCS#8 private key PEM strictly in memory and wipe BIO buffer before free
        BIO* keyBio = BIO_new(BIO_s_mem());
        if (keyBio == nullptr) {
            break;
        }
        const bool keyWritten = (PEM_write_bio_PKCS8PrivateKey(keyBio, pkey, nullptr, nullptr, 0,
                                                               nullptr, nullptr) == 1);
        char* keyPtr = nullptr;
        const long keyLen = BIO_get_mem_data(keyBio, &keyPtr);
        if (keyWritten && keyPtr != nullptr && keyLen > 0L) {
            outPrivateKeyPem.assign(std::string_view(keyPtr, static_cast<std::size_t>(keyLen)));
            OPENSSL_cleanse(keyPtr, static_cast<std::size_t>(keyLen));
        }
        BIO_free(keyBio);
        if (outPrivateKeyPem.empty()) {
            break;
        }

        ok = true;
    } while (false);

    X509_free(cert);
    EVP_PKEY_free(pkey);
    return ok;
}

[[nodiscard]] bool deriveEd25519PublicKey(std::span<const std::byte> rawPrivKey,
                                          core::DeviceId& outDeviceId) noexcept {
    if (rawPrivKey.size() != kEd25519PrivateKeyBytes) {
        return false;
    }
    EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(
        EVP_PKEY_ED25519, nullptr, reinterpret_cast<const unsigned char*>(rawPrivKey.data()),
        rawPrivKey.size());
    if (pkey == nullptr) {
        return false;
    }
    std::array<std::uint8_t, kEd25519PublicKeyBytes> pub{};
    std::size_t pubLen = pub.size();
    const bool ok =
        (EVP_PKEY_get_raw_public_key(pkey, pub.data(), &pubLen) == 1 && pubLen == pub.size());
    EVP_PKEY_free(pkey);
    if (!ok) {
        return false;
    }
    outDeviceId = core::DeviceId(pub);
    return true;
}

[[nodiscard]] bool generateEd25519Keypair(SecureByteBuffer& outPrivKey,
                                          core::DeviceId& outDeviceId) {
    EVP_PKEY* pkey = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    if (pkey == nullptr) {
        return false;
    }

    outPrivKey.resize(kEd25519PrivateKeyBytes);
    std::size_t privLen = outPrivKey.size();
    std::array<std::uint8_t, kEd25519PublicKeyBytes> pub{};
    std::size_t pubLen = pub.size();

    const bool okPriv =
        (EVP_PKEY_get_raw_private_key(pkey, reinterpret_cast<unsigned char*>(outPrivKey.data()),
                                      &privLen) == 1 &&
         privLen == kEd25519PrivateKeyBytes);
    const bool okPub =
        (EVP_PKEY_get_raw_public_key(pkey, pub.data(), &pubLen) == 1 && pubLen == pub.size());
    EVP_PKEY_free(pkey);

    if (!okPriv || !okPub) {
        outPrivKey.clear();
        return false;
    }
    outDeviceId = core::DeviceId(pub);
    return true;
}

[[nodiscard]] std::vector<std::byte> buildBindingMessage(std::string_view dtlsFingerprintSha256) {
    std::vector<std::byte> msg(kDtlsBindingDomain.size() + dtlsFingerprintSha256.size());
    std::memcpy(msg.data(), kDtlsBindingDomain.data(), kDtlsBindingDomain.size());
    for (std::size_t i = 0U; i < dtlsFingerprintSha256.size(); ++i) {
        msg[kDtlsBindingDomain.size() + i] = static_cast<std::byte>(
            std::toupper(static_cast<unsigned char>(dtlsFingerprintSha256[i])));
    }
    return msg;
}

[[nodiscard]] SecureByteBuffer serializeIdentityVault(std::span<const std::byte> edPrivKey,
                                                      std::string_view certPem,
                                                      std::string_view keyPem) {
    const std::size_t totalSize = kIdentityEnvelopeMagic.size() + 1U + kEd25519PrivateKeyBytes +
                                  4U + certPem.size() + 4U + keyPem.size();
    SecureByteBuffer buf(totalSize);
    std::size_t pos = 0U;

    std::memcpy(buf.data() + pos, kIdentityEnvelopeMagic.data(), kIdentityEnvelopeMagic.size());
    pos += kIdentityEnvelopeMagic.size();
    buf.data()[pos++] = static_cast<std::byte>(kIdentityEnvelopeVersion);

    std::memcpy(buf.data() + pos, edPrivKey.data(), kEd25519PrivateKeyBytes);
    pos += kEd25519PrivateKeyBytes;

    writeU32Le(buf.data() + pos, static_cast<std::uint32_t>(certPem.size()));
    pos += 4U;
    std::memcpy(buf.data() + pos, certPem.data(), certPem.size());
    pos += certPem.size();

    writeU32Le(buf.data() + pos, static_cast<std::uint32_t>(keyPem.size()));
    pos += 4U;
    std::memcpy(buf.data() + pos, keyPem.data(), keyPem.size());
    return buf;
}

[[nodiscard]] bool parseIdentityVault(std::span<const std::byte> raw, SecureByteBuffer& outEdPriv,
                                      std::string& outCertPem, SecureString& outKeyPem) {
    const std::size_t minLen = kIdentityEnvelopeMagic.size() + 1U + kEd25519PrivateKeyBytes + 8U;
    if (raw.size() < minLen) {
        return false;
    }
    if (std::memcmp(raw.data(), kIdentityEnvelopeMagic.data(), kIdentityEnvelopeMagic.size()) !=
        0) {
        return false;
    }
    std::size_t pos = kIdentityEnvelopeMagic.size();
    if (static_cast<std::uint8_t>(raw[pos++]) != kIdentityEnvelopeVersion) {
        return false;
    }

    outEdPriv.assign(raw.subspan(pos, kEd25519PrivateKeyBytes));
    pos += kEd25519PrivateKeyBytes;

    const std::uint32_t certLen = readU32Le(raw.data() + pos);
    pos += 4U;
    if (certLen == 0U || certLen > 65536U || pos + certLen + 4U > raw.size()) {
        return false;
    }
    outCertPem.assign(reinterpret_cast<const char*>(raw.data() + pos), certLen);
    pos += certLen;

    const std::uint32_t keyLen = readU32Le(raw.data() + pos);
    pos += 4U;
    if (keyLen == 0U || keyLen > 65536U || pos + keyLen != raw.size()) {
        return false;
    }
    outKeyPem.assign(std::string_view(reinterpret_cast<const char*>(raw.data() + pos), keyLen));
    return true;
}

} // namespace

core::Result<DeviceIdentity> DeviceIdentity::loadOrCreate(ISecureKeystore& keystore,
                                                          std::string_view keySlot) {
    if (keystore.exists(keySlot)) {
        auto rawRes = keystore.loadSecret(keySlot);
        if (!rawRes.has_value()) {
            return std::unexpected(std::move(rawRes.error()));
        }

        DeviceIdentity id;
        if (!parseIdentityVault(rawRes->span(), id.ed25519PrivateKey_,
                                id.public_.dtlsCertificatePem, id.dtlsPrivateKeyPem_)) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Persisted device identity vault is malformed");
        }

        if (!deriveEd25519PublicKey(id.ed25519PrivateKey_.span(), id.public_.deviceId)) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Failed to derive Ed25519 public key from keystore");
        }

        bool needsResave = false;
        if (!isCertValidWithMargin(id.public_.dtlsCertificatePem)) {
            RP_LOG_INFO(core::LogCategory::Security,
                        "Rotating expiring X.509 DTLS certificate while preserving Ed25519 "
                        "DeviceId");
            if (!generateSelfSignedDtlsCert(id.public_.deviceId, id.public_.dtlsCertificatePem,
                                            id.dtlsPrivateKeyPem_,
                                            id.public_.dtlsFingerprintSha256)) {
                return core::makeError(core::ErrorCode::InternalError,
                                       "Failed to rotate self-signed X.509 DTLS certificate");
            }
            needsResave = true;
        } else {
            auto fpRes = computeX509Sha256Fingerprint(id.public_.dtlsCertificatePem);
            if (!fpRes.has_value()) {
                return std::unexpected(std::move(fpRes.error()));
            }
            id.public_.dtlsFingerprintSha256 = std::move(*fpRes);
        }

        const auto bindMsg = buildBindingMessage(id.public_.dtlsFingerprintSha256);
        auto sigRes = id.sign(bindMsg);
        if (!sigRes.has_value()) {
            return std::unexpected(std::move(sigRes.error()));
        }
        id.public_.dtlsBindingSignature = *sigRes;
        id.public_.visualFingerprint =
            computeVisualFingerprint(id.public_.deviceId, id.public_.dtlsFingerprintSha256);

        if (needsResave) {
            auto vault =
                serializeIdentityVault(id.ed25519PrivateKey_.span(), id.public_.dtlsCertificatePem,
                                       id.dtlsPrivateKeyPem_.view());
            if (auto st = keystore.storeSecret(keySlot, vault.span()); !st.has_value()) {
                return std::unexpected(std::move(st.error()));
            }
        }

        RP_LOG_INFO(core::LogCategory::Security,
                    "Loaded persistent device identity (visual_fp={}, dtls_fp={})",
                    id.public_.visualFingerprint, id.public_.dtlsFingerprintSha256);
        return id;
    }

    // First launch: generate fresh Ed25519 keypair + self-signed X.509 DTLS cert and store via
    // OS encrypted keystore (never writing private keys in plaintext).
    auto freshRes = generateEphemeral();
    if (!freshRes.has_value()) {
        return freshRes;
    }

    auto vault = serializeIdentityVault(freshRes->ed25519PrivateKey_.span(),
                                        freshRes->public_.dtlsCertificatePem,
                                        freshRes->dtlsPrivateKeyPem_.view());
    if (auto st = keystore.storeSecret(keySlot, vault.span()); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
    }

    RP_LOG_INFO(core::LogCategory::Security,
                "Generated & vaulted new persistent device identity (visual_fp={}, dtls_fp={})",
                freshRes->public_.visualFingerprint, freshRes->public_.dtlsFingerprintSha256);
    return freshRes;
}

core::Result<DeviceIdentity> DeviceIdentity::generateEphemeral() {
    DeviceIdentity id;
    if (!generateEd25519Keypair(id.ed25519PrivateKey_, id.public_.deviceId)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to generate Ed25519 device identity keypair");
    }

    if (!generateSelfSignedDtlsCert(id.public_.deviceId, id.public_.dtlsCertificatePem,
                                    id.dtlsPrivateKeyPem_, id.public_.dtlsFingerprintSha256)) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to generate self-signed X.509 DTLS certificate");
    }

    const auto bindMsg = buildBindingMessage(id.public_.dtlsFingerprintSha256);
    auto sigRes = id.sign(bindMsg);
    if (!sigRes.has_value()) {
        return std::unexpected(std::move(sigRes.error()));
    }
    id.public_.dtlsBindingSignature = *sigRes;
    id.public_.visualFingerprint =
        computeVisualFingerprint(id.public_.deviceId, id.public_.dtlsFingerprintSha256);
    return id;
}

core::Result<std::array<std::uint8_t, kEd25519SignatureBytes>>
DeviceIdentity::sign(std::span<const std::byte> message) const {
    if (ed25519PrivateKey_.size() != kEd25519PrivateKeyBytes) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "DeviceIdentity has no loaded Ed25519 private key");
    }

    EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(
        EVP_PKEY_ED25519, nullptr,
        reinterpret_cast<const unsigned char*>(ed25519PrivateKey_.data()),
        ed25519PrivateKey_.size());
    if (pkey == nullptr) {
        return core::makeError(core::ErrorCode::InternalError,
                               "EVP_PKEY_new_raw_private_key(ED25519) failed");
    }

    EVP_MD_CTX* mdCtx = EVP_MD_CTX_new();
    if (mdCtx == nullptr) {
        EVP_PKEY_free(pkey);
        return core::makeError(core::ErrorCode::InternalError, "EVP_MD_CTX_new failed");
    }

    std::array<std::uint8_t, kEd25519SignatureBytes> sig{};
    std::size_t sigLen = sig.size();
    const bool ok = (EVP_DigestSignInit(mdCtx, nullptr, nullptr, nullptr, pkey) == 1) &&
                    (EVP_DigestSign(mdCtx, sig.data(), &sigLen,
                                    reinterpret_cast<const unsigned char*>(message.data()),
                                    message.size()) == 1) &&
                    (sigLen == kEd25519SignatureBytes);

    EVP_MD_CTX_free(mdCtx);
    EVP_PKEY_free(pkey);

    if (!ok) {
        return core::makeError(core::ErrorCode::InternalError, "Ed25519 signing failed");
    }
    return sig;
}

bool DeviceIdentity::verifySignature(
    const core::DeviceId& signerDeviceId, std::span<const std::byte> message,
    std::span<const std::uint8_t, kEd25519SignatureBytes> signature) noexcept {
    if (signerDeviceId.isZero()) {
        return false;
    }

    EVP_PKEY* pkey = EVP_PKEY_new_raw_public_key(
        EVP_PKEY_ED25519, nullptr, signerDeviceId.bytes().data(), signerDeviceId.bytes().size());
    if (pkey == nullptr) {
        return false;
    }

    EVP_MD_CTX* mdCtx = EVP_MD_CTX_new();
    if (mdCtx == nullptr) {
        EVP_PKEY_free(pkey);
        return false;
    }

    const bool ok = (EVP_DigestVerifyInit(mdCtx, nullptr, nullptr, nullptr, pkey) == 1) &&
                    (EVP_DigestVerify(mdCtx, signature.data(), signature.size(),
                                      reinterpret_cast<const unsigned char*>(message.data()),
                                      message.size()) == 1);

    EVP_MD_CTX_free(mdCtx);
    EVP_PKEY_free(pkey);
    return ok;
}

bool DeviceIdentity::verifyDtlsCertificateBinding(const DevicePublicIdentity& peer) noexcept {
    if (peer.deviceId.isZero() || peer.dtlsCertificatePem.empty() ||
        peer.dtlsFingerprintSha256.empty()) {
        return false;
    }

    auto actualFpRes = computeX509Sha256Fingerprint(peer.dtlsCertificatePem);
    if (!actualFpRes.has_value()) {
        return false;
    }

    // Constant-time uppercase comparison between advertised fingerprint and parsed X.509 cert
    if (actualFpRes->size() != peer.dtlsFingerprintSha256.size()) {
        return false;
    }
    unsigned char diff = 0U;
    for (std::size_t i = 0U; i < actualFpRes->size(); ++i) {
        const auto a =
            static_cast<unsigned char>(std::toupper(static_cast<unsigned char>((*actualFpRes)[i])));
        const auto b = static_cast<unsigned char>(
            std::toupper(static_cast<unsigned char>(peer.dtlsFingerprintSha256[i])));
        diff |= static_cast<unsigned char>(a ^ b);
    }
    if (diff != 0U) {
        return false;
    }

    const auto bindMsg = buildBindingMessage(*actualFpRes);
    return verifySignature(peer.deviceId, bindMsg, peer.dtlsBindingSignature);
}

std::string DeviceIdentity::computeVisualFingerprint(const core::DeviceId& deviceId,
                                                     std::string_view dtlsFingerprintSha256) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int digestLen = 0U;
    if (ctx != nullptr) {
        EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
        EVP_DigestUpdate(ctx, kVisualFingerprintDomain.data(), kVisualFingerprintDomain.size());
        EVP_DigestUpdate(ctx, deviceId.bytes().data(), deviceId.bytes().size());
        for (const char ch : dtlsFingerprintSha256) {
            const unsigned char uc =
                static_cast<unsigned char>(std::toupper(static_cast<unsigned char>(ch)));
            EVP_DigestUpdate(ctx, &uc, 1U);
        }
        EVP_DigestFinal_ex(ctx, digest, &digestLen);
        EVP_MD_CTX_free(ctx);
    }

    // Crockford Base32 (excludes I, L, O, U) — 80 bits -> 16 chars formatted XXXX-XXXX-XXXX-XXXX
    static constexpr char kAlphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    std::string out;
    out.reserve(19U);
    std::uint32_t bitBuf = 0U;
    int bitCount = 0;
    int charsEmitted = 0;
    for (std::size_t i = 0U; i < 10U && charsEmitted < 16; ++i) {
        bitBuf = (bitBuf << 8U) | digest[i];
        bitCount += 8;
        while (bitCount >= 5 && charsEmitted < 16) {
            if (charsEmitted > 0 && (charsEmitted % 4) == 0) {
                out.push_back('-');
            }
            bitCount -= 5;
            const std::uint32_t idx = (bitBuf >> static_cast<unsigned>(bitCount)) & 0x1FU;
            out.push_back(kAlphabet[idx]);
            ++charsEmitted;
        }
    }
    return out;
}

core::Result<std::string> DeviceIdentity::computeX509Sha256Fingerprint(std::string_view certPem) {
    if (certPem.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument, "Empty X.509 PEM certificate");
    }
    BIO* bio = BIO_new_mem_buf(certPem.data(), static_cast<int>(certPem.size()));
    if (bio == nullptr) {
        return core::makeError(core::ErrorCode::InternalError, "BIO_new_mem_buf failed");
    }
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (cert == nullptr) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Failed to parse X.509 PEM certificate");
    }
    std::string fp = computeX509Sha256(cert);
    X509_free(cert);
    if (fp.empty()) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to compute X.509 SHA-256 digest");
    }
    return fp;
}

} // namespace remoteplay::security
