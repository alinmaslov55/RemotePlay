#include "remoteplay/network/NetworkStub.hpp"

#include <rtc/rtc.hpp>

namespace remoteplay::network {

bool isNetworkSubsystemReady() noexcept {
    rtc::InitLogger(rtc::LogLevel::Warning);
    return true;
}

} // namespace remoteplay::network
