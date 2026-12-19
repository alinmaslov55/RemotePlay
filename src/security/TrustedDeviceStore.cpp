#include "remoteplay/security/TrustedDeviceStore.hpp"

#include "remoteplay/core/Logging.hpp"
#include "remoteplay/security/CertificatePinning.hpp"

#include <array>
#include <cstring>
#include <ctime>

namespace remoteplay::security {

namespace {

constexpr std::array<std::uint8_t, 4> kStoreMagic = {'R', 'P', 'T', 'D'};
constexpr std::uint8_t kStoreVersion = 1U;
constexpr std::size_t kMaxReplayCacheEntries = 512U;

void writeU32Le(std::vector<std::byte>& dst, std::uint32_t v) {
    dst.push_back(static_cast<std::byte>(v & 0xFFU));
    dst.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
    dst.push_back(static_cast<std::byte>((v >> 16U) & 0xFFU));
    dst.push_back(static_cast<std::byte>((v >> 24U) & 0xFFU));
}

void writeI64Le(std::vector<std::byte>& dst, std::int64_t v) {
    const auto u = static_cast<std::uint64_t>(v);
    for (std::size_t i = 0U; i < 8U; ++i) {
        dst.push_back(static_cast<std::byte>((u >> (i * 8U)) & 0xFFU));
    }
}

void writeString(std::vector<std::byte>& dst, std::string_view s) {
    writeU32Le(dst, static_cast<std::uint32_t>(s.size()));
    const std::size_t old = dst.size();
    dst.resize(old + s.size());
    if (!s.empty()) {
        std::memcpy(dst.data() + old, s.data(), s.size());
    }
}

[[nodiscard]] bool readU32Le(std::span<const std::byte> buf, std::size_t& pos,
                             std::uint32_t& out) noexcept {
    if (pos + 4U > buf.size()) {
        return false;
    }
    out = static_cast<std::uint32_t>(static_cast<std::uint8_t>(buf[pos + 0U])) |
          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(buf[pos + 1U])) << 8U) |
          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(buf[pos + 2U])) << 16U) |
          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(buf[pos + 3U])) << 24U);
    pos += 4U;
    return true;
}

[[nodiscard]] bool readI64Le(std::span<const std::byte> buf, std::size_t& pos,
                             std::int64_t& out) noexcept {
    if (pos + 8U > buf.size()) {
        return false;
    }
    std::uint64_t u = 0U;
    for (std::size_t i = 0U; i < 8U; ++i) {
        u |= (static_cast<std::uint64_t>(static_cast<std::uint8_t>(buf[pos + i])) << (i * 8U));
    }
    pos += 8U;
    out = static_cast<std::int64_t>(u);
    return true;
}

[[nodiscard]] bool readString(std::span<const std::byte> buf, std::size_t& pos, std::string& out,
                              std::size_t maxLen = 4096U) {
    std::uint32_t len = 0U;
    if (!readU32Le(buf, pos, len) || len > maxLen || pos + len > buf.size()) {
        return false;
    }
    out.assign(reinterpret_cast<const char*>(buf.data() + pos), len);
    pos += len;
    return true;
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

} // namespace

core::Status TrustedDeviceStore::load(ISecureKeystore& keystore, std::string_view keySlot) {
    std::lock_guard<std::mutex> lock(mutex_);
    keystore_ = &keystore;
    keySlot_ = std::string(keySlot);
    devices_.clear();

    if (!keystore_->exists(keySlot_)) {
        return {};
    }

    auto rawRes = keystore_->loadSecret(keySlot_);
    if (!rawRes.has_value()) {
        return std::unexpected(std::move(rawRes.error()));
    }

    const auto buf = rawRes->span();
    if (buf.size() < 9U || std::memcmp(buf.data(), kStoreMagic.data(), kStoreMagic.size()) != 0 ||
        static_cast<std::uint8_t>(buf[4]) != kStoreVersion) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "TrustedDeviceStore vault header is malformed");
    }

    std::size_t pos = 5U;
    std::uint32_t count = 0U;
    if (!readU32Le(buf, pos, count) || count > 4096U) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "TrustedDeviceStore record count is invalid");
    }

    for (std::uint32_t i = 0U; i < count; ++i) {
        if (pos + core::DeviceId::kSize > buf.size()) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "TrustedDeviceStore truncated DeviceId");
        }
        std::array<std::uint8_t, core::DeviceId::kSize> rawId{};
        std::memcpy(rawId.data(), buf.data() + pos, rawId.size());
        pos += rawId.size();

        TrustedDeviceRecord rec{};
        rec.deviceId = core::DeviceId(rawId);
        std::uint32_t permMask = 0U;
        if (!readString(buf, pos, rec.deviceName, 256U) ||
            !readString(buf, pos, rec.dtlsFingerprintSha256, 128U) ||
            !readString(buf, pos, rec.visualFingerprint, 64U) ||
            !readI64Le(buf, pos, rec.pairedAtUnixSec) ||
            !readI64Le(buf, pos, rec.lastConnectedUnixSec) || !readU32Le(buf, pos, permMask)) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "TrustedDeviceStore record is malformed");
        }
        rec.defaultPermissions = core::PermissionFlags(permMask);
        devices_[rec.deviceId] = std::move(rec);
    }

    RP_LOG_INFO(core::LogCategory::Security, "Loaded {} trusted device(s) from encrypted keystore",
                devices_.size());
    return {};
}

