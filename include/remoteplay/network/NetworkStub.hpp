#pragma once

namespace remoteplay::network {

/// Returns true if the network transport subsystem (libdatachannel) is ready.
[[nodiscard]] bool isNetworkSubsystemReady() noexcept;

} // namespace remoteplay::network
