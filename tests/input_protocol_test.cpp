#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/InputStateSync.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "test_alloc_tracker.hpp"

namespace remoteplay::protocol {
namespace {

class XorShift64Star final {
public:
    explicit constexpr XorShift64Star(std::uint64_t seed) noexcept : state_(seed) {}

    [[nodiscard]] constexpr std::uint64_t next() noexcept {
        std::uint64_t x = state_;
        x ^= x >> 12U;
        x ^= x << 25U;
        x ^= x >> 27U;
        state_ = x;
        return x * 2685821657736338717ULL;
    }

private:
    std::uint64_t state_;
};

class RecordingInputInjector final : public input::IInputInjector {
public:
    struct RecordedKeyOp {
        std::uint16_t scancode{0};
        bool extended{false};
        bool down{false};
    };

    struct RecordedButtonOp {
        input::MouseButton button{input::MouseButton::Left};
        bool down{false};
    };

    remoteplay::core::Status keyDown(std::uint16_t scancode, bool extended) override {
        keyOps.push_back(RecordedKeyOp{scancode, extended, true});
        return {};
    }

    remoteplay::core::Status keyUp(std::uint16_t scancode, bool extended) override {
        keyOps.push_back(RecordedKeyOp{scancode, extended, false});
        return {};
    }

    remoteplay::core::Status mouseMoveRelative(std::int32_t dx, std::int32_t dy) override {
        lastRelDx = dx;
        lastRelDy = dy;
        ++relMoveCount;
        return {};
    }

    remoteplay::core::Status mouseMoveAbsolute(std::uint16_t normalizedX, std::uint16_t normalizedY,
                                               std::uint32_t monitorId) override {
        lastAbsX = normalizedX;
        lastAbsY = normalizedY;
        lastAbsMonitor = monitorId;
        ++absMoveCount;
        return {};
    }

    remoteplay::core::Status mouseButton(input::MouseButton button, bool down) override {
        buttonOps.push_back(RecordedButtonOp{button, down});
        return {};
    }

    remoteplay::core::Status mouseWheel(std::int16_t deltaX, std::int16_t deltaY) override {
        lastWheelX = deltaX;
        lastWheelY = deltaY;
        ++wheelCount;
        return {};
    }

    void releaseAllRemoteInputs() noexcept override {
        ++releaseAllCount;
    }

