#include "remoteplay/host/HostSession.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/StoppableWorker.hpp"
#include "remoteplay/core/TripleBufferMailbox.hpp"
#include "remoteplay/core/WaitableSignal.hpp"
#include "remoteplay/input/GuardedInputInjector.hpp"
#include "remoteplay/input/InputInjectorFactory.hpp"
#include "remoteplay/input/InputStateSync.hpp"
#include "remoteplay/media/AudioCaptureFactory.hpp"
#include "remoteplay/media/AudioCodecFactory.hpp"
#include "remoteplay/media/CaptureMetadataUtils.hpp"
#include "remoteplay/media/CaptureTargets.hpp"
#include "remoteplay/media/EncoderCapabilityRegistry.hpp"
#include "remoteplay/media/EncoderRateController.hpp"
#include "remoteplay/media/VideoCaptureFactory.hpp"
#include "remoteplay/media/VideoEncoderFactory.hpp"
#include "remoteplay/network/DataChannelMultiplexer.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/LanDiscovery.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/network/RtpMediaTransport.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/security/PairingHandshake.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace remoteplay::host {

namespace {

constexpr std::uint32_t kDefaultVideoSsrc = 0x52505601U;
constexpr std::uint32_t kDefaultAudioSsrc = 0x52504101U;

[[nodiscard]] core::SessionId generateDefaultSessionId() noexcept {
    std::array<std::uint8_t, core::SessionId::kSize> bytes{};
    const auto now = static_cast<std::uint64_t>(core::nowNs());
    for (std::size_t i = 0; i < 8U; ++i) {
        bytes[i] = static_cast<std::uint8_t>((now >> (i * 8U)) & 0xFFU);
        bytes[i + 8U] =
            static_cast<std::uint8_t>(((now ^ 0xA55A5AA5F00DBABEU) >> (i * 8U)) & 0xFFU);
    }
    return core::SessionId(bytes);
}

[[nodiscard]] std::uint32_t buildLanCapabilityMask(const media::EncoderCapabilities& caps,
                                                   const media::DisplayOutputInfo& disp) noexcept {
    std::uint32_t mask = 0U;
    if (caps.supports444) {
        mask |= protocol::kLanCapYuv444;
    }
    if (caps.supports10Bit) {
        mask |= protocol::kLanCap10Bit;
    }
    if (disp.colorSpace.hdr.enabled) {
        mask |= protocol::kLanCapHdr10;
    }
    if (caps.supportsBitExactLossless) {
        mask |= protocol::kLanCapLossless;
    }
    return mask;
}

} // namespace

struct HostSession::Impl {
    enum class EventKind : std::uint8_t {
        TransportReady = 1,
        ControlPayload = 2,
        UserReconfigure = 3,
        DeadPeer = 4,
        GuestRevoked = 5,
        CaptureDisplayChanged = 6,
        CaptureTargetSwitched = 7,
    };

    struct ControlEvent {
        EventKind kind{EventKind::TransportReady};
        std::vector<std::byte> bytes{};
        core::QualityPolicy newPolicy{};
        std::optional<media::DisplayOutputInfo> newDisplay{};
        CaptureTargetSelection captureTarget{};
        std::int64_t switchRequestedAtUs{0};
        bool deviceRemoved{false};
        network::DeadPeerReason deadReason{network::DeadPeerReason::None};
        core::DeviceId revokedDeviceId{};
    };

    protocol::SessionStateMachine stateMachine{};
    HostSessionConfig config{};
    HostSessionDependencies deps{};

    media::DisplayOutputInfo activeDisplay{};
    media::EncoderCapabilities encoderCaps{};
    std::optional<protocol::GuestCapabilitiesResponse> lastGuestCaps{};
    std::optional<media::NegotiatedPipelineConfig> negotiated{};
    std::string lastExplanation{};
    std::uint32_t reconfigureEpoch{0U};
    std::uint32_t pendingAckEpoch{0U};
    std::optional<core::DeviceId> activeGuestDeviceId{};
    std::string activeGuestName{};
    std::string activeGuestVisualFingerprint{};
    bool activeGuestTrusted{false};
    std::int64_t sessionStartedAtUs{0};
    std::atomic<bool> allowUnattendedTrusted{false};
    std::atomic<std::uint64_t> nextApprovalReqId{1U};
    std::atomic<bool> offerNegotiationActive{false};
    std::uint64_t revocationListenerId{0U};
    std::uint64_t permissionListenerId{0U};

    // Callbacks (guarded by cbMutex)
    mutable std::mutex cbMutex{};
    NegotiatedCallback onNegotiatedCb{};
    NegotiationRejectedCallback onRejectedCb{};
    QualityAlertCallback onQualityAlertCb{};

    // Dynamic Rate Controller & Zero-Degradation Quality Guard
    mutable std::mutex rateCtrlMutex{};
    media::EncoderRateController rateController{};
    std::optional<protocol::QualityAlertMessage> lastQualityAlert{};
    std::atomic<bool> startIntraRefreshRequested{false};
    std::atomic<std::uint32_t> pendingIntraRefreshFrames{6U};
    std::atomic<std::uint32_t> activeTargetFps{60U};
    std::int64_t lastRateEvalUs{0};
    std::int64_t lastEncodedFrameEmitUs{0};
    std::uint64_t bytesAtLastRateEval{0U};

    // Snapshot guard for cross-thread getters
    mutable std::mutex stateMutex{};
    mutable std::mutex sessionResetMutex{};
    mutable std::mutex peerMutex{};

    // Networking stack
    network::LanDirectSignalingServer signalingServer{};
    network::LanHostAdvertiser advertiser{};
    std::shared_ptr<network::PeerConnection> peerConnection{};
    mutable std::mutex videoTrackMutex{};
    std::shared_ptr<network::MediaTrack> videoTrack{};
    network::DataChannelMultiplexer dataMux{};
    network::MediaTransportSender mediaSender{};
    bool mediaSenderInitialized{false};
    bool captureInitialized{false};
    bool videoCaptureCustom{false};
    bool cscInitialized{false};
    bool encoderInitialized{false};
    bool audioInitialized{false};
    bool audioEncoderInitialized{false};
    bool audioEncoderCustom{false};
    bool audioRunning{false};
    std::optional<std::uint32_t> preferredEncoderAdapterIdx{};
    media::VideoCaptureBackend activeCaptureBackend{
        media::VideoCaptureBackend::DxgiDesktopDuplication};
    std::atomic<std::int64_t> pendingSwitchStartUs{0};
    std::atomic<std::uint64_t> captureTargetSwitchCount{0U};
    std::atomic<std::int64_t> lastCaptureSwitchUs{0};

    // Pipeline workers & zero-copy Latest-Frame-Wins handoff
    core::TripleBufferMailbox<core::GpuVideoFrame> captureMailbox{};
    core::WaitableSignal captureSignal{};
    core::StoppableWorker captureWorker{};
    std::atomic<std::uint64_t> videoFramesSuppressedByPermission{0U};
    std::atomic<std::uint64_t> audioFramesMutedByPermission{0U};
    std::atomic<std::uint64_t> inputPacketsDroppedByPermission{0U};

    // Input reconciliation & cursor visibility / shape telemetry
    std::mutex inputMutex{};
    input::HostInputStateReconciler inputReconciler{};
    bool hasSentCursorVisibility{false};
    bool lastCursorVisible{true};
    std::uint32_t cursorVisibilitySeq{0U};
    std::uint64_t lastSentCursorShapeHash{0U};
    std::uint32_t cursorShapeSeq{0U};
    std::array<std::byte, protocol::kMaxCursorShapePayloadBytes> cursorRleScratch_{};
    std::atomic<bool> captureDisplayReconfigurePending{false};
    std::atomic<std::uint64_t> captureRecoveries{0U};
    std::atomic<std::int64_t> lastCaptureRecoveryUs{0};

