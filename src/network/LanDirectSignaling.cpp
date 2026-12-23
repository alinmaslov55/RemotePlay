#include "remoteplay/network/LanDirectSignaling.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/network/SocketTuning.hpp"
#include "remoteplay/protocol/RtpMediaHeader.hpp"
#include "remoteplay/security/CertificatePinning.hpp"
#include "remoteplay/security/SecureMemory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <stop_token>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::network {

namespace {

constexpr std::uint32_t kMaxSignalingFrameBytes = 65536U;

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;

void closeTcpSocket(NativeSocket& s) noexcept {
    if (s != INVALID_SOCKET) {
        closesocket(s);
        s = INVALID_SOCKET;
    }
}

class ScopedWsa final {
public:
    ScopedWsa() noexcept {
        WSADATA data{};
        ok_ = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
    }
    ~ScopedWsa() noexcept {
        if (ok_) {
            WSACleanup();
        }
    }
    [[nodiscard]] bool ok() const noexcept {
        return ok_;
    }

private:
    bool ok_{false};
};
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;

void closeTcpSocket(NativeSocket& s) noexcept {
    if (s >= 0) {
        close(s);
        s = -1;
    }
}
#endif

void configureTcpSocketTimeouts(NativeSocket sock, std::uint32_t timeoutMs) noexcept {
    const int noDelay = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay),
               sizeof(noDelay));
#ifdef _WIN32
    const DWORD tv = timeoutMs;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv{};
    tv.tv_sec = static_cast<long>(timeoutMs / 1000U);
    tv.tv_usec = static_cast<long>((timeoutMs % 1000U) * 1000U);
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

[[nodiscard]] std::string computeX509Sha256Fingerprint(const X509* cert) {
    if (cert == nullptr) {
        return {};
    }
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int len = 0U;
    if (X509_digest(cert, EVP_sha256(), digest, &len) != 1 || len == 0U) {
        return {};
    }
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

[[nodiscard]] bool generateEphemeralEcdsaCert(EVP_PKEY*& outKey, X509*& outCert) {
    outKey = EVP_EC_gen("P-256");
    if (outKey == nullptr) {
        return false;
    }

    outCert = X509_new();
    if (outCert == nullptr) {
        EVP_PKEY_free(outKey);
        outKey = nullptr;
        return false;
    }

    X509_set_version(outCert, 2L); // X.509 v3
    ASN1_INTEGER_set(X509_get_serialNumber(outCert), 1L);
    X509_gmtime_adj(X509_getm_notBefore(outCert), -60L);
    X509_gmtime_adj(X509_getm_notAfter(outCert), 60L * 60L * 24L * 365L);
    X509_set_pubkey(outCert, outKey);

    X509_NAME* name = X509_get_subject_name(outCert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("RemotePlay-LAN"), -1, -1, 0);
    X509_set_issuer_name(outCert, name);

    if (X509_sign(outCert, outKey, EVP_sha256()) <= 0) {
        X509_free(outCert);
        EVP_PKEY_free(outKey);
        outCert = nullptr;
        outKey = nullptr;
        return false;
    }
    return true;
}

[[nodiscard]] int waitSocketEventOrCancel(NativeSocket sock, bool wantWrite,
                                          std::uint32_t timeoutMs,
                                          const std::atomic<bool>* cancelFlag) noexcept {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            return 1; // Cancelled
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return -1; // Timeout
        }
        const auto remainMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int sliceMs = static_cast<int>(std::clamp<std::int64_t>(remainMs, 1LL, 50LL));
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = sock;
        pfd.events = wantWrite ? POLLWRNORM : POLLRDNORM;
        const int rc = ::WSAPoll(&pfd, 1U, sliceMs);
#else
        pollfd pfd{};
        pfd.fd = sock;
        pfd.events = wantWrite ? POLLOUT : POLLIN;
        const int rc = ::poll(&pfd, 1U, sliceMs);
#endif
        if (rc > 0) {
            return 0; // Ready or error/HUP ready to inspect
        }
        if (rc < 0) {
            return -1;
        }
    }
}

