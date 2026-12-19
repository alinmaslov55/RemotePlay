#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/security/PairingHandshake.hpp"
#include "remoteplay/security/SecureKeystore.hpp"

#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace remoteplay::security {

inline constexpr std::string_view kDefaultTrustedDevicesSlot = "trusted_devices";

/// Persistent record for a paired & trusted remote Guest device on the Host.
struct TrustedDeviceRecord {
    core::DeviceId deviceId{};
    std::string deviceName{};
    std::string dtlsFingerprintSha256{};
    std::string visualFingerprint{};
    std::int64_t pairedAtUnixSec{0};
    std::int64_t lastConnectedUnixSec{0};
    core::PermissionFlags defaultPermissions{core::PermissionFlags::coOpGaming()};

    [[nodiscard]] bool operator==(const TrustedDeviceRecord&) const noexcept = default;
};

/// Thread-safe, DPAPI-persisted Host Trusted Devices registry supporting one-click reconnect
/// verification (with nonce replay defense) and immediate active-session revocation hooks.
class TrustedDeviceStore final {
public:
    using RevocationCallback = std::function<void(const core::DeviceId& revokedDeviceId)>;

    TrustedDeviceStore() = default;
    ~TrustedDeviceStore() = default;

    TrustedDeviceStore(const TrustedDeviceStore&) = delete;
    TrustedDeviceStore& operator=(const TrustedDeviceStore&) = delete;

    /// Binds to `keystore` and loads persisted trusted devices (empty list on first launch).
    [[nodiscard]] core::Status load(ISecureKeystore& keystore,
                                    std::string_view keySlot = kDefaultTrustedDevicesSlot);

    /// Adds or updates a trusted Guest device and persists atomically through ISecureKeystore.
    [[nodiscard]] core::Status addOrUpdate(const TrustedDeviceRecord& record);

    /// Revokes trust for `deviceId`, persists atomically, clears replay cache, and synchronously
    /// invokes all registered revocation listeners (dropping active sessions immediately).
    [[nodiscard]] core::Status revoke(const core::DeviceId& deviceId);

    /// Updates `lastConnectedUnixSec` for a trusted device.
    void recordConnected(const core::DeviceId& deviceId,
                         std::optional<std::int64_t> nowUnixSecOverride = std::nullopt);

    [[nodiscard]] bool isTrusted(const core::DeviceId& deviceId) const noexcept;
    [[nodiscard]] std::optional<TrustedDeviceRecord> find(const core::DeviceId& deviceId) const;
    [[nodiscard]] std::vector<TrustedDeviceRecord> listAll() const;
    [[nodiscard]] std::size_t size() const noexcept;

    /// Verifies a Guest's one-click TrustedReconnectProof:
    /// 1. Guest DeviceId exists in TrustedDeviceStore (not revoked).
    /// 2. DTLS fingerprint matches pinned record in constant time.
    /// 3. Timestamp within skew window, Ed25519 signature valid, and nonce never replayed.
    [[nodiscard]] core::Result<TrustedDeviceRecord>
    verifyReconnectRequest(const TrustedReconnectProof& proof, const core::DeviceId& hostDeviceId,
                           std::optional<std::int64_t> nowUnixSecOverride = std::nullopt,
                           std::int64_t maxSkewSec = 60);

    /// Registers a listener invoked immediately when any trusted device is revoked.
    [[nodiscard]] std::uint64_t addRevocationListener(RevocationCallback callback);
    void removeRevocationListener(std::uint64_t listenerId) noexcept;

private:
    [[nodiscard]] core::Status persistLocked();

    mutable std::mutex mutex_{};
    ISecureKeystore* keystore_{nullptr};
    std::string keySlot_{kDefaultTrustedDevicesSlot};
    std::unordered_map<core::DeviceId, TrustedDeviceRecord> devices_{};

    // Bounded nonce replay cache (prevents replaying a captured TrustedReconnectProof within 60s)
    std::unordered_set<std::string> seenNonces_{};
    std::deque<std::string> nonceOrder_{};

    std::uint64_t nextListenerId_{1U};
    std::unordered_map<std::uint64_t, RevocationCallback> listeners_{};
};

} // namespace remoteplay::security
