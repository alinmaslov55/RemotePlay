#include "remoteplay/core/Config.hpp"

#include <atomic>
#include <fstream>
#include <nlohmann/json.hpp>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace remoteplay::core {

namespace {

using Json = nlohmann::json;

std::atomic<std::uint64_t> g_tempFileCounter{0};

[[nodiscard]] std::string toString(StartupMode m) {
    switch (m) {
    case StartupMode::Host:
        return "host";
    case StartupMode::Guest:
        return "guest";
    case StartupMode::Idle:
        return "idle";
    }
    return "idle";
}

[[nodiscard]] StartupMode startupModeFromString(std::string_view s) {
    if (s == "host") {
        return StartupMode::Host;
    }
    if (s == "guest") {
        return StartupMode::Guest;
    }
    return StartupMode::Idle;
}

[[nodiscard]] std::string toString(VideoCodec c) {
    switch (c) {
    case VideoCodec::H264:
        return "h264";
    case VideoCodec::Hevc:
        return "hevc";
    case VideoCodec::Av1:
        return "av1";
    }
    return "hevc";
}

[[nodiscard]] VideoCodec videoCodecFromString(std::string_view s) {
    if (s == "h264") {
        return VideoCodec::H264;
    }
    if (s == "av1") {
        return VideoCodec::Av1;
    }
    return VideoCodec::Hevc;
}

[[nodiscard]] std::string toString(AudioCodec c) {
    return c == AudioCodec::Opus ? "opus" : "raw_pcm";
}

[[nodiscard]] AudioCodec audioCodecFromString(std::string_view s) {
    return s == "opus" ? AudioCodec::Opus : AudioCodec::RawPcm;
}

[[nodiscard]] std::string toString(AudioSampleFormat f) {
    switch (f) {
    case AudioSampleFormat::Int16:
        return "int16";
    case AudioSampleFormat::Float32:
        return "float32";
    case AudioSampleFormat::Int24Packed:
        return "int24";
    }
    return "int24";
}

[[nodiscard]] AudioSampleFormat sampleFormatFromString(std::string_view s) {
    if (s == "int16") {
        return AudioSampleFormat::Int16;
    }
    if (s == "float32") {
        return AudioSampleFormat::Float32;
    }
    return AudioSampleFormat::Int24Packed;
}

[[nodiscard]] std::string toString(QualityTier t) {
    switch (t) {
    case QualityTier::BitExactLossless:
        return "bit_exact_lossless";
    case QualityTier::VisuallyLossless:
        return "visually_lossless";
    case QualityTier::ConstrainedHighFidelity:
        return "constrained_high_fidelity";
    }
    return "bit_exact_lossless";
}

[[nodiscard]] QualityTier qualityTierFromString(std::string_view s) {
    if (s == "visually_lossless") {
        return QualityTier::VisuallyLossless;
    }
    if (s == "constrained_high_fidelity") {
        return QualityTier::ConstrainedHighFidelity;
    }
    return QualityTier::BitExactLossless;
}

[[nodiscard]] std::string toString(DegradationAction a) {
    switch (a) {
    case DegradationAction::StepDownToVisuallyLossless:
        return "step_down_visually_lossless";
    case DegradationAction::ReduceFpsBeforeQuality:
        return "reduce_fps_before_quality";
    case DegradationAction::HoldQualityAndWarn:
        return "hold_quality_and_warn";
    }
    return "hold_quality_and_warn";
}

[[nodiscard]] DegradationAction degradationActionFromString(std::string_view s) {
    if (s == "step_down_visually_lossless") {
        return DegradationAction::StepDownToVisuallyLossless;
    }
    if (s == "reduce_fps_before_quality") {
        return DegradationAction::ReduceFpsBeforeQuality;
    }
    return DegradationAction::HoldQualityAndWarn;
}

[[nodiscard]] LogLevel logLevelFromString(std::string_view s) {
    if (s == "trace") {
        return LogLevel::Trace;
    }
    if (s == "debug") {
        return LogLevel::Debug;
    }
    if (s == "warn") {
        return LogLevel::Warn;
    }
    if (s == "error") {
        return LogLevel::Error;
    }
    if (s == "critical") {
        return LogLevel::Critical;
    }
    if (s == "off") {
        return LogLevel::Off;
    }
    return LogLevel::Info;
}

[[nodiscard]] Json serializeConfig(const AppConfig& c) {
    Json j;
    j["schemaVersion"] = kCurrentConfigSchemaVersion;
    j["deviceName"] = c.deviceName;
    j["defaultMode"] = toString(c.defaultMode);
    j["logLevel"] = std::string(logLevelName(c.logLevel));

    j["video"] = {
        {"width", c.video.width},
        {"height", c.video.height},
        {"refreshRateNumerator", c.video.refreshRateNumerator},
        {"refreshRateDenominator", c.video.refreshRateDenominator},
        {"codec", toString(c.video.codec)},
        {"bitrateKbps", c.video.bitrateKbps},
        {"constQp", c.video.constQp},
        {"intraRefreshEnabled", c.video.intraRefreshEnabled},
        {"fecPercent", c.video.fecPercent},
        {"colorSpace",
         {
             {"primaries", static_cast<std::uint8_t>(c.video.colorSpace.primaries)},
             {"transfer", static_cast<std::uint8_t>(c.video.colorSpace.transfer)},
             {"range", static_cast<std::uint8_t>(c.video.colorSpace.range)},
             {"bitDepth", c.video.colorSpace.bitDepth},
             {"chroma", static_cast<std::uint8_t>(c.video.colorSpace.chroma)},
             {"hdr",
              {
                  {"enabled", c.video.colorSpace.hdr.enabled},
                  {"minLuminanceNits", c.video.colorSpace.hdr.minLuminanceNits},
                  {"maxLuminanceNits", c.video.colorSpace.hdr.maxLuminanceNits},
                  {"maxContentLightLevel", c.video.colorSpace.hdr.maxContentLightLevel},
                  {"maxFrameAverageLightLevel", c.video.colorSpace.hdr.maxFrameAverageLightLevel},
              }},
         }},
    };

    j["audio"] = {
        {"codec", toString(c.audio.codec)},
        {"sampleRateHz", c.audio.sampleRateHz},
        {"channels", c.audio.channels},
        {"sampleFormat", toString(c.audio.sampleFormat)},
        {"frameDurationUs", c.audio.frameDurationUs},
        {"bitrateKbps", c.audio.bitrateKbps},
    };

    j["quality"] = {
        {"preferredTier", toString(c.quality.preferredTier)},
        {"minimumTier", toString(c.quality.minimumTier)},
        {"degradationAction", toString(c.quality.degradationAction)},
        {"requireNative1to1", c.quality.requireNative1to1},
        {"allowTearingVrr", c.quality.allowTearingVrr},
        {"preferLosslessAudio", c.quality.preferLosslessAudio},
        {"allowSoftwareFallback", c.quality.allowSoftwareFallback},
    };

    j["host"] = {
        {"defaultPermissionsMask", c.host.defaultPermissions.raw()},
        {"lanDiscoveryPort", c.host.lanDiscoveryPort},
        {"allowUnattendedTrusted", c.host.allowUnattendedTrusted},
        {"gameFocusGuard", c.host.gameFocusGuard},
        {"enableAudioCapture", c.host.enableAudioCapture},
        {"audioTargetProcessId", c.host.audioTargetProcessId},
        {"captureMonitorIndex", c.host.captureMonitorIndex},
        {"excludeSelfFromCapture", c.host.excludeSelfFromCapture},
        {"preferWgcCapture", c.host.preferWgcCapture},
        {"killSwitchChord", c.host.killSwitchChord},
    };

    j["guest"] = {
        {"startFullscreen", c.guest.startFullscreen},
        {"showTelemetryHud", c.guest.showTelemetryHud},
        {"enableAudioPlayback", c.guest.enableAudioPlayback},
        {"audioExclusiveMode", c.guest.audioExclusiveMode},
        {"autoMouseModeSwitch", c.guest.autoMouseModeSwitch},
        {"grabSystemShortcuts", c.guest.grabSystemShortcuts},
        {"scalingMode", c.guest.scalingMode},
        {"framePacingMode", c.guest.framePacingMode},
        {"enableGpuCursorOverlay", c.guest.enableGpuCursorOverlay},
        {"inputReleaseChord", c.guest.inputReleaseChord},
    };

    j["network"] = {
        {"signalingUrl", c.network.signalingUrl},
        {"preferLanDirect", c.network.preferLanDirect},
        {"stunServers", c.network.stunServers},
    };

    return j;
}

[[nodiscard]] Result<AppConfig> deserializeConfig(const Json& j) {
    if (!j.is_object()) {
        return makeError(ErrorCode::ConfigParseError, "Config root must be a JSON object");
    }

    const auto version = j.value("schemaVersion", 0U);
    if (version == 0U || version > kCurrentConfigSchemaVersion) {
        return makeError(ErrorCode::ConfigVersionUnsupported,
                         "Unsupported config schemaVersion: " + std::to_string(version));
    }

    AppConfig c{};
    c.schemaVersion = version;
    c.deviceName = j.value("deviceName", c.deviceName);
    c.defaultMode = startupModeFromString(j.value("defaultMode", std::string("idle")));
    c.logLevel = logLevelFromString(j.value("logLevel", std::string("info")));

    if (j.contains("video") && j["video"].is_object()) {
        const auto& v = j["video"];
        c.video.width = v.value("width", c.video.width);
        c.video.height = v.value("height", c.video.height);
        c.video.refreshRateNumerator =
            v.value("refreshRateNumerator", c.video.refreshRateNumerator);
        c.video.refreshRateDenominator =
            v.value("refreshRateDenominator", c.video.refreshRateDenominator);
        c.video.codec = videoCodecFromString(v.value("codec", std::string("hevc")));
        c.video.bitrateKbps = v.value("bitrateKbps", c.video.bitrateKbps);
        c.video.constQp = v.value("constQp", c.video.constQp);
        c.video.intraRefreshEnabled = v.value("intraRefreshEnabled", c.video.intraRefreshEnabled);
        c.video.fecPercent = v.value("fecPercent", c.video.fecPercent);

        if (v.contains("colorSpace") && v["colorSpace"].is_object()) {
            const auto& cs = v["colorSpace"];
            c.video.colorSpace.primaries = static_cast<ColorPrimaries>(
                cs.value("primaries", static_cast<std::uint8_t>(c.video.colorSpace.primaries)));
            c.video.colorSpace.transfer = static_cast<TransferFunction>(
                cs.value("transfer", static_cast<std::uint8_t>(c.video.colorSpace.transfer)));
            c.video.colorSpace.range = static_cast<ColorRange>(
                cs.value("range", static_cast<std::uint8_t>(c.video.colorSpace.range)));
            c.video.colorSpace.bitDepth = cs.value("bitDepth", c.video.colorSpace.bitDepth);
            c.video.colorSpace.chroma = static_cast<ChromaSubsampling>(
                cs.value("chroma", static_cast<std::uint8_t>(c.video.colorSpace.chroma)));
            if (cs.contains("hdr") && cs["hdr"].is_object()) {
                const auto& hdr = cs["hdr"];
                c.video.colorSpace.hdr.enabled = hdr.value("enabled", false);
                c.video.colorSpace.hdr.minLuminanceNits =
                    hdr.value("minLuminanceNits", c.video.colorSpace.hdr.minLuminanceNits);
                c.video.colorSpace.hdr.maxLuminanceNits =
                    hdr.value("maxLuminanceNits", c.video.colorSpace.hdr.maxLuminanceNits);
                c.video.colorSpace.hdr.maxContentLightLevel =
                    hdr.value("maxContentLightLevel", c.video.colorSpace.hdr.maxContentLightLevel);
                c.video.colorSpace.hdr.maxFrameAverageLightLevel = hdr.value(
                    "maxFrameAverageLightLevel", c.video.colorSpace.hdr.maxFrameAverageLightLevel);
            }
        }
    }

    if (j.contains("audio") && j["audio"].is_object()) {
        const auto& a = j["audio"];
        c.audio.codec = audioCodecFromString(a.value("codec", std::string("raw_pcm")));
        c.audio.sampleRateHz = a.value("sampleRateHz", c.audio.sampleRateHz);
        c.audio.channels = a.value("channels", c.audio.channels);
        c.audio.sampleFormat =
            sampleFormatFromString(a.value("sampleFormat", std::string("int24")));
        c.audio.frameDurationUs = a.value("frameDurationUs", c.audio.frameDurationUs);
        c.audio.bitrateKbps = a.value("bitrateKbps", c.audio.bitrateKbps);
    }

    if (j.contains("quality") && j["quality"].is_object()) {
        const auto& q = j["quality"];
        c.quality.preferredTier =
            qualityTierFromString(q.value("preferredTier", std::string("bit_exact_lossless")));
        c.quality.minimumTier =
            qualityTierFromString(q.value("minimumTier", std::string("visually_lossless")));
        c.quality.degradationAction = degradationActionFromString(
            q.value("degradationAction", std::string("hold_quality_and_warn")));
        c.quality.requireNative1to1 = q.value("requireNative1to1", c.quality.requireNative1to1);
        c.quality.allowTearingVrr = q.value("allowTearingVrr", c.quality.allowTearingVrr);
        c.quality.preferLosslessAudio =
            q.value("preferLosslessAudio", c.quality.preferLosslessAudio);
        c.quality.allowSoftwareFallback =
            q.value("allowSoftwareFallback", c.quality.allowSoftwareFallback);
    }

    if (j.contains("host") && j["host"].is_object()) {
        const auto& h = j["host"];
        c.host.defaultPermissions =
            PermissionFlags(h.value("defaultPermissionsMask", c.host.defaultPermissions.raw()));
        c.host.lanDiscoveryPort = h.value("lanDiscoveryPort", c.host.lanDiscoveryPort);
        c.host.allowUnattendedTrusted =
            h.value("allowUnattendedTrusted", c.host.allowUnattendedTrusted);
        c.host.gameFocusGuard = h.value("gameFocusGuard", c.host.gameFocusGuard);
        c.host.enableAudioCapture = h.value("enableAudioCapture", c.host.enableAudioCapture);
        c.host.audioTargetProcessId = h.value("audioTargetProcessId", c.host.audioTargetProcessId);
        c.host.captureMonitorIndex = h.value("captureMonitorIndex", c.host.captureMonitorIndex);
        c.host.excludeSelfFromCapture =
            h.value("excludeSelfFromCapture", c.host.excludeSelfFromCapture);
        c.host.preferWgcCapture = h.value("preferWgcCapture", c.host.preferWgcCapture);
        c.host.killSwitchChord = h.value("killSwitchChord", c.host.killSwitchChord);
    }

    if (j.contains("guest") && j["guest"].is_object()) {
        const auto& g = j["guest"];
        c.guest.startFullscreen = g.value("startFullscreen", c.guest.startFullscreen);
        c.guest.showTelemetryHud = g.value("showTelemetryHud", c.guest.showTelemetryHud);
        c.guest.enableAudioPlayback = g.value("enableAudioPlayback", c.guest.enableAudioPlayback);
        c.guest.audioExclusiveMode = g.value("audioExclusiveMode", c.guest.audioExclusiveMode);
        c.guest.scalingMode = g.value("scalingMode", c.guest.scalingMode);
        c.guest.framePacingMode = g.value("framePacingMode", c.guest.framePacingMode);
        c.guest.enableGpuCursorOverlay =
            g.value("enableGpuCursorOverlay", c.guest.enableGpuCursorOverlay);
        c.guest.autoMouseModeSwitch = g.value("autoMouseModeSwitch", c.guest.autoMouseModeSwitch);
        c.guest.grabSystemShortcuts = g.value("grabSystemShortcuts", c.guest.grabSystemShortcuts);
        c.guest.inputReleaseChord = g.value("inputReleaseChord", c.guest.inputReleaseChord);
    }

    if (j.contains("network") && j["network"].is_object()) {
        const auto& n = j["network"];
        c.network.signalingUrl = n.value("signalingUrl", c.network.signalingUrl);
        c.network.preferLanDirect = n.value("preferLanDirect", c.network.preferLanDirect);
        if (n.contains("stunServers") && n["stunServers"].is_array()) {
            c.network.stunServers = n["stunServers"].get<std::vector<std::string>>();
        }
    }

    return c;
}

[[nodiscard]] Status writeAndSyncTempFile(const std::filesystem::path& tempPath,
                                          const std::string& content) {
#ifdef _WIN32
    const auto wideTemp = tempPath.wstring();
    HANDLE file = ::CreateFileW(wideTemp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return makeError(ErrorCode::IoError,
                         "Failed to create temporary config file: " + tempPath.string());
    }

    const char* ptr = content.data();
    std::size_t remaining = content.size();
    while (remaining > 0) {
        const auto chunk = static_cast<DWORD>(remaining > 0x7FFFFFFFU ? 0x7FFFFFFFU : remaining);
        DWORD written = 0;
        if (::WriteFile(file, ptr, chunk, &written, nullptr) == FALSE || written == 0) {
            ::CloseHandle(file);
            return makeError(ErrorCode::IoError,
                             "Failed while writing temporary config file: " + tempPath.string());
        }
        ptr += written;
        remaining -= written;
    }

    if (::FlushFileBuffers(file) == FALSE) {
        ::CloseHandle(file);
        return makeError(ErrorCode::IoError, "Failed to flush temporary config file to disk");
    }
    ::CloseHandle(file);
    return {};
#else
    const int fd = ::open(tempPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        return makeError(ErrorCode::IoError,
                         "Failed to open temporary config file: " + tempPath.string());
    }
    const char* ptr = content.data();
    std::size_t remaining = content.size();
    while (remaining > 0) {
        const ssize_t written = ::write(fd, ptr, remaining);
        if (written <= 0) {
            ::close(fd);
            return makeError(ErrorCode::IoError, "Failed while writing temporary config file");
        }
        ptr += written;
        remaining -= static_cast<std::size_t>(written);
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        return makeError(ErrorCode::IoError, "Failed to fsync temporary config file");
    }
    ::close(fd);
    return {};
#endif
}

[[nodiscard]] Status atomicReplaceFile(const std::filesystem::path& tempPath,
                                       const std::filesystem::path& targetPath) {
#ifdef _WIN32
    const auto wideTemp = tempPath.wstring();
    const auto wideTarget = targetPath.wstring();
    if (::MoveFileExW(wideTemp.c_str(), wideTarget.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
        return makeError(ErrorCode::IoError,
                         "Atomic config replace failed for: " + targetPath.string());
    }
    return {};
#else
    std::error_code ec;
    std::filesystem::rename(tempPath, targetPath, ec);
    if (ec) {
        return makeError(ErrorCode::IoError, "Atomic config rename failed: " + ec.message());
    }
    return {};
#endif
}

} // namespace

Result<AppConfig> loadConfig(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return makeError(ErrorCode::FileNotFound, "Config file not found: " + path.string());
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return makeError(ErrorCode::IoError, "Unable to open config file: " + path.string());
    }