    std::vector<RecordedKeyOp> keyOps;
    std::vector<RecordedButtonOp> buttonOps;
    std::int32_t lastRelDx{0};
    std::int32_t lastRelDy{0};
    std::size_t relMoveCount{0};
    std::uint16_t lastAbsX{0};
    std::uint16_t lastAbsY{0};
    std::uint32_t lastAbsMonitor{0};
    std::size_t absMoveCount{0};
    std::int16_t lastWheelX{0};
    std::int16_t lastWheelY{0};
    std::size_t wheelCount{0};
    std::size_t releaseAllCount{0};
};

TEST(InputProtocolTest, WireSizeAndRoundTrip_AllPacketTypes_ZeroAllocs) {
    EXPECT_LE(kKeyEventBytes, 12U);
    EXPECT_LE(kMouseMoveRelBytes, 16U);
    EXPECT_LE(kGamepadStateBytes, 24U);

    std::array<std::byte, kMaxInputWirePacketBytes> buf{};
    InputMessageType peekedType{};
    std::uint8_t peekedVersion{0};

    const KeyEventMessage keyMsg{
        .flags = static_cast<std::uint8_t>(kKeyFlagDown | kKeyFlagExtended),
        .sequence = 1024U,
        .timestampUs = 0x12345678U,
        .scancode = 0x0048U,
    };
    const MouseMoveRelMessage relMsg{
        .flags = 0U,
        .sequence = 2048U,
        .timestampUs = 0xABCDEF01U,
        .dx = -321,
        .dy = 654,
    };
    const MouseMoveAbsMessage absMsg{
        .flags = 0U,
        .sequence = 3072U,
        .timestampUs = 98765432U,
        .normalizedX = 32768U,
        .normalizedY = 65535U,
        .monitorId = 2U,
    };
    const MouseButtonMessage btnMsg{
        .pressed = true,
        .sequence = 4096U,
        .timestampUs = 11223344U,
        .button = MouseButtonWire::XButton2,
    };
    const MouseWheelMessage wheelMsg{
        .highResolution = true,
        .sequence = 5120U,
        .timestampUs = 55667788U,
        .deltaX = -120,
        .deltaY = 240,
    };
    const GamepadStateMessage padMsg{
        .controllerSlot = 3U,
        .sequence = 6144U,
        .timestampUs = 0x76543210U,
        .buttonsMask = 0xF00DU,
        .leftStickX = -32768,
        .leftStickY = 32767,
        .rightStickX = -1234,
        .rightStickY = 4321,
        .leftTrigger = 65535U,
        .rightTrigger = 1024U,
    };
    const GamepadRumbleMessage rumbleMsg{
        .controllerSlot = 2U,
        .sequence = 7168U,
        .timestampUs = 12345U,
        .lowFrequencyMotor = 40000U,
        .highFrequencyMotor = 15000U,
        .leftTriggerMotor = 8000U,
        .rightTriggerMotor = 65535U,
        .durationMs = 250U,
    };
    InputStateSyncMessage syncMsg{
        .flags = 0U,
        .sequence = 8192U,
        .timestampUs = 99999999U,
        .syncEpoch = 42U,
        .mouseButtonsMask = 0x15U,
        .activeGamepadSlotsMask = 0x09U,
    };
    syncMsg.keys.set(0x1EU, false, true);
    syncMsg.keys.set(0x4BU, true, true);

    {
        remoteplay::test::ScopedAllocationCounter allocCounter;

        std::size_t n = serializeKeyEvent(buf, keyMsg);
        ASSERT_EQ(n, kKeyEventBytes);
        ASSERT_TRUE(peekInputMessageType(std::span<const std::byte>(buf.data(), n), peekedType,
                                         &peekedVersion));
        EXPECT_EQ(peekedType, InputMessageType::KeyEvent);
        EXPECT_EQ(peekedVersion, kInputWireVersion);
        KeyEventMessage keyOut{};
        ASSERT_TRUE(parseKeyEvent(std::span<const std::byte>(buf.data(), n), keyOut));
        EXPECT_EQ(keyOut, keyMsg);

        n = serializeMouseMoveRel(buf, relMsg);
        ASSERT_EQ(n, kMouseMoveRelBytes);
        MouseMoveRelMessage relOut{};
        ASSERT_TRUE(parseMouseMoveRel(std::span<const std::byte>(buf.data(), n), relOut));
        EXPECT_EQ(relOut, relMsg);

        n = serializeMouseMoveAbs(buf, absMsg);
        ASSERT_EQ(n, kMouseMoveAbsBytes);
        MouseMoveAbsMessage absOut{};
        ASSERT_TRUE(parseMouseMoveAbs(std::span<const std::byte>(buf.data(), n), absOut));
        EXPECT_EQ(absOut, absMsg);

        n = serializeMouseButton(buf, btnMsg);
        ASSERT_EQ(n, kMouseButtonBytes);
        MouseButtonMessage btnOut{};
        ASSERT_TRUE(parseMouseButton(std::span<const std::byte>(buf.data(), n), btnOut));
        EXPECT_EQ(btnOut, btnMsg);

        n = serializeMouseWheel(buf, wheelMsg);
        ASSERT_EQ(n, kMouseWheelBytes);
        MouseWheelMessage wheelOut{};
        ASSERT_TRUE(parseMouseWheel(std::span<const std::byte>(buf.data(), n), wheelOut));
        EXPECT_EQ(wheelOut, wheelMsg);

        n = serializeGamepadState(buf, padMsg);
        ASSERT_EQ(n, kGamepadStateBytes);
        GamepadStateMessage padOut{};
        ASSERT_TRUE(parseGamepadState(std::span<const std::byte>(buf.data(), n), padOut));
        EXPECT_EQ(padOut, padMsg);

        n = serializeGamepadRumble(buf, rumbleMsg);
        ASSERT_EQ(n, kGamepadRumbleBytes);
        GamepadRumbleMessage rumbleOut{};
        ASSERT_TRUE(parseGamepadRumble(std::span<const std::byte>(buf.data(), n), rumbleOut));
        EXPECT_EQ(rumbleOut, rumbleMsg);

        n = serializeInputStateSync(buf, syncMsg);
        ASSERT_EQ(n, kInputStateSyncBytes);
        InputStateSyncMessage syncOut{};
        ASSERT_TRUE(parseInputStateSync(std::span<const std::byte>(buf.data(), n), syncOut));
        EXPECT_EQ(syncOut, syncMsg);

        InputWirePacket varOut{};
        n = serializeInputPacket(buf, InputWirePacket{padMsg});
        ASSERT_EQ(n, kGamepadStateBytes);
        ASSERT_TRUE(parseInputPacket(std::span<const std::byte>(buf.data(), n), varOut));
        ASSERT_TRUE(std::holds_alternative<GamepadStateMessage>(varOut));
        EXPECT_EQ(std::get<GamepadStateMessage>(varOut), padMsg);

        if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
            EXPECT_EQ(allocCounter.allocations(), 0U);
        }
    }

