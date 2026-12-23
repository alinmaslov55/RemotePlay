#include "remoteplay/guest/GuestSession.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/StoppableWorker.hpp"
#include "remoteplay/core/TripleBufferMailbox.hpp"
#include "remoteplay/core/WaitableSignal.hpp"
#include "remoteplay/media/AudioCodecFactory.hpp"
#include "remoteplay/media/AudioRendererFactory.hpp"
#include "remoteplay/media/CaptureMetadataUtils.hpp"
#include "remoteplay/media/SessionFidelityNegotiator.hpp"
#include "remoteplay/media/VideoDecoderFactory.hpp"
#include "remoteplay/media/VideoRendererFactory.hpp"
#include "remoteplay/network/DataChannelMultiplexer.hpp"
#include "remoteplay/network/LanDirectSignaling.hpp"
#include "remoteplay/network/LanDiscovery.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/network/PeerConnection.hpp"
#include "remoteplay/network/RtpMediaTransport.hpp"
#include "remoteplay/security/PairingHandshake.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

namespace remoteplay::guest {

namespace {

constexpr std::uint32_t kDefaultVideoSsrc = 0x52505601U;
constexpr std::size_t kEncodedPacketSlotCount = 4U;

struct EncodedPacketSlot {
    std::vector<std::byte> storage{};
    std::size_t payloadBytes{0U};
    core::VideoCodec codec{core::VideoCodec::Hevc};
    core::ColorSpaceInfo colorSpace{};
    std::uint64_t frameIndex{0U};
    std::int64_t captureTimestampUs{0};
    std::int64_t encodeCompleteTimestampUs{0};
    bool isIdr{false};
};

} // namespace

struct GuestSession::Impl {
    enum class EventKind : std::uint8_t {
        ControlPayload = 1,
        DeadPeer = 2,
    };

    struct ControlEvent {
        EventKind kind{EventKind::ControlPayload};
        std::vector<std::byte> bytes{};
        network::DeadPeerReason deadReason{network::DeadPeerReason::None};
    };

    protocol::SessionStateMachine stateMachine{};
    GuestSessionConfig config{};
    GuestSessionDependencies deps{};

    media::DisplayOutputInfo guestDisplay{};
    media::DecoderCapabilities decoderCaps{};
    core::SessionId activeSessionId{};
    std::optional<protocol::NegotiatedConfigCommit> committed{};
    std::optional<protocol::QualityAlertMessage> lastQualityAlert{};
    std::string lastExplanation{};
    std::uint32_t activeEpoch{0U};

    // Callbacks
    mutable std::mutex cbMutex{};
    ConfigCommittedCallback onCommittedCb{};
    NegotiationRejectedCallback onRejectedCb{};
    CursorVisibilityCallback onCursorVisibilityCb{};
    CursorShapeCallback onCursorShapeCb{};
    PermissionUpdatedCallback onPermissionUpdatedCb{};
    QualityAlertCallback onQualityAlertCb{};
    std::atomic<std::uint32_t> grantedPermissionsMask_{
        core::PermissionFlags::spectatorOnly().raw()};
    std::atomic<bool> hasPermissionUpdate_{false};
    std::uint32_t lastPermissionEpoch_{0U};

    // Snapshot guard
    mutable std::mutex stateMutex{};

    // Networking stack
    network::LanHostBrowser browser{};
    std::unique_ptr<network::PeerConnection> peerConnection{};
    mutable std::mutex videoTrackMutex{};
    std::shared_ptr<network::MediaTrack> videoTrack{};
    network::DataChannelMultiplexer dataMux{};
    network::MediaTransportReceiver mediaReceiver{};
    bool mediaReceiverInitialized{false};
    bool decoderInitialized{false};
    bool rendererInitialized{false};
    bool audioInitialized{false};
    bool audioDecoderInitialized{false};
    bool audioDecoderCustom{false};
    core::AudioProfile activeAudioProfile{};

    // Pre-allocated zero-allocation encoded packet ring (MediaReceiver -> DecodeWorker).
    // Guarded by encodedRingMutex so drop-oldest backpressure on RX + consume on DecodeWorker is
    // strictly race-free (fixes the dual-consumer/dual-producer SPSC violation).
    std::array<EncodedPacketSlot, kEncodedPacketSlotCount> encodedSlots{};
    std::mutex encodedRingMutex{};
    std::condition_variable encodedRingCv{};
    std::array<std::size_t, kEncodedPacketSlotCount> freeRing{};
    std::size_t freeCount{0U};
    std::array<std::size_t, kEncodedPacketSlotCount> readyRing{};
    std::size_t readyHead{0U};
    std::size_t readyCount{0U};

    // Zero-copy Latest-Frame-Wins mailbox (DecodeWorker -> RenderWorker / external UI pull)
    core::TripleBufferMailbox<core::GpuVideoFrame> renderMailbox{};
    core::WaitableSignal renderSignal{};
    std::mutex renderWakeMutex{};
    std::condition_variable renderWakeCv{};
    std::uint64_t renderWakeEpoch{0U};

    core::StoppableWorker decodeWorker{};
    core::StoppableWorker renderWorker{};
    std::atomic<bool> streamingActive{false};

    // Telemetry counters
    std::atomic<std::uint64_t> videoPacketsReceived{0U};
    std::atomic<std::uint64_t> framesDecoded{0U};
    std::atomic<std::uint64_t> framesPresented{0U};
    std::atomic<std::uint64_t> audioFramesRendered{0U};

    // Serialized control coordinator thread
    std::mutex eventMutex{};
    std::condition_variable eventCv{};
    std::deque<ControlEvent> eventQueue{};
    std::jthread eventThread{};
    std::atomic<bool> stopping{false};

    void initEncodedRing(std::size_t maxFrameBytes) {
        std::lock_guard<std::mutex> lock(encodedRingMutex);
        freeCount = 0U;
        readyHead = 0U;
        readyCount = 0U;
        for (std::size_t i = 0U; i < kEncodedPacketSlotCount; ++i) {
            encodedSlots[i].storage.resize(maxFrameBytes);
            encodedSlots[i].payloadBytes = 0U;
            freeRing[freeCount++] = i;
        }
    }

    void pushFreeSlotLocked(std::size_t slotIdx) noexcept {
        if (freeCount < kEncodedPacketSlotCount) {
            freeRing[freeCount++] = slotIdx;
        }
    }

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

