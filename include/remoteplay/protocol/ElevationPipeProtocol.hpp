#pragma once

#include "remoteplay/protocol/InputProtocol.hpp"
#include "remoteplay/protocol/RtpMediaHeader.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace remoteplay::protocol {

inline constexpr std::uint32_t kElevationPipeMagic = 0x52504950U; // "RPIP"
inline constexpr std::uint8_t kElevationPipeVersion = 1U;
inline constexpr std::size_t kElevationPipeHeaderBytes = 12U;
inline constexpr std::size_t kMaxElevationPipeFrameBytes =
    kElevationPipeHeaderBytes + kMaxInputWirePacketBytes;

enum class ElevatedPipeOp : std::uint8_t {
    InjectInput = 1,
    ReleaseAll = 2,
    Ping = 3,
    Ack = 4,
};

struct ElevationPipeFrameHeader {
    std::uint8_t version{kElevationPipeVersion};
    ElevatedPipeOp op{ElevatedPipeOp::InjectInput};
    std::uint16_t payloadBytes{0U};
    std::uint32_t sequence{0U};
};

[[nodiscard]] inline std::size_t
serializeElevationPipeFrame(std::span<std::byte> out, ElevatedPipeOp op, std::uint32_t sequence,
                            std::span<const std::byte> payload = {}) noexcept {
    if (payload.size() > kMaxInputWirePacketBytes ||
        out.size() < kElevationPipeHeaderBytes + payload.size()) {
        return 0U;
    }
    writeLe32(out.data() + 0U, kElevationPipeMagic);
    out[4] = static_cast<std::byte>(kElevationPipeVersion);
    out[5] = static_cast<std::byte>(op);
    writeLe16(out.data() + 6U, static_cast<std::uint16_t>(payload.size()));
    writeLe32(out.data() + 8U, sequence);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        out[kElevationPipeHeaderBytes + i] = payload[i];
    }
    return kElevationPipeHeaderBytes + payload.size();
}

[[nodiscard]] inline bool parseElevationPipeFrame(std::span<const std::byte> in,
                                                  ElevationPipeFrameHeader& outHeader,
                                                  std::span<const std::byte>& outPayload) noexcept {
    if (in.size() < kElevationPipeHeaderBytes) {
        return false;
    }
    if (readLe32(in.data() + 0U) != kElevationPipeMagic) {
        return false;
    }
    const auto ver = static_cast<std::uint8_t>(in[4]);
    const auto rawOp = static_cast<std::uint8_t>(in[5]);
    if (ver != kElevationPipeVersion ||
        rawOp < static_cast<std::uint8_t>(ElevatedPipeOp::InjectInput) ||
        rawOp > static_cast<std::uint8_t>(ElevatedPipeOp::Ack)) {
        return false;
    }
    const std::uint16_t payloadBytes = readLe16(in.data() + 6U);
    if (payloadBytes > kMaxInputWirePacketBytes ||
        in.size() < kElevationPipeHeaderBytes + payloadBytes) {
        return false;
    }
    outHeader.version = ver;
    outHeader.op = static_cast<ElevatedPipeOp>(rawOp);
    outHeader.payloadBytes = payloadBytes;
    outHeader.sequence = readLe32(in.data() + 8U);
    outPayload = in.subspan(kElevationPipeHeaderBytes, payloadBytes);
    return true;
}

} // namespace remoteplay::protocol