    // Truncation and out-of-range fields must fail deterministically.
    EXPECT_EQ(serializeKeyEvent(std::span<std::byte>(buf.data(), kKeyEventBytes - 1U), keyMsg), 0U);
    KeyEventMessage badKey = keyMsg;
    badKey.flags = 0x80U;
    EXPECT_EQ(serializeKeyEvent(buf, badKey), 0U);

    GamepadStateMessage badPad = padMsg;
    badPad.controllerSlot = 4U;
    EXPECT_EQ(serializeGamepadState(buf, badPad), 0U);
    EXPECT_FALSE(
        parseGamepadState(std::span<const std::byte>(buf.data(), kGamepadStateBytes - 1U), badPad));

    std::array<std::byte, kInputStateSyncBytes> badBuf{};
    badBuf[0] = static_cast<std::byte>(0xF1U); // Invalid wire version 15
    InputWirePacket dummy{};
    EXPECT_FALSE(parseInputPacket(badBuf, dummy));
}

TEST(InputProtocolTest, SerializeDeserialize_Sub200NsPerPacket) {
    constexpr std::size_t kIterations = 200000U;
    std::array<std::byte, kMaxInputWirePacketBytes> buf{};
    KeyEventMessage keyIn{
        .flags = kKeyFlagDown,
        .sequence = 1U,
        .timestampUs = 5000U,
        .scancode = 0x11U,
    };
    GamepadStateMessage padIn{
        .controllerSlot = 0U,
        .sequence = 1U,
        .timestampUs = 5000U,
        .buttonsMask = 0x1234U,
        .leftStickX = 12000,
        .leftStickY = -8000,
        .rightStickX = -4000,
        .rightStickY = 16000,
        .leftTrigger = 40000U,
        .rightTrigger = 0U,
    };

    KeyEventMessage keyOut{};
    GamepadStateMessage padOut{};
    std::uint64_t sink = 0U;

    const auto startKey = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kIterations; ++i) {
        keyIn.sequence = static_cast<std::uint16_t>(i);
        const std::size_t len = serializeKeyEvent(buf, keyIn);
        if (parseKeyEvent(std::span<const std::byte>(buf.data(), len), keyOut)) {
            sink += keyOut.sequence;
        }
    }
    const auto elapsedKeyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - startKey)
                                  .count();

    const auto startPad = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < kIterations; ++i) {
        padIn.sequence = static_cast<std::uint16_t>(i);
        const std::size_t len = serializeGamepadState(buf, padIn);
        if (parseGamepadState(std::span<const std::byte>(buf.data(), len), padOut)) {
            sink += padOut.sequence;
        }
    }
    const auto elapsedPadNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                  std::chrono::steady_clock::now() - startPad)
                                  .count();

    EXPECT_GT(sink, 0U);
    const double keyNsPerOp = static_cast<double>(elapsedKeyNs) / static_cast<double>(kIterations);
    const double padNsPerOp = static_cast<double>(elapsedPadNs) / static_cast<double>(kIterations);
    RecordProperty("key_roundtrip_ns", std::to_string(keyNsPerOp));
    RecordProperty("gamepad_roundtrip_ns", std::to_string(padNsPerOp));

