#include "remoteplay/ui/UiStub.hpp"

#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"
#include "remoteplay/ui/UnifiedAppShell.hpp"

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <imgui.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {

namespace {

[[nodiscard]] UiStateSnapshot buildSnapshot(const session::ApplicationController& controller,
                                            const core::CliOptions& options,
                                            const UnifiedAppContext& ctx, std::uint64_t seq,
                                            std::string_view banner, bool bannerIsError,
                                            bool minimizeToTray) {
    UiStateSnapshot snap{};
    snap.sequence = seq;
    snap.mode = controller.currentMode();
    snap.config = controller.appConfig();
    snap.deviceName = snap.config.deviceName;
    snap.profileName = options.profile;
    snap.minimizeToTrayOnClose = minimizeToTray;
    snap.statusBanner = std::string(banner);
    snap.statusBannerIsError = bannerIsError;

    if (!ctx.localPublicIdentity.visualFingerprint.empty()) {
        snap.visualFingerprint = ctx.localPublicIdentity.visualFingerprint;
        snap.dtlsFingerprintSha256 = ctx.localPublicIdentity.dtlsFingerprintSha256;
    }

    if (snap.mode == session::AppMode::Host) {
        snap.sessionState = protocol::SessionState::DiscoveringOrSignaling;
        snap.hostSignalingPort = snap.config.host.lanDiscoveryPort;
    } else if (snap.mode == session::AppMode::Guest) {
        snap.sessionState = protocol::SessionState::DiscoveringOrSignaling;
    } else {
        snap.sessionState = protocol::SessionState::Idle;
    }

    if (ctx.pairingCodeManager) {
        if (auto active = ctx.pairingCodeManager->activeCodeInfo(); active.has_value()) {
            snap.activePairingCode = active->code;
            snap.pairingCreatedAtUs = active->createdAtUs;
            snap.pairingExpiresAtUs = active->expiresAtUs;
        }
    }

    if (ctx.trustedDeviceStore) {
        for (const auto& rec : ctx.trustedDeviceStore->listAll()) {
            snap.trustedDevices.push_back(UiTrustedDeviceEntry{
                .deviceId = rec.deviceId,
                .deviceName = rec.deviceName,
                .visualFingerprint = rec.visualFingerprint,
                .pairedAtUnixSec = rec.pairedAtUnixSec,
                .lastConnectedUnixSec = rec.lastConnectedUnixSec,
            });
        }
    }

    return snap;
}

} // namespace

int runUnifiedApp(session::ApplicationController& controller, const core::CliOptions& options,
                  const UnifiedAppContext& context) {
    auto bridge = std::make_shared<UiStateBridge>();
    UnifiedAppShell shell;
    UnifiedShellOptions shellOpts{};
    shellOpts.windowTitle = "RemotePlay - " + controller.appConfig().deviceName;
    shellOpts.enableSystemTray = true;
    shellOpts.enableVsync = true;

    auto initSt = shell.initialize(shellOpts, bridge);
    if (!initSt.has_value()) {
        RP_LOG_ERROR(core::LogCategory::Ui, "Failed to initialize UnifiedAppShell: {}",
                     initSt.error().message);
        return 1;
    }

    std::uint64_t seq = 1U;
    std::string banner{};
    bool bannerError = false;
    bool minimizeToTray = true;

    auto publish = [&]() {
        (void)bridge->publishSnapshot(buildSnapshot(controller, options, context, seq++, banner,
                                                    bannerError, minimizeToTray));
    };

    controller.setModeChangedCallback([&](session::AppMode, session::AppMode) { publish(); });
    publish();

    shell.runLoop([&](const UiCommand& cmd) {
        banner.clear();
        bannerError = false;

        switch (cmd.kind) {
        case UiCommandKind::SwitchToHost: {
            if (auto st = controller.switchMode(session::AppMode::Host); !st.has_value()) {
                banner = st.error().message;
                bannerError = true;
            }
            break;
        }
        case UiCommandKind::SwitchToGuest: {
            if (auto st = controller.switchMode(session::AppMode::Guest); !st.has_value()) {
                banner = st.error().message;
                bannerError = true;
            }
            break;
        }
        case UiCommandKind::SwitchToIdle:
        case UiCommandKind::DisconnectSession: {
            (void)controller.switchMode(session::AppMode::Idle);
            break;
        }
        case UiCommandKind::TriggerEmergencyKillSwitch: {
            if (context.pairingCodeManager) {
                context.pairingCodeManager->invalidateActiveCode();
            }
            (void)controller.switchMode(session::AppMode::Idle);
            banner = "Emergency Kill Switch activated: Host stopped & remote inputs released.";
            break;
        }
        case UiCommandKind::RegeneratePairingCode: {
            if (context.pairingCodeManager) {
                auto res = context.pairingCodeManager->generateCode();
                if (!res.has_value()) {
                    banner = res.error().message;
                    bannerError = true;
                } else {
                    controller.registerLocalAdvertisedPairingCode(res->code);
                }
            }
            break;
        }
        case UiCommandKind::InvalidatePairingCode: {
            if (context.pairingCodeManager) {
                context.pairingCodeManager->invalidateActiveCode();
            }
            break;
        }
        case UiCommandKind::RevokeTrustedDevice: {
            if (context.trustedDeviceStore) {
                (void)context.trustedDeviceStore->revoke(cmd.targetDeviceId);
                banner = "Trusted Guest revoked and disconnected.";
            }
            break;
        }
        case UiCommandKind::ConnectToHost: {
            guest::ConnectTarget target{};
            target.hostAddress = cmd.hostAddress;
            target.port = cmd.hostPort;
            target.pairingCode = cmd.pairingCode;
            if (!cmd.targetDeviceId.isZero()) {
                target.targetDeviceId = cmd.targetDeviceId;
            }
            if (auto st = controller.connectToHost(target); !st.has_value()) {
                banner = st.error().message;
                bannerError = true;
            }
            break;
        }
        case UiCommandKind::SaveSettings: {
            minimizeToTray = cmd.minimizeToTrayOnClose;
            if (!context.configPath.empty()) {
                if (auto st = core::saveConfigAtomic(context.configPath, cmd.updatedConfig);
                    !st.has_value()) {
                    banner = "Failed to save settings: " + st.error().message;
                    bannerError = true;
                } else {
                    banner = "Settings saved atomically.";
                }
            }
            break;
        }
        default:
            break;
        }
        publish();
    });

    shell.shutdown();
    return 0;
}

std::string_view imguiVersionString() noexcept {
    return ImGui::GetVersion();
}

} // namespace remoteplay::ui
