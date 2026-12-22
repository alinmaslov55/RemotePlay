#include "remoteplay/input/InputStateSync.hpp"

#include <bit>

namespace remoteplay::input {

namespace {

static_assert(static_cast<std::uint8_t>(MouseButton::Left) ==
              static_cast<std::uint8_t>(protocol::MouseButtonWire::Left));
static_assert(static_cast<std::uint8_t>(MouseButton::Right) ==
              static_cast<std::uint8_t>(protocol::MouseButtonWire::Right));
static_assert(static_cast<std::uint8_t>(MouseButton::Middle) ==
              static_cast<std::uint8_t>(protocol::MouseButtonWire::Middle));
static_assert(static_cast<std::uint8_t>(MouseButton::XButton1) ==
              static_cast<std::uint8_t>(protocol::MouseButtonWire::XButton1));
static_assert(static_cast<std::uint8_t>(MouseButton::XButton2) ==
              static_cast<std::uint8_t>(protocol::MouseButtonWire::XButton2));

[[nodiscard]] constexpr bool isSeqNewer16(std::uint16_t nextSeq, std::uint16_t prevSeq) noexcept {
    return static_cast<std::int16_t>(nextSeq - prevSeq) > 0;
}

} // namespace

void GuestInputStateTracker::recordKey(std::uint16_t scancode, bool extended, bool down) noexcept {
    keys_.set(scancode, extended, down);
}

void GuestInputStateTracker::recordMouseButton(MouseButton button, bool pressed) noexcept {
    const auto idx = static_cast<std::uint8_t>(button);
    if (idx > static_cast<std::uint8_t>(MouseButton::XButton2)) {
        return;
    }
    const auto mask = static_cast<std::uint8_t>(1U << idx);
    if (pressed) {
        mouseButtonsMask_ |= mask;
    } else {
        mouseButtonsMask_ &= static_cast<std::uint8_t>(~mask);
    }
}

void GuestInputStateTracker::recordGamepadActive(std::uint8_t controllerSlot,
                                                 bool active) noexcept {
    if (controllerSlot >= protocol::kMaxGamepadSlots) {
        return;
    }
    const auto mask = static_cast<std::uint8_t>(1U << controllerSlot);
    if (active) {
        activeGamepadSlotsMask_ |= mask;
    } else {
        activeGamepadSlotsMask_ &= static_cast<std::uint8_t>(~mask);
    }
}

void GuestInputStateTracker::clearAll() noexcept {
    keys_.clear();
    mouseButtonsMask_ = 0U;
    activeGamepadSlotsMask_ = 0U;
}

protocol::InputStateSyncMessage
GuestInputStateTracker::buildSyncSnapshot(std::uint16_t sequence, std::uint32_t timestampUs,
                                          std::uint32_t syncEpoch) const noexcept {
    protocol::InputStateSyncMessage sync{};
    sync.flags = 0U;
    sync.sequence = sequence;
    sync.timestampUs = timestampUs;
    sync.syncEpoch = syncEpoch;
    sync.mouseButtonsMask = mouseButtonsMask_;
    sync.activeGamepadSlotsMask = activeGamepadSlotsMask_;
    sync.keys = keys_;
    return sync;
}

void HostInputStateReconciler::applyKeyEvent(const protocol::KeyEventMessage& msg,
                                             IInputInjector& injector) noexcept {
    const bool down = msg.isDown();
    const bool extended = msg.isExtended();
    if (down) {
        (void)injector.keyDown(msg.scancode, extended);
    } else {
        (void)injector.keyUp(msg.scancode, extended);
    }
    heldKeys_.set(msg.scancode, extended, down);
}

void HostInputStateReconciler::applyMouseMoveRel(const protocol::MouseMoveRelMessage& msg,
                                                 IInputInjector& injector) noexcept {
    (void)injector.mouseMoveRelative(msg.dx, msg.dy);
}

void HostInputStateReconciler::applyMouseMoveAbs(const protocol::MouseMoveAbsMessage& msg,
                                                 IInputInjector& injector) noexcept {
    if (hasLastAbsSeq_ && !isSeqNewer16(msg.sequence, lastAbsSeq_)) {
        ++stats_.stalePacketsDropped;
        return;
    }
    hasLastAbsSeq_ = true;
    lastAbsSeq_ = msg.sequence;
    (void)injector.mouseMoveAbsolute(msg.normalizedX, msg.normalizedY, msg.monitorId);
}

void HostInputStateReconciler::applyMouseButton(const protocol::MouseButtonMessage& msg,
                                                IInputInjector& injector) noexcept {
    const auto idx = static_cast<std::uint8_t>(msg.button);
    if (idx > static_cast<std::uint8_t>(MouseButton::XButton2)) {
        return;
    }
    const auto btn = static_cast<MouseButton>(idx);
    (void)injector.mouseButton(btn, msg.pressed);
    const auto mask = static_cast<std::uint8_t>(1U << idx);
    if (msg.pressed) {
        heldMouseButtonsMask_ |= mask;
    } else {
        heldMouseButtonsMask_ &= static_cast<std::uint8_t>(~mask);
    }
}

void HostInputStateReconciler::applyMouseWheel(const protocol::MouseWheelMessage& msg,
                                               IInputInjector& injector) noexcept {
    (void)injector.mouseWheel(msg.deltaX, msg.deltaY);
}

void HostInputStateReconciler::applyStateSync(const protocol::InputStateSyncMessage& sync,
                                              IInputInjector& injector,
                                              bool pressMissingKeys) noexcept {
    if (hasLastSyncEpoch_ && static_cast<std::int32_t>(sync.syncEpoch - lastSyncEpoch_) < 0) {
        ++stats_.stalePacketsDropped;
        return;
    }
    hasLastSyncEpoch_ = true;
    lastSyncEpoch_ = sync.syncEpoch;

    // 1. Scan 512-bit key bitset in 8x 64-bit word ops (O(set-bits) stuck-key cleanup)
    for (std::size_t w = 0U; w < heldKeys_.words.size(); ++w) {
        const std::uint64_t hostWord = heldKeys_.words[w];
        const std::uint64_t syncWord = sync.keys.words[w];

        std::uint64_t stuckMask = hostWord & ~syncWord;
        while (stuckMask != 0ULL) {
            const int bit = std::countr_zero(stuckMask);
            stuckMask &= (stuckMask - 1ULL);
            const std::size_t globalBit = (w << 6U) + static_cast<std::size_t>(bit);
            const bool extended = globalBit >= 256U;
            const auto scancode = static_cast<std::uint16_t>(globalBit & 0xFFU);
            (void)injector.keyUp(scancode, extended);
            heldKeys_.set(scancode, extended, false);
            ++stats_.stuckKeysReleased;
        }

        if (pressMissingKeys) {
            std::uint64_t missingMask = syncWord & ~hostWord;
            while (missingMask != 0ULL) {
                const int bit = std::countr_zero(missingMask);
                missingMask &= (missingMask - 1ULL);
                const std::size_t globalBit = (w << 6U) + static_cast<std::size_t>(bit);
                const bool extended = globalBit >= 256U;
                const auto scancode = static_cast<std::uint16_t>(globalBit & 0xFFU);
                (void)injector.keyDown(scancode, extended);
                heldKeys_.set(scancode, extended, true);
                ++stats_.missingKeysPressed;
            }
        }
    }

    // 2. Reconcile 5 mouse buttons
    const std::uint8_t hostBtns = heldMouseButtonsMask_;
    const std::uint8_t syncBtns = sync.mouseButtonsMask & protocol::kMouseButtonsMaskAll;
    for (std::uint8_t idx = 0U; idx <= static_cast<std::uint8_t>(MouseButton::XButton2); ++idx) {
        const auto bitMask = static_cast<std::uint8_t>(1U << idx);
        const bool hostDown = (hostBtns & bitMask) != 0U;
        const bool syncDown = (syncBtns & bitMask) != 0U;
        if (hostDown && !syncDown) {
            (void)injector.mouseButton(static_cast<MouseButton>(idx), false);
            heldMouseButtonsMask_ &= static_cast<std::uint8_t>(~bitMask);
            ++stats_.stuckButtonsReleased;
        } else if (pressMissingKeys && !hostDown && syncDown) {
            (void)injector.mouseButton(static_cast<MouseButton>(idx), true);
            heldMouseButtonsMask_ |= bitMask;
            ++stats_.missingButtonsPressed;
        }
    }
}

void HostInputStateReconciler::releaseAll(IInputInjector& injector) noexcept {
    injector.releaseAllRemoteInputs();
    heldKeys_.clear();
    heldMouseButtonsMask_ = 0U;
}

void HostInputStateReconciler::resetTracking() noexcept {
    heldKeys_.clear();
    heldMouseButtonsMask_ = 0U;
    hasLastAbsSeq_ = false;
    lastAbsSeq_ = 0U;
    hasLastSyncEpoch_ = false;
    lastSyncEpoch_ = 0U;
}

} // namespace remoteplay::input