#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
    EXPECT_LT(keyNsPerOp, 200.0);
    EXPECT_LT(padNsPerOp, 200.0);
#else
    EXPECT_LT(keyNsPerOp, 5000.0);
    EXPECT_LT(padNsPerOp, 5000.0);
#endif
}

TEST(InputProtocolTest, FuzzParser_OneMillionIterations_ZeroCrashesOrOobReads) {
    constexpr std::size_t kIterations = 1000000U;
    XorShift64Star rng(0x9E3779B97F4A7C15ULL);
    std::array<std::byte, 96> noise{};
    std::size_t validCount = 0U;

    remoteplay::test::ScopedAllocationCounter allocCounter;

    for (std::size_t i = 0; i < kIterations; ++i) {
        const std::size_t len = static_cast<std::size_t>(rng.next() % (noise.size() + 1U));
        for (std::size_t offset = 0; offset < len; offset += 8U) {
            const std::uint64_t word = rng.next();
            const std::size_t remaining = std::min<std::size_t>(8U, len - offset);
            for (std::size_t b = 0; b < remaining; ++b) {
                noise[offset + b] = static_cast<std::byte>((word >> (b * 8U)) & 0xFFU);
            }
        }
        // Bias ~25% of iterations toward version 1 headers to deeply exercise all type branches.
        if ((i & 3U) == 0U && len > 0U) {
            const auto msgType = static_cast<std::uint8_t>((rng.next() % 10U));
            noise[0] = static_cast<std::byte>((kInputWireVersion << 4U) | (msgType & 0x0FU));
        }

        InputWirePacket parsed{};
        if (parseInputPacket(std::span<const std::byte>(noise.data(), len), parsed)) {
            ++validCount;
            std::array<std::byte, kMaxInputWirePacketBytes> roundTrip{};
            const std::size_t written = serializeInputPacket(roundTrip, parsed);
            EXPECT_GT(written, 0U);
            EXPECT_EQ(written, len);
        }
    }

    EXPECT_GT(validCount, 0U);
    if (remoteplay::test::ScopedAllocationCounter::isTrackingEnabled()) {
        EXPECT_EQ(allocCounter.allocations(), 0U);
    }
}

