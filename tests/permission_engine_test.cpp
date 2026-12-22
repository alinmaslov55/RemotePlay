#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/core/Permissions.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/security/PermissionManager.hpp"
#include "remoteplay/ui/GuestStreamViewport.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "test_alloc_tracker.hpp"

namespace remoteplay::security {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] core::DeviceId makeDeviceId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 37U) + static_cast<std::uint8_t>(i * 11U));
    }
    return core::DeviceId(raw);
}

[[nodiscard]] media::EncoderCapabilities makeMockEncoderCaps() noexcept {
    media::EncoderCapabilities caps{};
    caps.hevc = media::CodecCapabilities{
        .supported = true,
        .supports444 = true,
        .supports10Bit = true,
        .supportsBitExactLossless = true,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 3840U,
        .maxHeight = 2160U,
        .maxFps = 120U,
    };
    caps.h264 = caps.hevc;
    caps.syncAggregatesFromCodecs();
    return caps;
}

[[nodiscard]] media::DecoderCapabilities makeMockDecoderCaps() noexcept {
    media::DecoderCapabilities caps{};
    caps.activeBackend = media::DecoderBackend::NvdecCuda;
    caps.isHardwareAccelerated = true;
    caps.supportsH264 = true;
    caps.supportsHevc = true;
    caps.supports444 = true;
    caps.supportsH264_444 = true;
    caps.supportsHevc_444 = true;
    caps.supports10Bit = true;
    caps.supportsBitExactLossless = true;
    caps.maxWidth = 3840U;
    caps.maxHeight = 2160U;
    return caps;
}

class FastVideoCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        initialized_.store(true, std::memory_order_release);
        return {};
    }
    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        if (!initialized_.load(std::memory_order_acquire)) {
            return core::makeError(core::ErrorCode::NotInitialized, "stopped");
        }
        std::this_thread::sleep_for(2ms);
        const std::uint64_t idx = ++seq_;
        core::GpuVideoFrame f{};
        f.frameIndex = idx;
        f.captureTimestampUs = core::nowUs();
        f.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        f.surface.texture = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000U + idx));
        return std::optional<core::GpuVideoFrame>(f);
    }
    void releaseFrame() noexcept override {}
    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {
        initialized_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> initialized_{false};
    std::atomic<std::uint64_t> seq_{0U};
};

class FastColorProcessor final : public media::IGpuColorProcessor {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::ColorProcessConfig&) override {
        return {};
    }
    core::Result<media::ProcessedGpuFrame> process(const core::GpuVideoFrame& input) override {
        return media::ProcessedGpuFrame{.frame = input, .bypassedShader = true};
    }
    core::Status reconfigure(const media::ColorProcessConfig&) override {
        return {};
    }
    double lastGpuExecutionTimeUs() const noexcept override {
        return 0.0;
    }
    void shutdown() noexcept override {}
};

class FastVideoEncoder final : public media::IVideoEncoder {
public:
    explicit FastVideoEncoder(std::shared_ptr<std::atomic<std::uint64_t>> idrCounter)
        : idrCounter_(std::move(idrCounter)) {}

    core::Status initialize(core::NativeGpuDeviceHandle, const core::VideoProfile& p) override {
        profile_ = p;
        buf_.resize(1024U, std::byte{0x5AU});
        return {};
    }
    media::EncoderCapabilities capabilities() const noexcept override {
        return makeMockEncoderCaps();
    }
    core::Status encode(const core::GpuVideoFrame& frame, const media::EncodeHints& hints,
                        media::EncodedPacketCallback onPacket) override {
        const bool isIdr = hints.forceIdr || (frame.frameIndex == 1U);
        if (isIdr && idrCounter_) {
            idrCounter_->fetch_add(1U, std::memory_order_relaxed);
        }
        core::EncodedVideoPacket pkt{};
        pkt.payload = buf_;
        pkt.codec = profile_.codec;
        pkt.colorSpace = profile_.colorSpace;
        pkt.frameIndex = frame.frameIndex;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.isIdr = isIdr;
        onPacket(pkt);
        return {};
    }
    core::Status reconfigure(const core::VideoProfile& p) override {
        profile_ = p;
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}

private:
    core::VideoProfile profile_{};
    std::vector<std::byte> buf_{};
    std::shared_ptr<std::atomic<std::uint64_t>> idrCounter_{};
};

