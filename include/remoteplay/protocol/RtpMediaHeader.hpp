#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace remoteplay::protocol {

/// RFC 5761 RTCP-safe dynamic RTP payload types (outside 200..204 RTCP demux range).
inline constexpr std::uint8_t kPtVideoData = 96U;
inline constexpr std::uint8_t kPtVideoFec = 97U;
inline constexpr std::uint8_t kPtAudioData = 98U;
inline constexpr std::uint8_t kPtAudioFec = 99U;
inline constexpr std::uint8_t kPtMediaFeedback = 100U;

inline constexpr std::size_t kRtpHeaderBytes = 12U;
inline constexpr std::size_t kMediaSubheaderBytes = 16U;
inline constexpr std::size_t kMediaPacketHeaderBytes = kRtpHeaderBytes + kMediaSubheaderBytes;

/// Default Ethernet/IPv4/IPv6/PPPoE-safe MTU datagram budget (zero IP fragmentation).
inline constexpr std::size_t kDefaultMtuBytes = 1380U;
inline constexpr std::size_t kMaxShardPayloadBytes = kDefaultMtuBytes - kMediaPacketHeaderBytes;

/// Bit flags carried in MediaFrameSubheader::flags.
inline constexpr std::uint8_t kMediaFlagIdr = 1U << 0U;
inline constexpr std::uint8_t kMediaFlagEndOfFrame = 1U << 1U;
inline constexpr std::uint8_t kMediaFlagRetransmit = 1U << 2U;
inline constexpr std::uint8_t kMediaFlagFecParity = 1U << 3U;
inline constexpr std::uint8_t kMediaFlagAudio = 1U << 4U;

/// Upper flag bits (valid when kMediaFlagAudio is set) preserving AudioSampleFormat across RTP.
inline constexpr std::uint8_t kMediaAudioFormatShift = 5U;
inline constexpr std::uint8_t kMediaAudioFormatMask = 0x03U << kMediaAudioFormatShift;
inline constexpr std::uint8_t kMediaAudioMetaPresent = 1U << 7U;

/// Standard RFC 3550 12-byte RTP header (required by libsrtp for IV & replay protection).
struct RtpHeader {
    std::uint8_t payloadType{kPtVideoData};
    bool marker{false};
    std::uint16_t sequenceNumber{0};
    std::uint32_t timestamp{0};
    std::uint32_t ssrc{0};
};

/// 16-byte RemotePlay lossless-capable media framing subheader following the 12-byte RTP header.
/// Supports arbitrary multi-megabyte 4:4:4/lossless frames partitioned into bounded K<=64 FEC
/// blocks.
struct MediaFrameSubheader {
    std::uint32_t frameId{0};
    std::uint16_t shardIndex{0};
    std::uint16_t fecBlockId{0};
    std::uint16_t totalBlocksInFrame{1};
    std::uint8_t dataShardsInBlock{1};
    std::uint8_t parityShardsInBlock{0};
    std::uint8_t codecId{0};
    std::uint8_t flags{0};
    std::uint16_t payloadLength{0};
};

inline void writeBe16(std::byte* dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<std::byte>((v >> 8U) & 0xFFU);
    dst[1] = static_cast<std::byte>(v & 0xFFU);
}

inline void writeBe32(std::byte* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<std::byte>((v >> 24U) & 0xFFU);
    dst[1] = static_cast<std::byte>((v >> 16U) & 0xFFU);
    dst[2] = static_cast<std::byte>((v >> 8U) & 0xFFU);
    dst[3] = static_cast<std::byte>(v & 0xFFU);
}

[[nodiscard]] inline std::uint16_t readBe16(const std::byte* src) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(src[0]) << 8U) |
                                      static_cast<std::uint16_t>(src[1]));
}

[[nodiscard]] inline std::uint32_t readBe32(const std::byte* src) noexcept {
    return (static_cast<std::uint32_t>(src[0]) << 24U) |
           (static_cast<std::uint32_t>(src[1]) << 16U) |
           (static_cast<std::uint32_t>(src[2]) << 8U) | static_cast<std::uint32_t>(src[3]);
}

inline void writeLe16(std::byte* dst, std::uint16_t v) noexcept {
    dst[0] = static_cast<std::byte>(v & 0xFFU);
    dst[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
}

inline void writeLe32(std::byte* dst, std::uint32_t v) noexcept {
    dst[0] = static_cast<std::byte>(v & 0xFFU);
    dst[1] = static_cast<std::byte>((v >> 8U) & 0xFFU);
    dst[2] = static_cast<std::byte>((v >> 16U) & 0xFFU);
    dst[3] = static_cast<std::byte>((v >> 24U) & 0xFFU);
}

inline void writeLe64(std::byte* dst, std::uint64_t v) noexcept {
    for (std::size_t i = 0; i < 8U; ++i) {
        dst[i] = static_cast<std::byte>((v >> (i * 8U)) & 0xFFULL);
    }
}

[[nodiscard]] inline std::uint16_t readLe16(const std::byte* src) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(src[0]) |
                                      (static_cast<std::uint16_t>(src[1]) << 8U));
}

