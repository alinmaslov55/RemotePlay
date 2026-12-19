#include "remoteplay/security/SecurityStub.hpp"

#include "remoteplay/security/SecureMemory.hpp"

#include <openssl/crypto.h>

namespace remoteplay::security {

bool initializeSecurity() {
    return OPENSSL_init_crypto(0, nullptr) == 1;
}

std::string_view cryptoVersionString() noexcept {
    return OpenSSL_version(OPENSSL_VERSION);
}

void secureZeroMemory(void* ptr, std::size_t bytes) noexcept {
    if (ptr != nullptr && bytes > 0U) {
        OPENSSL_cleanse(ptr, bytes);
    }
}

} // namespace remoteplay::security
