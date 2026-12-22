#include "remoteplay/input/GuestInputPipeline.hpp"

#include "remoteplay/core/Clock.hpp"

#include <algorithm>
#include <utility>

namespace remoteplay::input {

GuestInputPipeline::GuestInputPipeline(const GuestInputPipelineConfig& config) noexcept
    : config_(config), coalescer_(config.mouseCoalesceWindowUs) {
    lastEffectiveMode_ = effectiveMouseMode();
    stats_.activeEffectiveMode = lastEffectiveMode_;
}

void GuestInputPipeline::setSendCallback(SendCallback callback) {
    sendCb_ = std::move(callback);
}

void GuestInputPipeline::setGrabStateCallback(GrabStateCallback callback) {
    grabCb_ = std::move(callback);
    if (grabCb_) {
        grabCb_(currentGrab_);
    }
}

void GuestInputPipeline::setConfig(const GuestInputPipelineConfig& config) noexcept {
    config_ = config;
    coalescer_.setCoalesceWindowUs(config.mouseCoalesceWindowUs);
    updateGrabState(core::nowUs());
}

void GuestInputPipeline::setEnabled(bool enabled, std::int64_t nowUs) noexcept {
    if (enabled_ == enabled) {
        return;
    }
    enabled_ = enabled;
    if (enabled_) {
        baseTimestampUs_ = nowUs;
        lastStateSyncUs_ = nowUs;
    } else {
        resetAllRemoteState(nowUs);
    }
    updateGrabState(nowUs);
}

void GuestInputPipeline::setInputPermissions(bool keyboardAllowed, bool mouseAllowed,
                                             std::int64_t nowUs) noexcept {
    if (keyboardAllowed_ == keyboardAllowed && mouseAllowed_ == mouseAllowed) {
        return;
    }
    const bool revokedKbd = keyboardAllowed_ && !keyboardAllowed;
    const bool revokedMouse = mouseAllowed_ && !mouseAllowed;
    keyboardAllowed_ = keyboardAllowed;
    mouseAllowed_ = mouseAllowed;
    if (revokedMouse) {
        coalescer_.discardPending();
    }
    if ((revokedKbd || revokedMouse) && enabled_) {
        resetAllRemoteState(nowUs);
    }
    updateGrabState(nowUs);
}

void GuestInputPipeline::setViewportFocused(bool focused, std::int64_t nowUs) noexcept {
    if (viewportFocused_ == focused) {
        return;
    }
    viewportFocused_ = focused;
    if (!focused) {
        resetAllRemoteState(nowUs);
    }
    updateGrabState(nowUs);
}

void GuestInputPipeline::setHostCursorVisible(bool visible, std::int64_t nowUs) noexcept {
    if (hostCursorVisible_ == visible) {
        return;
    }
    flushRelativeMotion(nowUs, true);
    hostCursorVisible_ = visible;
    updateGrabState(nowUs);
}

void GuestInputPipeline::setViewportBounds(float viewportWidth, float viewportHeight,
                                           const VideoContentRect& contentRect) noexcept {
    viewportWidth_ = std::max(1.0F, viewportWidth);
    viewportHeight_ = std::max(1.0F, viewportHeight);
    contentRect_ = contentRect;
}

void GuestInputPipeline::activateCapture(std::int64_t nowUs) noexcept {
    manualReleased_ = false;
    updateGrabState(nowUs);
}

void GuestInputPipeline::suppressKeyUpOnce(std::uint16_t sdlScancode) noexcept {
    if (sdlScancode == 0U) {
        return;
    }
    for (auto& slot : suppressedKeyUps_) {
        if (slot == 0U || slot == sdlScancode) {
            slot = sdlScancode;
            return;
        }
    }
    suppressedKeyUps_[0] = sdlScancode;
}

bool GuestInputPipeline::consumeSuppressedKeyUp(std::uint16_t sdlScancode) noexcept {
    if (sdlScancode == 0U) {
        return false;
    }
    for (auto& slot : suppressedKeyUps_) {
        if (slot == sdlScancode) {
            slot = 0U;
            return true;
        }
    }
    return false;
}

void GuestInputPipeline::handleLocalHotkeyTriggered(std::uint16_t chordKeySdlScancode,
                                                    bool releaseGrab, std::int64_t nowUs) noexcept {
    suppressKeyUpOnce(chordKeySdlScancode);
    ++stats_.suppressedHotkeyKeys;
    resetAllRemoteState(nowUs);
    if (releaseGrab) {
        manualReleased_ = true;
    }
    updateGrabState(nowUs);
}

void GuestInputPipeline::onKeyEvent(const RawKeyEventInput& ev) noexcept {
    const std::int64_t procStartUs = core::nowUs();
    if (!ev.down && consumeSuppressedKeyUp(ev.sdlScancode)) {
        return;
    }
    if (!enabled_ || !keyboardAllowed_ || !viewportFocused_ || manualReleased_) {
        return;
    }

    const Set1Scancode mapped = sdlScancodeToSet1(ev.sdlScancode);
    if (!mapped.valid()) {
        return;
    }

    std::uint8_t flags = 0U;
    if (ev.down) {
        flags |= protocol::kKeyFlagDown;
    }
    if (mapped.extended) {
        flags |= protocol::kKeyFlagExtended;
    }
    if (ev.repeat && ev.down) {
        flags |= protocol::kKeyFlagRepeat;
    }

    tracker_.recordKey(mapped.scancode, mapped.extended, ev.down);

    const protocol::KeyEventMessage msg{
        .flags = flags,
        .sequence = reliableSeq_++,
        .timestampUs = nextWireTimestampUs(ev.timestampUs),
        .scancode = mapped.scancode,
    };
    emitPacket(protocol::DataChannelKind::InputReliable, msg, procStartUs);
    ++stats_.keyEventsSent;
}

void GuestInputPipeline::onMouseMotion(const RawMouseMotionInput& ev) noexcept {
    const std::int64_t procStartUs = core::nowUs();
    if (!enabled_ || !mouseAllowed_ || !viewportFocused_ || manualReleased_) {
        return;
    }

    const auto mode = effectiveMouseMode();
    if (mode == MouseTrackingMode::Relative) {
        coalescer_.accumulateRelative(ev.dx, ev.dy, ev.timestampUs);
        flushRelativeMotion(ev.timestampUs, false);
        const std::int64_t doneUs = core::nowUs();
        const double latencyUs =
            static_cast<double>(std::max<std::int64_t>(0, doneUs - procStartUs));
        stats_.lastCaptureToSendUs = latencyUs;
        if (latencyUs > stats_.maxCaptureToSendUs) {
            stats_.maxCaptureToSendUs = latencyUs;
        }
        return;
    }

    const auto absMsg =
        normalizeAbsoluteCursor(ev.x, ev.y, viewportWidth_, viewportHeight_, contentRect_,
                                realtimeSeq_++, nextWireTimestampUs(ev.timestampUs));
    coalescer_.recordAbsoluteSent();
    emitPacket(protocol::DataChannelKind::InputRealtime, absMsg, procStartUs);
}

void GuestInputPipeline::onMouseButton(const RawMouseButtonInput& ev) noexcept {
    const std::int64_t procStartUs = core::nowUs();
    if (!enabled_ || !mouseAllowed_ || !viewportFocused_ || manualReleased_) {
        return;
    }

    std::uint8_t wireBtnIdx = 0U;
    if (!sdlMouseButtonToWire(ev.sdlButton, wireBtnIdx)) {
        return;
    }

    const auto mode = effectiveMouseMode();
    if (mode == MouseTrackingMode::Relative) {
        // Ensure pointer motion preceding a click arrives before the click itself.
        flushRelativeMotion(ev.timestampUs, true);
    } else if (ev.down) {
        const auto absMsg =
            normalizeAbsoluteCursor(ev.x, ev.y, viewportWidth_, viewportHeight_, contentRect_,
                                    realtimeSeq_++, nextWireTimestampUs(ev.timestampUs));
        coalescer_.recordAbsoluteSent();
        emitPacket(protocol::DataChannelKind::InputRealtime, absMsg, procStartUs);
    }

    const auto wireBtn = static_cast<protocol::MouseButtonWire>(wireBtnIdx);
    tracker_.recordMouseButton(static_cast<MouseButton>(wireBtnIdx), ev.down);

    const protocol::MouseButtonMessage msg{
        .pressed = ev.down,
        .sequence = reliableSeq_++,
        .timestampUs = nextWireTimestampUs(ev.timestampUs),
        .button = wireBtn,
    };
    emitPacket(protocol::DataChannelKind::InputReliable, msg, procStartUs);
    ++stats_.buttonEventsSent;
}

void GuestInputPipeline::onMouseWheel(const RawMouseWheelInput& ev) noexcept {
    const std::int64_t procStartUs = core::nowUs();
    if (!enabled_ || !mouseAllowed_ || !viewportFocused_ || manualReleased_) {
        return;
    }
    if (ev.deltaX == 0 && ev.deltaY == 0) {
        return;
    }

    if (effectiveMouseMode() == MouseTrackingMode::Relative) {
        flushRelativeMotion(ev.timestampUs, true);
    }

    const protocol::MouseWheelMessage msg{
        .highResolution = ev.highResolution,
        .sequence = reliableSeq_++,
        .timestampUs = nextWireTimestampUs(ev.timestampUs),
        .deltaX = ev.deltaX,
        .deltaY = ev.deltaY,
    };
    emitPacket(protocol::DataChannelKind::InputReliable, msg, procStartUs);
    ++stats_.wheelEventsSent;
}

void GuestInputPipeline::tick(std::int64_t nowUs) noexcept {
    if (!enabled_ || !viewportFocused_ || manualReleased_) {
        return;
    }

    flushRelativeMotion(nowUs, false);

    if (config_.stateSyncIntervalUs > 0LL &&
        (nowUs - lastStateSyncUs_) >= config_.stateSyncIntervalUs) {
        sendStateSyncNow(nowUs);
    }
}

void GuestInputPipeline::flushMouse(std::int64_t nowUs) noexcept {
    if (!enabled_ || !viewportFocused_ || manualReleased_) {
        return;
    }
    flushRelativeMotion(nowUs, true);
}

void GuestInputPipeline::resetAllRemoteState(std::int64_t nowUs) noexcept {
    coalescer_.discardPending();
    tracker_.clearAll();
    ++syncEpoch_;
    if (enabled_) {
        sendStateSyncNow(nowUs);
    }
}

MouseTrackingMode GuestInputPipeline::effectiveMouseMode() const noexcept {
    if (config_.mouseMode != MouseTrackingMode::Auto) {
        return config_.mouseMode;
    }
    return hostCursorVisible_ ? MouseTrackingMode::Absolute : MouseTrackingMode::Relative;
}

GuestGrabState GuestInputPipeline::grabState() const noexcept {
    return currentGrab_;
}

GuestInputPipelineStats GuestInputPipeline::stats() const noexcept {
    GuestInputPipelineStats s = stats_;
    s.mouse = coalescer_.stats();
    s.activeEffectiveMode = effectiveMouseMode();
    s.grabState = currentGrab_;
    return s;
}

std::uint32_t GuestInputPipeline::nextWireTimestampUs(std::int64_t nowUs) const noexcept {
    if (nowUs <= baseTimestampUs_) {
        return 0U;
    }
    return static_cast<std::uint32_t>(nowUs - baseTimestampUs_);
}

void GuestInputPipeline::updateGrabState(std::int64_t nowUs) noexcept {
    const MouseTrackingMode nextMode = effectiveMouseMode();
    if (nextMode != lastEffectiveMode_) {
        lastEffectiveMode_ = nextMode;
        ++stats_.modeSwitches;
    }

    GuestGrabState next{};
    next.manualReleased = manualReleased_;
    if (enabled_ && viewportFocused_ && !manualReleased_) {
        next.relativeMouse = mouseAllowed_ && (nextMode == MouseTrackingMode::Relative);
        next.grabMouse = next.relativeMouse;
        next.grabKeyboard = keyboardAllowed_ && config_.grabSystemShortcuts;
    }

    if (next != currentGrab_) {
        currentGrab_ = next;
        if (next.relativeMouse) {
            coalescer_.discardPending();
        } else {
            flushRelativeMotion(nowUs, true);
        }
        if (grabCb_) {
            grabCb_(currentGrab_);
        }
    }
}

void GuestInputPipeline::flushRelativeMotion(std::int64_t nowUs, bool force) noexcept {
    const std::int64_t procStartUs = core::nowUs();
    while (const auto rel =
               coalescer_.flushIfReady(nowUs, realtimeSeq_, nextWireTimestampUs(nowUs), force)) {
        ++realtimeSeq_;
        emitPacket(protocol::DataChannelKind::InputRealtime, *rel, procStartUs);
    }
}

void GuestInputPipeline::sendStateSyncNow(std::int64_t nowUs) noexcept {
    const std::int64_t procStartUs = core::nowUs();
    lastStateSyncUs_ = nowUs;
    const auto syncMsg =
        tracker_.buildSyncSnapshot(reliableSeq_++, nextWireTimestampUs(nowUs), syncEpoch_);
    emitPacket(protocol::DataChannelKind::InputReliable, syncMsg, procStartUs);
    ++stats_.stateSyncsSent;
}

void GuestInputPipeline::emitPacket(protocol::DataChannelKind channel,
                                    const protocol::InputWirePacket& packet,
                                    std::int64_t captureStartUs) noexcept {
    if (!sendCb_) {
        return;
    }
    const std::size_t n = protocol::serializeInputPacket(scratch_, packet);
    if (n == 0U) {
        return;
    }
    sendCb_(channel, std::span<const std::byte>(scratch_.data(), n));

    const std::int64_t doneUs = core::nowUs();
    if (doneUs >= captureStartUs && captureStartUs > 0LL) {
        const double latencyUs = static_cast<double>(doneUs - captureStartUs);
        stats_.lastCaptureToSendUs = latencyUs;
        if (latencyUs > stats_.maxCaptureToSendUs) {
            stats_.maxCaptureToSendUs = latencyUs;
        }
    }
}

} // namespace remoteplay::input
