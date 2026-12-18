#pragma once

#include "remoteplay/protocol/RtpMediaHeader.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace remoteplay::protocol {

enum class MediaFeedbackKind : std::uint8_t {
    FastNack = 1,
    RpiReferenceInvalidation = 2,
    PliKeyframeRequest = 3,
    ArrivalFeedback = 4,
};

/// Compact binary Fast NACK covering baseSeq + up to 64 subsequent packets in 24 payload bytes.
struct FastNackMessage {
    std::uint32_t frameId{0};
    std::uint16_t baseSequence{0};
    std::uint64_t lostBitmask{0}; ///< Bit i (0..63) set => (baseSequence + 1 + i) is missing.
    std::int64_t senderTimestampUs{0};
};

/// Reference Picture Invalidation (RPI) or Picture Loss Indication (PLI / IDR) request to Host
/// encoder.
struct RpiPliMessage {
    MediaFeedbackKind kind{MediaFeedbackKind::RpiReferenceInvalidation};
    std::uint32_t corruptedFrameId{0};
    std::uint32_t lastGoodFrameId{0};
    std::int64_t senderTimestampUs{0};
};

/// Receiver-to-sender arrival timing sample feeding Host DelayGradientBwe & RTT telemetry.
struct ArrivalFeedbackMessage {
    std::uint16_t lastSequence{0};
    std::uint16_t observedLossPermille{0}; ///< 0..1000 (e.g., 30 == 3.0% loss)
    std::int64_t senderSendTimeUs{0};
    std::int64_t receiverArrivalTimeUs{0};
    std::uint32_t receivedBytesWindow{0};
    std::uint32_t windowDurationUs{0};
};

inline constexpr std::size_t kFeedbackHeaderBytes = kRtpHeaderBytes + 4U; // RTP + kind + reserved
inline constexpr std::size_t kFastNackPacketBytes = kFeedbackHeaderBytes + 24U;
inline constexpr std::size_t kRpiPliPacketBytes = kFeedbackHeaderBytes + 16U;
inline constexpr std::size_t kArrivalFeedbackPacketBytes = kFeedbackHeaderBytes + 28U;

[[nodiscard]] inline bool serializeFastNack(std::span<std::byte> out, std::uint16_t rtpSeq,
                                            std::uint32_t ssrc,
                                            const FastNackMessage& msg) noexcept {
    if (out.size() < kFastNackPacketBytes) {
        return false;
    }
    const RtpHeader rtp{
        .payloadType = kPtMediaFeedback,
        .marker = true,
        .sequenceNumber = rtpSeq,
        .timestamp = static_cast<std::uint32_t>(msg.senderTimestampUs & 0xFFFFFFFFLL),
        .ssrc = ssrc,
    };
    if (!serializeRtpHeader(out, rtp)) {
        return false;
    }
    std::byte* p = out.data() + kRtpHeaderBytes;
    p[0] = static_cast<std::byte>(MediaFeedbackKind::FastNack);
    p[1] = std::byte{0};
    p[2] = std::byte{0};
    p[3] = std::byte{0};
    writeLe32(p + 4U, msg.frameId);
    writeLe16(p + 8U, msg.baseSequence);
    writeLe16(p + 10U, 0U);
    writeLe64(p + 12U, msg.lostBitmask);
    writeLe64(p + 20U, static_cast<std::uint64_t>(msg.senderTimestampUs));
    return true;
}

[[nodiscard]] inline bool serializeRpiPli(std::span<std::byte> out, std::uint16_t rtpSeq,
                                          std::uint32_t ssrc, const RpiPliMessage& msg) noexcept {
    if (out.size() < kRpiPliPacketBytes) {
        return false;
    }
    const RtpHeader rtp{
        .payloadType = kPtMediaFeedback,
        .marker = true,
        .sequenceNumber = rtpSeq,
        .timestamp = static_cast<std::uint32_t>(msg.senderTimestampUs & 0xFFFFFFFFLL),
        .ssrc = ssrc,
    };
    if (!serializeRtpHeader(out, rtp)) {
        return false;
    }
    std::byte* p = out.data() + kRtpHeaderBytes;
    p[0] = static_cast<std::byte>(msg.kind);
    p[1] = std::byte{0};
    p[2] = std::byte{0};
    p[3] = std::byte{0};
    writeLe32(p + 4U, msg.corruptedFrameId);
    writeLe32(p + 8U, msg.lastGoodFrameId);
    writeLe64(p + 12U, static_cast<std::uint64_t>(msg.senderTimestampUs));
    return true;
}

