#include "remoteplay/core/Clock.hpp"
#include "remoteplay/input/GuestInputPipeline.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/InputStateSync.hpp"
#include "remoteplay/input/MouseCoalescer.hpp"
#include "remoteplay/input/ScancodeMap.hpp"
#include "remoteplay/network/DataChannelMultiplexer.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/ui/GuestStreamViewport.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "test_alloc_tracker.hpp"

#ifdef _WIN32
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <SDL3/SDL.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#endif

namespace remoteplay::input {
namespace {

class RecordingHostInjector final : public IInputInjector {
public:
    core::Status keyDown(std::uint16_t scancode, bool extended) override {
        keyOps.push_back({scancode, extended, true});
        return {};
    }
    core::Status keyUp(std::uint16_t scancode, bool extended) override {
        keyOps.push_back({scancode, extended, false});
        return {};
    }
    core::Status mouseMoveRelative(std::int32_t dx, std::int32_t dy) override {
        sumRelDx += dx;
        sumRelDy += dy;
        ++relCount;
        return {};
    }
    core::Status mouseMoveAbsolute(std::uint16_t x, std::uint16_t y, std::uint32_t) override {
        lastAbsX = x;
        lastAbsY = y;
        ++absCount;
        return {};
    }
    core::Status mouseButton(MouseButton button, bool pressed) override {
        buttonOps.push_back({button, pressed});
        return {};
    }
    core::Status mouseWheel(std::int16_t dx, std::int16_t dy) override {
        wheelDx += dx;
        wheelDy += dy;
        ++wheelCount;
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        ++releaseAllCount;
    }

    struct KeyOp {
        std::uint16_t scancode{0};
        bool extended{false};
        bool down{false};
    };
    struct ButtonOp {
        MouseButton button{MouseButton::Left};
        bool pressed{false};
    };

    std::vector<KeyOp> keyOps;
    std::vector<ButtonOp> buttonOps;
    std::int64_t sumRelDx{0};
    std::int64_t sumRelDy{0};
    std::size_t relCount{0};
    std::uint16_t lastAbsX{0};
    std::uint16_t lastAbsY{0};
    std::size_t absCount{0};
    std::int64_t wheelDx{0};
    std::int64_t wheelDy{0};
    std::size_t wheelCount{0};
    std::size_t releaseAllCount{0};
};

class PairedEndpoint final : public network::IChannelEndpoint {
public:
    PairedEndpoint(std::string lbl, bool ord, std::optional<std::uint32_t> maxRetx)
        : label_(std::move(lbl)), ordered_(ord), maxRetransmits_(maxRetx) {}

    static void link(const std::shared_ptr<PairedEndpoint>& a,
                     const std::shared_ptr<PairedEndpoint>& b) {
        a->peer_ = b;
        b->peer_ = a;
        a->open_ = true;
        b->open_ = true;
    }

    void triggerOpen() {
        if (onOpenCb_) {
            onOpenCb_();
        }
    }

