#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/security/SecureMemory.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace remoteplay::security {

/// Unambiguous 31-character pairing code alphabet (strictly excludes 0/O and 1/I/L).
inline constexpr std::string_view kPairingAlphabet = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";
inline constexpr std::uint32_t kDefaultPairingTtlSeconds = 300U; // 5 minutes
inline constexpr std::uint32_t kDefaultMaxPairingAttempts = 5U;

/// Public snapshot of an active pairing code safe to display in the Host UI.
struct PairingCodeInfo {
    std::string code{}; ///< Formatted "XXXX-XXXX"
    std::int64_t createdAtUs{0};
    std::int64_t expiresAtUs{0};
    std::uint32_t remainingAttempts{kDefaultMaxPairingAttempts};
};

/// Thread-safe manager generating and enforcing cryptographically random, expiring,
/// single-use pairing codes with brute-force lockout and secure memory wiping.
class PairingCodeManager final {
public:
    /// Callback invoked with the active normalized pairing code (`XXXX-XXXX`) while holding the
    /// manager lock. Must return true iff the peer's cryptographic code commitment matches.
    using CodeVerifier = std::function<bool(std::string_view activeCode)>;

    PairingCodeManager() = default;
    ~PairingCodeManager() noexcept;

    PairingCodeManager(const PairingCodeManager&) = delete;
    PairingCodeManager& operator=(const PairingCodeManager&) = delete;

    /// Normalizes user-entered pairing code (uppercases, strips spaces/hyphens, validates every
    /// character against kPairingAlphabet). Returns empty string if malformed.
    [[nodiscard]] static std::string normalizeCode(std::string_view input);

    /// Generates a fresh cryptographically random single-use pairing code, atomically invalidating
    /// and wiping any previously active code.
    [[nodiscard]] core::Result<PairingCodeInfo>
    generateCode(std::uint32_t ttlSeconds = kDefaultPairingTtlSeconds,
                 std::uint32_t maxFailedAttempts = kDefaultMaxPairingAttempts,
                 std::optional<std::int64_t> nowUsOverride = std::nullopt);

    /// Returns the active unconsumed, unexpired pairing code info (or std::nullopt if
    /// none/expired).
    [[nodiscard]] std::optional<PairingCodeInfo>
    activeCodeInfo(std::optional<std::int64_t> nowUsOverride = std::nullopt) const;

    /// Immediately invalidates and securely wipes the currently active pairing code.
    void invalidateActiveCode() noexcept;

    /// Atomically checks expiry, single-use state, and attempt budget, then runs `verifier`
    /// against the active secret code:
    /// - Returns ErrorCode::PairingExpired unconditionally if no active code, already used, or
    ///   expired.
    /// - On verifier returning true: marks code consumed & wipes it immediately (single-use).
    /// - On verifier returning false: decrements remainingAttempts (wiping & invalidating on 0)
    ///   and returns ErrorCode::AuthFailed.
    [[nodiscard]] core::Status
    verifyAndConsume(const CodeVerifier& verifier,
                     std::optional<std::int64_t> nowUsOverride = std::nullopt);

private:
    void wipeLocked() noexcept;

    mutable std::mutex mutex_{};
    SecureString activeCode_{};
    std::int64_t createdAtUs_{0};
    std::int64_t expiresAtUs_{0};
    std::uint32_t remainingAttempts_{0U};
    bool consumed_{true};
};

} // namespace remoteplay::security