[[nodiscard]] inline bool serializeArrivalFeedback(std::span<std::byte> out, std::uint16_t rtpSeq,
                                                   std::uint32_t ssrc,
                                                   const ArrivalFeedbackMessage& msg) noexcept {
    if (out.size() < kArrivalFeedbackPacketBytes) {
        return false;
    }
    const RtpHeader rtp{
        .payloadType = kPtMediaFeedback,
        .marker = false,
        .sequenceNumber = rtpSeq,
        .timestamp = static_cast<std::uint32_t>(msg.receiverArrivalTimeUs & 0xFFFFFFFFLL),
        .ssrc = ssrc,
    };
    if (!serializeRtpHeader(out, rtp)) {
        return false;
    }
    std::byte* p = out.data() + kRtpHeaderBytes;
    p[0] = static_cast<std::byte>(MediaFeedbackKind::ArrivalFeedback);
    p[1] = std::byte{0};
    p[2] = std::byte{0};
    p[3] = std::byte{0};
    writeLe16(p + 4U, msg.lastSequence);
    writeLe16(p + 6U, msg.observedLossPermille);
    writeLe64(p + 8U, static_cast<std::uint64_t>(msg.senderSendTimeUs));
    writeLe64(p + 16U, static_cast<std::uint64_t>(msg.receiverArrivalTimeUs));
    writeLe32(p + 24U, msg.receivedBytesWindow);
    writeLe32(p + 28U, msg.windowDurationUs);
    return true;
}

[[nodiscard]] inline bool peekFeedbackKind(std::span<const std::byte> in,
                                           MediaFeedbackKind& outKind) noexcept {
    RtpHeader rtp{};
    if (in.size() < kFeedbackHeaderBytes || !parseRtpHeader(in, rtp) ||
        rtp.payloadType != kPtMediaFeedback) {
        return false;
    }
    const auto raw = static_cast<std::uint8_t>(in[kRtpHeaderBytes]);
    if (raw < static_cast<std::uint8_t>(MediaFeedbackKind::FastNack) ||
        raw > static_cast<std::uint8_t>(MediaFeedbackKind::ArrivalFeedback)) {
        return false;
    }
    outKind = static_cast<MediaFeedbackKind>(raw);
    return true;
}

[[nodiscard]] inline bool parseFastNack(std::span<const std::byte> in,
                                        FastNackMessage& out) noexcept {
    MediaFeedbackKind kind{};
    if (in.size() < kFastNackPacketBytes || !peekFeedbackKind(in, kind) ||
        kind != MediaFeedbackKind::FastNack) {
        return false;
    }
    const std::byte* p = in.data() + kRtpHeaderBytes;
    out.frameId = readLe32(p + 4U);
    out.baseSequence = readLe16(p + 8U);
    out.lostBitmask = readLe64(p + 12U);
    out.senderTimestampUs = static_cast<std::int64_t>(readLe64(p + 20U));
    return true;
}

[[nodiscard]] inline bool parseRpiPli(std::span<const std::byte> in, RpiPliMessage& out) noexcept {
    MediaFeedbackKind kind{};
    if (in.size() < kRpiPliPacketBytes || !peekFeedbackKind(in, kind) ||
        (kind != MediaFeedbackKind::RpiReferenceInvalidation &&
         kind != MediaFeedbackKind::PliKeyframeRequest)) {
        return false;
    }
    const std::byte* p = in.data() + kRtpHeaderBytes;
    out.kind = kind;
    out.corruptedFrameId = readLe32(p + 4U);
    out.lastGoodFrameId = readLe32(p + 8U);
    out.senderTimestampUs = static_cast<std::int64_t>(readLe64(p + 12U));
    return true;
}

[[nodiscard]] inline bool parseArrivalFeedback(std::span<const std::byte> in,
                                               ArrivalFeedbackMessage& out) noexcept {
    MediaFeedbackKind kind{};
    if (in.size() < kArrivalFeedbackPacketBytes || !peekFeedbackKind(in, kind) ||
        kind != MediaFeedbackKind::ArrivalFeedback) {
        return false;
    }
    const std::byte* p = in.data() + kRtpHeaderBytes;
    out.lastSequence = readLe16(p + 4U);
    out.observedLossPermille = readLe16(p + 6U);
    out.senderSendTimeUs = static_cast<std::int64_t>(readLe64(p + 8U));
    out.receiverArrivalTimeUs = static_cast<std::int64_t>(readLe64(p + 16U));
    out.receivedBytesWindow = readLe32(p + 24U);
    out.windowDurationUs = readLe32(p + 28U);
    return true;
}

} // namespace remoteplay::protocol