    core::Status sendBinary(std::span<const std::byte> payload) override {
        if (!open_) {
            return core::makeError(core::ErrorCode::NetworkError, "Closed endpoint");
        }
        if (auto peer = peer_.lock(); peer && peer->onMessageCb_) {
            peer->onMessageCb_(payload);
        }
        return {};
    }
    bool isOpen() const noexcept override {
        return open_;
    }
    std::size_t bufferedAmount() const noexcept override {
        return 0U;
    }
    bool isOrdered() const noexcept override {
        return ordered_;
    }
    std::optional<std::uint32_t> maxRetransmits() const noexcept override {
        return maxRetransmits_;
    }
    std::string label() const override {
        return label_;
    }
    void onOpen(VoidCallback callback) override {
        onOpenCb_ = std::move(callback);
    }
    void onClosed(VoidCallback callback) override {
        onClosedCb_ = std::move(callback);
    }
    void onBinaryMessage(BinaryCallback callback) override {
        onMessageCb_ = std::move(callback);
    }
    void close() noexcept override {
        open_ = false;
        if (onClosedCb_) {
            onClosedCb_();
        }
    }

private:
    std::string label_;
    bool ordered_{true};
    std::optional<std::uint32_t> maxRetransmits_{};
    bool open_{false};
    std::weak_ptr<PairedEndpoint> peer_{};
    VoidCallback onOpenCb_{};
    VoidCallback onClosedCb_{};
    BinaryCallback onMessageCb_{};
};

TEST(GuestInputCaptureTest, ScancodeMap_LayoutIndependentPhysicalKeys_AndExtendedFlags) {
    // Physical USB HID scancodes (layout-independent across QWERTY/AZERTY/QWERTZ)
    EXPECT_EQ(sdlScancodeToSet1(26U), (Set1Scancode{0x11U, false})); // W
    EXPECT_EQ(sdlScancodeToSet1(4U), (Set1Scancode{0x1EU, false}));  // A
    EXPECT_EQ(sdlScancodeToSet1(22U), (Set1Scancode{0x1FU, false})); // S
    EXPECT_EQ(sdlScancodeToSet1(7U), (Set1Scancode{0x20U, false}));  // D

    // Extended navigation, right modifiers, Win keys, keypad disambiguation
    EXPECT_EQ(sdlScancodeToSet1(79U), (Set1Scancode{0x4DU, true}));   // Right Arrow
    EXPECT_EQ(sdlScancodeToSet1(80U), (Set1Scancode{0x4BU, true}));   // Left Arrow
    EXPECT_EQ(sdlScancodeToSet1(224U), (Set1Scancode{0x1DU, false})); // LCTRL
    EXPECT_EQ(sdlScancodeToSet1(228U), (Set1Scancode{0x1DU, true}));  // RCTRL
    EXPECT_EQ(sdlScancodeToSet1(226U), (Set1Scancode{0x38U, false})); // LALT
    EXPECT_EQ(sdlScancodeToSet1(230U), (Set1Scancode{0x38U, true}));  // RALT
    EXPECT_EQ(sdlScancodeToSet1(227U), (Set1Scancode{0x5BU, true}));  // LGUI
    EXPECT_EQ(sdlScancodeToSet1(231U), (Set1Scancode{0x5CU, true}));  // RGUI
    EXPECT_EQ(sdlScancodeToSet1(88U), (Set1Scancode{0x1CU, true}));   // KP_ENTER
    EXPECT_EQ(sdlScancodeToSet1(84U), (Set1Scancode{0x35U, true}));   // KP_DIVIDE
    EXPECT_EQ(sdlScancodeToSet1(83U), (Set1Scancode{0x45U, true}));   // NUMLOCK
    EXPECT_FALSE(sdlScancodeToSet1(0U).valid());
    EXPECT_FALSE(sdlScancodeToSet1(999U).valid());

#ifdef _WIN32
    EXPECT_EQ(sdlScancodeToSet1(static_cast<std::uint16_t>(SDL_SCANCODE_W)),
              (Set1Scancode{0x11U, false}));
    EXPECT_EQ(sdlScancodeToSet1(static_cast<std::uint16_t>(SDL_SCANCODE_RIGHT)),
              (Set1Scancode{0x4DU, true}));
    std::uint8_t btn = 99U;
    EXPECT_TRUE(sdlMouseButtonToWire(SDL_BUTTON_LEFT, btn));
    EXPECT_EQ(btn, 0U);
    EXPECT_TRUE(sdlMouseButtonToWire(SDL_BUTTON_X2, btn));
    EXPECT_EQ(btn, 4U);
    EXPECT_FALSE(sdlMouseButtonToWire(99U, btn));
#endif
}

TEST(GuestInputCaptureTest,
     MouseCoalescer_ExactCountFidelity_At8000Hz_SubHalfMsOverhead_ZeroAllocs) {
    GuestInputPipeline pipeline(GuestInputPipelineConfig{
        .mouseMode = MouseTrackingMode::Relative,
        .grabSystemShortcuts = true,
        .mouseCoalesceWindowUs = 1000LL,
        .stateSyncIntervalUs = 0LL,
    });

    std::int64_t sentSumDx = 0;
    std::int64_t sentSumDy = 0;
    std::size_t relPackets = 0U;

    pipeline.setSendCallback(
        [&](protocol::DataChannelKind channel, std::span<const std::byte> bytes) {
            ASSERT_EQ(channel, protocol::DataChannelKind::InputRealtime);
            protocol::MouseMoveRelMessage rel{};
            ASSERT_TRUE(protocol::parseMouseMoveRel(bytes, rel));
            sentSumDx += rel.dx;
            sentSumDy += rel.dy;
            ++relPackets;
        });

    const std::int64_t baseUs = core::nowUs();
    pipeline.setEnabled(true, baseUs);
    pipeline.setViewportFocused(true, baseUs);

    std::int64_t expectedSumDx = 0;
    std::int64_t expectedSumDy = 0;

    {
        remoteplay::test::ScopedAllocationCounter allocCounter;

        // 8,000 raw reports over 1.0 simulated second (125 us per report = 8000 Hz)
        for (int i = 0; i < 8000; ++i) {
            const std::int32_t dx = ((i % 7) - 3) * 2 + 1;
            const std::int32_t dy = ((i % 5) - 2) * 3 - ((i & 1) == 0 ? 1 : -1);
            expectedSumDx += dx;
            expectedSumDy += dy;

            pipeline.onMouseMotion(RawMouseMotionInput{
                .x = 100.0F,
                .y = 100.0F,
                .dx = dx,
                .dy = dy,
                .timestampUs = baseUs + static_cast<std::int64_t>(i) * 125LL,
            });
        }
        pipeline.flushMouse(baseUs + 1'000'000LL);

        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(allocCounter.allocations(), 0U);
        }
    }