    void handleIncomingInputBytes(std::span<const std::byte> bytes) {
        if (!streamingActive.load(std::memory_order_acquire)) {
            return;
        }
        if (security::g_remoteInputKilled.load(std::memory_order_acquire)) {
            inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
            return;
        }
        protocol::InputWirePacket packet{};
        if (!protocol::parseInputPacket(bytes, packet)) {
            return;
        }

        const auto* pm = deps.permissionManager.get();
        const bool kbdAllowed = (pm == nullptr) || pm->has(core::Permission::Keyboard);
        const bool mouseAllowed = (pm == nullptr) || pm->has(core::Permission::Mouse);
        const bool padAllowed = (pm == nullptr) || pm->has(core::Permission::Gamepad);

        if (const auto* k = std::get_if<protocol::KeyEventMessage>(&packet)) {
            if (!kbdAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
            if (!deps.inputInjector) {
                return;
            }
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.applyKeyEvent(*k, *deps.inputInjector);
        } else if (const auto* rel = std::get_if<protocol::MouseMoveRelMessage>(&packet)) {
            if (!mouseAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
            if (!deps.inputInjector) {
                return;
            }
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.applyMouseMoveRel(*rel, *deps.inputInjector);
        } else if (const auto* abs = std::get_if<protocol::MouseMoveAbsMessage>(&packet)) {
            if (!mouseAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
            if (!deps.inputInjector) {
                return;
            }
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.applyMouseMoveAbs(*abs, *deps.inputInjector);
        } else if (const auto* btn = std::get_if<protocol::MouseButtonMessage>(&packet)) {
            if (!mouseAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
            if (!deps.inputInjector) {
                return;
            }
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.applyMouseButton(*btn, *deps.inputInjector);
        } else if (const auto* wh = std::get_if<protocol::MouseWheelMessage>(&packet)) {
            if (!mouseAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
            if (!deps.inputInjector) {
                return;
            }
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.applyMouseWheel(*wh, *deps.inputInjector);
        } else if (const auto* sync = std::get_if<protocol::InputStateSyncMessage>(&packet)) {
            if (!kbdAllowed && !mouseAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
            if (!deps.inputInjector) {
                return;
            }
            protocol::InputStateSyncMessage filtered = *sync;
            if (!kbdAllowed) {
                filtered.keys.clear();
            }
            if (!mouseAllowed) {
                filtered.mouseButtonsMask = 0U;
            }
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.applyStateSync(filtered, *deps.inputInjector, kbdAllowed);
        } else if (std::holds_alternative<protocol::GamepadStateMessage>(packet)) {
            if (!padAllowed) {
                inputPacketsDroppedByPermission.fetch_add(1U, std::memory_order_relaxed);
                return;
            }
        }
    }
    core::StoppableWorker encodeWorker{};
    std::atomic<bool> streamingActive{false};
    std::atomic<bool> forceIdrRequested{false};
    std::atomic<std::uint64_t> pendingInvalidateFrame{0U};

    // Telemetry counters
    std::atomic<std::uint64_t> framesCaptured{0U};
    std::atomic<std::uint64_t> framesEncoded{0U};
    std::atomic<std::uint64_t> encodedBytesTotal{0U};
    std::atomic<std::uint64_t> audioFramesSent{0U};
    std::atomic<std::uint64_t> pliCount{0U};
    std::atomic<std::uint64_t> rpiCount{0U};

    // Readiness tracking for Handshaking -> Negotiating
    std::atomic<bool> channelsOpen{false};
    std::atomic<bool> trackOpen{false};
    std::atomic<bool> offerSentForSession{false};

    // Dedicated serialized event coordinator thread (avoids blocking libdatachannel callbacks)
    std::mutex eventMutex{};
    std::condition_variable eventCv{};
    std::deque<ControlEvent> eventQueue{};
    std::jthread eventThread{};
    std::atomic<bool> stopping{false};

    void enqueueEvent(ControlEvent ev) {
        if (stopping.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(eventMutex);
            eventQueue.push_back(std::move(ev));
        }
        eventCv.notify_one();
    }

    void maybeSignalTransportReady() {
        if (channelsOpen.load(std::memory_order_acquire) &&
            trackOpen.load(std::memory_order_acquire) &&
            !offerSentForSession.exchange(true, std::memory_order_acq_rel)) {
            ControlEvent ev{};
            ev.kind = EventKind::TransportReady;
            enqueueEvent(std::move(ev));
        }
    }

    void stopStreamingWorkers() noexcept {
        streamingActive.store(false, std::memory_order_release);
        if (audioRunning && deps.audioCapture) {
            deps.audioCapture->stop();
            audioRunning = false;
        }
        captureWorker.requestStop();
        encodeWorker.requestStop();
        captureSignal.notifyAll();
        captureWorker.stopAndJoin();
        encodeWorker.stopAndJoin();
    }

    [[nodiscard]] core::Status sendHostCapabilitiesOffer() {
        protocol::HostCapabilitiesOffer offer{};
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            offer = media::buildHostCapabilitiesOffer(
                config.sessionId, config.hostDeviceId, activeDisplay, encoderCaps,
                deps.audioCapabilities, config.qualityPolicy, config.maxBandwidthKbps);
        }
        std::array<std::byte, 512> buf{};
        const std::size_t written = protocol::serializeHostCapabilitiesOffer(buf, offer);
        if (written == 0U) {
            return core::makeError(core::ErrorCode::InternalError,
                                   "Failed to serialize HostCapabilitiesOffer");
        }
        return dataMux.send(protocol::DataChannelKind::Control,
                            std::span<const std::byte>(buf.data(), written));
    }

    void sendCommitRejection(const std::string& reason) {
        RP_LOG_ERROR(core::LogCategory::Session, "HostSession rejected/failed pipeline: {}",
                     reason);
        protocol::NegotiatedConfigCommit reject{};
        reject.sessionId = config.sessionId;
        reject.reconfigureEpoch = reconfigureEpoch + 1U;
        reject.accepted = false;
        reject.hardwareMismatchDetected = true;
        reject.explanation = reason;

        {
            std::lock_guard<std::mutex> lock(stateMutex);
            lastExplanation = reason;
        }

        std::array<std::byte, 2048> buf{};
        const std::size_t n = protocol::serializeNegotiatedConfigCommit(buf, reject);
        if (n > 0U) {
            (void)dataMux.send(protocol::DataChannelKind::Control,
                               std::span<const std::byte>(buf.data(), n));
        }

        NegotiationRejectedCallback cb;
        {
            std::lock_guard<std::mutex> lock(cbMutex);
            cb = onRejectedCb;
        }
        if (cb) {
            cb(reason);
        }
        resetActiveGuestSessionToListening(reason, false);
    }

    [[nodiscard]] core::Status configureMediaPipeline(const media::NegotiatedPipelineConfig& cfg) {
        const core::NativeGpuDeviceHandle gpuDev =
            deps.gpuContext ? deps.gpuContext->nativeDevice() : core::NativeGpuDeviceHandle{};

        // 1. Capture init (idempotent across reconfigure)
        if (!captureInitialized && deps.videoCapture) {
            media::VideoCaptureConfig capCfg{};
            capCfg.backend = activeCaptureBackend;
            capCfg.monitorIndex = config.monitorIndex;
            capCfg.targetWindow = config.targetWindow;
            capCfg.captureCursorMetadata = true;
            capCfg.disableCaptureBorder = config.disableCaptureBorder;
            capCfg.excludeSelfWindows = config.excludeSelfWindows;
            capCfg.useInternalTextureRing = true;
            capCfg.skipStaticFrames = config.skipStaticFrames;
            capCfg.vfrHeartbeatIntervalUs = config.vfrHeartbeatIntervalUs;
            capCfg.recoveryTimeoutMs = config.captureRecoveryTimeoutMs;
            if (auto st = deps.videoCapture->initialize(gpuDev, capCfg); !st.has_value()) {
                return st;
            }
            captureInitialized = true;
        }

        // 2. GPU Color Processor init or reconfigure
        if (deps.colorProcessor) {
            if (!cscInitialized) {
                if (auto st = deps.colorProcessor->initialize(gpuDev, cfg.hostColorProcessConfig);
                    !st.has_value()) {
                    return st;
                }
                cscInitialized = true;
            } else {
                if (auto st = deps.colorProcessor->reconfigure(cfg.hostColorProcessConfig);
                    !st.has_value()) {
                    return st;
                }
            }
        }

        // 3. Hardware Video Encoder init or reconfigure + ENC-005 Rate Controller binding
        if (deps.videoEncoder) {
            if (!encoderInitialized) {
                if (auto st = deps.videoEncoder->initialize(gpuDev, cfg.videoProfile);
                    !st.has_value()) {
                    return st;
                }
                encoderInitialized = true;
            } else {
                if (auto st = deps.videoEncoder->reconfigure(cfg.videoProfile); !st.has_value()) {
                    return st;
                }
            }
        }
        {
            std::lock_guard<std::mutex> rlock(rateCtrlMutex);
            rateController.configure(cfg.videoProfile,
                                     media::qualityTierFromFidelityPreset(cfg.activePreset),
                                     encoderCaps, config.qualityPolicy);
            activeTargetFps.store(rateController.activeTargetFps(), std::memory_order_release);
            lastRateEvalUs = core::nowUs();
            lastEncodedFrameEmitUs = 0;
            bytesAtLastRateEval = encodedBytesTotal.load(std::memory_order_relaxed);
        }

        // 4. MediaTransportSender (zero-copy RTP + Cauchy RS FEC + Pacer)
        if (!mediaSenderInitialized) {
            network::MediaTransportSenderConfig txCfg{};
            txCfg.videoSsrc = kDefaultVideoSsrc;
            txCfg.audioSsrc = kDefaultAudioSsrc;
            txCfg.mtuBytes = 1200U;
            txCfg.pacer.enabled = config.enablePacketPacing;
            txCfg.fec.minParityShards = 2U;

            auto st = mediaSender.initialize(
                txCfg, [this](std::span<const std::byte> rtpPkt, network::TrafficClass) {
                    std::shared_ptr<network::MediaTrack> trackCopy;
                    {
                        std::lock_guard<std::mutex> lock(videoTrackMutex);
                        trackCopy = videoTrack;
                    }
                    if (trackCopy && trackCopy->isOpen()) {
                        (void)trackCopy->sendRtpPacket(rtpPkt);
                    }
                });
            if (!st.has_value()) {
                return st;
            }

            mediaSender.onPliRequested([this](std::uint32_t corruptedFrameId) {
                pliCount.fetch_add(1U, std::memory_order_relaxed);
                media::RecoveryAction act{};
                {
                    std::lock_guard<std::mutex> rlock(rateCtrlMutex);
                    act = rateController.onPliFeedback(corruptedFrameId, core::nowUs());
                }
                if (act.invalidateFrameIndex.has_value()) {
                    pendingInvalidateFrame.store(*act.invalidateFrameIndex,
                                                 std::memory_order_release);
                    if (deps.videoEncoder) {
                        deps.videoEncoder->invalidateReferenceFrame(*act.invalidateFrameIndex);
                    }
                } else if (act.startIntraRefresh) {
                    pendingIntraRefreshFrames.store(act.intraRefreshFrames,
                                                    std::memory_order_release);
                    startIntraRefreshRequested.store(true, std::memory_order_release);
                } else if (act.forceIdr) {
                    forceIdrRequested.store(true, std::memory_order_release);
                    if (deps.videoEncoder) {
                        deps.videoEncoder->requestIdr();
                    }
                }
            });
            mediaSender.onRpiRequested([this](std::uint32_t corruptedFrameId,
                                              std::uint32_t lastGoodId) {
                rpiCount.fetch_add(1U, std::memory_order_relaxed);
                media::RecoveryAction act{};
                {
                    std::lock_guard<std::mutex> rlock(rateCtrlMutex);
                    act = rateController.onRpiFeedback(corruptedFrameId, lastGoodId, core::nowUs());
                }
                if (act.invalidateFrameIndex.has_value()) {
                    pendingInvalidateFrame.store(*act.invalidateFrameIndex,
                                                 std::memory_order_release);
                    if (deps.videoEncoder) {
                        deps.videoEncoder->invalidateReferenceFrame(*act.invalidateFrameIndex);
                    }
                } else if (act.startIntraRefresh) {
                    pendingIntraRefreshFrames.store(act.intraRefreshFrames,
                                                    std::memory_order_release);
                    startIntraRefreshRequested.store(true, std::memory_order_release);
                } else if (act.forceIdr) {
                    forceIdrRequested.store(true, std::memory_order_release);
                    if (deps.videoEncoder) {
                        deps.videoEncoder->requestIdr();
                    }
                }
            });
            mediaSenderInitialized = true;
        }

        // 5. Optional Audio Capture + Audio Codec Engine
        if (deps.audioCapture) {
            if (!deps.audioEncoder ||
                (!audioEncoderCustom &&
                 deps.audioEncoder->capabilities().codec != cfg.audioProfile.codec)) {
                if (deps.audioEncoder) {
                    deps.audioEncoder->shutdown();
                }
                deps.audioEncoder = media::createAudioEncoder(cfg.audioProfile.codec);
                audioEncoderInitialized = false;
            }
            if (deps.audioEncoder) {
                if (auto encSt = deps.audioEncoder->initialize(cfg.audioProfile);
                    !encSt.has_value()) {
                    audioEncoderInitialized = false;
                    RP_LOG_WARN(core::LogCategory::Audio,
                                "HostSession audio encoder init failed: {}", encSt.error().message);
                } else {
                    audioEncoderInitialized = true;
                }
            }

            media::AudioCaptureConfig audCfg{};
            audCfg.profile = cfg.audioProfile;
            audCfg.targetProcessId = config.audioTargetProcessId;
            if (auto st = deps.audioCapture->initialize(audCfg); st.has_value()) {
                audioInitialized = true;
            } else {
                audioInitialized = false;
                RP_LOG_WARN(core::LogCategory::Audio,
                            "HostSession audio capture unavailable (continuing video-only): {}",
                            st.error().message);
                deps.audioCapture.reset();
                if (deps.audioEncoder) {
                    deps.audioEncoder->shutdown();
                    deps.audioEncoder.reset();
                    audioEncoderInitialized = false;
                }
            }
        }

        return {};
    }

    void startStreamingWorkers() {
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            sessionStartedAtUs = core::nowUs();
        }
        forceIdrRequested.store(true, std::memory_order_release);
        if (deps.videoEncoder) {
            deps.videoEncoder->requestIdr();
        }
        hasSentCursorVisibility = false;
        lastCursorVisible = true;
        lastSentCursorShapeHash = 0U;
        captureDisplayReconfigurePending.store(false, std::memory_order_release);
        streamingActive.store(true, std::memory_order_release);

        if (deps.permissionManager && dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
            (void)dataMux.sendPermissionUpdate(deps.permissionManager->snapshot().raw(),
                                               deps.permissionManager->epoch());
        }

        // Optional audio streaming (encode -> SRTP)
        if (deps.audioCapture && !audioRunning) {
            auto st = deps.audioCapture->start([this](const core::AudioFrameView& audio) {
                if (!streamingActive.load(std::memory_order_acquire)) {
                    return;
                }
                if (deps.permissionManager &&
                    !deps.permissionManager->has(core::Permission::Audio)) {
                    audioFramesMutedByPermission.fetch_add(1U, std::memory_order_relaxed);
                    return;
                }
                if (deps.audioEncoder && audioEncoderInitialized) {
                    (void)deps.audioEncoder->encode(
                        audio, [this](const core::EncodedAudioPacket& pkt) {
                            if (deps.permissionManager &&
                                !deps.permissionManager->has(core::Permission::Audio)) {
                                audioFramesMutedByPermission.fetch_add(1U,
                                                                       std::memory_order_relaxed);
                                return;
                            }
                            if (mediaSender.sendAudioPacket(pkt).has_value()) {
                                audioFramesSent.fetch_add(1U, std::memory_order_relaxed);
                            }
                        });
                } else if (mediaSender.sendAudioFrame(audio).has_value()) {
                    audioFramesSent.fetch_add(1U, std::memory_order_relaxed);
                }
            });
            if (st.has_value()) {
                audioRunning = true;
            } else {
                RP_LOG_WARN(core::LogCategory::Audio, "HostSession audio capture start failed: {}",
                            st.error().message);
            }
        }

        if (deps.videoCapture && deps.videoEncoder) {
            encodeWorker.start("RP-HostEncode", core::ThreadRole::Encode,
                               [this](std::stop_token st) { encodeLoop(std::move(st)); });
            captureWorker.start("RP-HostCapture", core::ThreadRole::Capture,
                                [this](std::stop_token st) { captureLoop(std::move(st)); });
        }
    }

    void publishCursorUpdatesIfChanged() noexcept {
        if (!deps.videoCapture || !dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
            return;
        }

        const auto cursor = deps.videoCapture->latestCursor();
        if (!hasSentCursorVisibility || cursor.visible != lastCursorVisible) {
            hasSentCursorVisibility = true;
            lastCursorVisible = cursor.visible;
            (void)dataMux.sendCursorVisibility(cursor.visible, ++cursorVisibilitySeq);
        }

        const auto shapeOpt = deps.videoCapture->latestCursorShape();
        if (shapeOpt.has_value() && shapeOpt->shapeHash != 0U &&
            shapeOpt->shapeHash != lastSentCursorShapeHash && shapeOpt->width > 0U &&
            shapeOpt->height > 0U && !shapeOpt->bgraPixels.empty()) {
            protocol::CursorShapeMessage msg{};
            msg.shapeHash = shapeOpt->shapeHash;
            msg.width = static_cast<std::uint16_t>(shapeOpt->width);
            msg.height = static_cast<std::uint16_t>(shapeOpt->height);
            msg.hotspotX = static_cast<std::int16_t>(shapeOpt->hotspotX);
            msg.hotspotY = static_cast<std::int16_t>(shapeOpt->hotspotY);
            msg.shapeType = static_cast<std::uint8_t>(shapeOpt->type);
            msg.sequence = ++cursorShapeSeq;

            const std::size_t rleBytes =
                media::rleEncodeCursorBgra(shapeOpt->bgraPixels, cursorRleScratch_);
            if (rleBytes > 0U && rleBytes <= protocol::kMaxCursorShapePayloadBytes &&
                rleBytes < shapeOpt->bgraPixels.size()) {
                msg.encoding = protocol::CursorShapeEncoding::RleBgra;
                msg.payload = std::span<const std::byte>(cursorRleScratch_.data(), rleBytes);
            } else if (shapeOpt->bgraPixels.size() <= protocol::kMaxCursorShapePayloadBytes) {
                msg.encoding = protocol::CursorShapeEncoding::RawBgra;
                msg.payload = shapeOpt->bgraPixels;
            }

            if (!msg.payload.empty()) {
                if (dataMux.sendCursorShape(msg).has_value()) {
                    lastSentCursorShapeHash = shapeOpt->shapeHash;
                }
            }
        }
    }

    void triggerDisplayModeReconfigure(std::optional<media::DisplayOutputInfo> updatedDisplay,
                                       bool deviceRemoved) {
        bool expected = false;
        if (!captureDisplayReconfigurePending.compare_exchange_strong(expected, true,
                                                                      std::memory_order_acq_rel)) {
            return;
        }
        ControlEvent ev{};
        ev.kind = EventKind::CaptureDisplayChanged;
        ev.newDisplay = std::move(updatedDisplay);
        ev.deviceRemoved = deviceRemoved;
        enqueueEvent(std::move(ev));
    }

    void captureLoop(std::stop_token st) {
        std::uint32_t expectedW = 0U;
        std::uint32_t expectedH = 0U;
        bool expectedHdr = false;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            expectedW = activeDisplay.width;
            expectedH = activeDisplay.height;
            expectedHdr = activeDisplay.colorSpace.hdr.enabled;
        }

        while (!st.stop_requested() && streamingActive.load(std::memory_order_acquire)) {
            // Event-driven kernel wait (50 ms idle cap): sleeps at 0% CPU on static desktop and
            // wakes instantaneously on 60/120/144/240 Hz & VRR DWM present notifications.
            auto frameRes = deps.videoCapture->acquireFrame(50000U);
            if (!frameRes.has_value()) {
                if (frameRes.error().code == core::ErrorCode::CaptureAccessLost) {
                    auto recRes = deps.videoCapture->recover(config.captureRecoveryTimeoutMs);
                    if (recRes.has_value()) {
                        captureRecoveries.fetch_add(1U, std::memory_order_relaxed);
                        lastCaptureRecoveryUs.store(
                            static_cast<std::int64_t>(recRes->recoveryMs * 1000.0),
                            std::memory_order_relaxed);

                        if (recRes->deviceRemoved) {
                            RP_LOG_WARN(core::LogCategory::Capture,
                                        "Host GPU TDR detected — rebuilding capture/encode "
                                        "pipeline without dropping session");
                            triggerDisplayModeReconfigure(std::nullopt, true);
                            return;
                        }
                        if (recRes->recovered && recRes->displayModeChanged) {
                            media::DisplayOutputInfo updatedDisp{};
                            {
                                std::lock_guard<std::mutex> lock(stateMutex);
                                updatedDisp = activeDisplay;
                            }
                            if (recRes->width > 0U && recRes->height > 0U) {
                                updatedDisp.width = recRes->width;
                                updatedDisp.height = recRes->height;
                            }
                            if (recRes->refreshRateNum > 0U && recRes->refreshRateDen > 0U) {
                                updatedDisp.refreshRateNum = recRes->refreshRateNum;
                                updatedDisp.refreshRateDen = recRes->refreshRateDen;
                            }
                            updatedDisp.colorSpace = recRes->colorSpace;
                            RP_LOG_INFO(core::LogCategory::Capture,
                                        "Display mode changed during capture recovery ({}x{}, "
                                        "hdr={}) — triggering seamless mid-session reconfigure",
                                        updatedDisp.width, updatedDisp.height,
                                        updatedDisp.colorSpace.hdr.enabled);
                            triggerDisplayModeReconfigure(updatedDisp, false);
                            return;
                        }
                        if (recRes->recovered) {
                            // Tier-A fast in-place recovery (Alt-Tab / FSE / UAC): force IDR and
                            // resume immediately without stopping workers or renegotiating.
                            forceIdrRequested.store(true, std::memory_order_release);
                            if (deps.videoEncoder) {
                                deps.videoEncoder->requestIdr();
                            }
                            continue;
                        }
                    } else if (recRes.error().code == core::ErrorCode::Unsupported) {
                        RP_LOG_WARN(core::LogCategory::Capture, "Host capture access lost: {}",
                                    frameRes.error().message);
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        continue;
                    }
                    // Still transitioning (e.g., UAC secure desktop active): stay connected and
                    // retry promptly until desktop returns.
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    continue;
                }

                RP_LOG_WARN(core::LogCategory::Capture, "Host capture error: {}",
                            frameRes.error().message);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            // Always publish hardware cursor visibility & shape updates even on cursor-only
            // updates or static desktop skips (zero video-frame delay for local Guest cursor).
            publishCursorUpdatesIfChanged();

            if (!frameRes->has_value()) {
                continue;
            }

            const auto& frame = **frameRes;
            if (expectedW > 0U && expectedH > 0U &&
                ((frame.surface.width > 0U && frame.surface.width != expectedW) ||
                 (frame.surface.height > 0U && frame.surface.height != expectedH) ||
                 frame.colorSpace.hdr.enabled != expectedHdr)) {
                deps.videoCapture->releaseFrame();
                media::DisplayOutputInfo updatedDisp{};
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    updatedDisp = activeDisplay;
                }
                if (frame.surface.width > 0U && frame.surface.height > 0U) {
                    updatedDisp.width = frame.surface.width;
                    updatedDisp.height = frame.surface.height;
                }
                updatedDisp.colorSpace = frame.colorSpace;
                triggerDisplayModeReconfigure(updatedDisp, false);
                return;
            }

            const bool viewAllowed = !deps.permissionManager ||
                                     deps.permissionManager->has(core::Permission::ViewScreen);
            if (viewAllowed) {
                (void)captureMailbox.publish(frame);
                deps.videoCapture->releaseFrame();
                framesCaptured.fetch_add(1U, std::memory_order_relaxed);
                captureSignal.notifyOne();
            } else {
                deps.videoCapture->releaseFrame();
                videoFramesSuppressedByPermission.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    void encodeLoop(std::stop_token st) {
        while (!st.stop_requested() && streamingActive.load(std::memory_order_acquire)) {
            const std::uint32_t epoch = captureSignal.currentEpoch();
            if (!captureMailbox.tryAcquireLatest()) {
                captureSignal.waitAfter(epoch, st);
                continue;
            }

            if (deps.permissionManager &&
                !deps.permissionManager->has(core::Permission::ViewScreen)) {
                videoFramesSuppressedByPermission.fetch_add(1U, std::memory_order_relaxed);
                continue;
            }

            // Periodic closed-loop transport feedback & Zero-Degradation Quality Guard
            const std::int64_t nowUs = core::nowUs();
            if (mediaSenderInitialized && (nowUs - lastRateEvalUs) >= 50'000LL) {
                const auto txStats = mediaSender.stats();
                const std::uint64_t curBytes = encodedBytesTotal.load(std::memory_order_relaxed);
                const std::int64_t dtUs = std::max<std::int64_t>(1LL, nowUs - lastRateEvalUs);
                const std::uint64_t actualBps =
                    ((curBytes - bytesAtLastRateEval) * 8ULL * 1'000'000ULL) /
                    static_cast<std::uint64_t>(dtUs);
                lastRateEvalUs = nowUs;
                bytesAtLastRateEval = curBytes;

                media::TransportFeedbackSnapshot fb{};
                fb.nowUs = nowUs;
                fb.estimatedBandwidthBps = txStats.bwe.estimatedBitrateBps;
                fb.actualEncodedBps = actualBps;
                fb.smoothedLossRate = txStats.bwe.smoothedLossRate;
                fb.rttMs = txStats.bwe.rttMs;
                fb.congestion = (txStats.bwe.signal == network::CongestionSignal::Overusing)
                                    ? media::RateCongestionState::Overusing
                                    : ((txStats.bwe.signal == network::CongestionSignal::Underusing)
                                           ? media::RateCongestionState::Underusing
                                           : media::RateCongestionState::Normal);
                fb.nackRetransmitsTotal = txStats.nackRetransmitsSent;
                fb.rpiRequestsTotal = txStats.rpiRequestsReceived;
                fb.pliRequestsTotal = txStats.pliRequestsReceived;

                media::RateControlDecision decision{};
                {
                    std::lock_guard<std::mutex> rlock(rateCtrlMutex);
                    decision = rateController.evaluate(fb);
                }

                if (decision.recommendedLossRateOverride.has_value()) {
                    mediaSender.setObservedLossRateOverride(*decision.recommendedLossRateOverride);
                }
                if (decision.targetFpsChanged) {
                    activeTargetFps.store(decision.targetFps, std::memory_order_release);
                }
                if (decision.reconfigureEncoder && deps.videoEncoder) {
                    auto reSt = deps.videoEncoder->reconfigure(decision.updatedProfile);
                    if (!reSt.has_value()) {
                        RP_LOG_WARN(core::LogCategory::Encode,
                                    "ENC-005 dynamic encoder reconfigure failed: {}",
                                    reSt.error().message);
                    }
                }
                if (decision.alert.has_value()) {
                    {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        lastQualityAlert = *decision.alert;
                    }
                    if (dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
                        (void)dataMux.sendQualityAlert(*decision.alert);
                    }
                    QualityAlertCallback alertCb;
                    {
                        std::lock_guard<std::mutex> lock(cbMutex);
                        alertCb = onQualityAlertCb;
                    }
                    if (alertCb) {
                        alertCb(*decision.alert);
                    }
                }
            }

            // FPS pacing gate when ReduceFpsBeforeQuality steps target FPS down
            const std::uint32_t pacedFps = activeTargetFps.load(std::memory_order_acquire);
            if (pacedFps > 0U && lastEncodedFrameEmitUs > 0) {
                const std::int64_t minIntervalUs =
                    static_cast<std::int64_t>(920'000ULL / static_cast<std::uint64_t>(pacedFps));
                if ((nowUs - lastEncodedFrameEmitUs) < minIntervalUs) {
                    continue;
                }
            }
            lastEncodedFrameEmitUs = nowUs;

            core::GpuVideoFrame inputFrame = captureMailbox.readSlot();
            core::GpuVideoFrame encodeFrame = inputFrame;
            if (deps.colorProcessor) {
                auto procRes = deps.colorProcessor->process(inputFrame);
                if (!procRes.has_value()) {
                    RP_LOG_WARN(core::LogCategory::Encode, "Host GPU CSC error: {}",
                                procRes.error().message);
                    continue;
                }
                encodeFrame = procRes->frame;
            }

            media::EncodeHints hints{};
            hints.forceIdr = forceIdrRequested.exchange(false, std::memory_order_acq_rel);
            hints.startIntraRefresh =
                startIntraRefreshRequested.exchange(false, std::memory_order_acq_rel);
            if (hints.startIntraRefresh) {
                hints.intraRefreshFrames =
                    pendingIntraRefreshFrames.load(std::memory_order_acquire);
            }
            const std::uint64_t inv =
                pendingInvalidateFrame.exchange(0U, std::memory_order_acq_rel);
            if (inv != 0U) {
                hints.invalidateFrameIndex = inv;
            }

            auto encSt = deps.videoEncoder->encode(
                encodeFrame, hints, [this](const core::EncodedVideoPacket& pkt) {
                    if (!streamingActive.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (deps.permissionManager &&
                        !deps.permissionManager->has(core::Permission::ViewScreen)) {
                        videoFramesSuppressedByPermission.fetch_add(1U, std::memory_order_relaxed);
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> rlock(rateCtrlMutex);
                        rateController.noteEncodedFrame(pkt.frameIndex);
                    }
                    (void)mediaSender.sendVideoFrame(pkt);
                    encodedBytesTotal.fetch_add(pkt.payload.size(), std::memory_order_relaxed);
                    framesEncoded.fetch_add(1U, std::memory_order_relaxed);
                });
            if (!encSt.has_value()) {
                RP_LOG_WARN(core::LogCategory::Encode, "Host video encode error: {}",
                            encSt.error().message);
            }
        }
    }

    void runNegotiationWithGuestCaps(const protocol::GuestCapabilitiesResponse& guestCaps) {
        protocol::HostCapabilitiesOffer offer{};
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            lastGuestCaps = guestCaps;
            offer = media::buildHostCapabilitiesOffer(
                config.sessionId, config.hostDeviceId, activeDisplay, encoderCaps,
                deps.audioCapabilities, config.qualityPolicy, config.maxBandwidthKbps);
        }

        auto negRes = media::negotiateSessionFidelity(offer, guestCaps);
        if (!negRes.has_value()) {
            RP_LOG_WARN(core::LogCategory::Session, "HostSession negotiation refused: {}",
                        negRes.error().message);
            sendCommitRejection(negRes.error().message);
            return;
        }

        if (auto cfgSt = configureMediaPipeline(*negRes); !cfgSt.has_value()) {
            sendCommitRejection("Host failed to initialize negotiated media pipeline: " +
                                cfgSt.error().message);
            return;
        }

        const std::uint32_t nextEpoch = ++reconfigureEpoch;
        pendingAckEpoch = nextEpoch;

        {
            std::lock_guard<std::mutex> lock(stateMutex);
            negotiated = *negRes;
            lastExplanation = negRes->explanation;
        }

        const auto commit = media::toNegotiatedConfigCommit(config.sessionId, nextEpoch, *negRes);
        std::array<std::byte, 2048> buf{};
        const std::size_t n = protocol::serializeNegotiatedConfigCommit(buf, commit);
        if (n == 0U || !dataMux
                            .send(protocol::DataChannelKind::Control,
                                  std::span<const std::byte>(buf.data(), n))
                            .has_value()) {
            RP_LOG_ERROR(core::LogCategory::Session,
                         "Failed to transmit NegotiatedConfigCommit; resetting session");
            resetActiveGuestSessionToListening("Failed to transmit NegotiatedConfigCommit", false);
            return;
        }

        NegotiatedCallback cb;
        {
            std::lock_guard<std::mutex> lock(cbMutex);
            cb = onNegotiatedCb;
        }
        if (cb) {
            cb(*negRes);
        }
    }

    void resetActiveGuestSessionToListening(std::string_view reason, bool sendDisconnectToGuest,
                                            std::uint16_t disconnectCode = 0U) noexcept {
        std::lock_guard<std::mutex> resetLock(sessionResetMutex);
        streamingActive.store(false, std::memory_order_release);
        captureSignal.notifyAll();
        stopStreamingWorkers();
        if (deps.inputInjector) {
            std::lock_guard<std::mutex> lock(inputMutex);
            inputReconciler.releaseAll(*deps.inputInjector);
        }
        for (auto& pad : deps.virtualGamepads) {
            if (pad && pad->isConnected()) {
                (void)pad->updateState(input::GamepadStateInput{});
                pad->disconnect();
            }
        }
        if (sendDisconnectToGuest && dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
            (void)dataMux.sendDisconnectImmediate(disconnectCode);
        }
        // Shut down mediaSender (joining PacketPacer thread) strictly BEFORE resetting
        // videoTrack so the pacer TX callback can never race with track teardown.
        if (mediaSenderInitialized) {
            mediaSender.shutdown();
            mediaSenderInitialized = false;
        }
        {
            std::shared_ptr<network::MediaTrack> trackToClose;
            {
                std::lock_guard<std::mutex> lock(videoTrackMutex);
                trackToClose = std::move(videoTrack);
            }
            if (trackToClose) {
                trackToClose->onRtpPacket(nullptr);
                trackToClose->close();
            }
        }
        dataMux.shutdown();
        {
            std::shared_ptr<network::PeerConnection> oldPc;
            {
                std::lock_guard<std::mutex> plock(peerMutex);
                oldPc = std::move(peerConnection);
            }
            if (oldPc) {
                oldPc->close();
            }
        }
        channelsOpen.store(false, std::memory_order_release);
        trackOpen.store(false, std::memory_order_release);
        offerSentForSession.store(false, std::memory_order_release);
        if (deps.permissionManager) {
            deps.permissionManager->unbindActiveGuest();
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            activeGuestDeviceId.reset();
            activeGuestName.clear();
            activeGuestVisualFingerprint.clear();
            activeGuestTrusted = false;
            sessionStartedAtUs = 0;
            lastGuestCaps.reset();
            negotiated.reset();
            lastExplanation = std::string(reason);
        }

        const auto cur = stateMachine.currentState();
        if (cur == protocol::SessionState::Streaming ||
            cur == protocol::SessionState::Negotiating ||
            cur == protocol::SessionState::Handshaking) {
            (void)stateMachine.transitionTo(protocol::SessionState::Reconnecting, reason);
            if (!stopping.load(std::memory_order_acquire) && signalingServer.isRunning()) {
                (void)stateMachine.transitionTo(protocol::SessionState::DiscoveringOrSignaling,
                                                "Ready for next Guest connection");
            }
        } else if (cur == protocol::SessionState::Reconnecting &&
                   !stopping.load(std::memory_order_acquire) && signalingServer.isRunning()) {
            (void)stateMachine.transitionTo(protocol::SessionState::DiscoveringOrSignaling,
                                            "Ready for next Guest connection");
        }
    }

    void handleControlEvent(const ControlEvent& ev) {
        switch (ev.kind) {
        case EventKind::TransportReady: {
            if (stateMachine.currentState() == protocol::SessionState::Handshaking) {
                (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                "SRTP + 4 SCTP channels open");
                if (auto st = sendHostCapabilitiesOffer(); !st.has_value()) {
                    RP_LOG_ERROR(core::LogCategory::Session,
                                 "Failed to send HostCapabilitiesOffer: {}", st.error().message);
                    resetActiveGuestSessionToListening(st.error().message, false);
                }
            }
            break;
        }
        case EventKind::ControlPayload: {
            protocol::SessionCommandKind cmdKind{};
            if (!protocol::peekSessionCommandKind(ev.bytes, cmdKind)) {
                return;
            }
            switch (cmdKind) {
            case protocol::SessionCommandKind::GuestCapabilitiesResponse: {
                protocol::GuestCapabilitiesResponse guestCaps{};
                if (!protocol::parseGuestCapabilitiesResponse(ev.bytes, guestCaps)) {
                    return;
                }
                if (stateMachine.currentState() == protocol::SessionState::Streaming) {
                    stopStreamingWorkers();
                    (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                    "Guest updated capabilities");
                }
                if (stateMachine.currentState() == protocol::SessionState::Negotiating) {
                    runNegotiationWithGuestCaps(guestCaps);
                }
                break;
            }
            case protocol::SessionCommandKind::NegotiatedConfigAck: {
                protocol::NegotiatedConfigAck ack{};
                if (!protocol::parseNegotiatedConfigAck(ev.bytes, ack)) {
                    return;
                }
                if (ack.reconfigureEpoch != pendingAckEpoch) {
                    return;
                }
                if (!ack.ready) {
                    const std::string msg =
                        "Guest failed to initialize negotiated pipeline: " + ack.errorDetail;
                    RP_LOG_ERROR(core::LogCategory::Session, "{}", msg);
                    resetActiveGuestSessionToListening(msg, false);
                    return;
                }
                if (stateMachine.currentState() == protocol::SessionState::Negotiating) {
                    (void)stateMachine.transitionTo(protocol::SessionState::Streaming,
                                                    "Guest ACK ready; starting zero-copy stream");
                    startStreamingWorkers();
                    const std::int64_t swStart =
                        pendingSwitchStartUs.exchange(0, std::memory_order_acq_rel);
                    if (swStart > 0) {
                        const std::int64_t swUs =
                            std::max<std::int64_t>(0, core::nowUs() - swStart);
                        lastCaptureSwitchUs.store(swUs, std::memory_order_relaxed);
                        captureTargetSwitchCount.fetch_add(1U, std::memory_order_relaxed);
                        RP_LOG_INFO(core::LogCategory::Capture,
                                    "Live capture target switch completed in {:.2f} ms (epoch={})",
                                    static_cast<double>(swUs) / 1000.0, reconfigureEpoch);
                    }
                }
                break;
            }
            case protocol::SessionCommandKind::ReconfigureRequest: {
                protocol::ReconfigureRequest req{};
                if (!protocol::parseReconfigureRequest(ev.bytes, req)) {
                    return;
                }
                if (req.requestIdrOnly) {
                    forceIdrRequested.store(true, std::memory_order_release);
                    if (deps.videoEncoder) {
                        deps.videoEncoder->requestIdr();
                    }
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    config.qualityPolicy = req.requestedPolicy;
                }
                if (lastGuestCaps.has_value() &&
                    stateMachine.currentState() == protocol::SessionState::Streaming) {
                    stopStreamingWorkers();
                    (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                    "Guest requested policy reconfigure");
                    runNegotiationWithGuestCaps(*lastGuestCaps);
                }
                break;
            }
            case protocol::SessionCommandKind::KeyframeRequest:
                forceIdrRequested.store(true, std::memory_order_release);
                if (deps.videoEncoder) {
                    deps.videoEncoder->requestIdr();
                }
                break;
            default:
                break;
            }
            break;
        }
        case EventKind::UserReconfigure: {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                config.qualityPolicy = ev.newPolicy;
                if (ev.newDisplay.has_value()) {
                    activeDisplay = *ev.newDisplay;
                }
            }
            if (lastGuestCaps.has_value() &&
                stateMachine.currentState() == protocol::SessionState::Streaming) {
                stopStreamingWorkers();
                (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                "Host initiated mid-session reconfigure");
                runNegotiationWithGuestCaps(*lastGuestCaps);
            }
            break;
        }
        case EventKind::CaptureDisplayChanged: {
            const auto cur = stateMachine.currentState();
            if (cur != protocol::SessionState::Streaming) {
                captureDisplayReconfigurePending.store(false, std::memory_order_release);
                break;
            }

            stopStreamingWorkers();
            captureDisplayReconfigurePending.store(false, std::memory_order_release);

            if (ev.deviceRemoved) {
                if (deps.videoCapture) {
                    deps.videoCapture->shutdown();
                    captureInitialized = false;
                }
                if (deps.colorProcessor) {
                    deps.colorProcessor->shutdown();
                    cscInitialized = false;
                }
                if (deps.videoEncoder) {
                    deps.videoEncoder->shutdown();
                    encoderInitialized = false;
                }
                if (deps.gpuContext) {
                    if (auto gpuSt = deps.gpuContext->initializeForMonitor(config.monitorIndex);
                        gpuSt.has_value()) {
                        std::lock_guard<std::mutex> lock(stateMutex);
                        activeDisplay = deps.gpuContext->activeDisplay();
                    } else {
                        RP_LOG_ERROR(core::LogCategory::Capture,
                                     "GPU TDR device rebuild failed: {}", gpuSt.error().message);
                    }
                }
            }

            if (ev.newDisplay.has_value()) {
                std::lock_guard<std::mutex> lock(stateMutex);
                activeDisplay = *ev.newDisplay;
            }

            if (lastGuestCaps.has_value()) {
                (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                ev.deviceRemoved
                                                    ? "GPU TDR recovery reconfigure"
                                                    : "Host display mode / HDR changed");
                runNegotiationWithGuestCaps(*lastGuestCaps);
            } else {
                startStreamingWorkers();
            }
            break;
        }
        case EventKind::CaptureTargetSwitched: {
            const auto cur = stateMachine.currentState();
            const bool wasStreaming = (cur == protocol::SessionState::Streaming);
            if (wasStreaming) {
                stopStreamingWorkers();
            }

            const auto& tgt = ev.captureTarget;
            media::DisplayOutputInfo nextDisp{};
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                nextDisp = activeDisplay;
                config.monitorIndex = tgt.monitorIndex;
                config.targetWindow = tgt.targetWindow;
                config.captureBackend = tgt.backend;
            }

            if (tgt.displayOverride.has_value()) {
                nextDisp = *tgt.displayOverride;
            } else if (tgt.targetWindow.valid()) {
                if (auto winDisp = media::resolveDisplayForWindow(tgt.targetWindow);
                    winDisp.has_value()) {
                    nextDisp = *winDisp;
                }
                std::uint32_t winW = 0U;
                std::uint32_t winH = 0U;
                if (media::queryWindowCaptureSize(tgt.targetWindow, winW, winH)) {
                    nextDisp.width = winW;
                    nextDisp.height = winH;
                }
            } else if (deps.gpuContext) {
                if (auto allDisp = deps.gpuContext->enumerateDisplays();
                    allDisp.has_value() && !allDisp->empty()) {
                    const std::size_t idx =
                        (tgt.monitorIndex < allDisp->size()) ? tgt.monitorIndex : 0U;
                    nextDisp = (*allDisp)[idx];
                }
            }

            const bool hybridOptimus = preferredEncoderAdapterIdx.has_value() &&
                                       (nextDisp.adapterIndex != *preferredEncoderAdapterIdx) &&
                                       media::isWindowsGraphicsCaptureSupported();
            const media::VideoCaptureBackend nextBackend =
                (tgt.targetWindow.valid() ||
                 tgt.backend == media::VideoCaptureBackend::WindowsGraphicsCapture ||
                 (tgt.backend == media::VideoCaptureBackend::Auto && hybridOptimus))
                    ? media::VideoCaptureBackend::WindowsGraphicsCapture
                    : media::VideoCaptureBackend::DxgiDesktopDuplication;

            if (!videoCaptureCustom && deps.gpuContext) {
                const bool needAdapterSwitch =
                    (nextBackend == media::VideoCaptureBackend::DxgiDesktopDuplication) &&
                    (deps.gpuContext->activeDisplay().adapterIndex != nextDisp.adapterIndex);
                if (needAdapterSwitch) {
                    if (deps.videoCapture) {
                        deps.videoCapture->shutdown();
                        captureInitialized = false;
                    }
                    if (deps.colorProcessor) {
                        deps.colorProcessor->shutdown();
                        cscInitialized = false;
                    }
                    if (deps.videoEncoder) {
                        deps.videoEncoder->shutdown();
                        encoderInitialized = false;
                    }
                    (void)deps.gpuContext->initializeForMonitor(nextDisp.monitorIndex);
                }

                if (nextBackend != activeCaptureBackend || !deps.videoCapture) {
                    if (deps.videoCapture) {
                        deps.videoCapture->shutdown();
                    }
                    deps.videoCapture = media::createPlatformVideoCapture(nextBackend);
                } else if (deps.videoCapture) {
                    deps.videoCapture->shutdown();
                }
                captureInitialized = false;
            } else if (deps.videoCapture) {
                deps.videoCapture->shutdown();
                captureInitialized = false;
            }

            activeCaptureBackend = nextBackend;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                activeDisplay = nextDisp;
            }

            if (wasStreaming && lastGuestCaps.has_value()) {
                pendingSwitchStartUs.store(ev.switchRequestedAtUs > 0 ? ev.switchRequestedAtUs
                                                                      : core::nowUs(),
                                           std::memory_order_release);
                (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                "Host switched capture monitor/window");
                runNegotiationWithGuestCaps(*lastGuestCaps);
            } else {
                const std::int64_t swUs =
                    (ev.switchRequestedAtUs > 0)
                        ? std::max<std::int64_t>(0, core::nowUs() - ev.switchRequestedAtUs)
                        : 0;
                lastCaptureSwitchUs.store(swUs, std::memory_order_relaxed);
                captureTargetSwitchCount.fetch_add(1U, std::memory_order_relaxed);
                if (wasStreaming) {
                    startStreamingWorkers();
                }
            }
            break;
        }
        case EventKind::DeadPeer: {
            resetActiveGuestSessionToListening(network::deadPeerReasonName(ev.deadReason), false);
            break;
        }
        case EventKind::GuestRevoked: {
            bool matchesActive = false;
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                matchesActive =
                    activeGuestDeviceId.has_value() && (*activeGuestDeviceId == ev.revokedDeviceId);
            }
            if (!matchesActive) {
                break;
            }

            // Immediately halt streaming, release remote inputs, notify Guest, drop PeerConnection,
            // and return Host to DiscoveringOrSignaling so Host stays ready for re-pairing.
            resetActiveGuestSessionToListening(
                "Trusted Guest device was revoked; active session terminated", true,
                static_cast<std::uint16_t>(core::ErrorCode::PermissionDenied));
            break;
        }
        }
    }

    void eventLoop(std::stop_token st) {
        while (!st.stop_requested()) {
            ControlEvent ev{};
            {
                std::unique_lock<std::mutex> lock(eventMutex);
                eventCv.wait(lock, [&]() { return st.stop_requested() || !eventQueue.empty(); });
                if (st.stop_requested()) {
                    break;
                }
                ev = std::move(eventQueue.front());
                eventQueue.pop_front();
            }
            handleControlEvent(ev);
        }
    }

    security::PairResponseMessage handleIncomingPairing(const security::PairInitMessage& init) {
        if (!deps.hostIdentity || !deps.pairingCodeManager) {
            security::PairResponseMessage rej{};
            rej.accepted = false;
            rej.errorCode = core::ErrorCode::Unsupported;
            rej.rejectReason = "Host pairing is not configured";
            return rej;
        }

        auto outcome = security::PairingHandshake::processHostPairing(
            *deps.hostIdentity, config.hostDeviceName, *deps.pairingCodeManager, init);
        if (outcome.response.accepted && outcome.pairedGuest.has_value() &&
            deps.trustedDeviceStore) {
            security::TrustedDeviceRecord rec{};
            rec.deviceId = outcome.pairedGuest->deviceId;
            rec.deviceName = outcome.pairedGuestName;
            rec.dtlsFingerprintSha256 = outcome.pairedGuest->dtlsFingerprintSha256;
            rec.visualFingerprint = outcome.pairedGuest->visualFingerprint;
            if (auto st = deps.trustedDeviceStore->addOrUpdate(rec); !st.has_value()) {
                outcome.response.accepted = false;
                outcome.response.errorCode = st.error().code;
                outcome.response.rejectReason =
                    "Failed to persist trusted device: " + st.error().message;
            }
        }
        return outcome.response;
    }

    network::LanSignalingAnswer handleIncomingOffer(const network::LanSignalingOffer& offer) {
        network::LanSignalingAnswer ans{};
        ans.hostDeviceId = config.hostDeviceId;
        ans.hostDeviceName = config.hostDeviceName;

        if (stopping.load(std::memory_order_acquire)) {
            ans.accepted = false;
            ans.rejectReason = "HostSession is stopping";
            return ans;
        }

        std::optional<std::string> pinnedGuestDtlsFp;
        std::string guestVisualFp;
        bool guestTrusted = false;
        if (config.requireTrustedOrPairing) {
            if (!deps.trustedDeviceStore) {
                ans.accepted = false;
                ans.rejectReason = "PermissionDenied: Host TrustedDeviceStore not configured";
                return ans;
            }
            if (!offer.reconnectProof.has_value()) {
                ans.accepted = false;
                ans.rejectReason =
                    "PermissionDenied: Untrusted Guest must pair or present TrustedReconnectProof";
                return ans;
            }
            auto trustRes = deps.trustedDeviceStore->verifyReconnectRequest(*offer.reconnectProof,
                                                                            config.hostDeviceId);
            if (!trustRes.has_value()) {
                ans.accepted = false;
                ans.rejectReason = "PermissionDenied: " + trustRes.error().message;
                return ans;
            }
            pinnedGuestDtlsFp = trustRes->dtlsFingerprintSha256;
            guestVisualFp = trustRes->visualFingerprint;
            guestTrusted = true;
        } else if (offer.offerSdp.fingerprint.has_value()) {
            guestVisualFp = offer.offerSdp.fingerprint->value;
        }

        auto isHostBusyForOffer = [&](const core::DeviceId& incomingId,
                                      bool& outSameGuestReconnect) noexcept -> bool {
            outSameGuestReconnect = false;
            const auto st = stateMachine.currentState();
            if (st == protocol::SessionState::DiscoveringOrSignaling ||
                st == protocol::SessionState::Reconnecting) {
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                outSameGuestReconnect = activeGuestDeviceId.has_value() && !incomingId.isZero() &&
                                        (*activeGuestDeviceId == incomingId);
            }
            if (outSameGuestReconnect) {
                return false;
            }
            return (st == protocol::SessionState::Streaming ||
                    st == protocol::SessionState::Negotiating ||
                    st == protocol::SessionState::Handshaking);
        };

        // Check active-session busy state BEFORE popping an interactive Host approval modal so
        // a second Guest cannot interrupt an active stream with a doomed prompt.
        bool sameGuestReconnect = false;
        if (isHostBusyForOffer(offer.guestDeviceId, sameGuestReconnect)) {
            ans.accepted = false;
            ans.rejectReason = "Host is busy with another active Guest session";
            return ans;
        }

        // Serialize concurrent incoming LAN offers so two simultaneous Guests cannot overwrite
        // the Host approval prompt or race on stateMachine transitions.
        bool expectedOffer = false;
        if (!offerNegotiationActive.compare_exchange_strong(expectedOffer, true,
                                                            std::memory_order_acq_rel)) {
            ans.accepted = false;
            ans.rejectReason = "Host is already handling another incoming connection request";
            return ans;
        }
        struct OfferNegotiationGuard {
            std::atomic<bool>& active;
            ~OfferNegotiationGuard() noexcept {
                active.store(false, std::memory_order_release);
            }
        } offerGuard{offerNegotiationActive};

        core::PermissionFlags initialPerms = config.initialPermissions;
        if (!allowUnattendedTrusted.load(std::memory_order_acquire) &&
            deps.incomingApprovalHandler) {
            IncomingConnectionRequest req{};
            req.requestId = nextApprovalReqId.fetch_add(1U, std::memory_order_acq_rel);
            req.guestDeviceId = offer.guestDeviceId;
            req.guestName = offer.guestDeviceName.empty() ? "Unknown Guest" : offer.guestDeviceName;
            req.visualFingerprint = guestVisualFp;
            req.isTrustedDevice = guestTrusted;
            req.requestedAtUs = core::nowUs();
            req.expiresAtUs = req.requestedAtUs +
                              static_cast<std::int64_t>(config.incomingApprovalTimeoutMs) * 1000LL;
            req.stopFlag = &stopping;

            const auto decision = deps.incomingApprovalHandler(req);
            if (stopping.load(std::memory_order_acquire)) {
                ans.accepted = false;
                ans.rejectReason = "HostSession is stopping";
                return ans;
            }
            if (!decision.approved) {
                ans.accepted = false;
                ans.rejectReason = decision.rejectReason.empty()
                                       ? std::string("Connection declined by Host")
                                       : decision.rejectReason;
                return ans;
            }
            if (decision.allowUnattendedFuture) {
                allowUnattendedTrusted.store(true, std::memory_order_release);
            }
            if (decision.initialPermissions.has_value()) {
                initialPerms = *decision.initialPermissions;
            }
        }

        // Re-verify state after any approval wait; handle same-Guest fast reconnect cleanly.
        const auto curState = stateMachine.currentState();
        if (curState != protocol::SessionState::DiscoveringOrSignaling) {
            if (isHostBusyForOffer(offer.guestDeviceId, sameGuestReconnect)) {
                ans.accepted = false;
                ans.rejectReason = "Host is busy with another active Guest session";
                return ans;
            }
            if (sameGuestReconnect || curState == protocol::SessionState::Reconnecting) {
                resetActiveGuestSessionToListening("Replacing stale session on Guest reconnect",
                                                   false);
            }
        }

        if (guestTrusted && deps.trustedDeviceStore) {
            deps.trustedDeviceStore->recordConnected(offer.guestDeviceId);
        }

        // Transition DiscoveringOrSignaling -> Handshaking
        if (auto st = stateMachine.transitionTo(protocol::SessionState::Handshaking,
                                                "Incoming Guest LAN Offer");
            !st.has_value()) {
            ans.accepted = false;
            ans.rejectReason = st.error().message;
            return ans;
        }

        network::PeerConnectionConfig pcCfg{};
        pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        pcCfg.mtu = 1200U;
        if (deps.hostIdentity && deps.hostIdentity->isValid()) {
            network::applyDeviceIdentity(pcCfg, *deps.hostIdentity);
        }
        if (pinnedGuestDtlsFp.has_value()) {
            (void)network::pinRemoteDtlsFingerprint(pcCfg, *pinnedGuestDtlsFp);
        } else {
            pcCfg.expectedRemoteFingerprint = offer.offerSdp.fingerprint;
        }

        auto pcRes = network::PeerConnection::create(pcCfg);
        if (!pcRes.has_value()) {
            ans.accepted = false;
            ans.rejectReason = pcRes.error().message;
            resetActiveGuestSessionToListening(pcRes.error().message, false);
            return ans;
        }

        std::shared_ptr<network::PeerConnection> pc(std::move(*pcRes));
        channelsOpen.store(false, std::memory_order_release);
        trackOpen.store(false, std::memory_order_release);
        offerSentForSession.store(false, std::memory_order_release);
        if (deps.permissionManager) {
            deps.permissionManager->unbindActiveGuest();
        }

        pc->onMediaTrack([this](std::shared_ptr<network::MediaTrack> track) {
            track->onRtpPacket([this](std::span<const std::byte> feedbackPkt) {
                if (mediaSenderInitialized) {
                    mediaSender.onFeedbackPacket(feedbackPkt);
                }
            });
            track->onOpen([this]() {
                trackOpen.store(true, std::memory_order_release);
                maybeSignalTransportReady();
            });
            const bool alreadyOpen = track->isOpen();
            {
                std::lock_guard<std::mutex> lock(videoTrackMutex);
                videoTrack = std::move(track);
            }
            if (alreadyOpen) {
                trackOpen.store(true, std::memory_order_release);
                maybeSignalTransportReady();
            }
        });

        network::DataChannelMuxConfig muxCfg{};
        muxCfg.isInitiator = false;
        muxCfg.heartbeat.enabled = true;
        muxCfg.heartbeat.runBackgroundMonitor = config.enableHeartbeatMonitor;
        muxCfg.heartbeat.deadTimeoutMs = config.heartbeatDeadTimeoutMs;

        dataMux.onAllChannelsOpen([this]() {
            channelsOpen.store(true, std::memory_order_release);
            maybeSignalTransportReady();
        });
        dataMux.onInputRealtime(
            [this](std::span<const std::byte> payload) { handleIncomingInputBytes(payload); });
        dataMux.onInputReliable(
            [this](std::span<const std::byte> payload) { handleIncomingInputBytes(payload); });
        dataMux.onControlMessage([this](std::span<const std::byte> payload) {
            ControlEvent ev{};
            ev.kind = EventKind::ControlPayload;
            ev.bytes.assign(payload.begin(), payload.end());
            enqueueEvent(std::move(ev));
        });
        dataMux.onDeadPeer([this](network::DeadPeerReason reason) {
            // Immediate failsafe release on dead peer
            if (deps.inputInjector) {
                std::lock_guard<std::mutex> lock(inputMutex);
                inputReconciler.releaseAll(*deps.inputInjector);
            }
            ControlEvent ev{};
            ev.kind = EventKind::DeadPeer;
            ev.deadReason = reason;
            enqueueEvent(std::move(ev));
        });

        if (auto st = dataMux.attachToPeerConnection(*pc, muxCfg); !st.has_value()) {
            ans.accepted = false;
            ans.rejectReason = st.error().message;
            return ans;
        }

        auto gathered = network::createLanDirectAnswer(*pc, offer, 400U);
        if (!gathered.has_value()) {
            ans.accepted = false;
            ans.rejectReason = gathered.error().message;
            return ans;
        }

        {
            std::lock_guard<std::mutex> plock(peerMutex);
            peerConnection = std::move(pc);
        }
        if (deps.permissionManager) {
            (void)deps.permissionManager->bindActiveGuest(offer.guestDeviceId, initialPerms);
            (void)deps.permissionManager->setPermissions(initialPerms);
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            activeGuestDeviceId = offer.guestDeviceId;
            activeGuestName =
                offer.guestDeviceName.empty() ? "Connected Guest" : offer.guestDeviceName;
            activeGuestVisualFingerprint = std::move(guestVisualFp);
            activeGuestTrusted = guestTrusted;
        }
        ans.accepted = true;
        ans.answerSdp = std::move(gathered->description);
        ans.hostCandidates = std::move(gathered->hostCandidates);
        return ans;
    }

    void teardownAll() noexcept {
        stopping.store(true, std::memory_order_release);

        if (deps.trustedDeviceStore && revocationListenerId != 0U) {
            deps.trustedDeviceStore->removeRevocationListener(revocationListenerId);
            revocationListenerId = 0U;
        }
        if (deps.permissionManager && permissionListenerId != 0U) {
            deps.permissionManager->removeChangeListener(permissionListenerId);
            permissionListenerId = 0U;
        }

        // 1. Stop signaling & discovery first so no new incoming offers arrive
        advertiser.stop();
        signalingServer.stop();

        // 2. Stop & join coordinator event thread
        if (eventThread.joinable()) {
            eventThread.request_stop();
            eventCv.notify_all();
            eventThread.join();
        }
        {
            std::lock_guard<std::mutex> lock(eventMutex);
            eventQueue.clear();
        }

        // 3. Stop & join capture/encode/audio workers
        stopStreamingWorkers();

        // 4. Notify peer disconnect & shut down network/transport handles
        if (dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
            (void)dataMux.sendDisconnectImmediate(0U);
        }
        // Always stop mediaSender (and its PacketPacer thread) strictly BEFORE resetting
        // videoTrack to guarantee zero TX callback UAF / data races on teardown.
        if (mediaSenderInitialized) {
            mediaSender.shutdown();
            mediaSenderInitialized = false;
        }
        {
            std::shared_ptr<network::MediaTrack> trackToClose;
            {
                std::lock_guard<std::mutex> lock(videoTrackMutex);
                trackToClose = std::move(videoTrack);
            }
            if (trackToClose) {
                trackToClose->onRtpPacket(nullptr);
                trackToClose->close();
            }
        }
        dataMux.shutdown();
        {
            std::shared_ptr<network::PeerConnection> pcToClose;
            {
                std::lock_guard<std::mutex> plock(peerMutex);
                pcToClose = std::move(peerConnection);
            }
            if (pcToClose) {
                pcToClose->close();
            }
        }

        // 5. Release remote input injector failsafe & unplug any virtual gamepads
        for (auto& pad : deps.virtualGamepads) {
            if (pad) {
                if (pad->isConnected()) {
                    (void)pad->updateState(input::GamepadStateInput{});
                }
                pad->disconnect();
            }
        }
        deps.virtualGamepads.clear();

        if (deps.inputInjector) {
            deps.inputInjector->releaseAllRemoteInputs();
            deps.inputInjector.reset();
        }
        security::g_remoteInputKilled.store(false, std::memory_order_release);

        // 6. Shut down GPU/media pipeline in strict reverse order
        if (deps.audioCapture) {
            deps.audioCapture->stop();
            deps.audioCapture.reset();
            audioInitialized = false;
        }
        if (deps.audioEncoder) {
            deps.audioEncoder->shutdown();
            deps.audioEncoder.reset();
            audioEncoderInitialized = false;
        }
        if (deps.videoEncoder) {
            deps.videoEncoder->shutdown();
            deps.videoEncoder.reset();
            encoderInitialized = false;
        }
        if (deps.colorProcessor) {
            deps.colorProcessor->shutdown();
            deps.colorProcessor.reset();
            cscInitialized = false;
        }
        if (deps.videoCapture) {
            deps.videoCapture->shutdown();
            deps.videoCapture.reset();
            captureInitialized = false;
        }
        if (deps.gpuContext) {
            deps.gpuContext->shutdown();
            deps.gpuContext.reset();
        }

        const auto cur = stateMachine.currentState();
        if (cur != protocol::SessionState::Idle && cur != protocol::SessionState::Terminated) {
            (void)stateMachine.transitionTo(protocol::SessionState::Terminated,
                                            "HostSession stopped");
        }
    }
};

HostSession::HostSession() : impl_(std::make_unique<Impl>()) {}

HostSession::~HostSession() {
    stop();
}

void HostSession::setStateChangedCallback(StateChangedCallback callback) {
    impl_->stateMachine.setStateChangedCallback(std::move(callback));
}

void HostSession::setNegotiatedCallback(NegotiatedCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onNegotiatedCb = std::move(callback);
}

void HostSession::setNegotiationRejectedCallback(NegotiationRejectedCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onRejectedCb = std::move(callback);
}

void HostSession::setQualityAlertCallback(QualityAlertCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onQualityAlertCb = std::move(callback);
}

void HostSession::updateQualityPolicy(const core::QualityPolicy& policy) noexcept {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->config.qualityPolicy = policy;
    }
    std::lock_guard<std::mutex> rlock(impl_->rateCtrlMutex);
    impl_->rateController.updatePolicy(policy);
}

core::Status HostSession::start(const HostSessionConfig& config, HostSessionDependencies deps) {
    if (impl_->stateMachine.currentState() != protocol::SessionState::Idle) {
        return core::makeError(core::ErrorCode::AlreadyInitialized,
                               "HostSession is not in Idle state");
    }

    if (auto netSt = network::initializeNetworkRuntime(); !netSt.has_value()) {
        return netSt;
    }

    impl_->stopping.store(false, std::memory_order_release);
    impl_->config = config;
    impl_->allowUnattendedTrusted.store(config.allowUnattendedTrusted, std::memory_order_release);
    if (impl_->config.sessionId.isZero()) {
        impl_->config.sessionId = generateDefaultSessionId();
    }
    impl_->deps = std::move(deps);
    impl_->audioEncoderCustom = (impl_->deps.audioEncoder != nullptr);
    impl_->videoCaptureCustom = (impl_->deps.videoCapture != nullptr);

    // 1. Probe hardware encoders first so Optimus/hybrid-GPU topologies can bind WGC + CSC +
    //    NVENC directly onto the single discrete encoder GPU with zero cross-adapter copies.
    if (impl_->deps.encoderCapabilitiesOverride.has_value()) {
        impl_->encoderCaps = *impl_->deps.encoderCapabilitiesOverride;
    } else if (impl_->deps.videoEncoder) {
        impl_->encoderCaps = impl_->deps.videoEncoder->capabilities();
    } else {
        media::EncoderCapabilityRegistry reg;
        auto probed = reg.probeAllAdapters();
        if (probed.has_value()) {
            if (const auto* best = reg.selectBestHardwareEncoder()) {
                impl_->encoderCaps = best->capabilities;
                impl_->preferredEncoderAdapterIdx = best->adapterIndex;
                if (!impl_->deps.videoEncoder) {
                    impl_->deps.videoEncoder = media::createPlatformVideoEncoder(best->vendor);
                }
            }
        }
    }

    // 2. Initialize authoritative Host GpuContext and choose DXGI vs WGC capture backend.
    if (!impl_->deps.displayOverride.has_value() && !impl_->deps.gpuContext) {
        impl_->deps.gpuContext = media::createPlatformGpuContext();
        if (impl_->deps.gpuContext) {
            media::DisplayOutputInfo targetDisp{};
            bool haveTargetDisp = false;
            if (auto dispRes = impl_->deps.gpuContext->enumerateDisplays();
                dispRes.has_value() && !dispRes->empty()) {
                const std::size_t idx =
                    (config.monitorIndex < dispRes->size()) ? config.monitorIndex : 0U;
                targetDisp = (*dispRes)[idx];
                haveTargetDisp = true;
            }

            const bool hybridOptimus =
                haveTargetDisp && impl_->preferredEncoderAdapterIdx.has_value() &&
                (targetDisp.adapterIndex != *impl_->preferredEncoderAdapterIdx) &&
                media::isWindowsGraphicsCaptureSupported();
            const bool useWgc =
                config.targetWindow.valid() ||
                config.captureBackend == media::VideoCaptureBackend::WindowsGraphicsCapture ||
                (config.captureBackend == media::VideoCaptureBackend::Auto && hybridOptimus);

            if (useWgc && media::isWindowsGraphicsCaptureSupported()) {
                const std::uint32_t targetAdapter = impl_->preferredEncoderAdapterIdx.value_or(
                    haveTargetDisp ? targetDisp.adapterIndex : 0U);
                if (auto st = impl_->deps.gpuContext->initializeForAdapter(targetAdapter);
                    !st.has_value()) {
                    impl_->teardownAll();
                    return st;
                }
                impl_->activeCaptureBackend = media::VideoCaptureBackend::WindowsGraphicsCapture;
                if (config.targetWindow.valid()) {
                    if (auto winDisp = media::resolveDisplayForWindow(config.targetWindow);
                        winDisp.has_value()) {
                        targetDisp = *winDisp;
                        haveTargetDisp = true;
                    }
                    std::uint32_t winW = 0U;
                    std::uint32_t winH = 0U;
                    if (media::queryWindowCaptureSize(config.targetWindow, winW, winH)) {
                        targetDisp.width = winW;
                        targetDisp.height = winH;
                    }
                }
                if (haveTargetDisp) {
                    impl_->activeDisplay = targetDisp;
                }
                RP_LOG_INFO(core::LogCategory::Capture,
                            "CAP-004 WGC zero-copy capture selected (hybrid_optimus={}, "
                            "target={}, gpu_adapter='{}', {}x{})",
                            hybridOptimus, config.targetWindow.valid() ? "window" : "monitor",
                            impl_->deps.gpuContext->activeDisplay().adapterName,
                            impl_->activeDisplay.width, impl_->activeDisplay.height);
            } else {
                const std::uint32_t monIdx =
                    haveTargetDisp ? targetDisp.monitorIndex : config.monitorIndex;
                if (auto st = impl_->deps.gpuContext->initializeForMonitor(monIdx);
                    !st.has_value()) {
                    impl_->teardownAll();
                    return st;
                }
                impl_->activeCaptureBackend = media::VideoCaptureBackend::DxgiDesktopDuplication;
                impl_->activeDisplay = impl_->deps.gpuContext->activeDisplay();
            }
        }
    } else if (impl_->deps.displayOverride.has_value()) {
        impl_->activeDisplay = *impl_->deps.displayOverride;
        impl_->activeCaptureBackend =
            (config.targetWindow.valid() ||
             config.captureBackend == media::VideoCaptureBackend::WindowsGraphicsCapture)
                ? media::VideoCaptureBackend::WindowsGraphicsCapture
                : media::VideoCaptureBackend::DxgiDesktopDuplication;
    } else if (impl_->deps.gpuContext && impl_->deps.gpuContext->isInitialized()) {
        impl_->activeDisplay = impl_->deps.gpuContext->activeDisplay();
    } else {
        impl_->activeDisplay.width = 1920U;
        impl_->activeDisplay.height = 1080U;
        impl_->activeDisplay.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    }

    if (!impl_->deps.videoCapture && impl_->deps.gpuContext &&
        impl_->deps.gpuContext->isInitialized()) {
        impl_->deps.videoCapture = media::createPlatformVideoCapture(impl_->activeCaptureBackend);
    }
    if (!impl_->deps.colorProcessor && impl_->deps.gpuContext &&
        impl_->deps.gpuContext->isInitialized()) {
        impl_->deps.colorProcessor = media::createPlatformGpuColorProcessor();
    }
    if (!impl_->deps.audioCapture && impl_->config.enableAudioCapture) {
        impl_->deps.audioCapture = media::createPlatformAudioCapture();
    }

    if (!impl_->deps.permissionManager) {
        impl_->deps.permissionManager =
            std::make_shared<security::PermissionManager>(impl_->config.initialPermissions);
    }
    if (!impl_->deps.inputInjector && impl_->config.enableInputInjection) {
        input::InputInjectorConfig injCfg{};
        injCfg.monitorIndex = impl_->config.monitorIndex;
        injCfg.tryElevationServicePipe = true;
        impl_->deps.inputInjector = input::createPlatformInputInjector(injCfg);
    }
    if (impl_->deps.inputInjector) {
        input::ForegroundGuardConfig fgCfg{};
        fgCfg.enabled = impl_->config.gameFocusGuard;
        fgCfg.targetProcessId = impl_->config.targetGameProcessId;
        auto guard = std::make_shared<input::ForegroundWindowGuard>(fgCfg);
        impl_->deps.inputInjector = std::make_unique<input::GuardedInputInjector>(
            std::move(impl_->deps.inputInjector), impl_->deps.permissionManager, std::move(guard));
    }

    if (impl_->deps.permissionManager) {
        impl_->permissionListenerId = impl_->deps.permissionManager->addChangeListener(
            [this](core::PermissionFlags prev, core::PermissionFlags curr, std::uint32_t epoch) {
                const bool lostKbd =
                    prev.has(core::Permission::Keyboard) && !curr.has(core::Permission::Keyboard);
                const bool lostMouse =
                    prev.has(core::Permission::Mouse) && !curr.has(core::Permission::Mouse);
                if ((lostKbd || lostMouse) && impl_->deps.inputInjector) {
                    std::lock_guard<std::mutex> lock(impl_->inputMutex);
                    impl_->inputReconciler.releaseAll(*impl_->deps.inputInjector);
                }
                if (!prev.has(core::Permission::ViewScreen) &&
                    curr.has(core::Permission::ViewScreen)) {
                    impl_->forceIdrRequested.store(true, std::memory_order_release);
                    if (impl_->deps.videoEncoder) {
                        impl_->deps.videoEncoder->requestIdr();
                    }
                }
                if (impl_->dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
                    (void)impl_->dataMux.sendPermissionUpdate(curr.raw(), epoch);
                }
            });
    }

    // Start serialized event coordinator thread
    impl_->eventThread =
        std::jthread([this](std::stop_token st) { impl_->eventLoop(std::move(st)); });

    // Start TLS 1.3 Direct LAN Signaling Server
    network::LanSignalingServerConfig srvCfg{};
    if (impl_->deps.hostIdentity && impl_->deps.hostIdentity->isValid()) {
        network::applyDeviceIdentity(srvCfg, *impl_->deps.hostIdentity);
        impl_->config.hostDeviceId = impl_->deps.hostIdentity->deviceId();
    } else {
        srvCfg.hostDeviceId = impl_->config.hostDeviceId;
    }
    srvCfg.hostDeviceName = impl_->config.hostDeviceName;
    srvCfg.bindAddress = impl_->config.bindAddress;
    srvCfg.listenPort = impl_->config.signalingListenPort;
    srvCfg.allowLoopback = impl_->config.allowLoopback;

    if (impl_->deps.pairingCodeManager && impl_->deps.hostIdentity) {
        impl_->signalingServer.setPairingHandler([this](const security::PairInitMessage& init) {
            return impl_->handleIncomingPairing(init);
        });
    }

    if (impl_->deps.trustedDeviceStore) {
        impl_->revocationListenerId = impl_->deps.trustedDeviceStore->addRevocationListener(
            [this](const core::DeviceId& revokedId) {
                if (impl_->deps.inputInjector) {
                    std::lock_guard<std::mutex> lock(impl_->inputMutex);
                    impl_->inputReconciler.releaseAll(*impl_->deps.inputInjector);
                }
                Impl::ControlEvent ev{};
                ev.kind = Impl::EventKind::GuestRevoked;
                ev.revokedDeviceId = revokedId;
                impl_->enqueueEvent(std::move(ev));
            });
    }

    if (auto st = impl_->signalingServer.start(srvCfg,
                                               [this](const network::LanSignalingOffer& offer) {
                                                   return impl_->handleIncomingOffer(offer);
                                               });
        !st.has_value()) {
        impl_->teardownAll();
        return st;
    }

    if (impl_->config.enableLanDiscovery) {
        network::LanAdvertiserConfig advCfg{};
        advCfg.deviceId = impl_->config.hostDeviceId;
        advCfg.deviceName = impl_->config.hostDeviceName;
        advCfg.signalingPort = impl_->signalingServer.listeningPort();
        advCfg.capabilityFlags = buildLanCapabilityMask(impl_->encoderCaps, impl_->activeDisplay);
        advCfg.tlsFingerprintSha256 = impl_->signalingServer.tlsFingerprintSha256();
        advCfg.enableMdns = impl_->config.enableMdns;
        advCfg.enableUdpBeacon = impl_->config.enableUdpBeacon;
        advCfg.udpBeaconPort = impl_->config.udpBeaconPort;
        advCfg.announceIntervalMs = 500U;
        advCfg.enableMulticastLoopback = true;
        if (auto st = impl_->advertiser.start(advCfg); !st.has_value()) {
            impl_->teardownAll();
            return st;
        }
    }

    (void)impl_->stateMachine.transitionTo(protocol::SessionState::DiscoveringOrSignaling,
                                           "Host advertising and listening on LAN TLS 1.3");
    return {};
}

core::Status HostSession::reconfigure(const core::QualityPolicy& newPolicy,
                                      std::optional<media::DisplayOutputInfo> newDisplay) {
    if (impl_->stateMachine.currentState() != protocol::SessionState::Streaming) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "HostSession::reconfigure requires Streaming state");
    }
    Impl::ControlEvent ev{};
    ev.kind = Impl::EventKind::UserReconfigure;
    ev.newPolicy = newPolicy;
    ev.newDisplay = std::move(newDisplay);
    impl_->enqueueEvent(std::move(ev));
    return {};
}