    void stopPipelineWorkers() noexcept {
        streamingActive.store(false, std::memory_order_release);
        decodeWorker.requestStop();
        renderWorker.requestStop();
        encodedRingCv.notify_all();
        renderSignal.notifyAll();
        renderWakeCv.notify_all();
        decodeWorker.stopAndJoin();
        renderWorker.stopAndJoin();

        // Reclaim any in-flight encoded slots back to free ring
        std::lock_guard<std::mutex> lock(encodedRingMutex);
        while (readyCount > 0U) {
            const std::size_t idx = readyRing[readyHead];
            readyHead = (readyHead + 1U) % kEncodedPacketSlotCount;
            --readyCount;
            pushFreeSlotLocked(idx);
        }
    }

    void onReassembledVideoFrame(const core::EncodedVideoPacket& frame) {
        if (!streamingActive.load(std::memory_order_acquire)) {
            return;
        }
        if (hasPermissionUpdate_.load(std::memory_order_acquire) &&
            !core::PermissionFlags(grantedPermissionsMask_.load(std::memory_order_acquire))
                 .has(core::Permission::ViewScreen)) {
            return;
        }
        videoPacketsReceived.fetch_add(1U, std::memory_order_relaxed);

        std::size_t slotIdx = 0U;
        {
            std::lock_guard<std::mutex> lock(encodedRingMutex);
            if (freeCount > 0U) {
                slotIdx = freeRing[--freeCount];
            } else if (readyCount > 0U) {
                // Drop oldest queued encoded frame to keep latency bounded under decode stall
                slotIdx = readyRing[readyHead];
                readyHead = (readyHead + 1U) % kEncodedPacketSlotCount;
                --readyCount;
            } else {
                return;
            }

            auto& slot = encodedSlots[slotIdx];
            if (frame.payload.size() > slot.storage.size()) {
                pushFreeSlotLocked(slotIdx);
                RP_LOG_WARN(core::LogCategory::Decode,
                            "Dropped oversized encoded video frame ({} bytes > {} byte ring cap)",
                            frame.payload.size(), slot.storage.size());
                return;
            }
            if (!frame.payload.empty()) {
                std::memcpy(slot.storage.data(), frame.payload.data(), frame.payload.size());
            }
            slot.payloadBytes = frame.payload.size();
            slot.codec = frame.codec;
            slot.colorSpace = frame.colorSpace;
            slot.frameIndex = frame.frameIndex;
            slot.captureTimestampUs = frame.captureTimestampUs;
            slot.encodeCompleteTimestampUs = frame.encodeCompleteTimestampUs;
            slot.isIdr = frame.isIdr;

            const std::size_t tail = (readyHead + readyCount) % kEncodedPacketSlotCount;
            readyRing[tail] = slotIdx;
            ++readyCount;
        }
        encodedRingCv.notify_one();
    }

    void decodeLoop(std::stop_token st) {
        while (!st.stop_requested() && streamingActive.load(std::memory_order_acquire)) {
            // Poll MediaTransportReceiver timeouts every ~1 ms so isolated packet loss exceeding
            // Cauchy RS parity automatically triggers Fast NACK / RPI / PLI recovery.
            if (mediaReceiverInitialized) {
                mediaReceiver.pollTimeouts(core::nowUs());
            }

            std::size_t slotIdx = 0U;
            bool hasSlot = false;
            {
                std::unique_lock<std::mutex> lock(encodedRingMutex);
                if (readyCount == 0U) {
                    encodedRingCv.wait_for(lock, std::chrono::milliseconds(1), [&]() {
                        return st.stop_requested() ||
                               !streamingActive.load(std::memory_order_acquire) || readyCount > 0U;
                    });
                }
                if (st.stop_requested() || !streamingActive.load(std::memory_order_acquire)) {
                    break;
                }
                if (readyCount > 0U) {
                    slotIdx = readyRing[readyHead];
                    readyHead = (readyHead + 1U) % kEncodedPacketSlotCount;
                    --readyCount;
                    hasSlot = true;
                }
            }

            if (!hasSlot) {
                continue;
            }

            const auto& slot = encodedSlots[slotIdx];
            core::EncodedVideoPacket pkt{};
            pkt.payload = std::span<const std::byte>(slot.storage.data(), slot.payloadBytes);
            pkt.codec = slot.codec;
            pkt.colorSpace = slot.colorSpace;
            pkt.frameIndex = slot.frameIndex;
            pkt.captureTimestampUs = slot.captureTimestampUs;
            pkt.encodeCompleteTimestampUs = slot.encodeCompleteTimestampUs;
            pkt.isIdr = slot.isIdr;

            if (deps.videoDecoder) {
                auto decSt = deps.videoDecoder->decode(pkt, [this](const core::GpuVideoFrame& gpu) {
                    framesDecoded.fetch_add(1U, std::memory_order_relaxed);
                    (void)renderMailbox.publish(gpu);
                    renderSignal.notifyOne();
                    {
                        std::lock_guard<std::mutex> wakeLock(renderWakeMutex);
                        ++renderWakeEpoch;
                    }
                    renderWakeCv.notify_one();
                });
                if (!decSt.has_value()) {
                    RP_LOG_WARN(core::LogCategory::Decode, "Guest decode error: {}",
                                decSt.error().message);
                }
            }

            {
                std::lock_guard<std::mutex> lock(encodedRingMutex);
                pushFreeSlotLocked(slotIdx);
            }
        }
    }

    void renderLoop(std::stop_token st) {
        while (!st.stop_requested() && streamingActive.load(std::memory_order_acquire)) {
            const std::uint32_t epoch = renderSignal.currentEpoch();
            if (!renderMailbox.tryAcquireLatest()) {
                renderSignal.waitAfter(epoch, st);
                continue;
            }

            const core::GpuVideoFrame frame = renderMailbox.readSlot();
            if (deps.videoRenderer) {
                media::PresentHints hints{};
                hints.allowTearing = config.qualityPolicy.allowTearingVrr;
                hints.renderOverlayHud = true;
                auto presSt = deps.videoRenderer->present(frame, hints);
                if (presSt.has_value()) {
                    framesPresented.fetch_add(1U, std::memory_order_relaxed);
                    if (deps.audioRenderer && audioInitialized && frame.captureTimestampUs > 0) {
                        deps.audioRenderer->notifyVideoPresentation(frame.captureTimestampUs,
                                                                    core::nowUs());
                    }
                } else {
                    RP_LOG_WARN(core::LogCategory::Render, "Guest present error: {}",
                                presSt.error().message);
                }
            } else {
                framesPresented.fetch_add(1U, std::memory_order_relaxed);
            }
        }
    }

