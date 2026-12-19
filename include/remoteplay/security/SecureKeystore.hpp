#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/security/SecureMemory.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

namespace remoteplay::security {

/// Platform-agnostic encrypted-at-rest secret vault interface.
/// - Windows: DPAPI (CryptProtectData / CryptUnprotectData, per-user, CRYPTPROTECT_UI_FORBIDDEN)
/// - macOS (future): Keychain Services
/// - Linux (future): libsecret / kernel keyring
class ISecureKeystore {
public:
    virtual ~ISecureKeystore() = default;

    ISecureKeystore(const ISecureKeystore&) = delete;
    ISecureKeystore& operator=(const ISecureKeystore&) = delete;
    ISecureKeystore(ISecureKeystore&&) = delete;
    ISecureKeystore& operator=(ISecureKeystore&&) = delete;

    /// Encrypts `plaintext` using the OS credential vault and persists it atomically under
    /// `keyName`. Private key bytes are never written to disk in plaintext.
    [[nodiscard]] virtual core::Status storeSecret(std::string_view keyName,
                                                   std::span<const std::byte> plaintext) = 0;

    /// Loads and decrypts the secret stored under `keyName` strictly into RAM (`SecureByteBuffer`).
    [[nodiscard]] virtual core::Result<SecureByteBuffer>
    loadSecret(std::string_view keyName) const = 0;

    [[nodiscard]] virtual bool exists(std::string_view keyName) const noexcept = 0;

    [[nodiscard]] virtual core::Status removeSecret(std::string_view keyName) = 0;

protected:
    ISecureKeystore() = default;
};

/// Creates the platform-native encrypted keystore storing DPAPI-protected vault files inside
/// `directory` (created automatically if missing).
[[nodiscard]] std::unique_ptr<ISecureKeystore>
createPlatformKeystore(const std::filesystem::path& directory);

/// Returns the default per-user RemotePlay keystore directory (e.g.
/// %LOCALAPPDATA%\RemotePlay\keys).
[[nodiscard]] std::filesystem::path defaultKeystoreDirectory();

} // namespace remoteplay::security
