#include "remoteplay/core/CliOptions.hpp"
#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/SingleInstance.hpp"
#include "remoteplay/core/Version.hpp"
#include "remoteplay/host/LiveHostEngine.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/SavedHostStore.hpp"
#include "remoteplay/security/SecureKeystore.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"
#include "remoteplay/session/ApplicationController.hpp"
#include "remoteplay/ui/UiStub.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <thread>

#ifdef _WIN32
// Hint Windows hybrid graphics drivers (NVIDIA Optimus / AMD Switchable Graphics) to bind
// RemotePlay to the high-performance discrete GPU (NVENC / NVDEC 4:4:4 hardware silicon).
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 0x00000001UL;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}
#endif

namespace {

std::atomic<bool> g_shutdownRequested{false};

void handleSignal(int) noexcept {
    g_shutdownRequested.store(true, std::memory_order_relaxed);
}

[[nodiscard]] std::filesystem::path resolveProfileDirectory(std::string_view profile) {
    std::filesystem::path baseDir;
#ifdef _WIN32
    char* localAppData = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&localAppData, &len, "LOCALAPPDATA") == 0 && localAppData != nullptr) {
        baseDir = std::filesystem::path(localAppData) / "RemotePlay";
        std::free(localAppData);
    } else {
        baseDir = std::filesystem::temp_directory_path() / "RemotePlay";
    }
#else
    if (const char* home = std::getenv("HOME"); home != nullptr) {
        baseDir = std::filesystem::path(home) / ".config" / "remoteplay";
    } else {
        baseDir = std::filesystem::temp_directory_path() / "remoteplay";
    }
#endif
    return baseDir / "profiles" / std::string(profile);
}

} // namespace

