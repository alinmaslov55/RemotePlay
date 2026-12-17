#include "remoteplay/guest/GuestStub.hpp"

#include "remoteplay/input/InputStub.hpp"
#include "remoteplay/media/MediaStub.hpp"
#include "remoteplay/network/NetworkStub.hpp"
#include "remoteplay/protocol/ProtocolStub.hpp"
#include "remoteplay/security/SecurityStub.hpp"

namespace remoteplay::guest {

bool isGuestEngineReady() noexcept {
    return protocol::wireProtocolVersion() > 0 && security::initializeSecurity() &&
           !media::ffmpegVersionString().empty() && network::isNetworkSubsystemReady() &&
           input::isInputSubsystemReady();
}

} // namespace remoteplay::guest
