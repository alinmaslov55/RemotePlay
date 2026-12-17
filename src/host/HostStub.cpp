#include "remoteplay/host/HostStub.hpp"

#include "remoteplay/input/InputStub.hpp"
#include "remoteplay/media/MediaStub.hpp"
#include "remoteplay/network/NetworkStub.hpp"
#include "remoteplay/protocol/ProtocolStub.hpp"
#include "remoteplay/security/SecurityStub.hpp"

namespace remoteplay::host {

bool isHostEngineReady() noexcept {
    return protocol::wireProtocolVersion() > 0 && security::initializeSecurity() &&
           !media::opusVersionString().empty() && network::isNetworkSubsystemReady() &&
           input::isInputSubsystemReady();
}

} // namespace remoteplay::host
