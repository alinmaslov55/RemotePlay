#include "remoteplay/core/Version.hpp"

#include <spdlog/spdlog.h>

int main() {
    spdlog::info("RemotePlay Signaling Server v{} scaffold ready.",
                 remoteplay::core::versionString());
    return 0;
}
