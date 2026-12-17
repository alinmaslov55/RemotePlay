#include "remoteplay/protocol/ProtocolStub.hpp"

namespace remoteplay::protocol {

std::uint16_t wireProtocolVersion() noexcept {
    return kWireProtocolVersion;
}

} // namespace remoteplay::protocol
