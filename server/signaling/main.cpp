#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"

int main() {
    remoteplay::core::LogConfig logCfg{};
    logCfg.level = remoteplay::core::LogLevel::Info;
    logCfg.enableConsole = true;
    (void)remoteplay::core::initializeLogging(logCfg);

    RP_LOG_INFO(remoteplay::core::LogCategory::Network,
                "RemotePlay Signaling Server v{} scaffold ready.",
                remoteplay::core::versionString());

    remoteplay::core::flushLogging();
    remoteplay::core::shutdownLogging();
    return 0;
}
