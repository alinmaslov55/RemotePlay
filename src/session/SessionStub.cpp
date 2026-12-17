#include "remoteplay/session/SessionStub.hpp"

#include "remoteplay/guest/GuestStub.hpp"
#include "remoteplay/host/HostStub.hpp"

namespace remoteplay::session {

AppMode defaultMode() noexcept {
    if (!host::isHostEngineReady() || !guest::isGuestEngineReady()) {
        return AppMode::Idle;
    }
    return AppMode::Idle;
}

} // namespace remoteplay::session