core::Status HostSession::switchCaptureTarget(const CaptureTargetSelection& target) {
    const auto cur = impl_->stateMachine.currentState();
    if (cur == protocol::SessionState::Idle || cur == protocol::SessionState::Terminated) {
        return core::makeError(core::ErrorCode::InvalidState,
                               "HostSession::switchCaptureTarget requires active HostSession");
    }
    Impl::ControlEvent ev{};
    ev.kind = Impl::EventKind::CaptureTargetSwitched;
    ev.captureTarget = target;
    ev.switchRequestedAtUs = core::nowUs();
    impl_->enqueueEvent(std::move(ev));
    return {};
}

void HostSession::requestKeyframe() noexcept {
    if (!impl_) {
        return;
    }
    impl_->forceIdrRequested.store(true, std::memory_order_release);
    if (impl_->deps.videoEncoder) {
        impl_->deps.videoEncoder->requestIdr();
    }
}

void HostSession::setActiveGuestPermissions(core::PermissionFlags flags) {
    if (impl_ && impl_->deps.permissionManager) {
        (void)impl_->deps.permissionManager->setPermissions(flags);
    }
}

void HostSession::applyPermissionPreset(security::PermissionPreset preset) {
    if (impl_ && impl_->deps.permissionManager) {
        (void)impl_->deps.permissionManager->applyPreset(preset);
    }
}