void setSocketNonBlocking(NativeSocket sock, bool nonBlocking) noexcept {
#ifdef _WIN32
    u_long mode = nonBlocking ? 1UL : 0UL;
    (void)::ioctlsocket(sock, FIONBIO, &mode);
#else
    const int flags = ::fcntl(sock, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(sock, F_SETFL, nonBlocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
    }
#endif
}

[[nodiscard]] bool sslWriteExact(SSL* ssl, const void* data, std::size_t len,
                                 NativeSocket sock = kInvalidSocket, std::uint32_t timeoutMs = 0U,
                                 const std::atomic<bool>* cancelFlag = nullptr,
                                 bool* outCancelled = nullptr) noexcept {
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t written = 0U;
    const bool nonBlocking = (sock != kInvalidSocket);
    const auto deadline =
        (timeoutMs > 0U) ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs))
                         : std::chrono::steady_clock::time_point{};
    while (written < len) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            if (outCancelled != nullptr) {
                *outCancelled = true;
            }
            return false;
        }
        const int n = SSL_write(ssl, ptr + written, static_cast<int>(len - written));
        if (n > 0) {
            written += static_cast<std::size_t>(n);
            continue;
        }
        if (!nonBlocking) {
            return false;
        }
        const int sslErr = SSL_get_error(ssl, n);
        if (sslErr != SSL_ERROR_WANT_READ && sslErr != SSL_ERROR_WANT_WRITE) {
            return false;
        }
        std::uint32_t remMs = (timeoutMs > 0U) ? timeoutMs : 2000U;
        if (timeoutMs > 0U) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            remMs = static_cast<std::uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        }
        const int waitRc =
            waitSocketEventOrCancel(sock, sslErr == SSL_ERROR_WANT_WRITE, remMs, cancelFlag);
        if (waitRc == 1) {
            if (outCancelled != nullptr) {
                *outCancelled = true;
            }
            return false;
        }
        if (waitRc < 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool sslReadExact(SSL* ssl, void* data, std::size_t len,
                                NativeSocket sock = kInvalidSocket, std::uint32_t timeoutMs = 0U,
                                const std::atomic<bool>* cancelFlag = nullptr,
                                bool* outCancelled = nullptr) noexcept {
    auto* ptr = static_cast<std::uint8_t*>(data);
    std::size_t total = 0U;
    const bool nonBlocking = (sock != kInvalidSocket);
    const auto deadline =
        (timeoutMs > 0U) ? (std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs))
                         : std::chrono::steady_clock::time_point{};
    while (total < len) {
        if (cancelFlag != nullptr && cancelFlag->load(std::memory_order_acquire)) {
            if (outCancelled != nullptr) {
                *outCancelled = true;
            }
            return false;
        }
        const int n = SSL_read(ssl, ptr + total, static_cast<int>(len - total));
        if (n > 0) {
            total += static_cast<std::size_t>(n);
            continue;
        }
        if (!nonBlocking) {
            return false;
        }
        const int sslErr = SSL_get_error(ssl, n);
        if (sslErr != SSL_ERROR_WANT_READ && sslErr != SSL_ERROR_WANT_WRITE) {
            return false;
        }
        std::uint32_t remMs = (timeoutMs > 0U) ? timeoutMs : 2000U;
        if (timeoutMs > 0U) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                return false;
            }
            remMs = static_cast<std::uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        }
        const int waitRc =
            waitSocketEventOrCancel(sock, sslErr == SSL_ERROR_WANT_WRITE, remMs, cancelFlag);
        if (waitRc == 1) {
            if (outCancelled != nullptr) {
                *outCancelled = true;
            }
            return false;
        }
        if (waitRc < 0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool writeFramedPayload(SSL* ssl, std::string_view payload,
                                      NativeSocket sock = kInvalidSocket,
                                      std::uint32_t timeoutMs = 0U,
                                      const std::atomic<bool>* cancelFlag = nullptr,
                                      bool* outCancelled = nullptr) noexcept {
    if (payload.empty() || payload.size() > kMaxSignalingFrameBytes) {
        return false;
    }
    std::array<std::byte, 4> hdr{};
    protocol::writeBe32(hdr.data(), static_cast<std::uint32_t>(payload.size()));
    return sslWriteExact(ssl, hdr.data(), hdr.size(), sock, timeoutMs, cancelFlag, outCancelled) &&
           sslWriteExact(ssl, payload.data(), payload.size(), sock, timeoutMs, cancelFlag,
                         outCancelled);
}

[[nodiscard]] bool readFramedPayload(SSL* ssl, std::string& out, NativeSocket sock = kInvalidSocket,
                                     std::uint32_t timeoutMs = 0U,
                                     const std::atomic<bool>* cancelFlag = nullptr,
                                     bool* outCancelled = nullptr) {
    std::array<std::byte, 4> hdr{};
    if (!sslReadExact(ssl, hdr.data(), hdr.size(), sock, timeoutMs, cancelFlag, outCancelled)) {
        return false;
    }
    const std::uint32_t len = protocol::readBe32(hdr.data());
    if (len == 0U || len > kMaxSignalingFrameBytes) {
        return false;
    }
    out.resize(len);
    return sslReadExact(ssl, out.data(), len, sock, timeoutMs, cancelFlag, outCancelled);
}

[[nodiscard]] nlohmann::json serializeCandidatesJson(const std::vector<IceCandidate>& cands) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : cands) {
        arr.push_back({{"candidate", c.candidate}, {"mid", c.mid}});
    }
    return arr;
}

[[nodiscard]] std::vector<IceCandidate> parseCandidatesJson(const nlohmann::json& arr) {
    std::vector<IceCandidate> out;
    if (!arr.is_array()) {
        return out;
    }
    for (const auto& item : arr) {
        if (item.is_object() && item.contains("candidate") && item["candidate"].is_string()) {
            const std::string candStr = item["candidate"].get<std::string>();
            const std::string midStr = item.value("mid", std::string{});
            out.push_back(classifyIceCandidate(candStr, midStr));
        }
    }
    prioritizeLanHostCandidates(out);
    return out;
}

