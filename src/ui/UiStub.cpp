#include "remoteplay/ui/UiStub.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Config.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/media/CaptureTargets.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/network/LanDiscovery.hpp"
#include "remoteplay/ui/GuestStreamViewport.hpp"
#include "remoteplay/ui/UnifiedAppShell.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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

[[nodiscard]] std::string formatCommitCodecSummary(const protocol::NegotiatedConfigCommit& c) {
    const auto& vp = c.videoProfile;
    const char* codecStr = (vp.codec == core::VideoCodec::Av1)
                               ? "AV1"
                               : ((vp.codec == core::VideoCodec::Hevc) ? "HEVC" : "H.264");
    const char* chromaStr =
        (vp.colorSpace.chroma == core::ChromaSubsampling::Yuv444) ? "4:4:4" : "4:2:0";
    return std::string(codecStr) + " " + std::to_string(vp.width) + "x" +
           std::to_string(vp.height) + " " +
           std::to_string(static_cast<unsigned>(vp.colorSpace.bitDepth)) + "-bit " + chromaStr;
}

[[nodiscard]] std::string formatPermissionsSummary(core::PermissionFlags flags) {
    std::string out;
    auto add = [&](core::Permission p, const char* label) {
        if (flags.has(p)) {
            if (!out.empty()) {
                out += " | ";
            }
            out += label;
        }
    };
    add(core::Permission::ViewScreen, "Screen");
    add(core::Permission::Audio, "Audio");
    add(core::Permission::Keyboard, "KBD");
    add(core::Permission::Mouse, "Mouse");
    add(core::Permission::Gamepad, "Pad");
    add(core::Permission::Clipboard, "Clip");
    add(core::Permission::Voice, "Voice");
    return out.empty() ? "None" : out;
}

struct PendingApprovalSync {
    std::mutex mutex{};
    std::condition_variable cv{};
    std::optional<UiPendingApprovalEntry> pending{};
    std::uint64_t resolvedId{0U};
    bool resolved{false};
    bool cancelled{false};
    host::IncomingApprovalDecision decision{};
    bool hasPendingToast{false};
    std::string pendingToastTitle{};
    std::string pendingToastBody{};
};

struct PendingGuestConnectResult {
    bool success{false};
    std::string bannerMessage{};
    std::string connectedHostName{};
    std::string hostAddress{};
    std::uint16_t hostPort{0U};
    std::optional<core::DeviceId> targetHostId{};
    ViewportDisplayMode targetDisplayMode{ViewportDisplayMode::BorderlessFullscreen};
    std::unique_ptr<guest::GuestSession> session{};
    std::unique_ptr<GuestStreamViewport> viewport{};
};

struct LiveUiCoordinator {
    session::ApplicationController& controller;
    const core::CliOptions& options;
    const UnifiedAppContext& context;
    UnifiedAppShell& shell;
    std::shared_ptr<UiStateBridge> bridge;

    std::uint64_t seq{1U};
    std::string banner{};
    bool bannerError{false};
    bool minimizeToTray{true};
    ViewportDisplayMode preferredViewportMode{ViewportDisplayMode::BorderlessFullscreen};

    // Guest-mode live LAN discovery
    network::LanHostBrowser lanBrowser{};
    bool lanBrowserActive{false};
    mutable std::mutex discoveryMutex{};
    std::vector<network::DiscoveredLanHost> discoveredHosts{};
    std::atomic<bool> snapshotDirty{true};

    // Async pairing job (off UI thread so TLS 1.3 never stalls ImGui)
    std::jthread pairWorker{};
    std::mutex pairResultMutex{};
    std::optional<std::pair<bool, std::string>> pendingPairResult{};
    std::atomic<bool> pairingInFlight{false};

    // Active Guest streaming session + native DXGI Flip-Model viewport
    std::unique_ptr<guest::GuestSession> guestSession{};
    std::unique_ptr<GuestStreamViewport> viewport{};
    std::string connectedHostName{};
    std::string activeGuestCodecSummary{};
    std::mutex sessionCbMutex{};
    std::optional<std::string> pendingCodecSummary{};
    std::optional<std::string> pendingRejectBanner{};
    std::optional<core::CursorShapeData> pendingCursorShape{};
    std::mutex killAlertMutex{};
    std::optional<std::pair<std::string, bool>> pendingKillAlert{};
    std::shared_ptr<PendingApprovalSync> approvalSync{std::make_shared<PendingApprovalSync>()};
    std::jthread connectWorker{};
    std::mutex connectMutex{};
    std::unique_ptr<PendingGuestConnectResult> completedConnect{};
    std::atomic<bool> connectInFlight{false};
    std::atomic<bool> cancelConnectRequested{false};
    std::atomic<bool> disconnectViewportRequested{false};
    std::atomic<bool> pendingHostCursorVisibilityUpdate{false};
    std::atomic<bool> latestHostCursorVisible{true};
    std::atomic<bool> pendingGuestPermissionUpdate{false};
    std::atomic<std::uint32_t> latestGuestPermissionsMask{
        core::PermissionFlags::spectatorOnly().raw()};

    // Host capture source cache (refreshed on Host mode entry & RefreshCaptureTargets)
    std::vector<UiMonitorEntry> cachedMonitors{};
    std::vector<UiWindowEntry> cachedWindows{};
    core::NativeWindowHandle activeCaptureWindow{};

    // Live FPS & bitrate calculation for Host / Guest telemetry
    std::int64_t lastStatsSampleUs{0};
    std::uint64_t lastHostEncodedFrames{0U};
    std::uint64_t lastHostEncodedBytes{0U};
    std::uint32_t hostBitrateKbps{0U};
    std::uint64_t lastGuestPresentedFrames{0U};
    std::uint64_t lastGuestReceivedBytes{0U};
    std::uint32_t guestBitrateKbps{0U};
    std::uint64_t guestPresentedCount{0U};
    double liveFps{0.0};
    std::int64_t lastPeriodicPublishUs{0};

    LiveUiCoordinator(session::ApplicationController& ctrl, const core::CliOptions& opts,
                      const UnifiedAppContext& ctx, UnifiedAppShell& appShell,
                      std::shared_ptr<UiStateBridge> uiBridge)
        : controller(ctrl), options(opts), context(ctx), shell(appShell),
          bridge(std::move(uiBridge)) {
        lastStatsSampleUs = core::nowUs();
        lastPeriodicPublishUs = lastStatsSampleUs;
    }

    ~LiveUiCoordinator() {
        cancelPendingApprovals();
        stopGuestStream(false, {});
        stopLanBrowser();
        if (pairWorker.joinable()) {
            pairWorker.join();
        }
    }