void HostSession::setGuestPermissions(const core::DeviceId& guestId, core::PermissionFlags flags) {
    if (impl_ && impl_->deps.permissionManager) {
        (void)impl_->deps.permissionManager->setGuestPermissions(guestId, flags);
    }
}

void HostSession::triggerEmergencyInputKillSwitch() noexcept {
    security::g_remoteInputKilled.store(true, std::memory_order_release);
    if (!impl_) {
        return;
    }

    if (impl_->deps.inputInjector) {
        std::lock_guard<std::mutex> lock(impl_->inputMutex);
        impl_->inputReconciler.releaseAll(*impl_->deps.inputInjector);
    }
    for (auto& pad : impl_->deps.virtualGamepads) {
        if (pad && pad->isConnected()) {
            (void)pad->updateState(input::GamepadStateInput{});
            pad->disconnect();
        }
    }
    if (impl_->deps.permissionManager) {
        (void)impl_->deps.permissionManager->setEmergencyInputKill(true);
    }
    RP_LOG_WARN(core::LogCategory::Security,
                "SEC-005 Emergency remote input kill switch ENGAGED (all remote inputs halted & "
                "released)");
}

void HostSession::clearEmergencyInputKillSwitch() noexcept {
    security::g_remoteInputKilled.store(false, std::memory_order_release);
    if (!impl_) {
        return;
    }
    if (impl_->deps.permissionManager) {
        (void)impl_->deps.permissionManager->setEmergencyInputKill(false);
    }
    RP_LOG_INFO(core::LogCategory::Security,
                "SEC-005 Emergency remote input kill switch CLEARED (remote input resumed per "
                "permission policy)");
}