    std::ostringstream buffer;
    buffer << ifs.rdbuf();
    if (ifs.bad()) {
        return makeError(ErrorCode::IoError, "Failed reading config file: " + path.string());
    }

    try {
        const auto parsed = Json::parse(buffer.str());
        return deserializeConfig(parsed);
    } catch (const Json::exception& ex) {
        return makeError(ErrorCode::ConfigParseError,
                         std::string("Malformed JSON in config: ") + ex.what());
    }
}

Result<AppConfig> loadConfigOrDefault(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return AppConfig{};
    }
    return loadConfig(path);
}

Status saveConfigAtomic(const std::filesystem::path& path, const AppConfig& config) {
    if (path.empty()) {
        return makeError(ErrorCode::InvalidArgument, "Config path must not be empty");
    }

    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return makeError(ErrorCode::IoError,
                             "Failed to create config parent directory: " + ec.message());
        }
    }

    const auto seq = g_tempFileCounter.fetch_add(1U, std::memory_order_relaxed);
    const auto tempPath =
        path.parent_path() / (path.filename().string() + "." + std::to_string(seq) + ".tmp");

    std::string serialized;
    try {
        serialized = serializeConfig(config).dump(2);
        serialized.push_back('\n');
    } catch (const std::exception& ex) {
        return makeError(ErrorCode::InternalError,
                         std::string("Failed to serialize config: ") + ex.what());
    }

    auto writeStatus = writeAndSyncTempFile(tempPath, serialized);
    if (!writeStatus.has_value()) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        return writeStatus;
    }

    auto replaceStatus = atomicReplaceFile(tempPath, path);
    if (!replaceStatus.has_value()) {
        std::error_code rmEc;
        std::filesystem::remove(tempPath, rmEc);
        return replaceStatus;
    }

    return {};
}

} // namespace remoteplay::core