class FastAudioCapture final : public media::IAudioCapture {
public:
    core::Status initialize(const media::AudioCaptureConfig& cfg) override {
        profile_ = cfg.profile;
        return {};
    }
    core::Status start(media::AudioFrameCallback onFrame) override {
        running_.store(true, std::memory_order_release);
        worker_ = std::jthread([this, cb = std::move(onFrame)](std::stop_token st) {
            std::array<std::byte, 960> pcm{}; // 5 ms 48 kHz stereo int16 = 240*4 bytes
            while (!st.stop_requested() && running_.load(std::memory_order_acquire)) {
                core::AudioFrameView view{};
                view.samples = pcm;
                view.format = profile_;
                view.sampleFrames = 240U;
                view.captureTimestampUs = core::nowUs();
                if (cb) {
                    cb(view);
                }
                std::this_thread::sleep_for(4ms);
            }
        });
        return {};
    }
    void stop() noexcept override {
        running_.store(false, std::memory_order_release);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }
    media::AudioCaptureStats stats() const noexcept override {
        return {};
    }
    core::AudioProfile activeProfile() const noexcept override {
        return profile_;
    }
    bool isRunning() const noexcept {
        return running_.load(std::memory_order_acquire);
    }

private:
    core::AudioProfile profile_{};
    std::atomic<bool> running_{false};
    std::jthread worker_{};
};

class FastVideoDecoder final : public media::IVideoDecoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo& cs) override {
        cs_ = cs;
        return {};
    }
    media::DecoderCapabilities capabilities() const noexcept override {
        return makeMockDecoderCaps();
    }
    core::Status decode(const core::EncodedVideoPacket& pkt,
                        media::DecodedFrameCallback onDecoded) override {
        core::GpuVideoFrame f{};
        f.frameIndex = pkt.frameIndex;
        f.captureTimestampUs = pkt.captureTimestampUs;
        f.colorSpace = cs_;
        f.surface.texture = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x4000U));
        onDecoded(f);
        return {};
    }
    void reset() noexcept override {}
    void shutdown() noexcept override {}

private:
    core::ColorSpaceInfo cs_{};
};

class FastVideoRenderer final : public media::IVideoRenderer {
public:
    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }
    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }
    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        ++presented;
        return {};
    }
    core::Status presentBlank(const media::PresentHints&) override {
        return {};
    }
    core::Status setExclusiveFullscreen(bool) override {
        return {};
    }
    void updateCursor(const core::CursorMetadata&) noexcept override {}
    media::RendererStats stats() const noexcept override {
        return {};
    }
    void shutdown() noexcept override {}
    std::atomic<std::uint64_t> presented{0U};
};

struct InputSpyCounters {
    std::atomic<std::uint64_t> keys{0U};
    std::atomic<std::uint64_t> mouseMoves{0U};
    std::atomic<std::uint64_t> releases{0U};
    std::atomic<std::int64_t> lastReleaseTimestampUs{0};
};

class SpyHostInputInjector final : public input::IInputInjector {
public:
    explicit SpyHostInputInjector(std::shared_ptr<InputSpyCounters> c) : c_(std::move(c)) {}

