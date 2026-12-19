#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/security/SecureKeystore.hpp"

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace remoteplay::security {

inline constexpr std::string_view kDefaultSavedHostsSlot = "saved_hosts";

/// Persistent Guest-side record for a paired & pinned remote Host device.
struct SavedHostRecord {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::string lastAddress{};
    std::uint16_t lastPort{0U};
    std::string dtlsFingerprintSha256{};
    std::string visualFingerprint{};
    std::int64_t pairedAtUnixSec{0};
    std::int64_t lastConnectedUnixSec{0};

    [[nodiscard]] bool operator==(const SavedHostRecord&) const noexcept = default;
};

/// Thread-safe, DPAPI-persisted Guest Saved Hosts registry storing verified remote Host
/// identities and pinned TLS/DTLS SHA-256 fingerprints for one-click trusted reconnect.
class SavedHostStore final {
public:
    SavedHostStore() = default;
    ~SavedHostStore() = default;

    SavedHostStore(const SavedHostStore&) = delete;
    SavedHostStore& operator=(const SavedHostStore&) = delete;

    /// Binds to `keystore` and loads persisted saved Hosts (empty list on first launch).
    [[nodiscard]] core::Status load(ISecureKeystore& keystore,
                                    std::string_view keySlot = kDefaultSavedHostsSlot);

    /// Adds or updates a saved Host record and persists atomically through ISecureKeystore.
    [[nodiscard]] core::Status addOrUpdate(const SavedHostRecord& record);

    /// Removes a saved Host by DeviceId and persists atomically.
    [[nodiscard]] core::Status remove(const core::DeviceId& deviceId);

    /// Updates last known LAN address/port and `lastConnectedUnixSec` for a saved Host.
    void updateLastEndpoint(const core::DeviceId& deviceId, std::string_view address,
                            std::uint16_t port,
                            std::optional<std::int64_t> nowUnixSecOverride = std::nullopt);

    [[nodiscard]] bool contains(const core::DeviceId& deviceId) const noexcept;
    [[nodiscard]] std::optional<SavedHostRecord> find(const core::DeviceId& deviceId) const;
    [[nodiscard]] std::vector<SavedHostRecord> listAll() const;
    [[nodiscard]] std::size_t size() const noexcept;

private:
    [[nodiscard]] core::Status persistLocked();

    mutable std::mutex mutex_{};
    ISecureKeystore* keystore_{nullptr};
    std::string keySlot_{kDefaultSavedHostsSlot};
    std::unordered_map<core::DeviceId, SavedHostRecord> hosts_{};
};

} // namespace remoteplay::security