    const auto st = pipeline.stats();
    EXPECT_EQ(st.mouse.rawRelEvents, 8000U);
    EXPECT_EQ(st.mouse.totalRawDx, expectedSumDx);
    EXPECT_EQ(st.mouse.totalRawDy, expectedSumDy);
    EXPECT_EQ(sentSumDx, expectedSumDx);
    EXPECT_EQ(sentSumDy, expectedSumDy);
    // Coalescing over 1 ms windows compresses 8000 reports cleanly while preserving exact counts
    EXPECT_LE(relPackets, 1005U);
    EXPECT_GE(relPackets, 500U);

    RecordProperty("max_capture_to_send_us", std::to_string(st.maxCaptureToSendUs));
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(st.maxCaptureToSendUs, 500.0); // < 0.5 ms capture-to-send overhead
#endif
}

TEST(GuestInputCaptureTest,
     AutoModeSwitching_HostCursorVisibility_SwitchesRelAndAbs_AndEscapeReleasesCleanly) {
    GuestInputPipeline pipeline(GuestInputPipelineConfig{
        .mouseMode = MouseTrackingMode::Auto,
        .grabSystemShortcuts = true,
        .mouseCoalesceWindowUs = 1000LL,
        .stateSyncIntervalUs = 250'000LL,
    });

    std::vector<GuestGrabState> grabHistory;
    std::vector<protocol::InputWirePacket> sentPackets;

    pipeline.setGrabStateCallback([&](const GuestGrabState& gs) { grabHistory.push_back(gs); });
    pipeline.setSendCallback([&](protocol::DataChannelKind, std::span<const std::byte> bytes) {
        protocol::InputWirePacket pkt{};
        ASSERT_TRUE(protocol::parseInputPacket(bytes, pkt));
        sentPackets.push_back(pkt);
    });

    const std::int64_t t0 = 1'000'000LL;
    pipeline.setViewportBounds(1280.0F, 720.0F, VideoContentRect{160.0F, 0.0F, 960.0F, 720.0F, 1U});
    pipeline.setEnabled(true, t0);
    pipeline.setViewportFocused(true, t0);

    // 1. Default Host cursor visible (desktop) -> Absolute mode, keyboard grabbed, relative mouse
    // off
    EXPECT_EQ(pipeline.effectiveMouseMode(), MouseTrackingMode::Absolute);
    EXPECT_FALSE(pipeline.grabState().relativeMouse);
    EXPECT_TRUE(pipeline.grabState().grabKeyboard);

    // Move cursor to center of letterboxed content rect (160 + 480 = 640, 360)
    pipeline.onMouseMotion(RawMouseMotionInput{.x = 640.0F, .y = 360.0F, .timestampUs = t0 + 100});
    ASSERT_EQ(sentPackets.size(), 1U);
    ASSERT_TRUE(std::holds_alternative<protocol::MouseMoveAbsMessage>(sentPackets.back()));
    const auto& absPkt = std::get<protocol::MouseMoveAbsMessage>(sentPackets.back());
    EXPECT_NEAR(absPkt.normalizedX, 32768U, 1U);
    EXPECT_NEAR(absPkt.normalizedY, 32768U, 1U);
    EXPECT_EQ(absPkt.monitorId, 1U);

    // 2. Host enters 3D game & hides DXGI cursor -> switches instantaneously to Relative raw mode
    pipeline.setHostCursorVisible(false, t0 + 5000);
    EXPECT_EQ(pipeline.effectiveMouseMode(), MouseTrackingMode::Relative);
    EXPECT_TRUE(pipeline.grabState().relativeMouse);
    EXPECT_TRUE(pipeline.grabState().grabMouse);
    EXPECT_TRUE(pipeline.grabState().grabKeyboard);

    sentPackets.clear();
    // Hold Ctrl + Alt + Shift modifiers while triggering Ctrl+Alt+Shift+G escape chord
    pipeline.onKeyEvent(
        RawKeyEventInput{.sdlScancode = 224U, .down = true, .timestampUs = t0 + 6000});
    pipeline.onKeyEvent(
        RawKeyEventInput{.sdlScancode = 226U, .down = true, .timestampUs = t0 + 6100});
    pipeline.onKeyEvent(
        RawKeyEventInput{.sdlScancode = 225U, .down = true, .timestampUs = t0 + 6200});

    pipeline.handleLocalHotkeyTriggered(/*SDL_SCANCODE_G=*/10U, true, t0 + 6300);
    EXPECT_TRUE(pipeline.grabState().manualReleased);
    EXPECT_FALSE(pipeline.grabState().relativeMouse);
    EXPECT_FALSE(pipeline.grabState().grabMouse);
    EXPECT_FALSE(pipeline.grabState().grabKeyboard);

    // Escaped release must emit zeroed InputStateSync so Ctrl/Alt/Shift are cleared immediately
    ASSERT_FALSE(sentPackets.empty());
    ASSERT_TRUE(std::holds_alternative<protocol::InputStateSyncMessage>(sentPackets.back()));
    const auto& resetSync = std::get<protocol::InputStateSyncMessage>(sentPackets.back());
    EXPECT_EQ(resetSync.keys, protocol::InputKeyBitset{});
    EXPECT_EQ(resetSync.mouseButtonsMask, 0U);

    // Key-up for G must be suppressed and not forwarded
    const std::size_t beforeCount = sentPackets.size();
    pipeline.onKeyEvent(
        RawKeyEventInput{.sdlScancode = 10U, .down = false, .timestampUs = t0 + 6400});
    pipeline.onMouseMotion(RawMouseMotionInput{.dx = 50, .dy = -20, .timestampUs = t0 + 6500});
    EXPECT_EQ(sentPackets.size(), beforeCount);

    // Clicking back into canvas re-engages capture cleanly
    pipeline.activateCapture(t0 + 10'000);
    EXPECT_FALSE(pipeline.grabState().manualReleased);
    EXPECT_TRUE(pipeline.grabState().relativeMouse);

    // Host opens pause menu -> cursor becomes visible -> switches back to Absolute
    pipeline.setHostCursorVisible(true, t0 + 15'000);
    EXPECT_EQ(pipeline.effectiveMouseMode(), MouseTrackingMode::Absolute);
    EXPECT_FALSE(pipeline.grabState().relativeMouse);
}

TEST(GuestInputCaptureTest, EndToEnd_GuestCapture_To_HostReconciler_OverSctpMux) {
    using protocol::DataChannelKind;
    std::array<std::shared_ptr<PairedEndpoint>, protocol::kDataChannelCount> hostEps;
    std::array<std::shared_ptr<PairedEndpoint>, protocol::kDataChannelCount> guestEps;
    std::array<std::shared_ptr<network::IChannelEndpoint>, protocol::kDataChannelCount> hostBaseEps;
    std::array<std::shared_ptr<network::IChannelEndpoint>, protocol::kDataChannelCount>
        guestBaseEps;
    const std::array<std::string, protocol::kDataChannelCount> labels{
        "control", "input-realtime", "input-reliable", "telemetry"};
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        const bool ord = (i == 0U || i == 2U);
        const auto retx = ord ? std::nullopt : std::optional<std::uint32_t>{0U};
        hostEps[i] = std::make_shared<PairedEndpoint>(labels[i], ord, retx);
        guestEps[i] = std::make_shared<PairedEndpoint>(labels[i], ord, retx);
        PairedEndpoint::link(hostEps[i], guestEps[i]);
        hostBaseEps[i] = hostEps[i];
        guestBaseEps[i] = guestEps[i];
    }

    network::DataChannelMultiplexer hostMux;
    network::DataChannelMultiplexer guestMux;
    network::DataChannelMuxConfig hostCfg{.isInitiator = false};
    hostCfg.heartbeat.runBackgroundMonitor = false;
    network::DataChannelMuxConfig guestCfg{.isInitiator = true};
    guestCfg.heartbeat.runBackgroundMonitor = false;

    RecordingHostInjector hostInjector;
    HostInputStateReconciler hostReconciler;

    hostMux.onInputRealtime([&](std::span<const std::byte> bytes) {
        protocol::InputWirePacket pkt{};
        if (protocol::parseInputPacket(bytes, pkt)) {
            if (const auto* rel = std::get_if<protocol::MouseMoveRelMessage>(&pkt)) {
                hostReconciler.applyMouseMoveRel(*rel, hostInjector);
            } else if (const auto* abs = std::get_if<protocol::MouseMoveAbsMessage>(&pkt)) {
                hostReconciler.applyMouseMoveAbs(*abs, hostInjector);
            }
        }
    });
    hostMux.onInputReliable([&](std::span<const std::byte> bytes) {
        protocol::InputWirePacket pkt{};
        if (protocol::parseInputPacket(bytes, pkt)) {
            if (const auto* k = std::get_if<protocol::KeyEventMessage>(&pkt)) {
                hostReconciler.applyKeyEvent(*k, hostInjector);
            } else if (const auto* btn = std::get_if<protocol::MouseButtonMessage>(&pkt)) {
                hostReconciler.applyMouseButton(*btn, hostInjector);
            } else if (const auto* wh = std::get_if<protocol::MouseWheelMessage>(&pkt)) {
                hostReconciler.applyMouseWheel(*wh, hostInjector);
            } else if (const auto* sync = std::get_if<protocol::InputStateSyncMessage>(&pkt)) {
                hostReconciler.applyStateSync(*sync, hostInjector, true);
            }
        }
    });

    GuestInputPipeline guestPipeline;
    guestMux.onCursorVisibilityReceived([&](const protocol::CursorVisibilityMessage& msg) {
        guestPipeline.setHostCursorVisible(msg.visible, core::nowUs());
    });
    guestPipeline.setSendCallback([&](DataChannelKind ch, std::span<const std::byte> bytes) {
        (void)guestMux.send(ch, bytes);
    });

    ASSERT_TRUE(hostMux.attachCustomEndpoints(hostBaseEps, hostCfg).has_value());
    ASSERT_TRUE(guestMux.attachCustomEndpoints(guestBaseEps, guestCfg).has_value());
    for (std::size_t i = 0; i < protocol::kDataChannelCount; ++i) {
        hostEps[i]->triggerOpen();
        guestEps[i]->triggerOpen();
    }

    const std::int64_t t0 = core::nowUs();
    guestPipeline.setEnabled(true, t0);
    guestPipeline.setViewportFocused(true, t0);

    // Host reports hidden cursor (FPS game started) -> Guest enters Relative mode automatically
    ASSERT_TRUE(hostMux.sendCursorVisibility(false, 1U).has_value());
    EXPECT_EQ(guestPipeline.effectiveMouseMode(), MouseTrackingMode::Relative);

    // Guest holds W, sweeps mouse 12x, clicks left mouse button
    guestPipeline.onKeyEvent(
        RawKeyEventInput{.sdlScancode = 26U, .down = true, .timestampUs = t0 + 100});
    for (int i = 0; i < 12; ++i) {
        guestPipeline.onMouseMotion(
            RawMouseMotionInput{.dx = 15, .dy = -7, .timestampUs = t0 + 200 + i * 150LL});
    }
    guestPipeline.onMouseButton(
        RawMouseButtonInput{.sdlButton = 1U, .down = true, .timestampUs = t0 + 2500});
    guestPipeline.onMouseWheel(RawMouseWheelInput{
        .deltaX = 0, .deltaY = 120, .highResolution = true, .timestampUs = t0 + 2600});

    EXPECT_EQ(hostInjector.sumRelDx, 12 * 15);
    EXPECT_EQ(hostInjector.sumRelDy, 12 * -7);
    EXPECT_EQ(hostInjector.wheelDy, 120);
    EXPECT_TRUE(hostReconciler.heldKeys().test(0x11U, false));
    EXPECT_EQ(hostReconciler.heldMouseButtonsMask(), 0x01U);

    // User presses Ctrl+Alt+Shift+G -> Host held state reconciled to zero cleanly
    guestPipeline.handleLocalHotkeyTriggered(10U, true, t0 + 3000);
    EXPECT_FALSE(hostReconciler.heldKeys().test(0x11U, false));
    EXPECT_EQ(hostReconciler.heldMouseButtonsMask(), 0U);

    hostMux.shutdown();
    guestMux.shutdown();
}

#ifdef _WIN32
TEST(GuestInputCaptureTest, ViewportSdlEvents_RouteScancodesCoalescedMouseAndEscapeChord) {
    ui::GuestStreamViewport viewport;
    ui::GuestViewportConfig cfg{};
    cfg.width = 800U;
    cfg.height = 600U;
    cfg.startHidden = false;
    cfg.autoMouseModeSwitch = true;
    cfg.grabSystemShortcuts = true;

    std::mutex txMutex;
    std::int64_t relSumDx = 0;
    std::size_t keyDownCount = 0U;
    std::size_t zeroSyncCount = 0U;

    viewport.setInputSink([&](protocol::DataChannelKind, std::span<const std::byte> bytes) {
        protocol::InputWirePacket pkt{};
        if (!protocol::parseInputPacket(bytes, pkt)) {
            return;
        }
        std::lock_guard<std::mutex> lock(txMutex);
        if (const auto* k = std::get_if<protocol::KeyEventMessage>(&pkt)) {
            if (k->isDown() && k->scancode == 0x11U) {
                ++keyDownCount;
            }
        } else if (const auto* rel = std::get_if<protocol::MouseMoveRelMessage>(&pkt)) {
            relSumDx += rel->dx;
        } else if (const auto* sync = std::get_if<protocol::InputStateSyncMessage>(&pkt)) {
            if (sync->keys == protocol::InputKeyBitset{}) {
                ++zeroSyncCount;
            }
        }
    });

    ASSERT_TRUE(viewport.initialize(cfg).has_value());
    viewport.handleFocusChanged(true);
    viewport.setHostCursorVisible(false);
    EXPECT_TRUE(viewport.isCursorLocked());

    const auto winId = static_cast<SDL_WindowID>(viewport.windowId());

    // Synthetic SDL W key down (scancode = SDL_SCANCODE_W)
    SDL_Event keyEv{};
    keyEv.type = SDL_EVENT_KEY_DOWN;
    keyEv.key.windowID = winId;
    keyEv.key.scancode = SDL_SCANCODE_W;
    keyEv.key.key = SDLK_W;
    keyEv.key.down = true;
    ASSERT_TRUE(viewport.handleSdlEvent(&keyEv));

    // Synthetic high-rate relative SDL mouse motion
    for (int i = 0; i < 40; ++i) {
        SDL_Event motEv{};
        motEv.type = SDL_EVENT_MOUSE_MOTION;
        motEv.motion.windowID = winId;
        motEv.motion.xrel = 3.0F;
        motEv.motion.yrel = -1.0F;
        ASSERT_TRUE(viewport.handleSdlEvent(&motEv));
    }
    // Left click forces immediate flush of coalesced relative deltas before button packet
    SDL_Event btnEv{};
    btnEv.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    btnEv.button.windowID = winId;
    btnEv.button.button = SDL_BUTTON_LEFT;
    btnEv.button.down = true;
    ASSERT_TRUE(viewport.handleSdlEvent(&btnEv));

    EXPECT_EQ(keyDownCount, 1U);
    EXPECT_EQ(relSumDx, 120);

    // Local escape chord Ctrl+Alt+Shift+G unlocks cursor grab & resets Host state
    SDL_Event escEv{};
    escEv.type = SDL_EVENT_KEY_DOWN;
    escEv.key.windowID = winId;
    escEv.key.scancode = SDL_SCANCODE_G;
    escEv.key.key = SDLK_G;
    escEv.key.mod = SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_SHIFT;
    escEv.key.down = true;
    ASSERT_TRUE(viewport.handleSdlEvent(&escEv));

    EXPECT_FALSE(viewport.isCursorLocked());
    EXPECT_GE(zeroSyncCount, 1U);

    viewport.shutdown();
}
#endif

} // namespace
} // namespace remoteplay::input