core::Status TrustedDeviceStore::addOrUpdate(const TrustedDeviceRecord& record) {
    if (record.deviceId.isZero()) {
        return core::makeError(core::ErrorCode::InvalidArgument, "Cannot trust a zero DeviceId");
    }
    const std::string normalizedFp = normalizeSha256Fingerprint(record.dtlsFingerprintSha256);
    if (normalizedFp.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "TrustedDeviceRecord requires a valid SHA-256 DTLS fingerprint");
    }

    TrustedDeviceRecord clean = record;
    clean.dtlsFingerprintSha256 = normalizedFp;
    if (clean.pairedAtUnixSec == 0) {
        clean.pairedAtUnixSec = static_cast<std::int64_t>(std::time(nullptr));
    }

    std::lock_guard<std::mutex> lock(mutex_);
    devices_[clean.deviceId] = std::move(clean);
    return persistLocked();
}

core::Status TrustedDeviceStore::revoke(const core::DeviceId& deviceId) {
    std::vector<RevocationCallback> callbacks;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto erased = devices_.erase(deviceId);
        if (erased > 0U) {
            if (auto st = persistLocked(); !st.has_value()) {
                return st;
            }
            RP_LOG_WARN(core::LogCategory::Security,
                        "Revoked trusted device {} — terminating active sessions",
                        deviceId.toHex().substr(0U, 12U));
        }
        callbacks.reserve(listeners_.size());
        for (const auto& [id, cb] : listeners_) {
            if (cb) {
                callbacks.push_back(cb);
            }
        }
    }

    // Invoke revocation hooks strictly outside mutex to avoid lock inversion with HostSession
    for (const auto& cb : callbacks) {
        cb(deviceId);
    }
    return {};
}

void TrustedDeviceStore::recordConnected(const core::DeviceId& deviceId,
                                         std::optional<std::int64_t> nowUnixSecOverride) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = devices_.find(deviceId); it != devices_.end()) {
        it->second.lastConnectedUnixSec =
            nowUnixSecOverride.value_or(static_cast<std::int64_t>(std::time(nullptr)));
        (void)persistLocked();
    }
}

bool TrustedDeviceStore::isTrusted(const core::DeviceId& deviceId) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return devices_.contains(deviceId);
}

std::optional<TrustedDeviceRecord> TrustedDeviceStore::find(const core::DeviceId& deviceId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto it = devices_.find(deviceId); it != devices_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::vector<TrustedDeviceRecord> TrustedDeviceStore::listAll() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<TrustedDeviceRecord> out;
    out.reserve(devices_.size());
    for (const auto& [id, rec] : devices_) {
        out.push_back(rec);
    }
    return out;
}

std::size_t TrustedDeviceStore::size() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return devices_.size();
}

core::Result<TrustedDeviceRecord> TrustedDeviceStore::verifyReconnectRequest(
    const TrustedReconnectProof& proof, const core::DeviceId& hostDeviceId,
    std::optional<std::int64_t> nowUnixSecOverride, std::int64_t maxSkewSec) {
    TrustedDeviceRecord rec{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = devices_.find(proof.guestDeviceId);
        if (it == devices_.end()) {
            return core::makeError(core::ErrorCode::PermissionDenied,
                                   "Guest device is not trusted or was revoked; re-pairing "
                                   "required");
        }
        rec = it->second;
    }

    if (auto st = PairingHandshake::verifyTrustedReconnectProof(
            proof, hostDeviceId, rec.dtlsFingerprintSha256, nowUnixSecOverride, maxSkewSec);
        !st.has_value()) {
        return std::unexpected(std::move(st.error()));
    }

    // Replay defense: reject duplicate nonces within the active window
    const std::string nonceHex = hexEncodeBytes(proof.nonce);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Re-check trust under lock in case revoke() raced with Ed25519 verify
        if (!devices_.contains(proof.guestDeviceId)) {
            return core::makeError(core::ErrorCode::PermissionDenied,
                                   "Guest device was revoked during handshake");
        }
        if (seenNonces_.contains(nonceHex)) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Replayed TrustedReconnectProof nonce rejected");
        }
        seenNonces_.insert(nonceHex);
        nonceOrder_.push_back(nonceHex);
        while (nonceOrder_.size() > kMaxReplayCacheEntries) {
            seenNonces_.erase(nonceOrder_.front());
            nonceOrder_.pop_front();
        }
    }

    return rec;
}

std::uint64_t TrustedDeviceStore::addRevocationListener(RevocationCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t id = nextListenerId_++;
    listeners_.emplace(id, std::move(callback));
    return id;
}

void TrustedDeviceStore::removeRevocationListener(std::uint64_t listenerId) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    listeners_.erase(listenerId);
}

core::Status TrustedDeviceStore::persistLocked() {
    if (keystore_ == nullptr) {
        return {}; // In-memory mode when no keystore bound
    }

    std::vector<std::byte> buf;
    buf.reserve(64U + devices_.size() * 256U);
    for (const auto b : kStoreMagic) {
        buf.push_back(static_cast<std::byte>(b));
    }
    buf.push_back(static_cast<std::byte>(kStoreVersion));
    writeU32Le(buf, static_cast<std::uint32_t>(devices_.size()));

    for (const auto& [id, rec] : devices_) {
        const auto idBytes = rec.deviceId.bytes();
        const std::size_t old = buf.size();
        buf.resize(old + idBytes.size());
        std::memcpy(buf.data() + old, idBytes.data(), idBytes.size());
        writeString(buf, rec.deviceName);
        writeString(buf, rec.dtlsFingerprintSha256);
        writeString(buf, rec.visualFingerprint);
        writeI64Le(buf, rec.pairedAtUnixSec);
        writeI64Le(buf, rec.lastConnectedUnixSec);
        writeU32Le(buf, rec.defaultPermissions.raw());
    }

    return keystore_->storeSecret(keySlot_, buf);
}

} // namespace remoteplay::security
