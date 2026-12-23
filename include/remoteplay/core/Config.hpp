#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/core/Permissions.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace remoteplay::core {

inline constexpr std::uint32_t kCurrentConfigSchemaVersion = 1;

enum class StartupMode : std::uint8_t {
    Idle = 0,
    Host = 1,
    Guest = 2,
};

struct HostConfig {
    PermissionFlags defaultPermissions{PermissionFlags::coOpGaming()};
    std::uint16_t lanDiscoveryPort{48910};
    bool allowUnattendedTrusted{false};
    bool gameFocusGuard{true};
    bool enableAudioCapture{true};
    std::uint32_t audioTargetProcessId{0};
    std::uint32_t captureMonitorIndex{0};
    bool excludeSelfFromCapture{true};
    bool preferWgcCapture{false};
    std::string killSwitchChord{"Ctrl+Alt+Shift+Pause"};

    [[nodiscard]] bool operator==(const HostConfig&) const = default;
};

struct GuestConfig {
    bool startFullscreen{false};
    bool showTelemetryHud{true};
    bool enableAudioPlayback{true};
    bool audioExclusiveMode{false};
    bool autoMouseModeSwitch{true};
    bool grabSystemShortcuts{true};
    std::uint8_t scalingMode{0U};     ///< 0=Native1to1, 1=IntegerScale, 2=Lanczos, 3=BilinearFit
    std::uint8_t framePacingMode{0U}; ///< 0=ImmediateVrr, 1=SmoothFixedRefresh
    bool enableGpuCursorOverlay{true};
    std::string inputReleaseChord{"Ctrl+Alt+Shift+G"};

    [[nodiscard]] bool operator==(const GuestConfig&) const = default;
};

struct NetworkConfig {
    std::string signalingUrl{};
    bool preferLanDirect{true};
    std::vector<std::string> stunServers{"stun:stun.l.google.com:19302"};

    [[nodiscard]] bool operator==(const NetworkConfig&) const = default;
};

/// Versioned application configuration shared by both Host and Guest modes.
struct AppConfig {
    std::uint32_t schemaVersion{kCurrentConfigSchemaVersion};
    std::string deviceName{"RemotePlay-PC"};
    StartupMode defaultMode{StartupMode::Idle};
    VideoProfile video{};
    AudioProfile audio{};
    QualityPolicy quality{};
    HostConfig host{};
    GuestConfig guest{};
    NetworkConfig network{};
    LogLevel logLevel{LogLevel::Info};

    [[nodiscard]] bool operator==(const AppConfig&) const = default;
};

/// Loads and validates a versioned JSON config file.
[[nodiscard]] Result<AppConfig> loadConfig(const std::filesystem::path& path);

/// Loads config if present; returns lossless-first defaults if the file does not exist.
/// Returns an error if the file exists but is malformed or has an unsupported schema version.
[[nodiscard]] Result<AppConfig> loadConfigOrDefault(const std::filesystem::path& path);

/// Atomically persists config to disk (write temp file -> OS flush -> atomic replace).
[[nodiscard]] Status saveConfigAtomic(const std::filesystem::path& path, const AppConfig& config);

} // namespace remoteplay::core
