#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstddef>
#include <cstdint>

namespace remoteplay::network {

/// Process-wide configuration for the underlying libdatachannel / usrsctp runtime.
struct NetworkRuntimeConfig {
    /// Worker threads for libdatachannel thread pool (0 = automatic min(4, hardware_concurrency)).
    std::uint32_t workerThreadCount{0};
    std::size_t sctpSendBufferBytes{4U * 1024U * 1024U};
    std::size_t sctpRecvBufferBytes{4U * 1024U * 1024U};
    std::size_t sctpMaxChunksOnQueue{2048U};
    std::uint32_t sctpDelayedSackMs{10U};
    std::uint32_t sctpMinRtoMs{50U};
};

/// Initializes the libdatachannel logger bridge, thread pool, and low-latency SCTP settings.
/// Safe to call multiple times (idempotent).
[[nodiscard]] core::Status initializeNetworkRuntime(const NetworkRuntimeConfig& config = {});

/// Flushes and releases global libdatachannel resources on clean process shutdown.
void shutdownNetworkRuntime() noexcept;

/// Returns true if libdatachannel was built with SRTP media transport enabled (RTC_ENABLE_MEDIA=1).
[[nodiscard]] bool isSrtpMediaSupported() noexcept;

} // namespace remoteplay::network