    [[nodiscard]] core::Status sendAck(std::uint32_t epoch, bool ready, std::string_view err = {}) {
        protocol::NegotiatedConfigAck ack{};
        ack.sessionId = activeSessionId;
        ack.reconfigureEpoch = epoch;
        ack.ready = ready;
        ack.errorDetail = std::string(err);

        std::array<std::byte, 768> buf{};
        const std::size_t n = protocol::serializeNegotiatedConfigAck(buf, ack);
        if (n == 0U) {
            return core::makeError(core::ErrorCode::InternalError,
                                   "Failed to serialize NegotiatedConfigAck");
        }
        return dataMux.send(protocol::DataChannelKind::Control,
                            std::span<const std::byte>(buf.data(), n));
    }

    [[nodiscard]] core::NativeGpuDeviceHandle activeGpuDeviceHandle() const noexcept {
        if (deps.externalGpuDevice.valid()) {
            return deps.externalGpuDevice;
        }
        return deps.gpuContext ? deps.gpuContext->nativeDevice() : core::NativeGpuDeviceHandle{};
    }

    [[nodiscard]] core::Status configureGuestPipeline(const protocol::NegotiatedConfigCommit& cfg) {
        const core::NativeGpuDeviceHandle gpuDev = activeGpuDeviceHandle();

        // 1. Hardware Video Decoder (re-initialize cleanly on codec/color change)
        if (deps.videoDecoder) {
            if (decoderInitialized) {
                deps.videoDecoder->shutdown();
                decoderInitialized = false;
            }
            if (auto st = deps.videoDecoder->initialize(gpuDev, cfg.videoProfile.codec,
                                                        cfg.videoProfile.colorSpace);
                !st.has_value()) {
                return st;
            }
            decoderInitialized = true;
        }

        // 2. Flip-Model Video Renderer (skipped when externalRenderPull owns presentation)
        if (!deps.externalRenderPull && deps.videoRenderer) {
            if (!rendererInitialized) {
                const auto rendCfg =
                    media::buildGuestRendererConfig(cfg, guestDisplay, config.qualityPolicy);
                if (auto st = deps.videoRenderer->initialize(deps.windowHandle, gpuDev, rendCfg);
                    !st.has_value()) {
                    return st;
                }
                rendererInitialized = true;
            } else {
                (void)deps.videoRenderer->resize(cfg.videoProfile.width, cfg.videoProfile.height);
            }
        }

        // 3. Audio Decoder + Optional Audio Renderer
        activeAudioProfile = cfg.audioProfile;
        if (!deps.audioDecoder || (!audioDecoderCustom && deps.audioDecoder->capabilities().codec !=
                                                              cfg.audioProfile.codec)) {
            if (deps.audioDecoder) {
                deps.audioDecoder->shutdown();
            }
            deps.audioDecoder = media::createAudioDecoder(cfg.audioProfile.codec);
            audioDecoderInitialized = false;
        }
        if (deps.audioDecoder) {
            if (auto decSt = deps.audioDecoder->initialize(cfg.audioProfile); !decSt.has_value()) {
                return decSt;
            }
            audioDecoderInitialized = true;
        }
        if (deps.audioRenderer) {
            if (audioInitialized) {
                deps.audioRenderer->shutdown();
                audioInitialized = false;
            }
            if (auto st =
                    deps.audioRenderer->initialize(cfg.audioProfile, config.audioExclusiveMode);
                st.has_value()) {
                audioInitialized = true;
            } else {
                audioInitialized = false;
                RP_LOG_WARN(core::LogCategory::Audio,
                            "GuestSession audio playback unavailable (continuing video-only): {}",
                            st.error().message);
                deps.audioRenderer.reset();
            }
        }

        // 4. MediaTransportReceiver (0-RTT Cauchy RS FEC + Fast NACK + RPI/PLI feedback)
        if (!mediaReceiverInitialized) {
            network::MediaTransportReceiverConfig rxCfg{};
            rxCfg.mtuBytes = 1200U;
            rxCfg.maxFrameBytes = config.maxEncodedFrameBytes;
            rxCfg.enableFastNack = true;
            rxCfg.enableArrivalFeedback = true;

            auto st = mediaReceiver.initialize(
                rxCfg,
                [this](const core::EncodedVideoPacket& frame) { onReassembledVideoFrame(frame); },
                [this](const core::AudioFrameView& audio) {
                    if (!streamingActive.load(std::memory_order_acquire)) {
                        return;
                    }
                    if (hasPermissionUpdate_.load(std::memory_order_acquire) &&
                        !core::PermissionFlags(
                             grantedPermissionsMask_.load(std::memory_order_acquire))
                             .has(core::Permission::Audio)) {
                        return;
                    }
                    if (deps.audioDecoder && audioDecoderInitialized) {
                        core::EncodedAudioPacket encPkt{};
                        encPkt.payload = audio.samples;
                        encPkt.format = activeAudioProfile;
                        encPkt.format.codec = audio.format.codec;
                        if (audio.format.codec == core::AudioCodec::RawPcm) {
                            encPkt.format.sampleFormat = audio.format.sampleFormat;
                            encPkt.sampleFrames = 0U;
                        } else {
                            encPkt.sampleFrames = core::audioSamplesPerFrame(
                                encPkt.format.sampleRateHz, encPkt.format.frameDurationUs);
                        }
                        encPkt.captureTimestampUs = audio.captureTimestampUs;
                        (void)deps.audioDecoder->decode(
                            encPkt, [this](const core::AudioFrameView& decoded) {
                                if (deps.audioRenderer && audioInitialized) {
                                    if (deps.audioRenderer->submitFrame(decoded).has_value()) {
                                        audioFramesRendered.fetch_add(1U,
                                                                      std::memory_order_relaxed);
                                    }
                                }
                            });
                    } else if (deps.audioRenderer && audioInitialized) {
                        if (deps.audioRenderer->submitFrame(audio).has_value()) {
                            audioFramesRendered.fetch_add(1U, std::memory_order_relaxed);
                        }
                    }
                },
                [this](std::span<const std::byte> feedbackPkt) {
                    std::shared_ptr<network::MediaTrack> trackCopy;
                    {
                        std::lock_guard<std::mutex> lock(videoTrackMutex);
                        trackCopy = videoTrack;
                    }
                    if (trackCopy && trackCopy->isOpen()) {
                        (void)trackCopy->sendRtpPacket(feedbackPkt);
                    }
                });
            if (!st.has_value()) {
                return st;
            }
            mediaReceiverInitialized = true;
        }

        return {};
    }

