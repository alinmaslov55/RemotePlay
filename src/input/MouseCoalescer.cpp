#include "remoteplay/input/MouseCoalescer.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace remoteplay::input {

void MouseMotionCoalescer::accumulateRelative(std::int32_t dx, std::int32_t dy,
                                              std::int64_t timestampUs) noexcept {
    ++stats_.rawRelEvents;
    stats_.totalRawDx += dx;
    stats_.totalRawDy += dy;

    if (dx == 0 && dy == 0) {
        return;
    }

    if (!hasWindowStart_) {
        hasWindowStart_ = true;
        windowStartUs_ = timestampUs;
    }
    pendingDx_ += dx;
    pendingDy_ += dy;
}

std::optional<protocol::MouseMoveRelMessage>
MouseMotionCoalescer::flushIfReady(std::int64_t nowUs, std::uint16_t sequence,
                                   std::uint32_t wireTimestampUs, bool force) noexcept {
    if (pendingDx_ == 0 && pendingDy_ == 0) {
        hasWindowStart_ = false;
        return std::nullopt;
    }

    if (!force && hasWindowStart_ && (nowUs - windowStartUs_) < coalesceWindowUs_) {
        return std::nullopt;
    }

    constexpr auto kMinI32 = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min());
    constexpr auto kMaxI32 = static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max());

    const std::int64_t emitDx64 = std::clamp(pendingDx_, kMinI32, kMaxI32);
    const std::int64_t emitDy64 = std::clamp(pendingDy_, kMinI32, kMaxI32);

    pendingDx_ -= emitDx64;
    pendingDy_ -= emitDy64;

    if (pendingDx_ == 0 && pendingDy_ == 0) {
        hasWindowStart_ = false;
    } else {
        windowStartUs_ = nowUs;
    }

    stats_.totalSentDx += emitDx64;
    stats_.totalSentDy += emitDy64;
    ++stats_.flushedRelPackets;

    return protocol::MouseMoveRelMessage{
        .flags = 0U,
        .sequence = sequence,
        .timestampUs = wireTimestampUs,
        .dx = static_cast<std::int32_t>(emitDx64),
        .dy = static_cast<std::int32_t>(emitDy64),
    };
}

protocol::MouseMoveAbsMessage normalizeAbsoluteCursor(float mouseX, float mouseY,
                                                      float viewportWidth, float viewportHeight,
                                                      const VideoContentRect& contentRect,
                                                      std::uint16_t sequence,
                                                      std::uint32_t wireTimestampUs) noexcept {
    const bool useRect = (contentRect.width > 0.5F && contentRect.height > 0.5F);
    const float originX = useRect ? contentRect.x : 0.0F;
    const float originY = useRect ? contentRect.y : 0.0F;
    const float spanW = useRect ? contentRect.width : std::max(1.0F, viewportWidth);
    const float spanH = useRect ? contentRect.height : std::max(1.0F, viewportHeight);

    const float u = std::clamp((mouseX - originX) / spanW, 0.0F, 1.0F);
    const float v = std::clamp((mouseY - originY) / spanH, 0.0F, 1.0F);

    const auto normX = static_cast<std::uint16_t>(
        std::clamp(std::llround(static_cast<double>(u) * 65535.0), 0LL, 65535LL));
    const auto normY = static_cast<std::uint16_t>(
        std::clamp(std::llround(static_cast<double>(v) * 65535.0), 0LL, 65535LL));

    return protocol::MouseMoveAbsMessage{
        .flags = 0U,
        .sequence = sequence,
        .timestampUs = wireTimestampUs,
        .normalizedX = normX,
        .normalizedY = normY,
        .monitorId = contentRect.monitorId,
    };
}

} // namespace remoteplay::input
