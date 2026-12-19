#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/MemoryPool.hpp"
#include "remoteplay/network/QosDscp.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

namespace remoteplay::network {

/// Configuration for the microsecond packet pacer spreading lossless video bursts evenly across
/// 50-65% of each frame interval while immediately preempting for Input / Control / Audio / NACK.
struct PacketPacerConfig {
    bool enabled{true};
    double burstSpreadFraction{0.55}; ///< Clamped to [0.50, 0.65] of frame interval
    std::uint32_t defaultFrameIntervalUs{16667U};
    std::uint32_t spinTailUs{120U};     ///< Final QPC spin precision window after high-res timer
    std::uint32_t maxBatchPerWake{64U}; ///< Max video packets dispatched per pacing tick
};

struct PacerStats {
    std::uint64_t highPrioritySent{0};
    std::uint64_t videoPacketsSent{0};
    std::uint64_t highPriorityPreemptions{0};
    std::uint64_t droppedQueueFull{0};
    double avgPacingDelayErrorUs{0.0};
    bool highResTimerActive{false};
};

using PacketDispatchCallback = std::function<void(std::span<const std::byte>, TrafficClass)>;

/// High-resolution microsecond packet pacer backed by Windows CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
/// and lock-free MPSC/SPSC queues (zero dynamic heap allocations during steady-state pacing).
class PacketPacer final {
public:
    PacketPacer();
    ~PacketPacer();

    PacketPacer(const PacketPacer&) = delete;
    PacketPacer& operator=(const PacketPacer&) = delete;
    PacketPacer(PacketPacer&&) = delete;
    PacketPacer& operator=(PacketPacer&&) = delete;

    [[nodiscard]] core::Status start(const PacketPacerConfig& config,
                                     PacketDispatchCallback dispatchFn);
    void stop() noexcept;

    /// Thread-safe (MPSC): enqueues an Input / Control / Audio / Fast NACK packet that
    /// immediately wakes the pacer and preempts any queued video burst.
    [[nodiscard]] bool enqueueHighPriority(core::SharedPooledBuffer packet,
                                           TrafficClass trafficClass) noexcept;

    /// Producer-side (Video thread): enqueues a paced video/FEC packet scheduled for
    /// `releaseTimeUs`.
    [[nodiscard]] bool enqueueVideoPacket(core::SharedPooledBuffer packet,
                                          std::int64_t releaseTimeUs) noexcept;

    /// Computes evenly distributed release timestamp for shard `index` of `totalPackets` in a
    /// burst.
    [[nodiscard]] std::int64_t computeReleaseTimeUs(std::int64_t frameStartUs,
                                                    std::uint32_t packetIndex,
                                                    std::uint32_t totalPacketsInFrame,
                                                    std::uint32_t frameIntervalUs) const noexcept;

    /// Blocks until both queues are drained (useful for clean shutdown & deterministic tests).
    void flush(std::uint32_t timeoutMs = 2000U) noexcept;

    [[nodiscard]] PacerStats stats() const noexcept;
    [[nodiscard]] bool isRunning() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::network