    void startPipelineWorkers() {
        streamingActive.store(true, std::memory_order_release);
        if (deps.videoDecoder) {
            if (!deps.externalRenderPull) {
                renderWorker.start("RP-GuestRender", core::ThreadRole::Render,
                                   [this](std::stop_token st) { renderLoop(std::move(st)); });
            }
            decodeWorker.start("RP-GuestDecode", core::ThreadRole::Decode,
                               [this](std::stop_token st) { decodeLoop(std::move(st)); });
        }
    }

    void handleControlEvent(const ControlEvent& ev) {
        switch (ev.kind) {
        case EventKind::ControlPayload: {
            protocol::SessionCommandKind cmdKind{};
            if (!protocol::peekSessionCommandKind(ev.bytes, cmdKind)) {
                return;
            }
            switch (cmdKind) {
            case protocol::SessionCommandKind::HostCapabilitiesOffer: {
                protocol::HostCapabilitiesOffer hostOffer{};
                if (!protocol::parseHostCapabilitiesOffer(ev.bytes, hostOffer)) {
                    return;
                }
                activeSessionId = hostOffer.sessionId;
                if (stateMachine.currentState() == protocol::SessionState::Handshaking) {
                    (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                    "Received HostCapabilitiesOffer");
                }

                const auto resp = media::buildGuestCapabilitiesResponse(
                    hostOffer.sessionId, config.guestDeviceId, guestDisplay, decoderCaps,
                    deps.audioCapabilities, config.qualityPolicy);

                std::array<std::byte, 512> buf{};
                const std::size_t n = protocol::serializeGuestCapabilitiesResponse(buf, resp);
                if (n > 0U) {
                    (void)dataMux.send(protocol::DataChannelKind::Control,
                                       std::span<const std::byte>(buf.data(), n));
                }
                break;
            }
            case protocol::SessionCommandKind::NegotiatedConfigCommit: {
                protocol::NegotiatedConfigCommit commit{};
                if (!protocol::parseNegotiatedConfigCommit(ev.bytes, commit)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    lastExplanation = commit.explanation;
                }

                if (!commit.accepted) {
                    NegotiationRejectedCallback rejCb;
                    {
                        std::lock_guard<std::mutex> lock(cbMutex);
                        rejCb = onRejectedCb;
                    }
                    if (rejCb) {
                        rejCb(commit.explanation);
                    }
                    stopPipelineWorkers();
                    (void)stateMachine.transitionTo(protocol::SessionState::Terminated,
                                                    commit.explanation);
                    return;
                }

                if (stateMachine.currentState() == protocol::SessionState::Streaming) {
                    stopPipelineWorkers();
                    (void)stateMachine.transitionTo(protocol::SessionState::Negotiating,
                                                    "Applying Host mid-session reconfigure");
                }

                if (auto st = configureGuestPipeline(commit); !st.has_value()) {
                    (void)sendAck(commit.reconfigureEpoch, false, st.error().message);
                    (void)stateMachine.transitionTo(protocol::SessionState::Terminated,
                                                    st.error().message);
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(stateMutex);
                    committed = commit;
                    activeEpoch = commit.reconfigureEpoch;
                }

                startPipelineWorkers();
                (void)sendAck(commit.reconfigureEpoch, true);
                (void)stateMachine.transitionTo(protocol::SessionState::Streaming,
                                                "Guest pipeline initialized and streaming");

                ConfigCommittedCallback okCb;
                {
                    std::lock_guard<std::mutex> lock(cbMutex);
                    okCb = onCommittedCb;
                }
                if (okCb) {
                    okCb(commit);
                }
                break;
            }
            default:
                break;
            }
            break;
        }
        case EventKind::DeadPeer: {
            stopPipelineWorkers();
            const auto cur = stateMachine.currentState();
            if (cur == protocol::SessionState::Streaming ||
                cur == protocol::SessionState::Negotiating ||
                cur == protocol::SessionState::Handshaking) {
                if (ev.deadReason == network::DeadPeerReason::HeartbeatTimeout ||
                    ev.deadReason == network::DeadPeerReason::PeerConnectionLost) {
                    (void)stateMachine.transitionTo(protocol::SessionState::Reconnecting,
                                                    network::deadPeerReasonName(ev.deadReason));
                } else {
                    (void)stateMachine.transitionTo(protocol::SessionState::Terminated,
                                                    network::deadPeerReasonName(ev.deadReason));
                }
            }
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

    [[nodiscard]] core::Status initializeDefaults(const GuestSessionConfig& cfg,
                                                  GuestSessionDependencies inDeps) {
        if (auto netSt = network::initializeNetworkRuntime(); !netSt.has_value()) {
            return netSt;
        }

        stopping.store(false, std::memory_order_release);
        config = cfg;
        deps = std::move(inDeps);
        audioDecoderCustom = (deps.audioDecoder != nullptr);
        initEncodedRing(config.maxEncodedFrameBytes);

        if (!deps.displayOverride.has_value() && !deps.gpuContext &&
            !deps.externalGpuDevice.valid()) {
            deps.gpuContext = media::createPlatformGpuContext();
            if (deps.gpuContext) {
                if (auto st = deps.gpuContext->initializeForMonitor(0U); !st.has_value()) {
                    return st;
                }
            }
        }

        if (deps.displayOverride.has_value()) {
            guestDisplay = *deps.displayOverride;
        } else if (deps.gpuContext && deps.gpuContext->isInitialized()) {
            guestDisplay = deps.gpuContext->activeDisplay();
        } else {
            guestDisplay.width = 1920U;
            guestDisplay.height = 1080U;
            guestDisplay.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        }

        const core::NativeGpuDeviceHandle gpuDev = activeGpuDeviceHandle();
        if (deps.decoderCapabilitiesOverride.has_value()) {
            decoderCaps = *deps.decoderCapabilitiesOverride;
        } else if (deps.videoDecoder) {
            decoderCaps = deps.videoDecoder->capabilities();
        } else if (gpuDev.valid()) {
            auto probed = media::probeDecoderCapabilities(gpuDev);
            if (probed.has_value()) {
                decoderCaps = *probed;
            }
        }

        if (!deps.videoDecoder && gpuDev.valid()) {
            media::DecoderOptions decOpts{};
            decOpts.preferredBackend = media::DecoderBackend::Auto;
            decOpts.allowSoftwareFallback = config.qualityPolicy.allowSoftwareFallback;
            deps.videoDecoder = media::createPlatformVideoDecoder(decOpts);
        }

        if (!deps.externalRenderPull && !deps.videoRenderer && deps.windowHandle.valid() &&
            gpuDev.valid()) {
            deps.videoRenderer = media::createPlatformVideoRenderer();
        }
        if (!deps.audioRenderer && config.enableAudioPlayback) {
            deps.audioRenderer = media::createPlatformAudioRenderer();
        }

        return {};
    }

    [[nodiscard]] core::Status
    performLanHandshake(std::string_view hostAddress, std::uint16_t hostPort,
                        std::optional<std::string> expectedTlsFp,
                        std::optional<core::DeviceId> expectedHostDeviceId = std::nullopt) {
        if (auto st =
                stateMachine.transitionTo(protocol::SessionState::Handshaking,
                                          "Starting pinned TLS 1.3 + LanDirectOnly handshake");
            !st.has_value()) {
            return st;
        }

        eventThread = std::jthread([this](std::stop_token st) { eventLoop(std::move(st)); });

        network::PeerConnectionConfig pcCfg{};
        pcCfg.connectionPolicy = network::ConnectionPolicy::LanDirectOnly;
        pcCfg.mtu = 1200U;
        if (deps.guestIdentity && deps.guestIdentity->isValid()) {
            network::applyDeviceIdentity(pcCfg, *deps.guestIdentity);
            config.guestDeviceId = deps.guestIdentity->deviceId();
            if (expectedHostDeviceId.has_value() && expectedTlsFp.has_value() &&
                !expectedTlsFp->empty()) {
                (void)network::pinRemoteDtlsFingerprint(pcCfg, *expectedTlsFp);
            }
        }
        auto pcRes = network::PeerConnection::create(pcCfg);
        if (!pcRes.has_value()) {
            return std::unexpected(std::move(pcRes.error()));
        }
        peerConnection = std::move(*pcRes);

        network::MediaTrackConfig videoCfg{};
        videoCfg.mid = "video";
        videoCfg.isVideo = true;
        videoCfg.direction = network::MediaTrackDirection::SendRecv;
        videoCfg.payloadType = 96U;
        videoCfg.ssrc = kDefaultVideoSsrc;
        videoCfg.codecName = "H265";

        auto trackRes = peerConnection->addMediaTrack(videoCfg);
        if (!trackRes.has_value()) {
            return std::unexpected(std::move(trackRes.error()));
        }
        {
            std::lock_guard<std::mutex> lock(videoTrackMutex);
            videoTrack = *trackRes;
        }
        (*trackRes)->onRtpPacket([this](std::span<const std::byte> rtpPkt) {
            if (mediaReceiverInitialized) {
                mediaReceiver.onIncomingPacket(rtpPkt);
            }
        });

        network::DataChannelMuxConfig muxCfg{};
        muxCfg.isInitiator = true;
        muxCfg.heartbeat.enabled = true;
        muxCfg.heartbeat.runBackgroundMonitor = config.enableHeartbeatMonitor;
        muxCfg.heartbeat.deadTimeoutMs = config.heartbeatDeadTimeoutMs;

        dataMux.onControlMessage([this](std::span<const std::byte> payload) {
            ControlEvent ev{};
            ev.kind = EventKind::ControlPayload;
            ev.bytes.assign(payload.begin(), payload.end());
            enqueueEvent(std::move(ev));
        });
        dataMux.onCursorVisibilityReceived([this](const protocol::CursorVisibilityMessage& msg) {
            CursorVisibilityCallback cb;
            {
                std::lock_guard<std::mutex> lock(cbMutex);
                cb = onCursorVisibilityCb;
            }
            if (cb) {
                cb(msg.visible);
            }
        });
        dataMux.onCursorShapeReceived([this](const protocol::CursorShapeMessage& msg) {
            CursorShapeCallback cb;
            {
                std::lock_guard<std::mutex> lock(cbMutex);
                cb = onCursorShapeCb;
            }
            if (!cb) {
                return;
            }
            const std::size_t pixelCount =
                static_cast<std::size_t>(msg.width) * static_cast<std::size_t>(msg.height);
            if (pixelCount == 0U ||
                pixelCount > (media::kMaxCursorDimension * media::kMaxCursorDimension)) {
                return;
            }
            core::CursorShapeData shape{};
            shape.width = msg.width;
            shape.height = msg.height;
            shape.hotspotX = msg.hotspotX;
            shape.hotspotY = msg.hotspotY;
            shape.type = static_cast<core::CursorShapeType>(msg.shapeType);
            shape.shapeHash = msg.shapeHash;
            shape.bgraPixels.resize(pixelCount * 4U);

            bool ok = false;
            if (msg.encoding == protocol::CursorShapeEncoding::RleBgra) {
                ok = media::rleDecodeCursorBgra(msg.payload, pixelCount, shape.bgraPixels);
            } else if (msg.payload.size() == shape.bgraPixels.size()) {
                std::memcpy(shape.bgraPixels.data(), msg.payload.data(), shape.bgraPixels.size());
                ok = true;
            }
            if (ok) {
                cb(shape);
            }
        });
        dataMux.onPermissionUpdateReceived([this](const protocol::PermissionUpdateMessage& msg) {
            PermissionUpdatedCallback cb;
            core::PermissionFlags nextFlags(msg.permissionMask);
            {
                std::lock_guard<std::mutex> lock(cbMutex);
                if (hasPermissionUpdate_.load(std::memory_order_relaxed) &&
                    msg.epoch < lastPermissionEpoch_) {
                    return;
                }
                lastPermissionEpoch_ = msg.epoch;
                grantedPermissionsMask_.store(nextFlags.raw(), std::memory_order_release);
                hasPermissionUpdate_.store(true, std::memory_order_release);
                cb = onPermissionUpdatedCb;
            }
            if (cb) {
                cb(nextFlags);
            }
        });
        dataMux.onQualityAlertReceived([this](const protocol::QualityAlertMessage& alert) {
            {
                std::lock_guard<std::mutex> lock(stateMutex);
                lastQualityAlert = alert;
            }
            QualityAlertCallback cb;
            {
                std::lock_guard<std::mutex> lock(cbMutex);
                cb = onQualityAlertCb;
            }
            if (cb) {
                cb(alert);
            }
        });
        dataMux.onDeadPeer([this](network::DeadPeerReason reason) {
            ControlEvent ev{};
            ev.kind = EventKind::DeadPeer;
            ev.deadReason = reason;
            enqueueEvent(std::move(ev));
        });

        if (auto st = dataMux.attachToPeerConnection(*peerConnection, muxCfg); !st.has_value()) {
            return st;
        }

        auto offerRes = network::gatherLanDirectOffer(*peerConnection, 400U);
        if (!offerRes.has_value()) {
            return std::unexpected(std::move(offerRes.error()));
        }

        network::LanSignalingOffer lanOffer{};
        lanOffer.guestDeviceId = config.guestDeviceId;
        lanOffer.guestDeviceName = config.guestDeviceName;
        lanOffer.offerSdp = std::move(offerRes->description);
        lanOffer.hostCandidates = std::move(offerRes->hostCandidates);

        if (deps.guestIdentity && deps.guestIdentity->isValid() &&
            expectedHostDeviceId.has_value() && !expectedHostDeviceId->isZero()) {
            auto proofRes = security::PairingHandshake::createTrustedReconnectProof(
                *deps.guestIdentity, *expectedHostDeviceId);
            if (!proofRes.has_value()) {
                return std::unexpected(std::move(proofRes.error()));
            }
            lanOffer.reconnectProof = std::move(*proofRes);
        }

        network::LanSignalingClientConfig cliCfg{};
        cliCfg.hostAddress = std::string(hostAddress);
        cliCfg.hostPort = hostPort;
        cliCfg.connectTimeoutMs = 2000U;
        cliCfg.ioTimeoutMs = 35000U;
        cliCfg.cancelFlag = config.cancelConnectFlag;
        cliCfg.expectedHostTlsFingerprintSha256 = std::move(expectedTlsFp);

        auto ansRes = network::LanDirectSignalingClient::exchangeOffer(cliCfg, lanOffer);
        if (!ansRes.has_value()) {
            return std::unexpected(std::move(ansRes.error()));
        }
        if (!ansRes->accepted) {
            const core::ErrorCode err =
                (ansRes->rejectReason.find("PermissionDenied") != std::string::npos)
                    ? core::ErrorCode::PermissionDenied
                    : core::ErrorCode::ConnectionRefused;
            return core::makeError(err, ansRes->rejectReason);
        }

        if (auto st = peerConnection->setRemoteDescription(ansRes->answerSdp); !st.has_value()) {
            return st;
        }
        for (const auto& cand : ansRes->hostCandidates) {
            (void)peerConnection->addRemoteCandidate(cand);
        }

        return {};
    }

    void teardownAll() noexcept {
        stopping.store(true, std::memory_order_release);

        // 1. Stop discovery browser first
        browser.stop();

        // 2. Detach inbound media track callback, stop workers, then shut down
        // MediaTransportReceiver
        {
            std::lock_guard<std::mutex> lock(videoTrackMutex);
            if (videoTrack) {
                videoTrack->onRtpPacket(nullptr);
            }
        }
        // 3. Stop & join serialized control coordinator thread
        if (eventThread.joinable()) {
            eventThread.request_stop();
            eventCv.notify_all();
            eventThread.join();
        }
        {
            std::lock_guard<std::mutex> lock(eventMutex);
            eventQueue.clear();
        }

        // 4. Stop & join Render + Decode pipeline workers (stops pollTimeouts calls first)
        stopPipelineWorkers();

        if (mediaReceiverInitialized) {
            mediaReceiver.shutdown();
            mediaReceiverInitialized = false;
        }

        // 5. Notify Host disconnect & tear down network handles
        if (dataMux.isChannelOpen(protocol::DataChannelKind::Control)) {
            (void)dataMux.sendDisconnectImmediate(0U);
        }
        {
            std::shared_ptr<network::MediaTrack> trackToClose;
            {
                std::lock_guard<std::mutex> lock(videoTrackMutex);
                trackToClose = std::move(videoTrack);
            }
            if (trackToClose) {
                trackToClose->close();
            }
        }
        dataMux.shutdown();
        if (peerConnection) {
            peerConnection->close();
            peerConnection.reset();
        }

        // 6. Shut down audio, renderer, decoder, GPU context in reverse dependency order
        if (deps.audioRenderer) {
            deps.audioRenderer->shutdown();
            deps.audioRenderer.reset();
            audioInitialized = false;
        }
        if (deps.audioDecoder) {
            deps.audioDecoder->shutdown();
            deps.audioDecoder.reset();
            audioDecoderInitialized = false;
        }
        if (deps.videoRenderer) {
            deps.videoRenderer->shutdown();
            deps.videoRenderer.reset();
            rendererInitialized = false;
        }
        if (deps.videoDecoder) {
            deps.videoDecoder->shutdown();
            deps.videoDecoder.reset();
            decoderInitialized = false;
        }
        if (deps.gpuContext) {
            deps.gpuContext->shutdown();
            deps.gpuContext.reset();
        }

        const auto cur = stateMachine.currentState();
        if (cur != protocol::SessionState::Idle && cur != protocol::SessionState::Terminated) {
            (void)stateMachine.transitionTo(protocol::SessionState::Terminated,
                                            "GuestSession stopped");
        }
    }
};

GuestSession::GuestSession() : impl_(std::make_unique<Impl>()) {}

GuestSession::~GuestSession() {
    stop();
}

void GuestSession::setStateChangedCallback(StateChangedCallback callback) {
    impl_->stateMachine.setStateChangedCallback(std::move(callback));
}

void GuestSession::setConfigCommittedCallback(ConfigCommittedCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onCommittedCb = std::move(callback);
}

void GuestSession::setNegotiationRejectedCallback(NegotiationRejectedCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onRejectedCb = std::move(callback);
}

void GuestSession::setCursorVisibilityCallback(CursorVisibilityCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onCursorVisibilityCb = std::move(callback);
}

void GuestSession::setCursorShapeCallback(CursorShapeCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onCursorShapeCb = std::move(callback);
}

void GuestSession::setPermissionUpdatedCallback(PermissionUpdatedCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onPermissionUpdatedCb = std::move(callback);
}

void GuestSession::setQualityAlertCallback(QualityAlertCallback callback) {
    std::lock_guard<std::mutex> lock(impl_->cbMutex);
    impl_->onQualityAlertCb = std::move(callback);
}

core::Status
GuestSession::connectViaLanDiscovery(const GuestSessionConfig& config,
                                     GuestSessionDependencies deps,
                                     std::optional<core::DeviceId> expectedHostDeviceId) {
    if (impl_->stateMachine.currentState() != protocol::SessionState::Idle) {
        return core::makeError(core::ErrorCode::AlreadyInitialized,
                               "GuestSession is not in Idle state");
    }

    if (auto st = impl_->initializeDefaults(config, std::move(deps)); !st.has_value()) {
        impl_->teardownAll();
        return st;
    }

    (void)impl_->stateMachine.transitionTo(protocol::SessionState::DiscoveringOrSignaling,
                                           "Browsing LAN Hosts via mDNS / UDP multicast");

    std::mutex discMutex;
    std::condition_variable discCv;
    std::optional<network::DiscoveredLanHost> targetHost;

    impl_->browser.onHostDiscovered([&](const network::DiscoveredLanHost& h) {
        if (expectedHostDeviceId.has_value() && h.deviceId != *expectedHostDeviceId) {
            return;
        }
        std::lock_guard<std::mutex> lock(discMutex);
        if (!targetHost.has_value()) {
            targetHost = h;
            discCv.notify_all();
        }
    });

    network::LanBrowserConfig brCfg{};
    brCfg.localDeviceId = config.guestDeviceId;
    brCfg.enableMdns = config.enableMdns;
    brCfg.enableUdpBeacon = config.enableUdpBeacon;
    brCfg.udpBeaconPort = config.udpBeaconPort;
    brCfg.probeIntervalMs = 200U;

    if (auto st = impl_->browser.start(brCfg); !st.has_value()) {
        impl_->teardownAll();
        return st;
    }

    {
        std::unique_lock<std::mutex> lock(discMutex);
        discCv.wait_for(lock, std::chrono::milliseconds(config.discoveryTimeoutMs),
                        [&]() { return targetHost.has_value(); });
    }
    impl_->browser.stop();
    impl_->browser.onHostDiscovered(nullptr);

    if (!targetHost.has_value()) {
        impl_->teardownAll();
        return core::makeError(core::ErrorCode::Timeout,
                               "Timed out discovering LAN Host via mDNS / UDP multicast");
    }

    auto hs = impl_->performLanHandshake(targetHost->address, targetHost->signalingPort,
                                         targetHost->tlsFingerprintSha256, targetHost->deviceId);
    if (!hs.has_value()) {
        impl_->teardownAll();
        return hs;
    }
    return {};
}

core::Result<security::DevicePublicIdentity> GuestSession::pairDirect(
    std::string_view hostAddress, std::uint16_t hostPort,
    std::optional<std::string> expectedHostTlsFingerprint, std::string_view pairingCode,
    const security::DeviceIdentity& guestIdentity, std::string_view guestDeviceName) {
    auto stateRes =
        security::PairingHandshake::beginGuestPairing(guestIdentity, guestDeviceName, pairingCode);
    if (!stateRes.has_value()) {
        return std::unexpected(std::move(stateRes.error()));
    }

    network::LanSignalingClientConfig cliCfg{};
    cliCfg.hostAddress = std::string(hostAddress);
    cliCfg.hostPort = hostPort;
    cliCfg.expectedHostTlsFingerprintSha256 = std::move(expectedHostTlsFingerprint);

    auto respRes =
        network::LanDirectSignalingClient::exchangePairing(cliCfg, stateRes->initMessage);
    if (!respRes.has_value()) {
        return std::unexpected(std::move(respRes.error()));
    }

    return security::PairingHandshake::completeGuestPairing(*stateRes, *respRes);
}

core::Status GuestSession::connectDirect(const GuestSessionConfig& config,
                                         std::string_view hostAddress, std::uint16_t hostPort,
                                         std::optional<std::string> expectedTlsFingerprint,
                                         GuestSessionDependencies deps,
                                         std::optional<core::DeviceId> expectedHostDeviceId) {
    if (impl_->stateMachine.currentState() != protocol::SessionState::Idle) {
        return core::makeError(core::ErrorCode::AlreadyInitialized,
                               "GuestSession is not in Idle state");
    }
    if (auto st = impl_->initializeDefaults(config, std::move(deps)); !st.has_value()) {
        impl_->teardownAll();
        return st;
    }
    auto hs = impl_->performLanHandshake(hostAddress, hostPort, std::move(expectedTlsFingerprint),
                                         expectedHostDeviceId);
    if (!hs.has_value()) {
        impl_->teardownAll();
        return hs;
    }
    return {};
}

core::Status GuestSession::requestReconfigure(const core::QualityPolicy& newPolicy) {
    if (impl_->stateMachine.currentState() != protocol::SessionState::Streaming) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "GuestSession::requestReconfigure requires Streaming state");
    }
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        impl_->config.qualityPolicy = newPolicy;
    }
    protocol::ReconfigureRequest req{};
    req.sessionId = impl_->activeSessionId;
    req.requestedEpoch = impl_->activeEpoch + 1U;
    req.requestIdrOnly = false;
    req.requestedPolicy = newPolicy;