    void cancelPendingApprovals() noexcept {
        if (!approvalSync) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(approvalSync->mutex);
            approvalSync->cancelled = true;
            approvalSync->resolved = true;
            approvalSync->decision.approved = false;
            approvalSync->decision.rejectReason = "Host went offline";
            approvalSync->pending.reset();
        }
        approvalSync->cv.notify_all();
    }

    void startLanBrowser() {
        stopLanBrowser();
        network::LanBrowserConfig brCfg{};
        brCfg.localDeviceId = context.localPublicIdentity.deviceId;
        brCfg.includeSelf = options.allowLoopback;
        brCfg.enableMdns = true;
        brCfg.enableUdpBeacon = true;
        brCfg.udpBeaconPort = controller.appConfig().host.lanDiscoveryPort;
        brCfg.probeIntervalMs = 500U;

        lanBrowser.onHostDiscovered([this](const network::DiscoveredLanHost&) {
            std::lock_guard<std::mutex> lock(discoveryMutex);
            discoveredHosts = lanBrowser.discoveredHosts();
            snapshotDirty.store(true, std::memory_order_release);
        });
        lanBrowser.onHostUpdated([this](const network::DiscoveredLanHost&) {
            std::lock_guard<std::mutex> lock(discoveryMutex);
            discoveredHosts = lanBrowser.discoveredHosts();
            snapshotDirty.store(true, std::memory_order_release);
        });
        lanBrowser.onHostLost([this](const core::DeviceId&) {
            std::lock_guard<std::mutex> lock(discoveryMutex);
            discoveredHosts = lanBrowser.discoveredHosts();
            snapshotDirty.store(true, std::memory_order_release);
        });

        if (auto st = lanBrowser.start(brCfg); st.has_value()) {
            lanBrowserActive = true;
        } else {
            RP_LOG_WARN(core::LogCategory::Network, "Guest LAN discovery start failed: {}",
                        st.error().message);
        }
    }

    void stopLanBrowser() noexcept {
        if (lanBrowserActive) {
            lanBrowser.onHostDiscovered(nullptr);
            lanBrowser.onHostUpdated(nullptr);
            lanBrowser.onHostLost(nullptr);
            lanBrowser.stop();
            lanBrowserActive = false;
        }
        std::lock_guard<std::mutex> lock(discoveryMutex);
        discoveredHosts.clear();
    }

    void refreshCaptureTargets() {
        cachedMonitors.clear();
        if (auto ctx = media::createPlatformGpuContext()) {
            if (auto displays = ctx->enumerateDisplays(); displays.has_value()) {
                for (const auto& d : *displays) {
                    const std::uint32_t hz =
                        (d.refreshRateDen > 0U) ? (d.refreshRateNum / d.refreshRateDen) : 60U;
                    cachedMonitors.push_back(UiMonitorEntry{
                        .monitorIndex = d.monitorIndex,
                        .monitorName = d.monitorName,
                        .adapterName = d.adapterName,
                        .width = d.width,
                        .height = d.height,
                        .refreshRateHz = hz,
                        .hdrEnabled = d.colorSpace.hdr.enabled,
                        .isPrimary = d.isPrimary,
                    });
                }
            }
        }
        cachedWindows.clear();
        for (const auto& w : media::enumerateCapturableWindows(true)) {
            cachedWindows.push_back(UiWindowEntry{
                .handle = w.handle,
                .processId = w.processId,
                .title = w.title,
                .processName = w.processName,
                .width = w.width,
                .height = w.height,
            });
        }
        snapshotDirty.store(true, std::memory_order_release);
    }

    void syncDiscoveryForMode(session::AppMode mode) {
        if (mode == session::AppMode::Guest) {
            shell.setExcludeFromCapture(false);
            if (!lanBrowserActive) {
                startLanBrowser();
            }
        } else {
            stopGuestStream(false, {});
            stopLanBrowser();
            if (mode == session::AppMode::Host) {
                shell.setExcludeFromCapture(controller.appConfig().host.excludeSelfFromCapture);
                refreshCaptureTargets();
            } else {
                shell.setExcludeFromCapture(false);
            }
        }
    }

    void stopGuestStream(bool showBanner, std::string_view reason) noexcept {
        cancelConnectRequested.store(true, std::memory_order_release);
        if (connectWorker.joinable()) {
            connectWorker.request_stop();
            connectWorker.join();
        }
        {
            std::lock_guard<std::mutex> lock(connectMutex);
            if (completedConnect) {
                if (completedConnect->session) {
                    completedConnect->session->stop();
                }
                if (completedConnect->viewport) {
                    completedConnect->viewport->shutdown();
                }
                completedConnect.reset();
            }
        }
        connectInFlight.store(false, std::memory_order_release);
        cancelConnectRequested.store(false, std::memory_order_release);

        disconnectViewportRequested.store(false, std::memory_order_release);
        shell.setActiveStreamingMode(false);
        shell.setExternalEventCallback(nullptr);

        if (viewport && viewport->isInitialized()) {
            (void)viewport->notifyDisconnected(reason.empty() ? "Disconnected" : reason);
        }
        if (guestSession) {
            guestSession->stop();
            guestSession.reset();
        }
        if (viewport) {
            viewport->shutdown();
            viewport.reset();
        }

        connectedHostName.clear();
        activeGuestCodecSummary.clear();
        guestPresentedCount = 0U;
        lastGuestPresentedFrames = 0U;
        liveFps = 0.0;

        if (showBanner && !reason.empty()) {
            banner = std::string(reason);
            bannerError = false;
        }
        snapshotDirty.store(true, std::memory_order_release);
    }

    void startAsyncPairing(const UiCommand& cmd) {
        if (pairingInFlight.load(std::memory_order_acquire)) {
            banner = "Pairing already in progress...";
            bannerError = false;
            return;
        }
        if (!context.localDeviceIdentity || !context.localDeviceIdentity->isValid()) {
            banner = "Local cryptographic DeviceIdentity is unavailable for pairing.";
            bannerError = true;
            return;
        }
        if (cmd.hostAddress.empty() || cmd.hostPort == 0U || cmd.pairingCode.empty()) {
            banner = "Pairing requires Host IP, signaling port, and 8-character pairing code.";
            bannerError = true;
            return;
        }

        if (pairWorker.joinable()) {
            pairWorker.join();
        }

        std::optional<std::string> expectedTlsFp;
        if (!cmd.expectedTlsFingerprint.empty()) {
            expectedTlsFp = cmd.expectedTlsFingerprint;
        } else {
            std::lock_guard<std::mutex> lock(discoveryMutex);
            for (const auto& h : discoveredHosts) {
                if (h.address == cmd.hostAddress && h.signalingPort == cmd.hostPort &&
                    !h.tlsFingerprintSha256.empty()) {
                    expectedTlsFp = h.tlsFingerprintSha256;
                    break;
                }
            }
        }

        const std::string addr = cmd.hostAddress;
        const std::uint16_t port = cmd.hostPort;
        const std::string code = cmd.pairingCode;
        const std::string guestName = controller.appConfig().deviceName;
        auto localId = context.localDeviceIdentity;
        auto savedStore = context.savedHostStore;

        pairingInFlight.store(true, std::memory_order_release);
        banner = "Pairing with " + addr + ":" + std::to_string(port) + "...";
        bannerError = false;

        pairWorker = std::jthread([this, addr, port, expectedTlsFp, code, guestName, localId,
                                   savedStore](std::stop_token) {
            auto res = guest::GuestSession::pairDirect(addr, port, expectedTlsFp, code, *localId,
                                                       guestName);
            std::pair<bool, std::string> outcome;
            if (res.has_value()) {
                std::string hostLabel = addr;
                {
                    std::lock_guard<std::mutex> lock(discoveryMutex);
                    for (const auto& h : discoveredHosts) {
                        if (h.deviceId == res->deviceId) {
                            hostLabel = h.deviceName;
                            break;
                        }
                    }
                }
                if (savedStore) {
                    security::SavedHostRecord rec{};
                    rec.deviceId = res->deviceId;
                    rec.deviceName = hostLabel;
                    rec.lastAddress = addr;
                    rec.lastPort = port;
                    rec.dtlsFingerprintSha256 = res->dtlsFingerprintSha256;
                    rec.visualFingerprint = res->visualFingerprint;
                    (void)savedStore->addOrUpdate(rec);
                }
                outcome = {true, "Paired with " + hostLabel + " [" + res->visualFingerprint +
                                     "]! Saved for one-click Connect."};
            } else {
                outcome = {false, "Pairing failed: " + res.error().message};
            }

            {
                std::lock_guard<std::mutex> lock(pairResultMutex);
                pendingPairResult = std::move(outcome);
            }
            pairingInFlight.store(false, std::memory_order_release);
            snapshotDirty.store(true, std::memory_order_release);
        });
    }

    void startGuestStream(const UiCommand& cmd) {
        if (connectInFlight.load(std::memory_order_acquire)) {
            banner = "Connection already in progress (awaiting Host approval)...";
            bannerError = false;
            return;
        }
        stopGuestStream(false, {});

        std::string hostAddr = cmd.hostAddress;
        std::uint16_t hostPort = cmd.hostPort;
        std::optional<std::string> expectedTlsFp;
        if (!cmd.expectedTlsFingerprint.empty()) {
            expectedTlsFp = cmd.expectedTlsFingerprint;
        }
        std::optional<core::DeviceId> targetHostId;
        if (!cmd.targetDeviceId.isZero()) {
            targetHostId = cmd.targetDeviceId;
        }
        std::string displayHostName = hostAddr;

        // Resolve missing address/port/fingerprint from live LAN discovery or SavedHostStore.
        if (targetHostId.has_value()) {
            {
                std::lock_guard<std::mutex> lock(discoveryMutex);
                for (const auto& h : discoveredHosts) {
                    if (h.deviceId == *targetHostId) {
                        if (hostAddr.empty()) {
                            hostAddr = h.address;
                        }
                        if (hostPort == 0U) {
                            hostPort = h.signalingPort;
                        }
                        if (!expectedTlsFp.has_value() && !h.tlsFingerprintSha256.empty()) {
                            expectedTlsFp = h.tlsFingerprintSha256;
                        }
                        displayHostName = h.deviceName;
                        break;
                    }
                }
            }
            if (context.savedHostStore) {
                if (auto rec = context.savedHostStore->find(*targetHostId); rec.has_value()) {
                    if (hostAddr.empty()) {
                        hostAddr = rec->lastAddress;
                    }
                    if (hostPort == 0U) {
                        hostPort = rec->lastPort;
                    }
                    if (!expectedTlsFp.has_value() && !rec->dtlsFingerprintSha256.empty()) {
                        expectedTlsFp = rec->dtlsFingerprintSha256;
                    }
                    if (!rec->deviceName.empty()) {
                        displayHostName = rec->deviceName;
                    }
                }
            }
        } else if (!hostAddr.empty()) {
            std::lock_guard<std::mutex> lock(discoveryMutex);
            for (const auto& h : discoveredHosts) {
                if (h.address == hostAddr && (hostPort == 0U || h.signalingPort == hostPort)) {
                    targetHostId = h.deviceId;
                    hostPort = h.signalingPort;
                    if (!expectedTlsFp.has_value() && !h.tlsFingerprintSha256.empty()) {
                        expectedTlsFp = h.tlsFingerprintSha256;
                    }
                    displayHostName = h.deviceName;
                    break;
                }
            }
        }

        if (hostAddr.empty() || hostPort == 0U) {
            banner = "Cannot connect: Host IP address and signaling port are required.";
            bannerError = true;
            return;
        }

        guest::ConnectTarget target{};
        target.hostAddress = hostAddr;
        target.port = hostPort;
        target.pairingCode = cmd.pairingCode;
        target.targetDeviceId = targetHostId;
        if (auto st = controller.validateConnectTarget(target); !st.has_value()) {
            banner = st.error().message;
            bannerError = true;
            return;
        }
        if (controller.currentMode() != session::AppMode::Guest) {
            if (auto st = controller.switchMode(session::AppMode::Guest); !st.has_value()) {
                banner = st.error().message;
                bannerError = true;
                return;
            }
        }

        auto vp = std::make_unique<GuestStreamViewport>();
        GuestViewportConfig vpCfg{};
        vpCfg.windowTitle = "RemotePlay Stream - " + displayHostName;
        vpCfg.width = 1280U;
        vpCfg.height = 720U;
        // Keep the stream window hidden while awaiting Host approval / LAN handshake so Windows
        // never shows an unpumped black window; reveal and apply targetDisplayMode in tick() once
        // the stream actually connects.
        vpCfg.displayMode = ViewportDisplayMode::Windowed;
        vpCfg.startHidden = true;
        vpCfg.allowTearingVrr = controller.appConfig().quality.allowTearingVrr;
        vpCfg.requireNative1to1 = controller.appConfig().quality.requireNative1to1;
        vpCfg.scalingMode = static_cast<media::VideoScalingMode>(
            std::min<std::uint8_t>(controller.appConfig().guest.scalingMode, 3U));
        vpCfg.framePacingMode = static_cast<media::FramePacingMode>(
            std::min<std::uint8_t>(controller.appConfig().guest.framePacingMode, 1U));
        vpCfg.enableGpuCursorOverlay = controller.appConfig().guest.enableGpuCursorOverlay;
        vpCfg.enableHdr10 = controller.appConfig().video.colorSpace.hdr.enabled;
        vpCfg.prefer10BitOutput = (controller.appConfig().video.colorSpace.bitDepth >= 10U);
        vpCfg.showHudInitially = controller.appConfig().guest.showTelemetryHud;
        vpCfg.autoMouseModeSwitch = controller.appConfig().guest.autoMouseModeSwitch;
        vpCfg.grabSystemShortcuts = controller.appConfig().guest.grabSystemShortcuts;
        vpCfg.hotkeys.releaseMouseChord = controller.appConfig().guest.inputReleaseChord;

        vp->setActionCallback([this](ViewportAction action) {
            if (action == ViewportAction::DisconnectRequested ||
                action == ViewportAction::WindowClosed) {
                disconnectViewportRequested.store(true, std::memory_order_release);
            }
        });

        if (auto vpSt = vp->initialize(vpCfg); !vpSt.has_value()) {
            banner = "Failed to open Guest Stream Viewport: " + vpSt.error().message;
            bannerError = true;
            return;
        }

        banner = "Connecting to " + displayHostName + " (awaiting Host approval if prompted)...";
        bannerError = false;
        connectInFlight.store(true, std::memory_order_release);
        cancelConnectRequested.store(false, std::memory_order_release);

        guest::GuestSessionConfig gsCfg{};
        gsCfg.guestDeviceId = context.localPublicIdentity.deviceId;
        gsCfg.guestDeviceName = controller.appConfig().deviceName;
        gsCfg.qualityPolicy = controller.appConfig().quality;
        gsCfg.udpBeaconPort = controller.appConfig().host.lanDiscoveryPort;
        gsCfg.enableAudioPlayback = controller.appConfig().guest.enableAudioPlayback;
        gsCfg.audioExclusiveMode = controller.appConfig().guest.audioExclusiveMode;
        gsCfg.cancelConnectFlag = &cancelConnectRequested;

        auto vpRaw = vp.release();
        auto localId = context.localDeviceIdentity;
        const ViewportDisplayMode targetDisplayMode = preferredViewportMode;
        connectWorker = std::jthread([this, gsCfg, hostAddr, hostPort, expectedTlsFp, targetHostId,
                                      displayHostName, targetDisplayMode, vpRaw,
                                      localId](std::stop_token) {
            std::unique_ptr<GuestStreamViewport> ownedVp(vpRaw);
            auto sess = std::make_unique<guest::GuestSession>();

            guest::GuestSessionDependencies gsDeps{};
            gsDeps.guestIdentity = localId;
            gsDeps.externalGpuDevice = ownedVp->nativeGpuDevice();
            gsDeps.externalRenderPull = true;
            if (const auto disp = ownedVp->activeDisplay(); disp.width > 0U && disp.height > 0U) {
                gsDeps.displayOverride = disp;
            }

            sess->setConfigCommittedCallback(
                [this](const protocol::NegotiatedConfigCommit& commit) {
                    {
                        std::lock_guard<std::mutex> lock(sessionCbMutex);
                        pendingCodecSummary = formatCommitCodecSummary(commit);
                    }
                    snapshotDirty.store(true, std::memory_order_release);
                });
            sess->setNegotiationRejectedCallback([this](std::string_view reason) {
                {
                    std::lock_guard<std::mutex> lock(sessionCbMutex);
                    pendingRejectBanner = "Negotiation rejected: " + std::string(reason);
                }
                disconnectViewportRequested.store(true, std::memory_order_release);
                snapshotDirty.store(true, std::memory_order_release);
            });
            latestHostCursorVisible.store(true, std::memory_order_release);
            pendingHostCursorVisibilityUpdate.store(false, std::memory_order_release);
            latestGuestPermissionsMask.store(core::PermissionFlags::spectatorOnly().raw(),
                                             std::memory_order_release);
            pendingGuestPermissionUpdate.store(false, std::memory_order_release);
            sess->setCursorVisibilityCallback([this](bool visible) {
                latestHostCursorVisible.store(visible, std::memory_order_release);
                pendingHostCursorVisibilityUpdate.store(true, std::memory_order_release);
            });
            sess->setCursorShapeCallback([this](const core::CursorShapeData& shape) {
                std::lock_guard<std::mutex> lock(sessionCbMutex);
                pendingCursorShape = shape;
            });
            sess->setPermissionUpdatedCallback([this](core::PermissionFlags flags) {
                latestGuestPermissionsMask.store(flags.raw(), std::memory_order_release);
                pendingGuestPermissionUpdate.store(true, std::memory_order_release);
            });
            sess->setQualityAlertCallback([this](const protocol::QualityAlertMessage& alert) {
                {
                    std::lock_guard<std::mutex> lock(sessionCbMutex);
                    pendingRejectBanner = "[Quality Guard] " + alert.message;
                }
                snapshotDirty.store(true, std::memory_order_release);
            });

            auto res = std::make_unique<PendingGuestConnectResult>();
            res->connectedHostName = displayHostName;
            res->hostAddress = hostAddr;
            res->hostPort = hostPort;
            res->targetHostId = targetHostId;
            res->targetDisplayMode = targetDisplayMode;

            auto connSt = sess->connectDirect(gsCfg, hostAddr, hostPort, expectedTlsFp,
                                              std::move(gsDeps), targetHostId);
            if (!connSt.has_value() || cancelConnectRequested.load(std::memory_order_acquire)) {
                sess->stop();
                // NEVER call ownedVp->shutdown() on a worker thread: SDL_DestroyWindow / Win32
                // DestroyWindow MUST run strictly on the main UI thread in
                // tick()/stopGuestStream().
                res->viewport = std::move(ownedVp);
                res->success = false;
                res->bannerMessage = !connSt.has_value()
                                         ? ("Connection failed: " + connSt.error().message)
                                         : "Connection cancelled.";
            } else {
                res->success = true;
                res->bannerMessage = "Connected to " + displayHostName + " (" + hostAddr + ":" +
                                     std::to_string(hostPort) + ")";
                res->session = std::move(sess);
                res->viewport = std::move(ownedVp);
            }

            {
                std::lock_guard<std::mutex> lock(connectMutex);
                completedConnect = std::move(res);
            }
            connectInFlight.store(false, std::memory_order_release);
            snapshotDirty.store(true, std::memory_order_release);
        });
    }

    [[nodiscard]] UiStateSnapshot buildSnapshot() {
        UiStateSnapshot snap{};
        snap.sequence = seq++;
        snap.mode = controller.currentMode();
        snap.config = controller.appConfig();
        snap.deviceName = snap.config.deviceName;
        snap.profileName = options.profile;
        snap.minimizeToTrayOnClose = minimizeToTray;
        snap.preferredViewportMode = preferredViewportMode;
        snap.statusBanner = banner;
        snap.statusBannerIsError = bannerError;

        if (!context.localPublicIdentity.visualFingerprint.empty()) {
            snap.visualFingerprint = context.localPublicIdentity.visualFingerprint;
            snap.dtlsFingerprintSha256 = context.localPublicIdentity.dtlsFingerprintSha256;
        }

        if (snap.mode == session::AppMode::Host) {
            snap.hostOnline = controller.isHostOnline();
            snap.hostAllowUnattendedTrusted = snap.config.host.allowUnattendedTrusted;
            const auto hostSnap = controller.hostRuntimeSnapshot();
            snap.sessionState = hostSnap.sessionState;
            snap.hostSignalingPort = hostSnap.signalingPort;
            snap.activeGuestName = hostSnap.activeGuestName;
            snap.hostActiveGuestVisualFingerprint = hostSnap.activeGuestVisualFingerprint;
            snap.hostActiveGuestTrusted = hostSnap.activeGuestTrusted;
            snap.hostActiveGuestSlot = hostSnap.activeGuestSlot;
            if (hostSnap.activeGuestDeviceId.has_value()) {
                snap.activeGuestDeviceId = *hostSnap.activeGuestDeviceId;
            }
            snap.hostActivePermissionsMask = hostSnap.activePermissionsMask;
            snap.hostSessionStartedAtUs = hostSnap.sessionStartedAtUs;
            snap.hostTransportRoute = hostSnap.transportRoute;
            snap.hostRttMs = hostSnap.rttMs;
            snap.bitrateKbps = hostBitrateKbps;
            snap.hostFramesEncoded = hostSnap.framesEncoded;
            snap.hostAudioFramesSent = hostSnap.audioFramesSent;
            snap.hostInputPacketsDropped = hostSnap.inputPacketsDroppedByPermission;
            snap.activeCodecSummary = hostSnap.activeCodecSummary;
            snap.fidelityExplanation = hostSnap.lastExplanation;
            snap.droppedFrames = hostSnap.droppedFrames;
            snap.fps = liveFps;
            snap.killSwitchArmed = hostSnap.running;
            snap.emergencyInputKilled = hostSnap.emergencyInputKilled;
            snap.hostMonitors = cachedMonitors;
            snap.hostWindows = cachedWindows;
            snap.hostActiveMonitorIndex = hostSnap.activeMonitorIndex;
            snap.hostActiveWindowHandle = activeCaptureWindow;
            snap.hostActiveCaptureBackend = hostSnap.activeCaptureBackend;
            snap.hostLastCaptureSwitchMs = hostSnap.lastCaptureSwitchMs;
            if (approvalSync) {
                std::lock_guard<std::mutex> lock(approvalSync->mutex);
                snap.pendingApproval = approvalSync->pending;
            }
        } else if (snap.mode == session::AppMode::Guest) {
            if (guestSession) {
                const auto gsStats = guestSession->stats();
                snap.sessionState = gsStats.state;
                snap.connectedHostName = connectedHostName;
                snap.guestGrantedPermissionsMask = guestSession->grantedPermissions().raw();
                snap.activeCodecSummary = activeGuestCodecSummary;
                snap.fidelityExplanation = gsStats.lastExplanation;
                snap.droppedFrames = gsStats.renderMailboxDrops;
                snap.rttMs = static_cast<double>(gsStats.rttMs);
                snap.bitrateKbps = guestBitrateKbps;
                snap.fps = liveFps;
            } else {
                snap.sessionState = protocol::SessionState::DiscoveringOrSignaling;
            }
        } else {
            snap.sessionState = protocol::SessionState::Idle;
        }

        if (context.pairingCodeManager) {
            if (auto active = context.pairingCodeManager->activeCodeInfo(); active.has_value()) {
                snap.activePairingCode = active->code;
                snap.pairingCreatedAtUs = active->createdAtUs;
                snap.pairingExpiresAtUs = active->expiresAtUs;
                snap.pairingRemainingAttempts = active->remainingAttempts;
            }
        }

        if (context.trustedDeviceStore) {
            for (const auto& rec : context.trustedDeviceStore->listAll()) {
                snap.trustedDevices.push_back(UiTrustedDeviceEntry{
                    .deviceId = rec.deviceId,
                    .deviceName = rec.deviceName,
                    .visualFingerprint = rec.visualFingerprint,
                    .pairedAtUnixSec = rec.pairedAtUnixSec,
                    .lastConnectedUnixSec = rec.lastConnectedUnixSec,
                });
            }
        }

        {
            std::lock_guard<std::mutex> lock(discoveryMutex);
            for (const auto& h : discoveredHosts) {
                snap.discoveredHosts.push_back(UiDiscoveredHostEntry{
                    .deviceId = h.deviceId,
                    .deviceName = h.deviceName,
                    .address = h.address,
                    .signalingPort = h.signalingPort,
                    .capabilityFlags = h.capabilityFlags,
                    .tlsFingerprintSha256 = h.tlsFingerprintSha256,
                    .viaMdns = h.viaMdns,
                });
            }
        }

        if (context.savedHostStore) {
            for (const auto& rec : context.savedHostStore->listAll()) {
                snap.savedHosts.push_back(UiSavedHostEntry{
                    .deviceId = rec.deviceId,
                    .deviceName = rec.deviceName,
                    .lastAddress = rec.lastAddress,
                    .lastPort = rec.lastPort,
                    .visualFingerprint = rec.visualFingerprint,
                    .tlsFingerprintSha256 = rec.dtlsFingerprintSha256,
                });
            }
        }

        return snap;
    }

    void publish() {
        (void)bridge->publishSnapshot(buildSnapshot());
        snapshotDirty.store(false, std::memory_order_release);
        lastPeriodicPublishUs = core::nowUs();
    }

    void handleCommand(const UiCommand& cmd) {
        banner.clear();
        bannerError = false;

        switch (cmd.kind) {
        case UiCommandKind::SwitchToHost: {
            stopGuestStream(false, {});
            if (approvalSync) {
                std::lock_guard<std::mutex> lock(approvalSync->mutex);
                approvalSync->cancelled = false;
            }
            if (auto st = controller.switchMode(session::AppMode::Host); !st.has_value()) {
                banner = st.error().message;
                bannerError = true;
            } else {
                const auto hostSnap = controller.hostRuntimeSnapshot();
                if (!hostSnap.activePairingCode.empty()) {
                    controller.registerLocalAdvertisedPairingCode(hostSnap.activePairingCode);
                }
                banner.clear();
                bannerError = false;
            }
            break;
        }
        case UiCommandKind::SetHostOnline: {
            if (!cmd.flag) {
                cancelPendingApprovals();
                if (context.pairingCodeManager) {
                    context.pairingCodeManager->invalidateActiveCode();
                }
                (void)controller.setHostOnline(false);
                hostBitrateKbps = 0U;
                liveFps = 0.0;
                banner = "Host is now OFFLINE (0 active sockets or GPU handles).";
                bannerError = false;
            } else {
                if (approvalSync) {
                    std::lock_guard<std::mutex> lock(approvalSync->mutex);
                    approvalSync->cancelled = false;
                }
                if (auto st = controller.setHostOnline(true); !st.has_value()) {
                    banner = st.error().message;
                    bannerError = true;
                } else {
                    const auto hostSnap = controller.hostRuntimeSnapshot();
                    if (!hostSnap.activePairingCode.empty()) {
                        controller.registerLocalAdvertisedPairingCode(hostSnap.activePairingCode);
                    }
                    banner = "Host is now ONLINE and ready for Guests.";
                    bannerError = false;
                }
            }
            break;
        }
        case UiCommandKind::SetAllowUnattendedTrusted: {
            controller.setAllowUnattendedTrusted(cmd.flag);
            if (!context.configPath.empty()) {
                (void)core::saveConfigAtomic(context.configPath, controller.appConfig());
            }
            banner = cmd.flag ? "Unattended trusted Guest auto-approval enabled."
                              : "Incoming connection approval prompt enabled.";
            bannerError = false;
            break;
        }
        case UiCommandKind::SwitchToGuest: {
            cancelPendingApprovals();
            if (auto st = controller.switchMode(session::AppMode::Guest); !st.has_value()) {
                banner = st.error().message;
                bannerError = true;
            }
            break;
        }
        case UiCommandKind::SwitchToIdle: {
            cancelPendingApprovals();
            stopGuestStream(false, {});
            (void)controller.switchMode(session::AppMode::Idle);
            break;
        }
        case UiCommandKind::DisconnectActiveGuest: {
            controller.disconnectActiveHostGuest("Terminated by Host from Control Center");
            hostBitrateKbps = 0U;
            liveFps = 0.0;
            banner = "Active Guest disconnected; Host remains Online.";
            bannerError = false;
            break;
        }
        case UiCommandKind::ResolveConnectionApproval: {
            if (approvalSync) {
                {
                    std::lock_guard<std::mutex> lock(approvalSync->mutex);
                    approvalSync->resolvedId = cmd.requestId;
                    approvalSync->resolved = true;
                    approvalSync->decision.approved = cmd.flag;
                    approvalSync->decision.allowUnattendedFuture = cmd.secondaryFlag;
                    approvalSync->decision.initialPermissions =
                        core::PermissionFlags(cmd.permissionMask);
                    approvalSync->decision.rejectReason = "Connection declined by Host";
                    approvalSync->pending.reset();
                }
                approvalSync->cv.notify_all();
                if (cmd.flag && cmd.secondaryFlag) {
                    controller.setAllowUnattendedTrusted(true);
                    if (!context.configPath.empty()) {
                        (void)core::saveConfigAtomic(context.configPath, controller.appConfig());
                    }
                }
                banner = cmd.flag ? "Approved incoming Guest connection."
                                  : "Rejected incoming Guest connection.";
                bannerError = !cmd.flag;
            }
            break;
        }
        case UiCommandKind::DisconnectSession: {
            if (guestSession || viewport || connectInFlight.load(std::memory_order_acquire)) {
                stopGuestStream(true, "Disconnected from Host.");
            } else {
                (void)controller.switchMode(session::AppMode::Idle);
            }
            break;
        }
        case UiCommandKind::TriggerEmergencyKillSwitch: {
            controller.triggerEmergencyInputKill();
            banner = "Emergency Kill Switch engaged: all remote inputs halted & released.";
            bannerError = true;
            break;
        }
        case UiCommandKind::ResumeRemoteInput: {
            controller.resumeRemoteInput();
            banner = "Remote input resumed per Host permission policy.";
            bannerError = false;
            break;
        }
        case UiCommandKind::TerminateAllSessions: {
            cancelPendingApprovals();
            stopGuestStream(false, {});
            if (context.pairingCodeManager) {
                context.pairingCodeManager->invalidateActiveCode();
            }
            controller.terminateAllSessions();
            banner = "All sessions terminated: peers closed, capture/encode stopped, virtual "
                     "gamepads unplugged.";
            bannerError = false;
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
        case UiCommandKind::SetGuestPermissions: {
            const core::PermissionFlags updated(cmd.permissionMask);
            controller.setActiveHostPermissions(updated);
            if (!cmd.targetDeviceId.isZero()) {
                controller.setGuestPermissions(cmd.targetDeviceId, updated);
            }
            banner = "Updated permissions: " + formatPermissionsSummary(updated);
            break;
        }
        case UiCommandKind::RefreshLanHosts: {
            if (controller.currentMode() == session::AppMode::Guest) {
                if (lanBrowserActive) {
                    lanBrowser.sendImmediateProbe();
                } else {
                    startLanBrowser();
                }
                banner = "Refreshed LAN discovery scan.";
            }
            break;
        }
        case UiCommandKind::ForgetSavedHost: {
            if (context.savedHostStore) {
                (void)context.savedHostStore->remove(cmd.targetDeviceId);
                banner = "Removed Host from Saved Trusted Hosts.";
            }
            break;
        }
        case UiCommandKind::SetViewportDisplayMode: {
            preferredViewportMode = cmd.viewportMode;
            if (viewport && viewport->isInitialized()) {
                (void)viewport->setDisplayMode(preferredViewportMode);
            }
            break;
        }
        case UiCommandKind::PairWithHost: {
            startAsyncPairing(cmd);
            break;
        }
        case UiCommandKind::ConnectToHost: {
            startGuestStream(cmd);
            break;
        }
        case UiCommandKind::SaveSettings: {
            minimizeToTray = cmd.minimizeToTrayOnClose;
            controller.updateHostKillSwitchChord(cmd.updatedConfig.host.killSwitchChord);
            controller.updateAppConfig(cmd.updatedConfig);
            if (controller.currentMode() == session::AppMode::Host) {
                shell.setExcludeFromCapture(cmd.updatedConfig.host.excludeSelfFromCapture);
            }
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
        case UiCommandKind::RefreshCaptureTargets: {
            refreshCaptureTargets();
            banner = "Refreshed monitors and capturable application windows.";
            break;
        }
        case UiCommandKind::SelectCaptureTarget: {
            host::CaptureTargetSelection sel{};
            sel.backend = cmd.captureBackend;
            sel.monitorIndex = cmd.monitorIndex;
            sel.targetWindow = cmd.targetWindow;
            activeCaptureWindow = cmd.targetWindow;
            if (auto st = controller.switchHostCaptureTarget(sel); !st.has_value()) {
                banner = "Capture target switch failed: " + st.error().message;
                bannerError = true;
            } else {
                banner = cmd.targetWindow.valid()
                             ? "Switched Host capture to selected application window (WGC)."
                             : ("Switched Host capture to Monitor " +
                                std::to_string(cmd.monitorIndex) + ".");
            }
            break;
        }
        default:
            break;
        }
        publish();
    }

    void tick() {
        // 1. Drain completed async pairing outcome & thread-safe GuestSession callbacks
        {
            std::optional<std::pair<bool, std::string>> done;
            {
                std::lock_guard<std::mutex> lock(pairResultMutex);
                if (pendingPairResult.has_value()) {
                    done = std::move(pendingPairResult);
                    pendingPairResult.reset();
                }
            }
            if (done.has_value()) {
                bannerError = !done->first;
                banner = std::move(done->second);
                snapshotDirty.store(true, std::memory_order_release);
            }

            std::optional<std::string> nextCodec;
            std::optional<std::string> nextReject;
            {
                std::lock_guard<std::mutex> lock(sessionCbMutex);
                if (pendingCodecSummary.has_value()) {
                    nextCodec = std::move(pendingCodecSummary);
                    pendingCodecSummary.reset();
                }
                if (pendingRejectBanner.has_value()) {
                    nextReject = std::move(pendingRejectBanner);
                    pendingRejectBanner.reset();
                }
            }
            if (nextCodec.has_value()) {
                activeGuestCodecSummary = std::move(*nextCodec);
                snapshotDirty.store(true, std::memory_order_release);
            }
            if (nextReject.has_value()) {
                RP_LOG_ERROR(core::LogCategory::Session, "{}", *nextReject);
                banner = std::move(*nextReject);
                bannerError = true;
                snapshotDirty.store(true, std::memory_order_release);
            }

            std::optional<std::pair<std::string, bool>> killAlert;
            {
                std::lock_guard<std::mutex> lock(killAlertMutex);
                if (pendingKillAlert.has_value()) {
                    killAlert = std::move(pendingKillAlert);
                    pendingKillAlert.reset();
                }
            }
            if (killAlert.has_value()) {
                const auto& [chord, killed] = *killAlert;
                if (killed) {
                    banner = "EMERGENCY KILL SWITCH (" + chord +
                             "): Remote keyboard, mouse & gamepad halted!";
                    bannerError = true;
                    shell.showTrayNotification("RemotePlay Emergency Kill Switch", banner, true);
#ifdef _WIN32
                    (void)MessageBeep(MB_ICONWARNING);
#endif
                } else {
                    banner = "Remote input resumed per Host permission policy.";
                    bannerError = false;
                    shell.showTrayNotification("RemotePlay Input Resumed", banner, false);
                }
                snapshotDirty.store(true, std::memory_order_release);
            }

            if (approvalSync) {
                std::string tTitle;
                std::string tBody;
                {
                    std::lock_guard<std::mutex> lock(approvalSync->mutex);
                    if (approvalSync->hasPendingToast) {
                        tTitle = std::move(approvalSync->pendingToastTitle);
                        tBody = std::move(approvalSync->pendingToastBody);
                        approvalSync->hasPendingToast = false;
                    }
                }
                if (!tTitle.empty()) {
                    shell.showTrayNotification(tTitle, tBody, false);
#ifdef _WIN32
                    (void)MessageBeep(MB_ICONASTERISK);
#endif
                }
            }

            std::unique_ptr<PendingGuestConnectResult> doneConn;
            {
                std::lock_guard<std::mutex> lock(connectMutex);
                if (completedConnect) {
                    doneConn = std::move(completedConnect);
                }
            }
            if (doneConn) {
                if (!doneConn->success) {
                    if (doneConn->viewport) {
                        doneConn->viewport->shutdown();
                        doneConn->viewport.reset();
                    }
                    RP_LOG_ERROR(core::LogCategory::Session, "{}", doneConn->bannerMessage);
                    banner = std::move(doneConn->bannerMessage);
                    bannerError = true;
                } else {
                    if (doneConn->targetHostId.has_value() && context.savedHostStore) {
                        context.savedHostStore->updateLastEndpoint(
                            *doneConn->targetHostId, doneConn->hostAddress, doneConn->hostPort);
                    }
                    connectedHostName = std::move(doneConn->connectedHostName);
                    guestPresentedCount = 0U;
                    lastGuestPresentedFrames = 0U;
                    viewport = std::move(doneConn->viewport);
                    guestSession = std::move(doneConn->session);
                    viewport->setInputSink(
                        [this](protocol::DataChannelKind ch, std::span<const std::byte> raw) {
                            if (guestSession) {
                                (void)guestSession->sendRawInputBytes(ch, raw);
                            }
                        });
                    shell.setExternalEventCallback([this](const void* sdlEv) {
                        if (viewport && viewport->isInitialized()) {
                            (void)viewport->handleSdlEvent(sdlEv);
                        }
                    });
                    viewport->show();
                    if (doneConn->targetDisplayMode != ViewportDisplayMode::Windowed) {
                        (void)viewport->setDisplayMode(doneConn->targetDisplayMode);
                    }
                    shell.setActiveStreamingMode(true);
                    banner = std::move(doneConn->bannerMessage);
                    bannerError = false;
                }
                snapshotDirty.store(true, std::memory_order_release);
            }
        }

        // 2. Drive active GuestStreamViewport presentation & 1 ms input flush on the main UI thread
        if (guestSession && viewport) {
            if (pendingHostCursorVisibilityUpdate.exchange(false, std::memory_order_acq_rel)) {
                viewport->setHostCursorVisible(
                    latestHostCursorVisible.load(std::memory_order_acquire));
            }
            {
                std::optional<core::CursorShapeData> nextShape;
                {
                    std::lock_guard<std::mutex> lock(sessionCbMutex);
                    if (pendingCursorShape.has_value()) {
                        nextShape = std::move(pendingCursorShape);
                        pendingCursorShape.reset();
                    }
                }
                if (nextShape.has_value()) {
                    viewport->setRemoteCursorShape(*nextShape);
                }
            }
            if (pendingGuestPermissionUpdate.exchange(false, std::memory_order_acq_rel)) {
                const core::PermissionFlags gFlags(
                    latestGuestPermissionsMask.load(std::memory_order_acquire));
                (void)viewport->setViewScreenGranted(gFlags.has(core::Permission::ViewScreen));
                viewport->setInputPermissions(gFlags.has(core::Permission::Keyboard),
                                              gFlags.has(core::Permission::Mouse));
                snapshotDirty.store(true, std::memory_order_release);
            }
            viewport->tickInputCapture();

            const auto gsState = guestSession->state();
            if (disconnectViewportRequested.load(std::memory_order_acquire) ||
                gsState == protocol::SessionState::Terminated ||
                gsState == protocol::SessionState::Reconnecting) {
                if (bannerError && !banner.empty()) {
                    // Preserve detailed rejection/error banner surfaced by callback
                    stopGuestStream(false, {});
                } else {
                    const bool lost = (gsState == protocol::SessionState::Reconnecting ||
                                       gsState == protocol::SessionState::Terminated);
                    stopGuestStream(true, lost ? "Session ended by Host or connection lost."
                                               : "Disconnected from Host.");
                }
            } else {
                core::GpuVideoFrame decodedFrame{};
                bool presented = false;
                if (guestSession->tryAcquireLatestDecodedFrame(decodedFrame)) {
                    if (viewport->presentFrame(decodedFrame).has_value()) {
                        ++guestPresentedCount;
                        presented = true;
                    }
                }
                if (!presented) {
                    // Brief bounded wait (1 ms) on decode wakeup so CPU stays cool while
                    // keeping frame presentation latency < 1 ms.
                    if (guestSession->waitForDecodedFrame(1U) &&
                        guestSession->tryAcquireLatestDecodedFrame(decodedFrame)) {
                        if (viewport->presentFrame(decodedFrame).has_value()) {
                            ++guestPresentedCount;
                        }
                    }
                }
            }
        }

        // 3. Periodic telemetry & HUD update (~250 ms)
        const std::int64_t nowUs = core::nowUs();
        const std::int64_t elapsedUs = nowUs - lastStatsSampleUs;
        if (elapsedUs >= 250'000LL) {
            const double sec = static_cast<double>(elapsedUs) / 1'000'000.0;
            if (controller.currentMode() == session::AppMode::Host) {
                const auto hostSnap = controller.hostRuntimeSnapshot();
                const std::uint64_t delta = (hostSnap.framesEncoded >= lastHostEncodedFrames)
                                                ? (hostSnap.framesEncoded - lastHostEncodedFrames)
                                                : 0U;
                lastHostEncodedFrames = hostSnap.framesEncoded;
                liveFps = static_cast<double>(delta) / sec;
                const std::uint64_t bytesDelta =
                    (hostSnap.encodedBytesTotal >= lastHostEncodedBytes)
                        ? (hostSnap.encodedBytesTotal - lastHostEncodedBytes)
                        : 0U;
                lastHostEncodedBytes = hostSnap.encodedBytesTotal;
                hostBitrateKbps = static_cast<std::uint32_t>(
                    (static_cast<double>(bytesDelta) * 8.0) / (sec * 1000.0));
                snapshotDirty.store(true, std::memory_order_release);
            } else if (guestSession && viewport) {
                const auto gsStats = guestSession->stats();
                const std::uint64_t delta = (guestPresentedCount >= lastGuestPresentedFrames)
                                                ? (guestPresentedCount - lastGuestPresentedFrames)
                                                : 0U;
                lastGuestPresentedFrames = guestPresentedCount;
                liveFps = static_cast<double>(delta) / sec;
                const std::uint64_t rxDelta =
                    (gsStats.bytesReceivedTotal >= lastGuestReceivedBytes)
                        ? (gsStats.bytesReceivedTotal - lastGuestReceivedBytes)
                        : 0U;
                lastGuestReceivedBytes = gsStats.bytesReceivedTotal;
                guestBitrateKbps = static_cast<std::uint32_t>((static_cast<double>(rxDelta) * 8.0) /
                                                              (sec * 1000.0));

                const core::PermissionFlags gFlags(
                    latestGuestPermissionsMask.load(std::memory_order_acquire));
                GuestViewportHudInfo hud{};
                hud.hostName = connectedHostName;
                hud.codecSummary = activeGuestCodecSummary;
                hud.permissionsSummary = formatPermissionsSummary(gFlags);
                hud.fps = liveFps;
                hud.connected = true;
                hud.viewScreenGranted = gFlags.has(core::Permission::ViewScreen);
                viewport->setHudInfo(hud);
                snapshotDirty.store(true, std::memory_order_release);
            } else {
                liveFps = 0.0;
            }
            lastStatsSampleUs = nowUs;
        }

        if (snapshotDirty.load(std::memory_order_acquire) ||
            (nowUs - lastPeriodicPublishUs) >= 500'000LL) {
            publish();
        }
    }
};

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

    LiveUiCoordinator coordinator(controller, options, context, shell, bridge);
    controller.setEmergencyKillAlertCallback([&coordinator](std::string_view chord, bool killed) {
        std::lock_guard<std::mutex> lock(coordinator.killAlertMutex);
        coordinator.pendingKillAlert = std::make_pair(std::string(chord), killed);
        coordinator.snapshotDirty.store(true, std::memory_order_release);
    });
    controller.setIncomingApprovalCallback(
        [&coordinator, sync = coordinator.approvalSync](
            const host::IncomingConnectionRequest& req) -> host::IncomingApprovalDecision {
            host::IncomingApprovalDecision rej{};
            rej.approved = false;
            rej.rejectReason = "Host approval timed out";
            if (!sync) {
                return rej;
            }
            UiPendingApprovalEntry uiEntry{};
            uiEntry.requestId = req.requestId;
            uiEntry.guestDeviceId = req.guestDeviceId;
            uiEntry.guestName = req.guestName;
            uiEntry.visualFingerprint = req.visualFingerprint;
            uiEntry.isTrustedDevice = req.isTrustedDevice;
            uiEntry.requestedAtUs = req.requestedAtUs;
            uiEntry.expiresAtUs = req.expiresAtUs;
            {
                std::lock_guard<std::mutex> lock(sync->mutex);
                if (sync->cancelled ||
                    (req.stopFlag != nullptr && req.stopFlag->load(std::memory_order_acquire))) {
                    rej.rejectReason = "Host is offline";
                    return rej;
                }
                if (sync->pending.has_value()) {
                    rej.rejectReason = "Another incoming connection approval is already pending";
                    return rej;
                }
                sync->pending = std::move(uiEntry);
                sync->resolved = false;
                sync->resolvedId = 0U;
                sync->hasPendingToast = true;
                sync->pendingToastTitle = "Incoming RemotePlay Request";
                sync->pendingToastBody = req.guestName + " requests to connect to this Host.";
            }
            coordinator.snapshotDirty.store(true, std::memory_order_release);

            const auto timeoutMs =
                (req.expiresAtUs > req.requestedAtUs)
                    ? static_cast<std::int64_t>((req.expiresAtUs - req.requestedAtUs) / 1000LL)
                    : 30000LL;
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);

            std::unique_lock<std::mutex> lock(sync->mutex);
            bool completed = false;
            while (!completed) {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline) {
                    break;
                }
                if (req.stopFlag != nullptr && req.stopFlag->load(std::memory_order_acquire)) {
                    break;
                }
                const auto step = std::min(deadline, now + std::chrono::milliseconds(100));
                completed = sync->cv.wait_until(lock, step, [&]() {
                    return sync->cancelled ||
                           (sync->resolved && sync->resolvedId == req.requestId) ||
                           (req.stopFlag != nullptr &&
                            req.stopFlag->load(std::memory_order_acquire));
                });
            }
            if (sync->pending.has_value() && sync->pending->requestId == req.requestId) {
                sync->pending.reset();
            }
            coordinator.snapshotDirty.store(true, std::memory_order_release);
            const bool hostStopped =
                (req.stopFlag != nullptr && req.stopFlag->load(std::memory_order_acquire));
            if (!completed || sync->cancelled || hostStopped) {
                rej.rejectReason = (sync->cancelled || hostStopped) ? "Host went offline"
                                                                    : "Approval prompt timed out";
                return rej;
            }
            return sync->decision;
        });
    controller.setModeChangedCallback([&coordinator](session::AppMode, session::AppMode newMode) {
        coordinator.syncDiscoveryForMode(newMode);
        coordinator.snapshotDirty.store(true, std::memory_order_release);
    });
    coordinator.syncDiscoveryForMode(controller.currentMode());
    if (controller.currentMode() == session::AppMode::Host) {
        const auto hostSnap = controller.hostRuntimeSnapshot();
        if (!hostSnap.activePairingCode.empty()) {
            controller.registerLocalAdvertisedPairingCode(hostSnap.activePairingCode);
        }
    }
    coordinator.publish();

    shell.runLoop([&coordinator](const UiCommand& cmd) { coordinator.handleCommand(cmd); },
                  [&coordinator]() { coordinator.tick(); });

    coordinator.cancelPendingApprovals();
    coordinator.stopGuestStream(false, {});
    coordinator.stopLanBrowser();
    shell.shutdown();
    return 0;
}

std::string_view imguiVersionString() noexcept {
    return ImGui::GetVersion();
}

} // namespace remoteplay::ui