[[nodiscard]] inline std::uint32_t readLe32(const std::byte* src) noexcept {
    return static_cast<std::uint32_t>(src[0]) | (static_cast<std::uint32_t>(src[1]) << 8U) |
           (static_cast<std::uint32_t>(src[2]) << 16U) |
           (static_cast<std::uint32_t>(src[3]) << 24U);
}

[[nodiscard]] inline std::uint64_t readLe64(const std::byte* src) noexcept {
    std::uint64_t v = 0U;
    for (std::size_t i = 0; i < 8U; ++i) {
        v |= static_cast<std::uint64_t>(src[i]) << (i * 8U);
    }
    return v;
}

[[nodiscard]] inline bool serializeRtpHeader(std::span<std::byte> out,
                                             const RtpHeader& hdr) noexcept {
    if (out.size() < kRtpHeaderBytes) {
        return false;
    }
    out[0] = std::byte{0x80U}; // V=2, P=0, X=0, CC=0
    out[1] = static_cast<std::byte>((hdr.marker ? 0x80U : 0x00U) | (hdr.payloadType & 0x7FU));
    writeBe16(out.data() + 2U, hdr.sequenceNumber);
    writeBe32(out.data() + 4U, hdr.timestamp);
    writeBe32(out.data() + 8U, hdr.ssrc);
    return true;
}

[[nodiscard]] inline bool parseRtpHeader(std::span<const std::byte> in, RtpHeader& out) noexcept {
    if (in.size() < kRtpHeaderBytes) {
        return false;
    }
    const auto b0 = static_cast<std::uint8_t>(in[0]);
    if ((b0 >> 6U) != 2U) {
        return false;
    }
    const auto b1 = static_cast<std::uint8_t>(in[1]);
    out.marker = (b1 & 0x80U) != 0U;
    out.payloadType = static_cast<std::uint8_t>(b1 & 0x7FU);
    out.sequenceNumber = readBe16(in.data() + 2U);
    out.timestamp = readBe32(in.data() + 4U);
    out.ssrc = readBe32(in.data() + 8U);
    return true;
}

[[nodiscard]] inline bool serializeMediaPacketHeader(std::span<std::byte> out, const RtpHeader& rtp,
                                                     const MediaFrameSubheader& sub) noexcept {
    if (out.size() < kMediaPacketHeaderBytes) {
        return false;
    }
    if (!serializeRtpHeader(out, rtp)) {
        return false;
    }
    std::byte* p = out.data() + kRtpHeaderBytes;
    writeLe32(p + 0U, sub.frameId);
    writeLe16(p + 4U, sub.shardIndex);
    writeLe16(p + 6U, sub.fecBlockId);
    writeLe16(p + 8U, sub.totalBlocksInFrame);
    p[10] = static_cast<std::byte>(sub.dataShardsInBlock);
    p[11] = static_cast<std::byte>(sub.parityShardsInBlock);
    p[12] = static_cast<std::byte>(sub.codecId);
    p[13] = static_cast<std::byte>(sub.flags);
    writeLe16(p + 14U, sub.payloadLength);
    return true;
}

[[nodiscard]] inline bool parseMediaPacketHeader(std::span<const std::byte> in, RtpHeader& outRtp,
                                                 MediaFrameSubheader& outSub) noexcept {
    if (in.size() < kMediaPacketHeaderBytes) {
        return false;
    }
    if (!parseRtpHeader(in, outRtp)) {
        return false;
    }
    const std::byte* p = in.data() + kRtpHeaderBytes;
    outSub.frameId = readLe32(p + 0U);
    outSub.shardIndex = readLe16(p + 4U);
    outSub.fecBlockId = readLe16(p + 6U);
    outSub.totalBlocksInFrame = readLe16(p + 8U);
    outSub.dataShardsInBlock = static_cast<std::uint8_t>(p[10]);
    outSub.parityShardsInBlock = static_cast<std::uint8_t>(p[11]);
    outSub.codecId = static_cast<std::uint8_t>(p[12]);
    outSub.flags = static_cast<std::uint8_t>(p[13]);
    outSub.payloadLength = readLe16(p + 14U);
    return true;
}

} // namespace remoteplay::protocol