    std::array<std::byte, 128> buf{};
    const std::size_t n = protocol::serializeReconfigureRequest(buf, req);
    if (n == 0U) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize ReconfigureRequest");
    }
    return impl_->dataMux.send(protocol::DataChannelKind::Control,
                               std::span<const std::byte>(buf.data(), n));
}

core::Status GuestSession::requestKeyframe() {
    if (impl_->stateMachine.currentState() != protocol::SessionState::Streaming) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "GuestSession::requestKeyframe requires Streaming state");
    }
    protocol::ReconfigureRequest req{};
    req.sessionId = impl_->activeSessionId;
    req.requestedEpoch = impl_->activeEpoch;
    req.requestIdrOnly = true;
    req.requestedPolicy = impl_->config.qualityPolicy;

    std::array<std::byte, 128> buf{};
    const std::size_t n = protocol::serializeReconfigureRequest(buf, req);
    if (n == 0U) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to serialize Keyframe ReconfigureRequest");
    }
    return impl_->dataMux.send(protocol::DataChannelKind::Control,
                               std::span<const std::byte>(buf.data(), n));
}

core::Status GuestSession::sendInputPacket(const protocol::InputWirePacket& packet) {
    if (!impl_ || impl_->stateMachine.currentState() != protocol::SessionState::Streaming) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestSession input requires Streaming state");
    }
    const bool isRealtime = std::holds_alternative<protocol::MouseMoveRelMessage>(packet) ||
                            std::holds_alternative<protocol::MouseMoveAbsMessage>(packet);
    const auto channel = isRealtime ? protocol::DataChannelKind::InputRealtime
                                    : protocol::DataChannelKind::InputReliable;
    std::array<std::byte, protocol::kMaxInputWirePacketBytes> buf{};
    const std::size_t n = protocol::serializeInputPacket(buf, packet);
    if (n == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Failed to serialize InputWirePacket");
    }
    return impl_->dataMux.send(channel, std::span<const std::byte>(buf.data(), n));
}