TEST(InputProtocolTest, InputStateSync_ReconcilerEliminatesStuckKeysAndButtons) {
    input::GuestInputStateTracker guestTracker;
    input::HostInputStateReconciler hostReconciler;
    RecordingInputInjector injector;

    // Guest presses W (0x11), Left Shift (0x2A), Right Arrow (0x4D, extended), and Left Mouse.
    guestTracker.recordKey(0x11U, false, true);
    guestTracker.recordKey(0x2AU, false, true);
    guestTracker.recordKey(0x4DU, true, true);
    guestTracker.recordMouseButton(input::MouseButton::Left, true);

    hostReconciler.applyKeyEvent(
        KeyEventMessage{
            .flags = kKeyFlagDown, .sequence = 1U, .timestampUs = 100U, .scancode = 0x11U},
        injector);
    hostReconciler.applyKeyEvent(
        KeyEventMessage{
            .flags = kKeyFlagDown, .sequence = 2U, .timestampUs = 110U, .scancode = 0x2AU},
        injector);
    hostReconciler.applyKeyEvent(
        KeyEventMessage{
            .flags = static_cast<std::uint8_t>(kKeyFlagDown | kKeyFlagExtended),
            .sequence = 3U,
            .timestampUs = 120U,
            .scancode = 0x4DU,
        },
        injector);
    hostReconciler.applyMouseButton(
        MouseButtonMessage{
            .pressed = true, .sequence = 4U, .timestampUs = 130U, .button = MouseButtonWire::Left},
        injector);

    EXPECT_TRUE(hostReconciler.heldKeys().test(0x11U, false));
    EXPECT_TRUE(hostReconciler.heldKeys().test(0x4DU, true));
    EXPECT_EQ(hostReconciler.heldMouseButtonsMask(), 0x01U);

    // Simulate lost release packets for W and Left Mouse on the Guest side, plus a missed Space
    // key down packet.
    guestTracker.recordKey(0x11U, false, false);
    guestTracker.recordKey(0x39U, false, true); // Space pressed on Guest, missed on Host
    guestTracker.recordMouseButton(input::MouseButton::Left, false);

    injector.keyOps.clear();
    injector.buttonOps.clear();

    const InputStateSyncMessage sync1 = guestTracker.buildSyncSnapshot(10U, 2000U, 1U);
    hostReconciler.applyStateSync(sync1, injector, true);

    EXPECT_FALSE(hostReconciler.heldKeys().test(0x11U, false));
    EXPECT_TRUE(hostReconciler.heldKeys().test(0x2AU, false));
    EXPECT_TRUE(hostReconciler.heldKeys().test(0x4DU, true));
    EXPECT_TRUE(hostReconciler.heldKeys().test(0x39U, false));
    EXPECT_EQ(hostReconciler.heldMouseButtonsMask(), 0x00U);
    EXPECT_EQ(hostReconciler.stats().stuckKeysReleased, 1U);
    EXPECT_EQ(hostReconciler.stats().missingKeysPressed, 1U);
    EXPECT_EQ(hostReconciler.stats().stuckButtonsReleased, 1U);

    // Stale InputStateSync from an older epoch must be ignored cleanly.
    const InputStateSyncMessage staleEpochSync = guestTracker.buildSyncSnapshot(11U, 1900U, 0U);
    hostReconciler.applyStateSync(staleEpochSync, injector, true);
    EXPECT_EQ(hostReconciler.stats().stalePacketsDropped, 1U);

    // Stale MouseMoveAbs packet (older 16-bit wrapped sequence) must be dropped.
    hostReconciler.applyMouseMoveAbs(MouseMoveAbsMessage{.flags = 0U,
                                                         .sequence = 100U,
                                                         .timestampUs = 3000U,
                                                         .normalizedX = 5000U,
                                                         .normalizedY = 6000U,
                                                         .monitorId = 0U},
                                     injector);
    hostReconciler.applyMouseMoveAbs(MouseMoveAbsMessage{.flags = 0U,
                                                         .sequence = 99U,
                                                         .timestampUs = 2900U,
                                                         .normalizedX = 1U,
                                                         .normalizedY = 1U,
                                                         .monitorId = 0U},
                                     injector);
    EXPECT_EQ(injector.absMoveCount, 1U);
    EXPECT_EQ(injector.lastAbsX, 5000U);
    EXPECT_EQ(hostReconciler.stats().stalePacketsDropped, 2U);

    hostReconciler.releaseAll(injector);
    EXPECT_EQ(injector.releaseAllCount, 1U);
    EXPECT_EQ(hostReconciler.heldMouseButtonsMask(), 0U);
    EXPECT_FALSE(hostReconciler.heldKeys().test(0x2AU, false));
}

} // namespace
} // namespace remoteplay::protocol
