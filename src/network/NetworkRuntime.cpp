#include "remoteplay/network/NetworkRuntime.hpp"

#include "remoteplay/core/Logging.hpp"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <rtc/rtc.hpp>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::network {

namespace {

std::mutex gRuntimeMutex;
bool gRuntimeInitialized = false;

void bridgeRtcLog(rtc::LogLevel level, rtc::string message) {
    switch (level) {
    case rtc::LogLevel::Fatal:
    case rtc::LogLevel::Error:
        RP_LOG_ERROR(core::LogCategory::Network, "[libdatachannel] {}", message);
        break;
    case rtc::LogLevel::Warning:
        RP_LOG_WARN(core::LogCategory::Network, "[libdatachannel] {}", message);
        break;
    case rtc::LogLevel::Info:
        RP_LOG_INFO(core::LogCategory::Network, "[libdatachannel] {}", message);
        break;
    case rtc::LogLevel::Debug:
    case rtc::LogLevel::Verbose:
        RP_LOG_DEBUG(core::LogCategory::Network, "[libdatachannel] {}", message);
        break;
    case rtc::LogLevel::None:
        break;
    }
}

} // namespace

core::Status initializeNetworkRuntime(const NetworkRuntimeConfig& config) {
    std::lock_guard<std::mutex> lock(gRuntimeMutex);
    if (gRuntimeInitialized) {
        return {};
    }

    try {
        rtc::InitLogger(rtc::LogLevel::Warning, bridgeRtcLog);

        const unsigned int hwThreads = std::max(1U, std::thread::hardware_concurrency());
        const unsigned int workers =
            (config.workerThreadCount > 0U) ? config.workerThreadCount : std::min(hwThreads, 4U);
        rtc::SetThreadPoolSize(workers);

        rtc::SctpSettings sctp{};
        sctp.sendBufferSize = config.sctpSendBufferBytes;
        sctp.recvBufferSize = config.sctpRecvBufferBytes;
        sctp.maxChunksOnQueue = config.sctpMaxChunksOnQueue;
        sctp.delayedSackTime = std::chrono::milliseconds(config.sctpDelayedSackMs);
        sctp.minRetransmitTimeout = std::chrono::milliseconds(config.sctpMinRtoMs);
        rtc::SetSctpSettings(sctp);

        rtc::Preload();
        gRuntimeInitialized = true;

        RP_LOG_INFO(core::LogCategory::Network,
                    "NetworkRuntime initialized (libdatachannel workers={}, srtpMedia={}, "
                    "sctpBuf={} KiB)",
                    workers, isSrtpMediaSupported(), config.sctpRecvBufferBytes / 1024U);
        return {};
    } catch (const std::exception& ex) {
        return core::makeError(core::ErrorCode::NetworkError,
                               std::string("initializeNetworkRuntime failed: ") + ex.what());
    }
}

void shutdownNetworkRuntime() noexcept {
    std::lock_guard<std::mutex> lock(gRuntimeMutex);
    if (!gRuntimeInitialized) {
        return;
    }
    try {
        auto future = rtc::Cleanup();
        if (future.valid()) {
            future.wait_for(std::chrono::seconds(2));
        }
    } catch (...) {
        // Best-effort cleanup on shutdown.
    }
    gRuntimeInitialized = false;
}

bool isSrtpMediaSupported() noexcept {
#if defined(RTC_ENABLE_MEDIA) && (RTC_ENABLE_MEDIA != 0)
    return true;
#else
    return false;
#endif
}

} // namespace remoteplay::network