core::Status GuestSession::sendRawInputBytes(protocol::DataChannelKind channel,
                                             std::span<const std::byte> bytes) {
    if (!impl_ || impl_->stateMachine.currentState() != protocol::SessionState::Streaming) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestSession input requires Streaming state");
    }
    return impl_->dataMux.send(channel, bytes);
}

bool GuestSession::tryAcquireLatestDecodedFrame(core::GpuVideoFrame& out) noexcept {
    if (!impl_) {
        return false;
    }
    if (!impl_->renderMailbox.tryAcquireLatest()) {
        return false;
    }
    out = impl_->renderMailbox.readSlot();
    if (impl_->deps.audioRenderer && impl_->audioInitialized && out.captureTimestampUs > 0) {
        impl_->deps.audioRenderer->notifyVideoPresentation(out.captureTimestampUs, core::nowUs());
    }
    return true;
}

bool GuestSession::waitForDecodedFrame(std::uint32_t timeoutMs) noexcept {
    if (!impl_ || !impl_->streamingActive.load(std::memory_order_acquire)) {
        return false;
    }
    if (impl_->renderMailbox.hasUnreadFrame()) {
        return true;
    }
    std::unique_lock<std::mutex> lock(impl_->renderWakeMutex);
    const std::uint64_t seenEpoch = impl_->renderWakeEpoch;
    return impl_->renderWakeCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&]() {
        return !impl_->streamingActive.load(std::memory_order_acquire) ||
               impl_->renderWakeEpoch != seenEpoch || impl_->renderMailbox.hasUnreadFrame();
    });
}

