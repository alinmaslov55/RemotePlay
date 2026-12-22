#pragma once

#include "remoteplay/protocol/InputProtocol.hpp"

#include <cstdint>
#include <optional>

namespace remoteplay::input {

enum class MouseTrackingMode : std::uint8_t {
    Auto = 0,     ///< Switches automatically by Host cursor visibility (desktop Abs vs game Rel)
    Relative = 1, ///< Always lock & send raw relative hardware deltas
    Absolute = 2, ///< Always map window coordinates to normalized [0..65535]
};

/// Active rendered stream rectangle within the Guest viewport window (window pixels/DIPs matching
/// SDL mouse event coordinates), used to map Absolute cursor positions accurately when letterboxed.
struct VideoContentRect {
    float x{0.0F};
    float y{0.0F};
    float width{0.0F};
    float height{0.0F};
    std::uint32_t monitorId{0U};
};

struct MouseCoalescerStats {
    std::uint64_t rawRelEvents{0U};
    std::int64_t totalRawDx{0};
    std::int64_t totalRawDy{0};
    std::int64_t totalSentDx{0};
    std::int64_t totalSentDy{0};
    std::uint64_t flushedRelPackets{0U};
    std::uint64_t absPackets{0U};
};

/// Lossless high-polling mouse delta coalescer (supports 1000-8000 Hz mice with 0 lost counts).
/// Accumulates exact dx/dy sums over a configurable coalesce window (default 1000 us = 1 ms) and
/// clamps overflow cleanly across consecutive MouseMoveRel packets without ever dropping a count.
class MouseMotionCoalescer final {
public:
    explicit MouseMotionCoalescer(std::int64_t coalesceWindowUs = 1000LL) noexcept
        : coalesceWindowUs_(coalesceWindowUs > 0LL ? coalesceWindowUs : 1000LL) {}

    void setCoalesceWindowUs(std::int64_t windowUs) noexcept {
        coalesceWindowUs_ = (windowUs > 0LL) ? windowUs : 1000LL;
    }

    [[nodiscard]] std::int64_t coalesceWindowUs() const noexcept {
        return coalesceWindowUs_;
    }

    /// Accumulates raw hardware mouse counts in O(1) with zero allocations.
    void accumulateRelative(std::int32_t dx, std::int32_t dy, std::int64_t timestampUs) noexcept;

    /// Returns a coalesced MouseMoveRelMessage iff accumulated motion is non-zero AND either
    /// `force == true` or `coalesceWindowUs` has elapsed since the first un-flushed event.
    [[nodiscard]] std::optional<protocol::MouseMoveRelMessage>
    flushIfReady(std::int64_t nowUs, std::uint16_t sequence, std::uint32_t wireTimestampUs,
                 bool force = false) noexcept;

    [[nodiscard]] bool hasPendingRelative() const noexcept {
        return pendingDx_ != 0 || pendingDy_ != 0;
    }

    void recordAbsoluteSent() noexcept {
        ++stats_.absPackets;
    }

    void discardPending() noexcept {
        pendingDx_ = 0;
        pendingDy_ = 0;
        hasWindowStart_ = false;
        windowStartUs_ = 0;
    }

    [[nodiscard]] MouseCoalescerStats stats() const noexcept {
        return stats_;
    }

private:
    std::int64_t coalesceWindowUs_{1000LL};
    std::int64_t pendingDx_{0};
    std::int64_t pendingDy_{0};
    std::int64_t windowStartUs_{0};
    bool hasWindowStart_{false};
    MouseCoalescerStats stats_{};
};

/// Normalizes window coordinates `(mouseX, mouseY)` inside `contentRect` into `[0..65535]`.
/// When `contentRect` has zero width/height, falls back to `(viewportWidth, viewportHeight)`.
[[nodiscard]] protocol::MouseMoveAbsMessage
normalizeAbsoluteCursor(float mouseX, float mouseY, float viewportWidth, float viewportHeight,
                        const VideoContentRect& contentRect, std::uint16_t sequence,
                        std::uint32_t wireTimestampUs) noexcept;

} // namespace remoteplay::input
