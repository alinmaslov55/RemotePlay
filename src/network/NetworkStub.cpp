#include "remoteplay/network/NetworkStub.hpp"

#include "remoteplay/network/NetworkRuntime.hpp"

namespace remoteplay::network {

bool isNetworkSubsystemReady() noexcept {
    return initializeNetworkRuntime().has_value() && isSrtpMediaSupported();
}

} // namespace remoteplay::network
