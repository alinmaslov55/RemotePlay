#pragma once

#include "remoteplay/core/Error.hpp"
#include "remoteplay/core/FrameTypes.hpp"
#include "remoteplay/network/DelayGradientBwe.hpp"
#include "remoteplay/network/PacketPacer.hpp"
#include "remoteplay/network/QosDscp.hpp"
#include "remoteplay/protocol/MediaFeedback.hpp"
#include "remoteplay/protocol/ReedSolomonFec.hpp"
#include "remoteplay/protocol/RtpMediaHeader.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

namespace remoteplay::network {

struct MediaTransportSenderConfig {
    std::uint32_t videoSsrc{0x52505601U};
    std::uint32_t audioSsrc{0x52504101U};
    std::size_t mtuBytes{protocol::kDefaultMtuBytes}; ///< <= 1400 B to prevent IP fragmentation
    std::uint32_t poolPacketBlocks{24576U};  ///< Pre-allocated slab blocks (0 steady allocs)
    std::uint32_t frameIntervalUs{16667U};   ///< Target frame interval (16.67 ms = 60 FPS)
    std::int64_t maxNackDeadlineUs{12000LL}; ///< Cutoff past which NACKs are suppressed
    protocol::AdaptiveFecConfig fec{};
    PacketPacerConfig pacer{};
    DelayGradientBweConfig bwe{};
};

struct MediaSenderStats {
    std::uint64_t videoFramesSent{0};
    std::uint64_t audioFramesSent{0};
    std::uint64_t dataPacketsSent{0};
    std::uint64_t fecParityPacketsSent{0};
    std::uint64_t nackRetransmitsSent{0};
    std::uint64_t nackExpiredSuppressed{0};
    std::uint64_t rpiRequestsReceived{0};
    std::uint64_t pliRequestsReceived{0};
    double avgPacketizeAndFecUs{0.0};
    PacerStats pacer{};
    BandwidthEstimate bwe{};
};

/// Zero-copy high-bitrate RTP/SRTP media sender with Cauchy RS FEC, microsecond pacer,
/// Fast NACK retransmission cache (with strict deadline cutoff), RPI/PLI callbacks, and BWE.
class MediaTransportSender final {
public:
    using PacketSink = std::function<void(std::span<const std::byte>, TrafficClass)>;
    using RpiCallback =
        std::function<void(std::uint32_t corruptedFrameId, std::uint32_t lastGoodId)>;
    using PliCallback = std::function<void(std::uint32_t corruptedFrameId)>;

    MediaTransportSender();
    ~MediaTransportSender();

    MediaTransportSender(const MediaTransportSender&) = delete;
    MediaTransportSender& operator=(const MediaTransportSender&) = delete;
    MediaTransportSender(MediaTransportSender&&) = delete;
    MediaTransportSender& operator=(MediaTransportSender&&) = delete;

    [[nodiscard]] core::Status initialize(const MediaTransportSenderConfig& config,
                                          PacketSink sink);
    void shutdown() noexcept;

    void onRpiRequested(RpiCallback callback);
    void onPliRequested(PliCallback callback);

    /// Packetizes an encoded video frame into MTU-bounded RTP shards + adaptive Cauchy RS parity
    /// and schedules them across the pacer spread window (zero steady-state heap allocations).
    [[nodiscard]] core::Status sendVideoFrame(const core::EncodedVideoPacket& frame);

    /// Packetizes a lossless Raw PCM or Opus audio frame and dispatches it on the EF high-priority
    /// lane.
    [[nodiscard]] core::Status sendAudioFrame(const core::AudioFrameView& audio);

    /// Packetizes an encoded Raw PCM or Opus audio packet and dispatches it on the EF high-priority
    /// lane.
    [[nodiscard]] core::Status sendAudioPacket(const core::EncodedAudioPacket& audio);

    /// Dispatches a high-priority Input/Control/Rumble datagram preempting queued video bursts.
    [[nodiscard]] core::Status
    sendHighPriorityPacket(std::span<const std::byte> packet,
                           TrafficClass trafficClass = TrafficClass::InputControlEf);

    /// Processes incoming Fast NACK, RPI/PLI, and ArrivalFeedback packets from the Guest receiver.
    void onFeedbackPacket(std::span<const std::byte> feedbackPacket);

    void setObservedLossRateOverride(double lossRate) noexcept;
    void flushPacer(std::uint32_t timeoutMs = 2000U) noexcept;

    [[nodiscard]] MediaSenderStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct MediaTransportReceiverConfig {
    std::uint32_t feedbackSsrc{0x52504601U};
    std::size_t mtuBytes{protocol::kDefaultMtuBytes};
    std::size_t maxFrameBytes{1U * 1024U * 1024U}; ///< Pre-allocated per-slot frame slab (1 MiB)
    std::uint32_t maxBlocksPerFrame{16U};          ///< Pre-allocated FEC block metadata per slot
    bool enableFastNack{true};
    bool enableArrivalFeedback{true};
    std::int64_t nackTriggerDelayUs{800LL};
    std::int64_t maxNackDeadlineUs{12000LL};
    std::int64_t frameTimeoutUs{25000LL};
    std::uint32_t arrivalFeedbackPacketInterval{32U};
};

struct MediaReceiverStats {
    std::uint64_t packetsReceived{0};
    std::uint64_t videoFramesDelivered{0};
    std::uint64_t audioFramesDelivered{0};
    std::uint64_t framesRecoveredByFec{0};
    std::uint64_t framesRecoveredByNack{0};
    std::uint64_t framesUnrecoverable{0};
    std::uint64_t nacksSent{0};
    std::uint64_t rpiSent{0};
    std::uint64_t pliSent{0};
    double avgReassemblyUs{0.0};
};

/// Zero-copy RTP/SRTP media receiver performing 0-RTT Cauchy RS FEC recovery, Fast NACK emission,
/// RPI/PLI feedback, and arrival timing reporting (zero steady-state heap allocations).
class MediaTransportReceiver final {
public:
    using VideoFrameCallback = std::function<void(const core::EncodedVideoPacket&)>;
    using AudioFrameCallback = std::function<void(const core::AudioFrameView&)>;
    using FeedbackSink = std::function<void(std::span<const std::byte>)>;

    MediaTransportReceiver();
    ~MediaTransportReceiver();

    MediaTransportReceiver(const MediaTransportReceiver&) = delete;
    MediaTransportReceiver& operator=(const MediaTransportReceiver&) = delete;
    MediaTransportReceiver(MediaTransportReceiver&&) = delete;
    MediaTransportReceiver& operator=(MediaTransportReceiver&&) = delete;

    [[nodiscard]] core::Status initialize(const MediaTransportReceiverConfig& config,
                                          VideoFrameCallback onVideoFrame,
                                          AudioFrameCallback onAudioFrame,
                                          FeedbackSink feedbackSink);
    void shutdown() noexcept;

    /// Ingests a decrypted RTP/SRTP packet from MediaTrack::onRtpPacket (zero steady-state allocs).
    void onIncomingPacket(std::span<const std::byte> rtpPacket);

    /// Checks active incomplete frames against `frameTimeoutUs` and emits NACK / RPI / PLI as
    /// needed.
    void pollTimeouts(std::int64_t nowUs);

    [[nodiscard]] MediaReceiverStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace remoteplay::network