void HostSession::disconnectActiveGuest(std::string_view reason) noexcept {
    if (!impl_) {
        return;
    }
    impl_->streamingActive.store(false, std::memory_order_release);
    impl_->captureSignal.notifyAll();
    if (impl_->deps.inputInjector) {
        std::lock_guard<std::mutex> lock(impl_->inputMutex);
        impl_->inputReconciler.releaseAll(*impl_->deps.inputInjector);
    }
    impl_->resetActiveGuestSessionToListening(reason, true);
    RP_LOG_INFO(core::LogCategory::Session,
                "Host disconnected active Guest ({}); Host remains online & listening", reason);
}

void HostSession::setAllowUnattendedTrusted(bool allow) noexcept {
    if (impl_) {
        impl_->allowUnattendedTrusted.store(allow, std::memory_order_release);
    }
}

void HostSession::stop() noexcept {
    if (impl_) {
        impl_->teardownAll();
    }
}

protocol::SessionState HostSession::state() const noexcept {
    return impl_ ? impl_->stateMachine.currentState() : protocol::SessionState::Terminated;
}

std::uint16_t HostSession::signalingPort() const noexcept {
    return impl_ ? impl_->signalingServer.listeningPort() : 0U;
}

std::string HostSession::tlsFingerprintSha256() const {
    return impl_ ? impl_->signalingServer.tlsFingerprintSha256() : std::string{};
}

