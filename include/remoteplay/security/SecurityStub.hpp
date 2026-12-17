#pragma once

#include <string_view>

namespace remoteplay::security {

/// Initializes the cryptographic security subsystem (OpenSSL 3).
[[nodiscard]] bool initializeSecurity();

/// Returns the linked OpenSSL version string.
[[nodiscard]] std::string_view cryptoVersionString() noexcept;

} // namespace remoteplay::security
