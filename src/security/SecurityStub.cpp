#include "remoteplay/security/SecurityStub.hpp"

#include <openssl/crypto.h>

namespace remoteplay::security {

bool initializeSecurity() {
    return OPENSSL_init_crypto(0, nullptr) == 1;
}

std::string_view cryptoVersionString() noexcept {
    return OpenSSL_version(OPENSSL_VERSION);
}

} // namespace remoteplay::security
