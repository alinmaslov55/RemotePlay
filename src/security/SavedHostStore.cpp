#include "remoteplay/security/SavedHostStore.hpp"

#include "remoteplay/core/Logging.hpp"
#include "remoteplay/security/CertificatePinning.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>

namespace remoteplay::security {

namespace {

constexpr std::array<std::uint8_t, 4> kStoreMagic = {'R', 'P', 'S', 'H'};
constexpr std::uint8_t kStoreVersion = 1U;

void writeU16Le(std::vector<std::byte>& dst, std::uint16_t v) {
    dst.push_back(static_cast<std::byte>(v & 0xFFU));
    dst.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
}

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

[[nodiscard]] bool readU16Le(std::span<const std::byte> buf, std::size_t& pos,
                             std::uint16_t& out) noexcept {
    if (pos + 2U > buf.size()) {
        return false;
    }
    out = static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(static_cast<std::uint8_t>(buf[pos + 0U])) |
        (static_cast<std::uint16_t>(static_cast<std::uint8_t>(buf[pos + 1U])) << 8U));
    pos += 2U;
    return true;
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

} // namespace

core::Status SavedHostStore::load(ISecureKeystore& keystore, std::string_view keySlot) {
    std::lock_guard<std::mutex> lock(mutex_);
    keystore_ = &keystore;
    keySlot_ = std::string(keySlot);
    hosts_.clear();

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
                               "SavedHostStore vault header is malformed");
    }

    std::size_t pos = 5U;
    std::uint32_t count = 0U;
    if (!readU32Le(buf, pos, count) || count > 4096U) {
        return core::makeError(core::ErrorCode::AuthFailed,
                               "SavedHostStore record count is invalid");
    }

    for (std::uint32_t i = 0U; i < count; ++i) {
        if (pos + core::DeviceId::kSize > buf.size()) {
            return core::makeError(core::ErrorCode::AuthFailed, "SavedHostStore truncated ID");
        }
        std::array<std::uint8_t, core::DeviceId::kSize> rawId{};
        std::memcpy(rawId.data(), buf.data() + pos, rawId.size());
        pos += rawId.size();

        SavedHostRecord rec{};
        rec.deviceId = core::DeviceId(rawId);
        if (!readString(buf, pos, rec.deviceName, 256U) ||
            !readString(buf, pos, rec.lastAddress, 128U) || !readU16Le(buf, pos, rec.lastPort) ||
            !readString(buf, pos, rec.dtlsFingerprintSha256, 128U) ||
            !readString(buf, pos, rec.visualFingerprint, 64U) ||
            !readI64Le(buf, pos, rec.pairedAtUnixSec) ||
            !readI64Le(buf, pos, rec.lastConnectedUnixSec)) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "SavedHostStore record is malformed");
        }
        hosts_[rec.deviceId] = std::move(rec);
    }

    RP_LOG_INFO(core::LogCategory::Security, "Loaded {} saved Host(s) from encrypted keystore",
                hosts_.size());
    return {};
}

core::Status SavedHostStore::addOrUpdate(const SavedHostRecord& record) {
    if (record.deviceId.isZero()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Cannot save a Host with zero DeviceId");
    }
    const std::string normalizedFp = normalizeSha256Fingerprint(record.dtlsFingerprintSha256);
    if (normalizedFp.empty()) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "SavedHostRecord requires a valid SHA-256 DTLS fingerprint");
    }

    SavedHostRecord clean = record;
    clean.dtlsFingerprintSha256 = normalizedFp;
    if (clean.pairedAtUnixSec == 0) {
        clean.pairedAtUnixSec = static_cast<std::int64_t>(std::time(nullptr));
    }

    std::lock_guard<std::mutex> lock(mutex_);
    hosts_[clean.deviceId] = std::move(clean);
    return persistLocked();
}

core::Status SavedHostStore::remove(const core::DeviceId& deviceId) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (hosts_.erase(deviceId) > 0U) {
        return persistLocked();
    }
    return {};
}

void SavedHostStore::updateLastEndpoint(const core::DeviceId& deviceId, std::string_view address,
                                        std::uint16_t port,
                                        std::optional<std::int64_t> nowUnixSecOverride) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = hosts_.find(deviceId);
    if (it == hosts_.end()) {
        return;
    }
    if (!address.empty()) {
        it->second.lastAddress = std::string(address);
    }
    if (port != 0U) {
        it->second.lastPort = port;
    }
    it->second.lastConnectedUnixSec =
        nowUnixSecOverride.value_or(static_cast<std::int64_t>(std::time(nullptr)));
    (void)persistLocked();
}

bool SavedHostStore::contains(const core::DeviceId& deviceId) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return hosts_.find(deviceId) != hosts_.end();
}

std::optional<SavedHostRecord> SavedHostStore::find(const core::DeviceId& deviceId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = hosts_.find(deviceId);
    if (it == hosts_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::vector<SavedHostRecord> SavedHostStore::listAll() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<SavedHostRecord> out;
    out.reserve(hosts_.size());
    for (const auto& [id, rec] : hosts_) {
        out.push_back(rec);
    }
    std::sort(out.begin(), out.end(), [](const SavedHostRecord& a, const SavedHostRecord& b) {
        if (a.lastConnectedUnixSec != b.lastConnectedUnixSec) {
            return a.lastConnectedUnixSec > b.lastConnectedUnixSec;
        }
        return a.deviceName < b.deviceName;
    });
    return out;
}

std::size_t SavedHostStore::size() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return hosts_.size();
}

core::Status SavedHostStore::persistLocked() {
    if (keystore_ == nullptr) {
        return {};
    }

    std::vector<std::byte> out;
    out.reserve(64U + hosts_.size() * 256U);
    for (const auto c : kStoreMagic) {
        out.push_back(static_cast<std::byte>(c));
    }
    out.push_back(static_cast<std::byte>(kStoreVersion));
    writeU32Le(out, static_cast<std::uint32_t>(hosts_.size()));

    for (const auto& [id, rec] : hosts_) {
        const auto& bytes = rec.deviceId.bytes();
        const std::size_t old = out.size();
        out.resize(old + bytes.size());
        std::memcpy(out.data() + old, bytes.data(), bytes.size());

        writeString(out, rec.deviceName);
        writeString(out, rec.lastAddress);
        writeU16Le(out, rec.lastPort);
        writeString(out, rec.dtlsFingerprintSha256);
        writeString(out, rec.visualFingerprint);
        writeI64Le(out, rec.pairedAtUnixSec);
        writeI64Le(out, rec.lastConnectedUnixSec);
    }

    return keystore_->storeSecret(keySlot_, out);
}

} // namespace remoteplay::security