[[nodiscard]] std::string hexEncodeBytes(std::span<const std::uint8_t> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2U);
    for (const auto b : bytes) {
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

template <std::size_t N>
[[nodiscard]] bool hexDecodeFixed(std::string_view hex, std::array<std::uint8_t, N>& out) noexcept {
    if (hex.size() != N * 2U) {
        return false;
    }
    auto nib = [](char ch) noexcept -> int {
        if (ch >= '0' && ch <= '9')
            return ch - '0';
        if (ch >= 'a' && ch <= 'f')
            return 10 + (ch - 'a');
        if (ch >= 'A' && ch <= 'F')
            return 10 + (ch - 'A');
        return -1;
    };
    for (std::size_t i = 0U; i < N; ++i) {
        const int hi = nib(hex[i * 2U]);
        const int lo = nib(hex[i * 2U + 1U]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return true;
}

[[nodiscard]] nlohmann::json serializePublicIdentityJson(const security::DevicePublicIdentity& id) {
    return {
        {"deviceId", id.deviceId.toHex()},
        {"certPem", id.dtlsCertificatePem},
        {"dtlsFp", id.dtlsFingerprintSha256},
        {"visualFp", id.visualFingerprint},
        {"bindingSig", hexEncodeBytes(id.dtlsBindingSignature)},
    };
}

[[nodiscard]] bool parsePublicIdentityJson(const nlohmann::json& j,
                                           security::DevicePublicIdentity& out) {
    if (!j.is_object()) {
        return false;
    }
    auto idRes = core::DeviceId::fromHex(j.value("deviceId", std::string{}));
    if (!idRes.has_value()) {
        return false;
    }
    out.deviceId = *idRes;
    out.dtlsCertificatePem = j.value("certPem", std::string{});
    out.dtlsFingerprintSha256 = j.value("dtlsFp", std::string{});
    out.visualFingerprint = j.value("visualFp", std::string{});
    return hexDecodeFixed(j.value("bindingSig", std::string{}), out.dtlsBindingSignature);
}

[[nodiscard]] std::string serializePairInitJson(const security::PairInitMessage& init) {
    nlohmann::json j = {
        {"version", 1},
        {"type", "pair_init"},
        {"guestIdentity", serializePublicIdentityJson(init.guestIdentity)},
        {"guestDeviceName", init.guestDeviceName},
        {"guestEphPub", hexEncodeBytes(init.guestEphemeralX25519Pub)},
        {"guestNonce", hexEncodeBytes(init.guestNonce)},
        {"codeCommit", hexEncodeBytes(init.codeCommitment)},
        {"guestSig", hexEncodeBytes(init.guestSignature)},
    };
    return j.dump();
}

[[nodiscard]] bool parsePairInitJson(const nlohmann::json& j, security::PairInitMessage& out) {
    if (!j.is_object() || j.value("version", 0) != 1 ||
        j.value("type", std::string{}) != "pair_init" || !j.contains("guestIdentity")) {
        return false;
    }
    out = {};
    if (!parsePublicIdentityJson(j["guestIdentity"], out.guestIdentity)) {
        return false;
    }
    out.guestDeviceName = j.value("guestDeviceName", std::string{});
    return hexDecodeFixed(j.value("guestEphPub", std::string{}), out.guestEphemeralX25519Pub) &&
           hexDecodeFixed(j.value("guestNonce", std::string{}), out.guestNonce) &&
           hexDecodeFixed(j.value("codeCommit", std::string{}), out.codeCommitment) &&
           hexDecodeFixed(j.value("guestSig", std::string{}), out.guestSignature);
}

[[nodiscard]] std::string serializePairResponseJson(const security::PairResponseMessage& resp) {
    nlohmann::json j = {
        {"version", 1},
        {"type", "pair_response"},
        {"accepted", resp.accepted},
        {"errorCode", static_cast<std::uint32_t>(resp.errorCode)},
        {"rejectReason", resp.rejectReason},
        {"hostIdentity", serializePublicIdentityJson(resp.hostIdentity)},
        {"hostDeviceName", resp.hostDeviceName},
        {"hostEphPub", hexEncodeBytes(resp.hostEphemeralX25519Pub)},
        {"hostNonce", hexEncodeBytes(resp.hostNonce)},
        {"hostConfirmMac", hexEncodeBytes(resp.hostConfirmationMac)},
        {"hostSig", hexEncodeBytes(resp.hostSignature)},
    };
    return j.dump();
}

[[nodiscard]] bool parsePairResponseJson(std::string_view text,
                                         security::PairResponseMessage& out) {
    try {
        const auto j = nlohmann::json::parse(text);
        if (!j.is_object() || j.value("version", 0) != 1 ||
            j.value("type", std::string{}) != "pair_response") {
            return false;
        }
        out = {};
        out.accepted = j.value("accepted", false);
        out.errorCode = static_cast<core::ErrorCode>(j.value("errorCode", 0U));
        out.rejectReason = j.value("rejectReason", std::string{});
        out.hostDeviceName = j.value("hostDeviceName", std::string{});
        if (!out.accepted) {
            return true;
        }
        if (!j.contains("hostIdentity") ||
            !parsePublicIdentityJson(j["hostIdentity"], out.hostIdentity)) {
            return false;
        }
        return hexDecodeFixed(j.value("hostEphPub", std::string{}), out.hostEphemeralX25519Pub) &&
               hexDecodeFixed(j.value("hostNonce", std::string{}), out.hostNonce) &&
               hexDecodeFixed(j.value("hostConfirmMac", std::string{}), out.hostConfirmationMac) &&
               hexDecodeFixed(j.value("hostSig", std::string{}), out.hostSignature);
    } catch (...) {
        return false;
    }
}

[[nodiscard]] std::string serializeOfferJson(const LanSignalingOffer& offer) {
    nlohmann::json j = {
        {"version", 1},
        {"type", "offer"},
        {"guestDeviceId", offer.guestDeviceId.toHex()},
        {"guestDeviceName", offer.guestDeviceName},
        {"pairingToken", offer.pairingToken},
        {"sdp", offer.offerSdp.sdp},
        {"candidates", serializeCandidatesJson(offer.hostCandidates)},
    };
    if (offer.offerSdp.fingerprint.has_value()) {
        j["dtlsFpAlg"] = offer.offerSdp.fingerprint->algorithm;
        j["dtlsFpVal"] = offer.offerSdp.fingerprint->value;
    }
    if (offer.reconnectProof.has_value()) {
        const auto& p = *offer.reconnectProof;
        j["reconnectProof"] = {
            {"guestDeviceId", p.guestDeviceId.toHex()},
            {"hostDeviceId", p.hostDeviceId.toHex()},
            {"guestDtlsFp", p.guestDtlsFingerprintSha256},
            {"timestampUnixSec", p.timestampUnixSec},
            {"nonce", hexEncodeBytes(p.nonce)},
            {"signature", hexEncodeBytes(p.signature)},
        };
    }
    return j.dump();
}

[[nodiscard]] bool parseOfferJson(std::string_view text, LanSignalingOffer& out) {
    try {
        const auto j = nlohmann::json::parse(text);
        if (!j.is_object() || j.value("version", 0) != 1) {
            return false;
        }
        auto idRes = core::DeviceId::fromHex(j.value("guestDeviceId", std::string{}));
        if (!idRes.has_value()) {
            return false;
        }
        out = {};
        out.guestDeviceId = *idRes;
        out.guestDeviceName = j.value("guestDeviceName", std::string{});
        out.pairingToken = j.value("pairingToken", std::string{});
        out.offerSdp.type = SdpType::Offer;
        out.offerSdp.sdp = j.value("sdp", std::string{});
        if (out.offerSdp.sdp.empty()) {
            return false;
        }
        if (j.contains("dtlsFpVal") && j["dtlsFpVal"].is_string()) {
            out.offerSdp.fingerprint = CertificateFingerprint{
                .algorithm = j.value("dtlsFpAlg", std::string{"sha-256"}),
                .value = j["dtlsFpVal"].get<std::string>(),
            };
        }
        if (j.contains("candidates")) {
            out.hostCandidates = parseCandidatesJson(j["candidates"]);
        }
        if (j.contains("reconnectProof") && j["reconnectProof"].is_object()) {
            const auto& pj = j["reconnectProof"];
            auto gRes = core::DeviceId::fromHex(pj.value("guestDeviceId", std::string{}));
            auto hRes = core::DeviceId::fromHex(pj.value("hostDeviceId", std::string{}));
            security::TrustedReconnectProof p{};
            if (!gRes.has_value() || !hRes.has_value() ||
                !hexDecodeFixed(pj.value("nonce", std::string{}), p.nonce) ||
                !hexDecodeFixed(pj.value("signature", std::string{}), p.signature)) {
                return false;
            }
            p.guestDeviceId = *gRes;
            p.hostDeviceId = *hRes;
            p.guestDtlsFingerprintSha256 = pj.value("guestDtlsFp", std::string{});
            p.timestampUnixSec = pj.value("timestampUnixSec", std::int64_t{0});
            out.reconnectProof = std::move(p);
        }
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] std::string serializeAnswerJson(const LanSignalingAnswer& ans) {
    nlohmann::json j = {
        {"version", 1},
        {"accepted", ans.accepted},
        {"rejectReason", ans.rejectReason},
        {"hostDeviceId", ans.hostDeviceId.toHex()},
        {"hostDeviceName", ans.hostDeviceName},
        {"sdp", ans.answerSdp.sdp},
        {"candidates", serializeCandidatesJson(ans.hostCandidates)},
    };
    if (ans.answerSdp.fingerprint.has_value()) {
        j["dtlsFpAlg"] = ans.answerSdp.fingerprint->algorithm;
        j["dtlsFpVal"] = ans.answerSdp.fingerprint->value;
    }
    return j.dump();
}

[[nodiscard]] bool parseAnswerJson(std::string_view text, LanSignalingAnswer& out) {
    try {
        const auto j = nlohmann::json::parse(text);
        if (!j.is_object() || j.value("version", 0) != 1) {
            return false;
        }
        out = {};
        out.accepted = j.value("accepted", false);
        out.rejectReason = j.value("rejectReason", std::string{});
        if (const auto idHex = j.value("hostDeviceId", std::string{}); !idHex.empty()) {
            if (auto idRes = core::DeviceId::fromHex(idHex); idRes.has_value()) {
                out.hostDeviceId = *idRes;
            }
        }
        out.hostDeviceName = j.value("hostDeviceName", std::string{});
        out.answerSdp.type = SdpType::Answer;
        out.answerSdp.sdp = j.value("sdp", std::string{});
        if (j.contains("dtlsFpVal") && j["dtlsFpVal"].is_string()) {
            out.answerSdp.fingerprint = CertificateFingerprint{
                .algorithm = j.value("dtlsFpAlg", std::string{"sha-256"}),
                .value = j["dtlsFpVal"].get<std::string>(),
            };
        }
        if (j.contains("candidates")) {
            out.hostCandidates = parseCandidatesJson(j["candidates"]);
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

// ---------------------------------------------------------------------------
// LanDirectSignalingServer
// ---------------------------------------------------------------------------
struct LanDirectSignalingServer::Impl {
#ifdef _WIN32
    ScopedWsa wsa{};
#endif
    LanSignalingServerConfig config{};
    OfferHandler handler{};
    std::mutex offerHandlerMutex{};
    mutable std::mutex pairingMutex{};
    PairingHandler pairingHandler{};
    SSL_CTX* sslCtx{nullptr};
    NativeSocket listenSock{kInvalidSocket};
    std::uint16_t boundPort{0U};
    std::string tlsFingerprint{};
    std::atomic<bool> running{false};
    std::atomic<bool> shuttingDown{false};
    std::jthread acceptThread{};

    static constexpr std::uint32_t kMaxConcurrentClients = 8U;
    std::mutex clientWorkersMutex{};
    std::condition_variable clientWorkersCv{};
    std::uint32_t activeClientWorkers{0U};
    std::vector<NativeSocket> activeClientSockets{};

    [[nodiscard]] bool waitReadableOrShutdown(NativeSocket sock,
                                              std::uint32_t timeoutMs) const noexcept {
        const std::int64_t deadlineUs =
            core::nowUs() + static_cast<std::int64_t>(timeoutMs) * 1000LL;
        while (!shuttingDown.load(std::memory_order_acquire)) {
            const std::int64_t remainingUs = deadlineUs - core::nowUs();
            if (remainingUs <= 0) {
                return false;
            }
            const std::int64_t sliceUs = std::min<std::int64_t>(remainingUs, 40'000LL);
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(sock, &readSet);
            timeval tv{};
            tv.tv_sec = static_cast<long>(sliceUs / 1'000'000LL);
            tv.tv_usec = static_cast<long>(sliceUs % 1'000'000LL);
#ifdef _WIN32
            const int rc = select(0, &readSet, nullptr, nullptr, &tv);
#else
            const int rc = select(sock + 1, &readSet, nullptr, nullptr, &tv);
#endif
            if (rc > 0 && FD_ISSET(sock, &readSet)) {
                return true;
            }
            if (rc < 0) {
                return false;
            }
        }
        return false;
    }

    void handleClient(NativeSocket clientSock) {
        configureTcpSocketTimeouts(clientSock, config.handshakeTimeoutMs);

        // Wait for ClientHello bytes in 40 ms slices so server.stop() exits immediately even if
        // stalled Slowloris TCP clients hold open idle sockets without starting TLS.
        if (!waitReadableOrShutdown(clientSock, config.handshakeTimeoutMs)) {
            {
                std::lock_guard<std::mutex> lock(clientWorkersMutex);
                std::erase(activeClientSockets, clientSock);
            }
            closeTcpSocket(clientSock);
            return;
        }

        SSL* ssl = SSL_new(sslCtx);
        if (ssl == nullptr) {
            {
                std::lock_guard<std::mutex> lock(clientWorkersMutex);
                std::erase(activeClientSockets, clientSock);
            }
            closeTcpSocket(clientSock);
            return;
        }
        SSL_set_fd(ssl, static_cast<int>(clientSock));

        if (SSL_accept(ssl) == 1) {
            std::string reqPayload;
            if (!shuttingDown.load(std::memory_order_acquire) &&
                waitReadableOrShutdown(clientSock, config.handshakeTimeoutMs) &&
                readFramedPayload(ssl, reqPayload)) {
                std::string msgType;
                nlohmann::json parsedRoot;
                try {
                    parsedRoot = nlohmann::json::parse(reqPayload);
                    if (parsedRoot.is_object()) {
                        msgType = parsedRoot.value("type", std::string{"offer"});
                    }
                } catch (...) {
                    msgType.clear();
                }

                if (msgType == "pair_init") {
                    security::PairInitMessage init{};
                    security::PairResponseMessage resp{};
                    resp.accepted = false;
                    PairingHandler pHandler;
                    {
                        std::lock_guard<std::mutex> lock(pairingMutex);
                        pHandler = pairingHandler;
                    }
                    if (!parsePairInitJson(parsedRoot, init)) {
                        resp.errorCode = core::ErrorCode::InvalidArgument;
                        resp.rejectReason = "Malformed PairInit payload";
                    } else if (!config.allowLoopback && !config.hostDeviceId.isZero() &&
                               init.guestIdentity.deviceId == config.hostDeviceId) {
                        resp.errorCode = core::ErrorCode::SelfLoopBlocked;
                        resp.rejectReason = "SelfLoopBlocked: Guest DeviceId matches Host DeviceId";
                    } else if (!pHandler) {
                        resp.errorCode = core::ErrorCode::Unsupported;
                        resp.rejectReason = "Host pairing handler is not enabled";
                    } else {
                        resp = pHandler(init);
                    }
                    const std::string respJson = serializePairResponseJson(resp);
                    (void)writeFramedPayload(ssl, respJson);
                } else {
                    LanSignalingOffer offer{};
                    LanSignalingAnswer ans{};
                    ans.hostDeviceId = config.hostDeviceId;
                    ans.hostDeviceName = config.hostDeviceName;

                    if (!parseOfferJson(reqPayload, offer)) {
                        ans.accepted = false;
                        ans.rejectReason = "Malformed LAN signaling offer";
                    } else if (!config.allowLoopback && !config.hostDeviceId.isZero() &&
                               offer.guestDeviceId == config.hostDeviceId) {
                        RP_LOG_WARN(core::LogCategory::Security,
                                    "Blocked self-loop LAN handshake from identical DeviceId");
                        ans.accepted = false;
                        ans.rejectReason = "SelfLoopBlocked: Guest DeviceId matches Host DeviceId";
                    } else if (handler) {
                        std::unique_lock<std::mutex> offerLock(offerHandlerMutex, std::try_to_lock);
                        if (!offerLock.owns_lock()) {
                            ans.accepted = false;
                            ans.rejectReason =
                                "Host is already handling another incoming connection request";
                        } else {
                            ans = handler(offer);
                            if (ans.hostDeviceId.isZero()) {
                                ans.hostDeviceId = config.hostDeviceId;
                            }
                            if (ans.hostDeviceName.empty()) {
                                ans.hostDeviceName = config.hostDeviceName;
                            }
                        }
                    } else {
                        ans.accepted = false;
                        ans.rejectReason = "Host signaling handler not registered";
                    }

                    const std::string respPayload = serializeAnswerJson(ans);
                    (void)writeFramedPayload(ssl, respPayload);
                }
            }
            SSL_shutdown(ssl);
        }

        SSL_free(ssl);
        {
            std::lock_guard<std::mutex> lock(clientWorkersMutex);
            std::erase(activeClientSockets, clientSock);
        }
        closeTcpSocket(clientSock);
    }

    void acceptLoop(std::stop_token st) {
        while (!st.stop_requested()) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listenSock, &readSet);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 40'000; // 40 ms poll so stop() exits immediately

#ifdef _WIN32
            const int rc = select(0, &readSet, nullptr, nullptr, &tv);
#else
            const int rc = select(listenSock + 1, &readSet, nullptr, nullptr, &tv);
#endif
            if (rc <= 0 || !FD_ISSET(listenSock, &readSet)) {
                continue;
            }

            sockaddr_in clientAddr{};
            socklen_t addrLen = static_cast<socklen_t>(sizeof(clientAddr));
            NativeSocket clientSock =
                accept(listenSock, reinterpret_cast<sockaddr*>(&clientAddr), &addrLen);
            if (clientSock == kInvalidSocket) {
                continue;
            }

            // Dispatch onto bounded concurrent worker thread so a stalled Slowloris TCP client
            // never head-of-line blocks legitimate LAN pairing or signaling handshakes.
            {
                std::lock_guard<std::mutex> lock(clientWorkersMutex);
                if (shuttingDown.load(std::memory_order_acquire) ||
                    activeClientWorkers >= kMaxConcurrentClients) {
                    closeTcpSocket(clientSock);
                    continue;
                }
                ++activeClientWorkers;
                activeClientSockets.push_back(clientSock);
            }

            std::thread([this, clientSock]() {
                handleClient(clientSock);
                {
                    std::lock_guard<std::mutex> lock(clientWorkersMutex);
                    if (activeClientWorkers > 0U) {
                        --activeClientWorkers;
                    }
                }
                clientWorkersCv.notify_all();
            }).detach();
        }
    }

    void cleanup() noexcept {
        shuttingDown.store(true, std::memory_order_release);
        if (acceptThread.joinable()) {
            acceptThread.request_stop();
            acceptThread.join();
        }
        closeTcpSocket(listenSock);

        // Abort any blocked client sockets immediately so stop() returns promptly even under
        // stalled Slowloris connections, then wait until all client workers exit before freeing
        // SSL_CTX.
        {
            std::lock_guard<std::mutex> lock(clientWorkersMutex);
            for (NativeSocket s : activeClientSockets) {
                if (s != kInvalidSocket) {
#ifdef _WIN32
                    shutdown(s, SD_BOTH);
#else
                    shutdown(s, SHUT_RDWR);
#endif
                }
            }
        }
        {
            std::unique_lock<std::mutex> lock(clientWorkersMutex);
            clientWorkersCv.wait(lock, [this]() { return activeClientWorkers == 0U; });
            activeClientSockets.clear();
        }

        if (sslCtx != nullptr) {
            SSL_CTX_free(sslCtx);
            sslCtx = nullptr;
        }
        boundPort = 0U;
        tlsFingerprint.clear();
        running.store(false, std::memory_order_release);
        shuttingDown.store(false, std::memory_order_release);
    }
};

LanDirectSignalingServer::LanDirectSignalingServer() : impl_(std::make_unique<Impl>()) {}

LanDirectSignalingServer::~LanDirectSignalingServer() {
    stop();
}

void LanDirectSignalingServer::setPairingHandler(PairingHandler handler) {
    std::lock_guard<std::mutex> lock(impl_->pairingMutex);
    impl_->pairingHandler = std::move(handler);
}

core::Status LanDirectSignalingServer::start(const LanSignalingServerConfig& config,
                                             OfferHandler handler) {
    stop();

#ifdef _WIN32
    if (!impl_->wsa.ok()) {
        return core::makeError(core::ErrorCode::NetworkError, "WSAStartup failed");
    }
#endif
    if (!handler) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "LanDirectSignalingServer requires a valid OfferHandler");
    }

    impl_->config = config;
    impl_->handler = std::move(handler);

    impl_->sslCtx = SSL_CTX_new(TLS_server_method());
    if (impl_->sslCtx == nullptr) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "SSL_CTX_new(TLS_server_method) failed");
    }
    SSL_CTX_set_min_proto_version(impl_->sslCtx, TLS1_3_VERSION);

    if (config.certificatePem.has_value() && config.privateKeyPem.has_value()) {
        BIO* certBio = BIO_new_mem_buf(config.certificatePem->data(),
                                       static_cast<int>(config.certificatePem->size()));
        BIO* keyBio = BIO_new_mem_buf(config.privateKeyPem->data(),
                                      static_cast<int>(config.privateKeyPem->size()));
        X509* cert = certBio ? PEM_read_bio_X509(certBio, nullptr, nullptr, nullptr) : nullptr;
        EVP_PKEY* pkey =
            keyBio ? PEM_read_bio_PrivateKey(keyBio, nullptr, nullptr, nullptr) : nullptr;
        if (certBio != nullptr) {
            BIO_free(certBio);
        }
        if (keyBio != nullptr) {
            BIO_free(keyBio);
        }
        const bool okCert = (cert != nullptr && SSL_CTX_use_certificate(impl_->sslCtx, cert) == 1);
        const bool okKey = (pkey != nullptr && SSL_CTX_use_PrivateKey(impl_->sslCtx, pkey) == 1);
        if (okCert) {
            impl_->tlsFingerprint = computeX509Sha256Fingerprint(cert);
        }
        if (cert != nullptr) {
            X509_free(cert);
        }
        if (pkey != nullptr) {
            EVP_PKEY_free(pkey);
        }
        // Wipe private key copy held inside impl_->config immediately after SSL_CTX load
        if (impl_->config.privateKeyPem.has_value() && !impl_->config.privateKeyPem->empty()) {
            security::secureZeroMemory(impl_->config.privateKeyPem->data(),
                                       impl_->config.privateKeyPem->size());
            impl_->config.privateKeyPem->clear();
        }
        if (!okCert || !okKey) {
            impl_->cleanup();
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Failed to load in-memory Host TLS certificate/key PEM");
        }
    } else if (config.certificatePemFile.has_value() && config.keyPemFile.has_value()) {
        if (SSL_CTX_use_certificate_file(impl_->sslCtx, config.certificatePemFile->c_str(),
                                         SSL_FILETYPE_PEM) != 1 ||
            SSL_CTX_use_PrivateKey_file(impl_->sslCtx, config.keyPemFile->c_str(),
                                        SSL_FILETYPE_PEM) != 1) {
            impl_->cleanup();
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Failed to load Host TLS certificate/key PEM files");
        }
        const X509* loadedCert = SSL_CTX_get0_certificate(impl_->sslCtx);
        impl_->tlsFingerprint = computeX509Sha256Fingerprint(loadedCert);
    } else {
        EVP_PKEY* pkey = nullptr;
        X509* cert = nullptr;
        if (!generateEphemeralEcdsaCert(pkey, cert)) {
            impl_->cleanup();
            return core::makeError(core::ErrorCode::InternalError,
                                   "Failed to generate ephemeral ECDSA P-256 TLS certificate");
        }
        impl_->tlsFingerprint = computeX509Sha256Fingerprint(cert);
        const bool okCert = (SSL_CTX_use_certificate(impl_->sslCtx, cert) == 1);
        const bool okKey = (SSL_CTX_use_PrivateKey(impl_->sslCtx, pkey) == 1);
        X509_free(cert);
        EVP_PKEY_free(pkey);
        if (!okCert || !okKey) {
            impl_->cleanup();
            return core::makeError(core::ErrorCode::InternalError,
                                   "Failed to attach ephemeral ECDSA cert/key to SSL_CTX");
        }
    }

    impl_->listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (impl_->listenSock == kInvalidSocket) {
        impl_->cleanup();
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to create LAN signaling TCP listen socket");
    }

    const int reuse = 1;
    setsockopt(impl_->listenSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
               sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(config.listenPort);
    if (config.bindAddress.empty() || config.bindAddress == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, config.bindAddress.c_str(), &addr.sin_addr) != 1) {
        impl_->cleanup();
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Invalid LanSignalingServerConfig bindAddress");
    }

    if (bind(impl_->listenSock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
        listen(impl_->listenSock, 8) != 0) {
        impl_->cleanup();
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to bind/listen on LAN signaling port");
    }

    sockaddr_in bound{};
    socklen_t boundLen = static_cast<socklen_t>(sizeof(bound));
    if (getsockname(impl_->listenSock, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0) {
        impl_->boundPort = ntohs(bound.sin_port);
    }

    impl_->running.store(true, std::memory_order_release);
    impl_->acceptThread =
        std::jthread([this](std::stop_token st) { impl_->acceptLoop(std::move(st)); });

    RP_LOG_INFO(core::LogCategory::Network,
                "LanDirectSignalingServer listening on {}:{} (TLS 1.3, fp={})", config.bindAddress,
                impl_->boundPort, impl_->tlsFingerprint);
    return {};
}

void LanDirectSignalingServer::stop() noexcept {
    if (impl_) {
        impl_->cleanup();
    }
}

bool LanDirectSignalingServer::isRunning() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

std::uint16_t LanDirectSignalingServer::listeningPort() const noexcept {
    return impl_ ? impl_->boundPort : 0U;
}

std::string LanDirectSignalingServer::tlsFingerprintSha256() const {
    return impl_ ? impl_->tlsFingerprint : std::string{};
}

void applyDeviceIdentity(LanSignalingServerConfig& config,
                         const security::DeviceIdentity& identity) {
    config.hostDeviceId = identity.deviceId();
    config.certificatePem = identity.dtlsCertificatePem();
    config.privateKeyPem = std::string(identity.dtlsPrivateKeyPemForInMemoryUse());
}

namespace {

[[nodiscard]] core::Result<std::string>
exchangeTlsFramedJson(const LanSignalingClientConfig& config, std::string_view requestJson) {
#ifdef _WIN32
    ScopedWsa wsa;
    if (!wsa.ok()) {
        return core::makeError(core::ErrorCode::NetworkError, "WSAStartup failed");
    }
#endif

    if (config.hostAddress.empty() || config.hostPort == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "LanSignalingClientConfig requires hostAddress and hostPort");
    }

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(config.hostPort);
    if (inet_pton(AF_INET, config.hostAddress.c_str(), &dst.sin_addr) != 1) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Invalid IPv4 hostAddress for LAN signaling");
    }

    NativeSocket sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == kInvalidSocket) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to create LAN signaling TCP client socket");
    }
    configureTcpSocketTimeouts(sock, config.ioTimeoutMs);
    setSocketNonBlocking(sock, true);

    if (config.cancelFlag != nullptr && config.cancelFlag->load(std::memory_order_acquire)) {
        closeTcpSocket(sock);
        return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
    }

    const std::uint32_t connectBudgetMs =
        (config.connectTimeoutMs > 0U) ? config.connectTimeoutMs : 2000U;
    if (connect(sock, reinterpret_cast<const sockaddr*>(&dst), sizeof(dst)) != 0) {
#ifdef _WIN32
        const int err = ::WSAGetLastError();
        const bool inProgress = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
#else
        const bool inProgress = (errno == EINPROGRESS);
#endif
        if (!inProgress) {
            closeTcpSocket(sock);
            return core::makeError(core::ErrorCode::ConnectionRefused,
                                   "Failed to connect to LAN Host signaling port");
        }
        const int waitRc =
            waitSocketEventOrCancel(sock, /*wantWrite=*/true, connectBudgetMs, config.cancelFlag);
        if (waitRc == 1) {
            closeTcpSocket(sock);
            return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
        }
        if (waitRc < 0) {
            closeTcpSocket(sock);
            return core::makeError(core::ErrorCode::Timeout,
                                   "Timed out connecting to LAN Host signaling port");
        }
        int soErr = 0;
#ifdef _WIN32
        int soLen = sizeof(soErr);
        const int optRc =
            getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &soLen);
#else
        socklen_t soLen = sizeof(soErr);
        const int optRc = getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &soLen);
#endif
        if (optRc != 0 || soErr != 0) {
            closeTcpSocket(sock);
            return core::makeError(core::ErrorCode::ConnectionRefused,
                                   "Failed to connect to LAN Host signaling port");
        }
    }

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    if (ctx == nullptr) {
        closeTcpSocket(sock);
        return core::makeError(core::ErrorCode::NetworkError,
                               "SSL_CTX_new(TLS_client_method) failed");
    }
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);

    SSL* ssl = SSL_new(ctx);
    if (ssl == nullptr) {
        SSL_CTX_free(ctx);
        closeTcpSocket(sock);
        return core::makeError(core::ErrorCode::NetworkError, "SSL_new failed");
    }
    SSL_set_fd(ssl, static_cast<int>(sock));

    auto cleanup = [&]() noexcept {
        SSL_shutdown(ssl);
        SSL_free(ssl);
        SSL_CTX_free(ctx);
        closeTcpSocket(sock);
    };

    const auto handshakeDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(connectBudgetMs);
    for (;;) {
        if (config.cancelFlag != nullptr && config.cancelFlag->load(std::memory_order_acquire)) {
            cleanup();
            return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
        }
        const int hsRc = SSL_connect(ssl);
        if (hsRc == 1) {
            break;
        }
        const int sslErr = SSL_get_error(ssl, hsRc);
        if (sslErr != SSL_ERROR_WANT_READ && sslErr != SSL_ERROR_WANT_WRITE) {
            cleanup();
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "TLS 1.3 handshake with LAN Host failed");
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= handshakeDeadline) {
            cleanup();
            return core::makeError(core::ErrorCode::Timeout,
                                   "TLS 1.3 handshake with LAN Host timed out");
        }
        const auto remMs = static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(handshakeDeadline - now).count());
        const int waitRc =
            waitSocketEventOrCancel(sock, sslErr == SSL_ERROR_WANT_WRITE,
                                    std::max<std::uint32_t>(1U, remMs), config.cancelFlag);
        if (waitRc == 1) {
            cleanup();
            return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
        }
        if (waitRc < 0) {
            cleanup();
            return core::makeError(core::ErrorCode::Timeout,
                                   "TLS 1.3 handshake with LAN Host timed out");
        }
    }

    X509* peerCert = SSL_get1_peer_certificate(ssl);
    const std::string peerFp = computeX509Sha256Fingerprint(peerCert);
    if (peerCert != nullptr) {
        X509_free(peerCert);
    }
    if (peerFp.empty()) {
        cleanup();
        return core::makeError(core::ErrorCode::AuthFailed,
                               "LAN Host did not present a valid TLS X.509 certificate");
    }
    if (config.expectedHostTlsFingerprintSha256.has_value() &&
        !config.expectedHostTlsFingerprintSha256->empty() &&
        !security::constantTimeFingerprintEquals(*config.expectedHostTlsFingerprintSha256,
                                                 peerFp)) {
        RP_LOG_ERROR(core::LogCategory::Security,
                     "LAN Host TLS certificate fingerprint mismatch — aborting handshake!");
        cleanup();
        return core::makeError(core::ErrorCode::AuthFailed,
                               "LAN Host TLS SHA-256 fingerprint does not match discovered/pinned "
                               "Host");
    }

    if (config.cancelFlag != nullptr && config.cancelFlag->load(std::memory_order_acquire)) {
        cleanup();
        return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
    }

    bool writeCancelled = false;
    if (!writeFramedPayload(ssl, requestJson, sock, config.ioTimeoutMs, config.cancelFlag,
                            &writeCancelled)) {
        cleanup();
        if (writeCancelled) {
            return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
        }
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to write LAN signaling payload over TLS 1.3");
    }

    std::string responseJson;
    bool cancelled = false;
    if (!readFramedPayload(ssl, responseJson, sock, config.ioTimeoutMs, config.cancelFlag,
                           &cancelled)) {
        cleanup();
        if (cancelled) {
            return core::makeError(core::ErrorCode::Timeout, "LAN signaling cancelled by caller");
        }
        return core::makeError(core::ErrorCode::NetworkError,
                               "Failed to read LAN signaling response over TLS 1.3");
    }

    cleanup();
    return responseJson;
}

} // namespace