void GuestSession::stop() noexcept {
    if (impl_) {
        impl_->teardownAll();
    }
}

protocol::SessionState GuestSession::state() const noexcept {
    return impl_ ? impl_->stateMachine.currentState() : protocol::SessionState::Terminated;
}

std::optional<protocol::NegotiatedConfigCommit> GuestSession::activeCommit() const {
    if (!impl_) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(impl_->stateMutex);
    return impl_->committed;
}

core::PermissionFlags GuestSession::grantedPermissions() const noexcept {
    if (!impl_) {
        return core::PermissionFlags::none();
    }
    return core::PermissionFlags(impl_->grantedPermissionsMask_.load(std::memory_order_acquire));
}

GuestSessionStats GuestSession::stats() const {
    GuestSessionStats s{};
    if (!impl_) {
        return s;
    }
    s.state = impl_->stateMachine.currentState();
    s.reconfigureEpoch = impl_->activeEpoch;
    s.videoPacketsReceived = impl_->videoPacketsReceived.load(std::memory_order_relaxed);
    if (impl_->peerConnection) {
        const auto pcStats = impl_->peerConnection->stats();
        s.bytesReceivedTotal = pcStats.bytesReceived;
        if (pcStats.rttMs.has_value()) {
            s.rttMs = *pcStats.rttMs;
        }
    }
    s.framesDecoded = impl_->framesDecoded.load(std::memory_order_relaxed);
    s.framesPresented = impl_->framesPresented.load(std::memory_order_relaxed);
    s.audioFramesRendered = impl_->audioFramesRendered.load(std::memory_order_relaxed);
    s.renderMailboxDrops = impl_->renderMailbox.droppedFrameCount();
    s.activeThreads = activeThreadCount();
    s.activeResources = activeResourceCount();
    if (impl_->deps.audioRenderer && impl_->audioInitialized) {
        s.audioRendererStats = impl_->deps.audioRenderer->stats();
    }
    {
        std::lock_guard<std::mutex> lock(impl_->stateMutex);
        s.lastExplanation = impl_->lastExplanation;
        s.lastQualityAlert = impl_->lastQualityAlert;
    }
    return s;
}

std::size_t GuestSession::activeThreadCount() const noexcept {
    if (!impl_) {
        return 0U;
    }
    std::size_t n = 0U;
    if (impl_->eventThread.joinable()) {
        ++n;
    }
    if (impl_->decodeWorker.isRunning()) {
        ++n;
    }
    if (impl_->renderWorker.isRunning()) {
        ++n;
    }
    return n;
}

std::size_t GuestSession::activeResourceCount() const noexcept {
    if (!impl_) {
        return 0U;
    }
    std::size_t n = 0U;
    if (impl_->browser.isRunning()) {
        ++n;
    }
    if (impl_->peerConnection) {
        ++n;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->videoTrackMutex);
        if (impl_->videoTrack) {
            ++n;
        }
    }
    if (impl_->mediaReceiverInitialized) {
        ++n;
    }
    if (impl_->deps.gpuContext) {
        ++n;
    }
    if (impl_->deps.videoDecoder) {
        ++n;
    }
    if (impl_->deps.videoRenderer) {
        ++n;
    }
    if (impl_->deps.audioRenderer) {
        ++n;
    }
    return n;
}

} // namespace remoteplay::guest