    core::Status keyDown(std::uint16_t, bool) override {
        c_->keys.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    core::Status keyUp(std::uint16_t, bool) override {
        return {};
    }
    core::Status mouseMoveRelative(std::int32_t, std::int32_t) override {
        c_->mouseMoves.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    core::Status mouseMoveAbsolute(std::uint16_t, std::uint16_t, std::uint32_t) override {
        c_->mouseMoves.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    core::Status mouseButton(input::MouseButton, bool) override {
        c_->mouseMoves.fetch_add(1U, std::memory_order_relaxed);
        return {};
    }
    core::Status mouseWheel(std::int16_t, std::int16_t) override {
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        c_->lastReleaseTimestampUs.store(core::nowUs(), std::memory_order_release);
        c_->releases.fetch_add(1U, std::memory_order_acq_rel);
    }

private:
    std::shared_ptr<InputSpyCounters> c_;
};

TEST(PermissionEngineTest, PerGuestPolicies_Presets_And_DefaultOffClipboardVoice) {
    // 1. Canonical presets all enforce Clipboard = OFF, Voice = OFF by default
    const auto coop = flagsForPreset(PermissionPreset::CoOpGaming);
    const auto full = flagsForPreset(PermissionPreset::FullRemoteGaming);
    const auto spec = flagsForPreset(PermissionPreset::SpectatorOnly);
    const auto admin = flagsForPreset(PermissionPreset::RemoteAdmin);

    for (const auto p : {coop, full, spec, admin}) {
        EXPECT_FALSE(p.has(core::Permission::Clipboard));
        EXPECT_FALSE(p.has(core::Permission::Voice));
        EXPECT_TRUE(p.has(core::Permission::ViewScreen));
        EXPECT_TRUE(p.has(core::Permission::Audio));
    }
    EXPECT_TRUE(coop.has(core::Permission::Gamepad));
    EXPECT_FALSE(coop.has(core::Permission::Keyboard));
    EXPECT_FALSE(coop.has(core::Permission::Mouse));
    EXPECT_TRUE(full.has(core::Permission::Keyboard));
    EXPECT_TRUE(full.has(core::Permission::Mouse));
    EXPECT_TRUE(full.has(core::Permission::Gamepad));
    EXPECT_FALSE(spec.has(core::Permission::Gamepad));
    EXPECT_TRUE(admin.has(core::Permission::Keyboard));
    EXPECT_TRUE(admin.has(core::Permission::Mouse));
    EXPECT_FALSE(admin.has(core::Permission::Gamepad));

    // 2. Per-Guest policy binding & live isolation
    PermissionManager mgr(coop);
    const auto guestA = makeDeviceId(1U);
    const auto guestB = makeDeviceId(2U);

    (void)mgr.applyPresetForGuest(guestA, PermissionPreset::FullRemoteGaming);
    (void)mgr.applyPresetForGuest(guestB, PermissionPreset::SpectatorOnly);

    const auto boundA = mgr.bindActiveGuest(guestA, coop);
    EXPECT_EQ(boundA, full);
    EXPECT_TRUE(mgr.has(core::Permission::Keyboard));
    EXPECT_TRUE(mgr.has(core::Permission::Mouse));

    // Wait-free check performs zero heap allocations
    {
        remoteplay::test::ScopedAllocationCounter allocCounter;
        for (int i = 0; i < 1000; ++i) {
            EXPECT_TRUE(mgr.has(core::Permission::ViewScreen));
            EXPECT_FALSE(mgr.has(core::Permission::Clipboard));
        }
        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(allocCounter.allocations(), 0U);
        }
    }

    // Switching active Guest immediately reflects guestB's SpectatorOnly policy
    const auto boundB = mgr.bindActiveGuest(guestB, coop);
    EXPECT_EQ(boundB, spec);
    EXPECT_FALSE(mgr.has(core::Permission::Keyboard));
    EXPECT_FALSE(mgr.has(core::Permission::Gamepad));

    // Granting Clipboard/Voice explicitly for guestB updates only guestB
    (void)mgr.grantForGuest(guestB, core::Permission::Clipboard);
    EXPECT_TRUE(mgr.has(core::Permission::Clipboard));
    EXPECT_FALSE(mgr.guestPermissions(guestA)->has(core::Permission::Clipboard));

    mgr.unbindActiveGuest();
    EXPECT_FALSE(mgr.activeGuestId().has_value());
}

TEST(PermissionEngineTest, LiveRevocation_StopsVideoAudioInputWithin10Ms_UnderMaliciousFlooding) {
    auto idrCounter = std::make_shared<std::atomic<std::uint64_t>>(0U);
    auto spyCounters = std::make_shared<InputSpyCounters>();

    host::HostSession hostSess;
    host::HostSessionConfig hostCfg{};
    hostCfg.hostDeviceId = makeDeviceId(10U);
    hostCfg.hostDeviceName = "SEC004-Host";
    hostCfg.enableLanDiscovery = false;
    hostCfg.allowLoopback = true;
    hostCfg.enableAudioCapture = true;
    hostCfg.enableInputInjection = true;
    hostCfg.initialPermissions = core::PermissionFlags::fullRemoteGaming();
    hostCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;

    host::HostSessionDependencies hostDeps{};
    hostDeps.displayOverride = media::DisplayOutputInfo{
        .monitorIndex = 0U,
        .width = 1920U,
        .height = 1080U,
        .colorSpace = core::ColorSpaceInfo::sdrBt709Full444(),
    };
    hostDeps.encoderCapabilitiesOverride = makeMockEncoderCaps();
    hostDeps.videoCapture = std::make_unique<FastVideoCapture>();
    hostDeps.colorProcessor = std::make_unique<FastColorProcessor>();
    hostDeps.videoEncoder = std::make_unique<FastVideoEncoder>(idrCounter);
    hostDeps.audioCapture = std::make_unique<FastAudioCapture>();
    hostDeps.inputInjector = std::make_unique<SpyHostInputInjector>(spyCounters);

    ASSERT_TRUE(hostSess.start(hostCfg, std::move(hostDeps)).has_value());
    const std::uint16_t port = hostSess.signalingPort();
    ASSERT_NE(port, 0U);

    guest::GuestSession guestSess;
    std::mutex permCbMutex;
    std::vector<core::PermissionFlags> guestObservedPerms;
    guestSess.setPermissionUpdatedCallback([&](core::PermissionFlags f) {
        std::lock_guard<std::mutex> lock(permCbMutex);
        guestObservedPerms.push_back(f);
    });

    guest::GuestSessionConfig guestCfg{};
    guestCfg.guestDeviceId = makeDeviceId(20U);
    guestCfg.guestDeviceName = "FloodingGuest";
    guestCfg.enableMdns = false;
    guestCfg.enableUdpBeacon = false;
    guestCfg.enableAudioPlayback = false;
    guestCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;

    guest::GuestSessionDependencies guestDeps{};
    guestDeps.displayOverride = hostDeps.displayOverride;
    guestDeps.decoderCapabilitiesOverride = makeMockDecoderCaps();
    guestDeps.videoDecoder = std::make_unique<FastVideoDecoder>();
    guestDeps.videoRenderer = std::make_unique<FastVideoRenderer>();

    ASSERT_TRUE(
        guestSess.connectDirect(guestCfg, "127.0.0.1", port, std::nullopt, std::move(guestDeps))
            .has_value());

    const auto deadline = std::chrono::steady_clock::now() + 3000ms;
    while (std::chrono::steady_clock::now() < deadline) {
        if (hostSess.state() == protocol::SessionState::Streaming &&
            guestSess.state() == protocol::SessionState::Streaming &&
            hostSess.stats().framesEncoded >= 5U && hostSess.stats().audioFramesSent >= 2U) {
            break;
        }
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_EQ(hostSess.state(), protocol::SessionState::Streaming);
    ASSERT_EQ(guestSess.state(), protocol::SessionState::Streaming);

    // Verify Guest received FullRemoteGaming permission state on stream start
    std::this_thread::sleep_for(25ms);
    EXPECT_EQ(guestSess.grantedPermissions(), core::PermissionFlags::fullRemoteGaming());

    // 1. Live KBM revocation under continuous Guest packet flooding (must stop & release in < 10
    // ms)
    std::atomic<bool> keepFlooding{true};
    std::jthread flooder([&]() {
        std::uint16_t seq = 1U;
        while (keepFlooding.load(std::memory_order_acquire)) {
            (void)guestSess.sendInputPacket(protocol::KeyEventMessage{
                .flags = protocol::kKeyFlagDown,
                .sequence = seq++,
                .scancode = 0x11U,
            });
            (void)guestSess.sendInputPacket(protocol::MouseMoveRelMessage{
                .sequence = seq++,
                .dx = 10,
                .dy = -5,
            });
            protocol::InputStateSyncMessage forcedSync{};
            forcedSync.sequence = seq++;
            forcedSync.syncEpoch = 99U;
            forcedSync.keys.set(0x1EU, false, true);
            (void)guestSess.sendInputPacket(forcedSync);
            std::this_thread::sleep_for(200us);
        }
    });

    std::this_thread::sleep_for(25ms);
    ASSERT_GT(spyCounters->keys.load(std::memory_order_relaxed), 0U);
    ASSERT_GT(spyCounters->mouseMoves.load(std::memory_order_relaxed), 0U);

    const std::uint64_t releasesBefore = spyCounters->releases.load(std::memory_order_acquire);
    const std::int64_t revokeStartUs = core::nowUs();
    hostSess.applyPermissionPreset(PermissionPreset::SpectatorOnly); // revokes KBD + Mouse + Pad
    const std::int64_t releaseDoneUs =
        spyCounters->lastReleaseTimestampUs.load(std::memory_order_acquire);
    const double revokeLatencyMs =
        static_cast<double>(std::max<std::int64_t>(0, releaseDoneUs - revokeStartUs)) / 1000.0;

    EXPECT_GT(spyCounters->releases.load(std::memory_order_acquire), releasesBefore);
    EXPECT_LT(revokeLatencyMs, 10.0); // Strict < 10 ms enforcement criterion

    // Snapshot injected counts after revocation while flooder continues hammering Host
    const std::uint64_t keysAfterRevoke = spyCounters->keys.load(std::memory_order_acquire);
    const std::uint64_t movesAfterRevoke = spyCounters->mouseMoves.load(std::memory_order_acquire);
    std::this_thread::sleep_for(40ms);
    keepFlooding.store(false, std::memory_order_release);
    flooder.join();

    // Zero additional flooded packets may inject after revocation
    EXPECT_EQ(spyCounters->keys.load(std::memory_order_acquire), keysAfterRevoke);
    EXPECT_EQ(spyCounters->mouseMoves.load(std::memory_order_acquire), movesAfterRevoke);
    EXPECT_GT(hostSess.stats().inputPacketsDroppedByPermission, 0U);

    // 2. Live ViewScreen & Audio revocation -> stops encoded frames and audio within < 10 ms
    hostSess.setActiveGuestPermissions(core::PermissionFlags::none());
    std::this_thread::sleep_for(10ms); // allow any already-in-flight slice/frame to settle
    const std::uint64_t vidFrozen = hostSess.stats().framesEncoded;
    const std::uint64_t audFrozen = hostSess.stats().audioFramesSent;
    std::this_thread::sleep_for(50ms);

    EXPECT_EQ(hostSess.stats().framesEncoded, vidFrozen);
    EXPECT_EQ(hostSess.stats().audioFramesSent, audFrozen);
    EXPECT_GT(hostSess.stats().videoFramesSuppressedByPermission, 0U);
    EXPECT_GT(hostSess.stats().audioFramesMutedByPermission, 0U);
    EXPECT_EQ(guestSess.grantedPermissions(), core::PermissionFlags::none());

    // 3. Live re-grant ViewScreen + Audio -> forces immediate IDR and resumes media cleanly
    const std::uint64_t idrsBefore = idrCounter->load(std::memory_order_relaxed);
    hostSess.applyPermissionPreset(PermissionPreset::SpectatorOnly);
    std::this_thread::sleep_for(50ms);
    EXPECT_GT(hostSess.stats().framesEncoded, vidFrozen);
    EXPECT_GT(hostSess.stats().audioFramesSent, audFrozen);
    EXPECT_GT(idrCounter->load(std::memory_order_relaxed), idrsBefore);
    EXPECT_EQ(guestSess.grantedPermissions(), core::PermissionFlags::spectatorOnly());

    guestSess.stop();
    hostSess.stop();
}

#ifdef _WIN32
TEST(PermissionEngineTest, GuestViewport_SyncsViewScreenAndInputPermissionRevocations) {
    ui::GuestStreamViewport viewport;
    ui::GuestViewportConfig cfg{};
    cfg.width = 640U;
    cfg.height = 360U;
    cfg.startHidden = false;
    cfg.autoMouseModeSwitch = true;

    std::atomic<std::size_t> txPackets{0U};
    viewport.setInputSink([&](protocol::DataChannelKind, std::span<const std::byte>) {
        txPackets.fetch_add(1U, std::memory_order_relaxed);
    });

    ASSERT_TRUE(viewport.initialize(cfg).has_value());
    viewport.handleFocusChanged(true);
    viewport.setHostCursorVisible(false);
    EXPECT_TRUE(viewport.isCursorLocked());

    // Revoking KBM on Guest unlocks mouse grab and blocks capture cleanly
    viewport.setInputPermissions(false, false);
    EXPECT_FALSE(viewport.isCursorLocked());

    // Revoking ViewScreen immediately blanks canvas
    ASSERT_TRUE(viewport.setViewScreenGranted(false).has_value());
    EXPECT_TRUE(viewport.isBlanked());
    EXPECT_FALSE(viewport.isCursorLocked());

    viewport.shutdown();
}
#endif

} // namespace
} // namespace remoteplay::security