// ---------------------------------------------------------------------------
// LanDirectSignalingClient
// ---------------------------------------------------------------------------
core::Result<LanSignalingAnswer>
LanDirectSignalingClient::exchangeOffer(const LanSignalingClientConfig& config,
                                        const LanSignalingOffer& offer) {
    const std::string offerJson = serializeOfferJson(offer);
    auto respJsonRes = exchangeTlsFramedJson(config, offerJson);
    if (!respJsonRes.has_value()) {
        return std::unexpected(std::move(respJsonRes.error()));
    }

    LanSignalingAnswer answer{};
    if (!parseAnswerJson(*respJsonRes, answer)) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "Malformed LAN signaling answer JSON from Host");
    }
    if (!answer.accepted && answer.rejectReason.find("SelfLoopBlocked") != std::string::npos) {
        return core::makeError(core::ErrorCode::SelfLoopBlocked, answer.rejectReason);
    }
    return answer;
}

core::Result<security::PairResponseMessage>
LanDirectSignalingClient::exchangePairing(const LanSignalingClientConfig& config,
                                          const security::PairInitMessage& init) {
    const std::string initJson = serializePairInitJson(init);
    auto respJsonRes = exchangeTlsFramedJson(config, initJson);
    if (!respJsonRes.has_value()) {
        return std::unexpected(std::move(respJsonRes.error()));
    }

    security::PairResponseMessage resp{};
    if (!parsePairResponseJson(*respJsonRes, resp)) {
        return core::makeError(core::ErrorCode::NetworkError,
                               "Malformed PairResponse JSON from Host");
    }
    return resp;
}

