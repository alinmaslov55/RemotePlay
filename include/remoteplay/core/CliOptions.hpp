#pragma once

#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Error.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace remoteplay::core {

/// Parsed command-line options for the unified RemotePlay executable.
struct CliOptions {
    std::optional<StartupMode> mode{};
    bool headlessHost{false};
    std::string profile{"default"};
    std::string connectCode{};
    bool allowLoopback{false};
    std::filesystem::path configPath{};
    bool showHelp{false};
    bool showVersion{false};

    [[nodiscard]] bool operator==(const CliOptions&) const = default;
};

/// Validates a profile name ([A-Za-z0-9_-]{1,32}) safe for OS mutexes, IPC pipes, and paths.
[[nodiscard]] bool isValidProfileName(std::string_view profile) noexcept;

/// Parses command-line arguments into validated CliOptions.
[[nodiscard]] Result<CliOptions> parseCliOptions(int argc, const char* const* argv);

/// Returns human-readable CLI usage text.
[[nodiscard]] std::string formatCliUsage();

} // namespace remoteplay::core
