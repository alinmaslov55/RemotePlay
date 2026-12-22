#pragma once

#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"

#include <cstdint>

namespace remoteplay::input {

/// Guest-side lock-free/zero-alloc held input bitset tracker generating periodic InputStateSync
/// snapshots to eliminate drift and stuck keys across sessions.
class GuestInputStateTracker final {
public:
    void recordKey(std::uint16_t scancode, bool extended, bool down) noexcept;
    void recordMouseButton(MouseButton button, bool pressed) noexcept;
    void recordGamepadActive(std::uint8_t controllerSlot, bool active) noexcept;
    void clearAll() noexcept;

    [[nodiscard]] protocol::InputStateSyncMessage
    buildSyncSnapshot(std::uint16_t sequence, std::uint32_t timestampUs,
                      std::uint32_t syncEpoch) const noexcept;

    [[nodiscard]] const protocol::InputKeyBitset& heldKeys() const noexcept {
        return keys_;
    }
    [[nodiscard]] std::uint8_t heldMouseButtonsMask() const noexcept {
        return mouseButtonsMask_;
    }
    [[nodiscard]] std::uint8_t activeGamepadSlotsMask() const noexcept {
        return activeGamepadSlotsMask_;
    }

private:
    protocol::InputKeyBitset keys_{};
    std::uint8_t mouseButtonsMask_{0U};
    std::uint8_t activeGamepadSlotsMask_{0U};
};

struct InputReconcileStats {
    std::uint64_t stuckKeysReleased{0U};
    std::uint64_t missingKeysPressed{0U};
    std::uint64_t stuckButtonsReleased{0U};
    std::uint64_t missingButtonsPressed{0U};
    std::uint64_t stalePacketsDropped{0U};
};

/// Host-side stateful input applier and periodic InputStateSync reconciler driving IInputInjector.
class HostInputStateReconciler final {
public:
    void applyKeyEvent(const protocol::KeyEventMessage& msg, IInputInjector& injector) noexcept;
    void applyMouseMoveRel(const protocol::MouseMoveRelMessage& msg,
                           IInputInjector& injector) noexcept;
    void applyMouseMoveAbs(const protocol::MouseMoveAbsMessage& msg,
                           IInputInjector& injector) noexcept;
    void applyMouseButton(const protocol::MouseButtonMessage& msg,
                          IInputInjector& injector) noexcept;
    void applyMouseWheel(const protocol::MouseWheelMessage& msg, IInputInjector& injector) noexcept;

    /// Compares Host's held remote bitsets against Guest's authoritative InputStateSync snapshot.
    /// Immediately releases any stuck key/button that Host believes held while Guest reports up;
    /// optionally presses missed keys when `pressMissingKeys` is true.
    void applyStateSync(const protocol::InputStateSyncMessage& sync, IInputInjector& injector,
                        bool pressMissingKeys = false) noexcept;

    void releaseAll(IInputInjector& injector) noexcept;
    void resetTracking() noexcept;

    [[nodiscard]] const protocol::InputKeyBitset& heldKeys() const noexcept {
        return heldKeys_;
    }
    [[nodiscard]] std::uint8_t heldMouseButtonsMask() const noexcept {
        return heldMouseButtonsMask_;
    }
    [[nodiscard]] InputReconcileStats stats() const noexcept {
        return stats_;
    }

private:
    protocol::InputKeyBitset heldKeys_{};
    std::uint8_t heldMouseButtonsMask_{0U};
    bool hasLastAbsSeq_{false};
    std::uint16_t lastAbsSeq_{0U};
    bool hasLastSyncEpoch_{false};
    std::uint32_t lastSyncEpoch_{0U};
    InputReconcileStats stats_{};
};

} // namespace remoteplay::input