std::optional<media::NegotiatedPipelineConfig> HostSession::negotiatedConfig() const {
    if (!impl_) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->negotiated;
}

HostSessionStats HostSession::stats() const {
    HostSessionStats s{};
    if (!impl_) {
        return s;
    }
    s.state = impl_->stateMachine.currentState();
    s.reconfigureEpoch = impl_->reconfigureEpoch;
    s.framesCaptured = impl_->framesCaptured.load(std::memory_order_relaxed);
    s.framesEncoded = impl_->framesEncoded.load(std::memory_order_relaxed);
    if (impl_->deps.videoCapture) {
        const auto capStats = impl_->deps.videoCapture->stats();
        s.staticFramesSkipped = capStats.staticFramesSkipped;
        s.captureRecoveries = std::max(capStats.recoveryCount,
                                       impl_->captureRecoveries.load(std::memory_order_relaxed));
        s.lastCaptureRecoveryMs = (capStats.lastRecoveryMs > 0.0)
                                      ? capStats.lastRecoveryMs
                                      : static_cast<double>(impl_->lastCaptureRecoveryUs.load(
                                            std::memory_order_relaxed)) /
                                            1000.0;
    } else {
        s.captureRecoveries = impl_->captureRecoveries.load(std::memory_order_relaxed);
        s.lastCaptureRecoveryMs =
            static_cast<double>(impl_->lastCaptureRecoveryUs.load(std::memory_order_relaxed)) /
            1000.0;
    }
    s.captureTargetSwitchCount = impl_->captureTargetSwitchCount.load(std::memory_order_relaxed);
    s.lastCaptureSwitchMs =
        static_cast<double>(impl_->lastCaptureSwitchUs.load(std::memory_order_relaxed)) / 1000.0;
    s.activeCaptureBackend = impl_->activeCaptureBackend;
    s.activeMonitorIndex = impl_->config.monitorIndex;
    s.encodedBytesTotal = impl_->encodedBytesTotal.load(std::memory_order_relaxed);
    s.audioFramesSent = impl_->audioFramesSent.load(std::memory_order_relaxed);
    s.videoFramesSuppressedByPermission =
        impl_->videoFramesSuppressedByPermission.load(std::memory_order_relaxed);
    s.audioFramesMutedByPermission =
        impl_->audioFramesMutedByPermission.load(std::memory_order_relaxed);
    s.inputPacketsDroppedByPermission =
        impl_->inputPacketsDroppedByPermission.load(std::memory_order_relaxed);
    if (impl_->deps.permissionManager) {
        s.activePermissionsMask = impl_->deps.permissionManager->snapshot().raw();
    }
    s.emergencyInputKilled =
        security::g_remoteInputKilled.load(std::memory_order_acquire) ||
        (impl_->deps.permissionManager && impl_->deps.permissionManager->isEmergencyInputKilled());
    s.mailboxDroppedFrames = impl_->captureMailbox.droppedFrameCount();
    s.pliCount = impl_->pliCount.load(std::memory_order_relaxed);
    s.rpiCount = impl_->rpiCount.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> rlock(impl_->rateCtrlMutex);
        s.intraRefreshRecoveries = impl_->rateController.intraRefreshRecoveriesCount();
    }
    s.activeTargetFps = impl_->activeTargetFps.load(std::memory_order_relaxed);
    s.activeThreads = activeThreadCount();
    s.activeResources = activeResourceCount();
    {
        std::shared_ptr<network::PeerConnection> pcCopy;
        {
            std::lock_guard<std::mutex> plock(impl_->peerMutex);
            pcCopy = impl_->peerConnection;
        }
        if (pcCopy) {
            if (const auto pair = pcCopy->selectedCandidatePair(); pair.has_value()) {
                if (pair->isRelayed) {
                    s.transportRoute = TransportRouteKind::TurnRelay;
                } else if (pair->isDirectLan) {
                    s.transportRoute = TransportRouteKind::DirectLanP2P;
                } else {
                    s.transportRoute = TransportRouteKind::DirectWanP2P;
                }
            }
            const auto pcStats = pcCopy->stats();
            if (pcStats.rttMs.has_value()) {
                s.rttMs = *pcStats.rttMs;
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        s.activeGuestDeviceId = impl_->activeGuestDeviceId;
        s.activeGuestName = impl_->activeGuestName;
        s.activeGuestVisualFingerprint = impl_->activeGuestVisualFingerprint;
        s.activeGuestTrusted = impl_->activeGuestTrusted;
        s.sessionStartedAtUs = impl_->sessionStartedAtUs;
        s.lastExplanation = impl_->lastExplanation;
        s.lastQualityAlert = impl_->lastQualityAlert;
        if (impl_->negotiated.has_value()) {
            const auto& vp = impl_->negotiated->videoProfile;
            const char* codecStr = (vp.codec == core::VideoCodec::Av1)
                                       ? "AV1"
                                       : ((vp.codec == core::VideoCodec::Hevc) ? "HEVC" : "H.264");
            const char* chromaStr =
                (vp.colorSpace.chroma == core::ChromaSubsampling::Yuv444) ? "4:4:4" : "4:2:0";
            s.activeCodecSummary = std::string(codecStr) + " " + std::to_string(vp.width) + "x" +
                                   std::to_string(vp.height) + " " +
                                   std::to_string(static_cast<unsigned>(vp.colorSpace.bitDepth)) +
                                   "-bit " + chromaStr;
        }
    }
    return s;
}

std::shared_ptr<security::PermissionManager> HostSession::permissionManager() const noexcept {
    return impl_ ? impl_->deps.permissionManager : nullptr;
}

std::size_t HostSession::activeThreadCount() const noexcept {
    if (!impl_) {
        return 0U;
    }
    std::size_t n = 0U;
    if (impl_->eventThread.joinable()) {
        ++n;
    }
    if (impl_->captureWorker.isRunning()) {
        ++n;
    }
    if (impl_->encodeWorker.isRunning()) {
        ++n;
    }
    return n;
}

std::size_t HostSession::activeResourceCount() const noexcept {
    if (!impl_) {
        return 0U;
    }
    std::size_t n = 0U;
    if (impl_->signalingServer.isRunning()) {
        ++n;
    }
    if (impl_->advertiser.isRunning()) {
        ++n;
    }
    {
        std::lock_guard<std::mutex> plock(impl_->peerMutex);
        if (impl_->peerConnection) {
            ++n;
        }
    }
    {
        std::lock_guard<std::mutex> lock(impl_->videoTrackMutex);
        if (impl_->videoTrack) {
            ++n;
        }
    }
    if (impl_->mediaSenderInitialized) {
        ++n;
    }
    if (impl_->deps.gpuContext) {
        ++n;
    }
    if (impl_->deps.videoCapture) {
        ++n;
    }
    if (impl_->deps.colorProcessor) {
        ++n;
    }
    if (impl_->deps.videoEncoder) {
        ++n;
    }
    if (impl_->deps.audioCapture) {
        ++n;
    }
    if (impl_->deps.inputInjector) {
        ++n;
    }
    n += impl_->deps.virtualGamepads.size();
    return n;
}

} // namespace remoteplay::host