int main(int argc, char* argv[]) {
    using namespace remoteplay;

    auto parsedCli = core::parseCliOptions(argc, argv);
    if (!parsedCli.has_value()) {
        std::cerr << "Error: " << parsedCli.error().message << "\n\n" << core::formatCliUsage();
        return 2;
    }

    const core::CliOptions& options = *parsedCli;
    if (options.showHelp) {
        std::cout << core::formatCliUsage();
        return 0;
    }
    if (options.showVersion) {
        std::cout << "RemotePlay " << core::versionString() << "\n";
        return 0;
    }

    const auto profileDir = resolveProfileDirectory(options.profile);
    const auto configPath =
        options.configPath.empty() ? (profileDir / "config.json") : options.configPath;

    auto loadedCfg = core::loadConfigOrDefault(configPath);
    if (!loadedCfg.has_value()) {
        std::cerr << "Failed to load config '" << configPath.string()
                  << "': " << loadedCfg.error().message << "\n";
        return 1;
    }

    core::LogConfig logCfg{};
    logCfg.level = loadedCfg->logLevel;
    logCfg.filePath = profileDir / "logs" / "remoteplay.log";
    logCfg.enableConsole = true;
    (void)core::initializeLogging(logCfg);

    core::SingleInstanceGuard singleInstance;
    auto acquired = singleInstance.acquire(options.profile);
    if (!acquired.has_value()) {
        RP_LOG_ERROR(core::LogCategory::Core, "Single-instance lock error: {}",
                     acquired.error().message);
        core::shutdownLogging();
        return 1;
    }

    if (!*acquired) {
        core::IpcActivationCommand cmd{};
        cmd.requestedMode = options.mode;
        cmd.connectCode = options.connectCode;
        cmd.bringToFront = true;

        auto ipcStatus = core::SingleInstanceGuard::sendActivationToPrimary(options.profile, cmd);
        if (!ipcStatus.has_value()) {
            RP_LOG_WARN(core::LogCategory::Core,
                        "Another instance owns profile '{}' but IPC forward failed: {}",
                        options.profile, ipcStatus.error().message);
            core::shutdownLogging();
            return 1;
        }

        RP_LOG_INFO(core::LogCategory::Core,
                    "Forwarded activation to primary RemotePlay instance (profile='{}')",
                    options.profile);
        core::flushLogging();
        core::shutdownLogging();
        return 0;
    }

    // Load or create persistent DPAPI-backed cryptographic DeviceIdentity (SEC-001),
    // Host TrustedDeviceStore, and Guest SavedHostStore.
    auto keystore = security::createPlatformKeystore(profileDir / "keys");
    std::shared_ptr<security::DeviceIdentity> localIdentity{};
    security::DevicePublicIdentity localPublicId{};
    auto pairingCodeMgr = std::make_shared<security::PairingCodeManager>();
    auto trustedStore = std::make_shared<security::TrustedDeviceStore>();
    auto savedHostStore = std::make_shared<security::SavedHostStore>();
    if (keystore) {
        auto idRes = security::DeviceIdentity::loadOrCreate(*keystore);
        if (idRes.has_value()) {
            localIdentity = std::make_shared<security::DeviceIdentity>(std::move(*idRes));
            localPublicId = localIdentity->publicIdentity();
        } else {
            RP_LOG_WARN(core::LogCategory::Security, "Failed to load persistent DeviceIdentity: {}",
                        idRes.error().message);
        }
        if (auto st = trustedStore->load(*keystore); !st.has_value()) {
            RP_LOG_WARN(core::LogCategory::Security, "Failed to load TrustedDeviceStore: {}",
                        st.error().message);
        }
        if (auto st = savedHostStore->load(*keystore); !st.has_value()) {
            RP_LOG_WARN(core::LogCategory::Security, "Failed to load SavedHostStore: {}",
                        st.error().message);
        }
    }

    session::ApplicationRuntimeConfig runtimeCfg{};
    runtimeCfg.appConfig = std::move(*loadedCfg);
    runtimeCfg.cliOptions = options;
    runtimeCfg.localDeviceId = localPublicId.deviceId;
    runtimeCfg.hostFactory = [localIdentity, pairingCodeMgr, trustedStore]() {
        host::LiveHostEngineConfig liveCfg{};
        liveCfg.hostIdentity = localIdentity;
        liveCfg.pairingCodeManager = pairingCodeMgr;
        liveCfg.trustedDeviceStore = trustedStore;
        liveCfg.requireTrustedOrPairing = true;
        liveCfg.autoGeneratePairingCodeOnStart = true;
        return std::make_unique<host::LiveHostEngine>(std::move(liveCfg));
    };
    session::ApplicationController controller(std::move(runtimeCfg));

    auto ipcStartStatus =
        singleInstance.startIpcServer([&controller](const core::IpcActivationCommand& cmd) {
            auto st = controller.handleIpcActivation(cmd);
            if (!st.has_value()) {
                RP_LOG_WARN(core::LogCategory::Session, "IPC activation rejected: {}",
                            st.error().message);
            }
        });
    if (!ipcStartStatus.has_value()) {
        RP_LOG_WARN(core::LogCategory::Core, "Failed to start local IPC server: {}",
                    ipcStartStatus.error().message);
    }

    auto startupStatus = controller.applyStartupOptions();
    if (!startupStatus.has_value()) {
        RP_LOG_ERROR(core::LogCategory::Session, "Startup transition failed: {}",
                     startupStatus.error().message);
        controller.shutdown();
        singleInstance.release();
        core::flushLogging();
        core::shutdownLogging();
        return 1;
    }

    int exitCode = 0;
    if (options.headlessHost) {
        g_shutdownRequested.store(false, std::memory_order_relaxed);
        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);

        RP_LOG_INFO(core::LogCategory::Session,
                    "Running RemotePlay in headless Host mode (profile='{}'); Ctrl+C to stop.",
                    options.profile);
        while (!g_shutdownRequested.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    } else {
        ui::UnifiedAppContext uiCtx{};
        uiCtx.configPath = configPath;
        uiCtx.localDeviceIdentity = localIdentity;
        uiCtx.localPublicIdentity = std::move(localPublicId);
        uiCtx.pairingCodeManager = pairingCodeMgr;
        uiCtx.trustedDeviceStore = trustedStore;
        uiCtx.savedHostStore = savedHostStore;
        exitCode = ui::runUnifiedApp(controller, options, uiCtx);
    }

    controller.shutdown();
    singleInstance.release();
    core::flushLogging();
    core::shutdownLogging();
    return exitCode;
}