// ---------------------------------------------------------------------------
// ConnectionPolicy::LanDirectOnly Fast-Path Helpers
// ---------------------------------------------------------------------------
namespace {

struct LanGatherState {
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<SessionDescription> localDesc;
    std::vector<IceCandidate> candidates;
    bool gatheringComplete{false};
};

struct ScopedClearGatherCallbacks {
    PeerConnection& pc;
    ~ScopedClearGatherCallbacks() noexcept {
        pc.onLocalDescription(nullptr);
        pc.onLocalCandidate(nullptr);
        pc.onGatheringStateChange(nullptr);
    }
};

} // namespace

core::Result<GatheredLanDescription> gatherLanDirectOffer(PeerConnection& guestPc,
                                                          std::uint32_t maxGatherMs) {
    auto state = std::make_shared<LanGatherState>();
    ScopedClearGatherCallbacks clearGuard{guestPc};

    guestPc.onLocalDescription([state](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->localDesc = d;
        state->cv.notify_all();
    });
    guestPc.onLocalCandidate([state](const IceCandidate& c) {
        if (c.type != IceCandidateType::Host) {
            return;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        state->candidates.push_back(c);
        state->cv.notify_all();
    });
    guestPc.onGatheringStateChange([state](IceGatheringState s) {
        if (s == IceGatheringState::Complete) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->gatheringComplete = true;
            state->cv.notify_all();
        }
    });

    if (auto st = guestPc.startLocalOffer(); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxGatherMs);
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->cv.wait_until(lock, deadline, [&]() {
            return state->localDesc.has_value() &&
                   (state->gatheringComplete || !state->candidates.empty());
        });
        // Give a tiny 15 ms grace window after first host candidate for dual-stack / other NICs
        if (state->localDesc.has_value() && !state->gatheringComplete) {
            state->cv.wait_for(lock, std::chrono::milliseconds(15),
                               [&]() { return state->gatheringComplete; });
        }
    }

    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->localDesc.has_value()) {
        return core::makeError(core::ErrorCode::Timeout,
                               "Timed out waiting for LanDirectOnly local SDP Offer");
    }

    auto candidates = state->candidates;
    prioritizeLanHostCandidates(candidates);
    return GatheredLanDescription{
        .description = *state->localDesc,
        .hostCandidates = std::move(candidates),
    };
}

