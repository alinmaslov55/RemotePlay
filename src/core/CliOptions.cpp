#include "remoteplay/core/CliOptions.hpp"

#include <algorithm>
#include <cctype>

namespace remoteplay::core {

namespace {

[[nodiscard]] Result<StartupMode> parseModeValue(std::string_view value) {
    if (value == "host") {
        return StartupMode::Host;
    }
    if (value == "guest") {
        return StartupMode::Guest;
    }
    if (value == "idle") {
        return StartupMode::Idle;
    }
    return makeError(ErrorCode::InvalidArgument, "Invalid --mode value '" + std::string(value) +
                                                     "'; expected 'host', 'guest', or 'idle'");
}

} // namespace

bool isValidProfileName(std::string_view profile) noexcept {
    if (profile.empty() || profile.size() > 32U) {
        return false;
    }
    return std::ranges::all_of(
        profile, [](unsigned char ch) { return std::isalnum(ch) != 0 || ch == '-' || ch == '_'; });
}

Result<CliOptions> parseCliOptions(int argc, const char* const* argv) {
    CliOptions opts{};
    if (argc <= 1 || argv == nullptr) {
        return opts;
    }

    auto readFlagValue = [&](int& idx, std::string_view flagName,
                             std::string_view arg) -> Result<std::string_view> {
        const auto eqPos = arg.find('=');
        if (eqPos != std::string_view::npos) {
            const auto val = arg.substr(eqPos + 1);
            if (val.empty()) {
                return makeError(ErrorCode::InvalidArgument,
                                 "Flag " + std::string(flagName) + " requires a non-empty value");
            }
            return val;
        }
        if (idx + 1 >= argc || argv[idx + 1] == nullptr) {
            return makeError(ErrorCode::InvalidArgument,
                             "Flag " + std::string(flagName) + " requires a value");
        }
        ++idx;
        const std::string_view nextVal(argv[idx]);
        if (nextVal.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             "Flag " + std::string(flagName) + " requires a non-empty value");
        }
        return nextVal;
    };

    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) {
            continue;
        }
        const std::string_view arg(argv[i]);

        if (arg == "--help" || arg == "-h") {
            opts.showHelp = true;
            continue;
        }
        if (arg == "--version" || arg == "-v") {
            opts.showVersion = true;
            continue;
        }
        if (arg == "--headless-host") {
            opts.headlessHost = true;
            continue;
        }
        if (arg == "--allow-loopback") {
            opts.allowLoopback = true;
            continue;
        }
        if (arg == "--mode" || arg.starts_with("--mode=")) {
            auto val = readFlagValue(i, "--mode", arg);
            if (!val.has_value()) {
                return std::unexpected(std::move(val.error()));
            }
            auto parsedMode = parseModeValue(*val);
            if (!parsedMode.has_value()) {
                return std::unexpected(std::move(parsedMode.error()));
            }
            opts.mode = *parsedMode;
            continue;
        }
        if (arg == "--profile" || arg.starts_with("--profile=")) {
            auto val = readFlagValue(i, "--profile", arg);
            if (!val.has_value()) {
                return std::unexpected(std::move(val.error()));
            }
            if (!isValidProfileName(*val)) {
                return makeError(ErrorCode::InvalidArgument,
                                 "Invalid --profile value '" + std::string(*val) +
                                     "'; must be 1-32 alphanumeric, '-', or '_' characters");
            }
            opts.profile = std::string(*val);
            continue;
        }
        if (arg == "--connect" || arg.starts_with("--connect=")) {
            auto val = readFlagValue(i, "--connect", arg);
            if (!val.has_value()) {
                return std::unexpected(std::move(val.error()));
            }
            opts.connectCode = std::string(*val);
            continue;
        }
        if (arg == "--config" || arg.starts_with("--config=")) {
            auto val = readFlagValue(i, "--config", arg);
            if (!val.has_value()) {
                return std::unexpected(std::move(val.error()));
            }
            opts.configPath = std::filesystem::path(*val);
            continue;
        }

        return makeError(ErrorCode::InvalidArgument,
                         "Unknown command-line argument: " + std::string(arg));
    }

    // Validate mutually incompatible combinations
    if (opts.headlessHost) {
        if (opts.mode.has_value() && *opts.mode != StartupMode::Host) {
            return makeError(ErrorCode::InvalidArgument,
                             "--headless-host cannot be combined with --mode=guest or --mode=idle");
        }
        if (!opts.connectCode.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             "--headless-host cannot be combined with --connect");
        }
        opts.mode = StartupMode::Host;
    }

    if (!opts.connectCode.empty()) {
        if (opts.mode.has_value() && *opts.mode != StartupMode::Guest) {
            return makeError(ErrorCode::InvalidArgument,
                             "--connect requires Guest mode and conflicts with --mode=host/idle");
        }
        opts.mode = StartupMode::Guest;
    }

    return opts;
}

std::string formatCliUsage() {
    return "RemotePlay — Unified Host & Guest Desktop Application\n"
           "Usage: remoteplay [options]\n\n"
           "Options:\n"
           "  --mode=<host|guest|idle>  Launch directly into Host, Guest, or Idle mode\n"
           "  --headless-host           Run Host mode without GUI (no SDL3/ImGui window)\n"
           "  --profile=<id>            Isolate single-instance lock, IPC, and config per profile\n"
           "  --connect=<code>          Switch to Guest mode and connect using pairing code\n"
           "  --allow-loopback          Developer opt-in allowing same-machine self-connection\n"
           "  --config=<path>           Override JSON config file path\n"
           "  -v, --version             Print version information and exit\n"
           "  -h, --help                Show this help message and exit\n";
}

} // namespace remoteplay::core