core::Result<GatheredLanDescription> createLanDirectAnswer(PeerConnection& hostPc,
                                                           const LanSignalingOffer& offer,
                                                           std::uint32_t maxGatherMs) {
    auto state = std::make_shared<LanGatherState>();
    ScopedClearGatherCallbacks clearGuard{hostPc};

    hostPc.onLocalDescription([state](const SessionDescription& d) {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->localDesc = d;
        state->cv.notify_all();
    });
    hostPc.onLocalCandidate([state](const IceCandidate& c) {
        if (c.type != IceCandidateType::Host) {
            return;
        }
        std::lock_guard<std::mutex> lock(state->mutex);
        state->candidates.push_back(c);
        state->cv.notify_all();
    });
    hostPc.onGatheringStateChange([state](IceGatheringState s) {
        if (s == IceGatheringState::Complete) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->gatheringComplete = true;
            state->cv.notify_all();
        }
    });

    if (auto st = hostPc.setRemoteDescription(offer.offerSdp); !st.has_value()) {
        return std::unexpected(std::move(st.error()));
    }

    for (const auto& remoteCand : offer.hostCandidates) {
        (void)hostPc.addRemoteCandidate(remoteCand);
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxGatherMs);
    {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->cv.wait_until(lock, deadline, [&]() {
            return state->localDesc.has_value() &&
                   (state->gatheringComplete || !state->candidates.empty());
        });
        if (state->localDesc.has_value() && !state->gatheringComplete) {
            state->cv.wait_for(lock, std::chrono::milliseconds(15),
                               [&]() { return state->gatheringComplete; });
        }
    }

    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->localDesc.has_value()) {
        return core::makeError(core::ErrorCode::Timeout,
                               "Timed out waiting for LanDirectOnly local SDP Answer");
    }

    auto candidates = state->candidates;
    prioritizeLanHostCandidates(candidates);
    return GatheredLanDescription{
        .description = *state->localDesc,
        .hostCandidates = std::move(candidates),
    };
}

} // namespace remoteplay::network
