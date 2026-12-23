#pragma once

#include "remoteplay/core/MediaTypes.hpp"
#include "remoteplay/protocol/RtpMediaHeader.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace remoteplay::protocol {

inline constexpr std::uint16_t kControlWireMagic = 0x5250U; // "RP"
inline constexpr std::uint8_t kControlWireVersion = 1U;
inline constexpr std::size_t kControlHeaderBytes = 8U;

/// Four canonical SCTP DataChannels multiplexed over each RemotePlay PeerConnection.
/// Enum values also define strict dispatch priority order (0 = highest priority).
enum class DataChannelKind : std::uint8_t {
    Control = 0,       ///< Ordered, Reliable — commands, negotiation, permissions, heartbeats
    InputRealtime = 1, ///< Unordered, maxRetransmits=0 — relative mouse deltas, gamepad analog
    InputReliable = 2, ///< Ordered, Reliable — discrete keys/buttons, periodic full state sync
    Telemetry = 3,     ///< Unordered, maxRetransmits=0 — latency, FPS, bitrate, loss reports
};

inline constexpr std::size_t kDataChannelCount = 4U;

inline constexpr std::string_view kLabelControl = "control";
inline constexpr std::string_view kLabelInputRealtime = "input-realtime";
inline constexpr std::string_view kLabelInputReliable = "input-reliable";
inline constexpr std::string_view kLabelTelemetry = "telemetry";

/// Per-channel reliability, priority, and DoS / bufferbloat bounds.
struct DataChannelSpec {
    DataChannelKind kind{DataChannelKind::Control};
    std::string_view label{kLabelControl};
    bool ordered{true};
    std::optional<std::uint32_t> maxRetransmits{};
    std::uint8_t priority{0U};           ///< 0 = Critical, 1 = Realtime, 2 = High, 3 = Low
    std::size_t maxMessageBytes{16384U}; ///< Strict per-message DoS bound (TX & RX)
    std::size_t maxBufferedBytes{65536U};
};

[[nodiscard]] constexpr DataChannelSpec defaultChannelSpec(DataChannelKind kind) noexcept {
    switch (kind) {
    case DataChannelKind::Control:
        return DataChannelSpec{
            .kind = DataChannelKind::Control,
            .label = kLabelControl,
            .ordered = true,
            .maxRetransmits = std::nullopt,
            .priority = 0U,
            .maxMessageBytes = 16384U,
            .maxBufferedBytes = 65536U,
        };
    case DataChannelKind::InputRealtime:
        return DataChannelSpec{
            .kind = DataChannelKind::InputRealtime,
            .label = kLabelInputRealtime,
            .ordered = false,
            .maxRetransmits = 0U,
            .priority = 1U,
            .maxMessageBytes = 256U,
            .maxBufferedBytes = 16384U,
        };
    case DataChannelKind::InputReliable:
        return DataChannelSpec{
            .kind = DataChannelKind::InputReliable,
            .label = kLabelInputReliable,
            .ordered = true,
            .maxRetransmits = std::nullopt,
            .priority = 2U,
            .maxMessageBytes = 4096U,
            .maxBufferedBytes = 32768U,
        };
    case DataChannelKind::Telemetry:
        return DataChannelSpec{
            .kind = DataChannelKind::Telemetry,
            .label = kLabelTelemetry,
            .ordered = false,
            .maxRetransmits = 0U,
            .priority = 3U,
            .maxMessageBytes = 4096U,
            .maxBufferedBytes = 16384U,
        };
    }
    return DataChannelSpec{};
}

[[nodiscard]] constexpr std::optional<DataChannelKind>
parseDataChannelLabel(std::string_view label) noexcept {
    if (label == kLabelControl) {
        return DataChannelKind::Control;
    }
    if (label == kLabelInputRealtime) {
        return DataChannelKind::InputRealtime;
    }
    if (label == kLabelInputReliable) {
        return DataChannelKind::InputReliable;
    }
    if (label == kLabelTelemetry) {
        return DataChannelKind::Telemetry;
    }
    return std::nullopt;
}

/// Control channel binary message opcodes carried inside `control` (ordered, reliable).
enum class ControlMessageType : std::uint8_t {
    HeartbeatPing = 1,
    HeartbeatPong = 2,
    DisconnectImmediate = 3,
    PermissionUpdate = 4,
    SessionCommand = 5,
    InputResetRequest = 6,
    CursorVisibility = 7,
    CursorShape = 8,
    CursorPosition = 9,
    QualityAlert = 10,
};

struct HeartbeatPingMessage {
    std::uint32_t sequence{0};
    std::int64_t senderTimestampUs{0};
};

struct HeartbeatPongMessage {
    std::uint32_t sequence{0};
    std::int64_t echoTimestampUs{0};
    std::int64_t responderTimestampUs{0};
};

struct DisconnectMessage {
    std::uint16_t reasonCode{0};
    std::int64_t senderTimestampUs{0};
};

struct PermissionUpdateMessage {
    std::uint32_t permissionMask{0};
    std::uint32_t epoch{0};
};

struct CursorVisibilityMessage {
    bool visible{true};
    std::uint32_t sequence{0};
};

enum class CursorShapeEncoding : std::uint8_t {
    RawBgra = 0,
    RleBgra = 1,
};

struct CursorShapeMessage {
    std::uint64_t shapeHash{0};
    std::uint16_t width{0};
    std::uint16_t height{0};
    std::int16_t hotspotX{0};
    std::int16_t hotspotY{0};
    std::uint8_t shapeType{0};
    CursorShapeEncoding encoding{CursorShapeEncoding::RleBgra};
    std::uint32_t sequence{0};
    std::span<const std::byte> payload{};
};

struct CursorPositionMessage {
    std::int32_t x{0};
    std::int32_t y{0};
    bool visible{true};
    std::uint32_t sequence{0};
};

/// Structured quality-guard & rate-control alert codes emitted by Host (ENC-005).
enum class QualityAlertCode : std::uint8_t {
    None = 0,
    BandwidthBelowLossless = 1,
    CongestionSustained = 2,
    PacketLossElevated = 3,
    SteppedDownToVisuallyLossless = 4,
    FpsReducedToPreserveQuality = 5,
    QualityFloorHolding = 6,
    RecoveredToPreferred = 7,
    RpiRecoveryTriggered = 8,
    IntraRefreshRecoveryTriggered = 9,
};

enum class QualityAlertSeverity : std::uint8_t {
    Info = 0,
    Warning = 1,
    Critical = 2,
};

inline constexpr std::size_t kQualityAlertFixedBytes = 36U;
inline constexpr std::size_t kMaxQualityAlertMessageBytes = 256U;

/// Structured QualityAlert carried over `control` DataChannel (Host -> Guest + Host UI).
struct QualityAlertMessage {
    QualityAlertCode code{QualityAlertCode::None};
    QualityAlertSeverity severity{QualityAlertSeverity::Info};
    core::QualityTier activeTier{core::QualityTier::BitExactLossless};
    core::QualityTier preferredTier{core::QualityTier::BitExactLossless};
    core::DegradationAction appliedAction{core::DegradationAction::HoldQualityAndWarn};
    std::uint32_t estimatedBandwidthKbps{0U};
    std::uint32_t requiredBandwidthKbps{0U};
    std::uint32_t targetBitrateKbps{0U};
    std::uint16_t targetFps{60U};
    std::uint16_t lossPermille{0U};
    std::uint16_t rttMs{0U};
    std::int64_t timestampUs{0};
    std::string message{};
};

/// Fixed 48-byte binary telemetry report carried over `telemetry` (unordered, unreliable).
struct TelemetryReportMessage {
    std::int64_t timestampUs{0};
    std::uint32_t rttUs{0};
    std::uint32_t glassToGlassUs{0};
    std::uint32_t fpsX100{0};
    std::uint32_t videoBitrateKbps{0};
    std::uint16_t lossPermille{0};
    std::uint16_t qualityTier{0};
    std::uint32_t fecRecoveredFrames{0};
    std::uint32_t droppedFrames{0};
    std::uint32_t flags{0};
    std::uint64_t reserved{0};
};

inline constexpr std::size_t kHeartbeatPingBytes = kControlHeaderBytes + 12U;
inline constexpr std::size_t kHeartbeatPongBytes = kControlHeaderBytes + 20U;
inline constexpr std::size_t kDisconnectMessageBytes = kControlHeaderBytes + 10U;
inline constexpr std::size_t kPermissionUpdateBytes = kControlHeaderBytes + 8U;
inline constexpr std::size_t kCursorVisibilityBytes = kControlHeaderBytes + 8U;
inline constexpr std::size_t kCursorShapeHeaderBytes = 28U;
inline constexpr std::size_t kMaxCursorShapePayloadBytes = 16300U;
inline constexpr std::size_t kCursorPositionBytes = kControlHeaderBytes + 16U;
inline constexpr std::size_t kTelemetryReportBytes = 48U;

[[nodiscard]] inline bool writeControlHeader(std::span<std::byte> out, ControlMessageType type,
                                             std::uint8_t flags,
                                             std::uint16_t payloadLen) noexcept {
    if (out.size() < kControlHeaderBytes + payloadLen) {
        return false;
    }
    writeLe16(out.data() + 0U, kControlWireMagic);
    out[2] = static_cast<std::byte>(kControlWireVersion);
    out[3] = static_cast<std::byte>(type);
    out[4] = static_cast<std::byte>(flags);
    out[5] = std::byte{0};
    writeLe16(out.data() + 6U, payloadLen);
    return true;
}

[[nodiscard]] inline bool peekControlMessageType(std::span<const std::byte> in,
                                                 ControlMessageType& outType,
                                                 std::uint16_t& outPayloadLen) noexcept {
    if (in.size() < kControlHeaderBytes) {
        return false;
    }
    if (readLe16(in.data()) != kControlWireMagic ||
        static_cast<std::uint8_t>(in[2]) != kControlWireVersion) {
        return false;
    }
    const auto rawType = static_cast<std::uint8_t>(in[3]);
    if (rawType < static_cast<std::uint8_t>(ControlMessageType::HeartbeatPing) ||
        rawType > static_cast<std::uint8_t>(ControlMessageType::QualityAlert)) {
        return false;
    }
    const std::uint16_t len = readLe16(in.data() + 6U);
    if (in.size() < kControlHeaderBytes + len) {
        return false;
    }
    outType = static_cast<ControlMessageType>(rawType);
    outPayloadLen = len;
    return true;
}

[[nodiscard]] inline bool serializeHeartbeatPing(std::span<std::byte> out,
                                                 const HeartbeatPingMessage& msg) noexcept {
    if (!writeControlHeader(out, ControlMessageType::HeartbeatPing, 0U, 12U)) {
        return false;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    writeLe32(p + 0U, msg.sequence);
    writeLe64(p + 4U, static_cast<std::uint64_t>(msg.senderTimestampUs));
    return true;
}

[[nodiscard]] inline bool parseHeartbeatPing(std::span<const std::byte> in,
                                             HeartbeatPingMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::HeartbeatPing ||
        len < 12U) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.sequence = readLe32(p + 0U);
    out.senderTimestampUs = static_cast<std::int64_t>(readLe64(p + 4U));
    return true;
}

[[nodiscard]] inline bool serializeHeartbeatPong(std::span<std::byte> out,
                                                 const HeartbeatPongMessage& msg) noexcept {
    if (!writeControlHeader(out, ControlMessageType::HeartbeatPong, 0U, 20U)) {
        return false;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    writeLe32(p + 0U, msg.sequence);
    writeLe64(p + 4U, static_cast<std::uint64_t>(msg.echoTimestampUs));
    writeLe64(p + 12U, static_cast<std::uint64_t>(msg.responderTimestampUs));
    return true;
}

[[nodiscard]] inline bool parseHeartbeatPong(std::span<const std::byte> in,
                                             HeartbeatPongMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::HeartbeatPong ||
        len < 20U) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.sequence = readLe32(p + 0U);
    out.echoTimestampUs = static_cast<std::int64_t>(readLe64(p + 4U));
    out.responderTimestampUs = static_cast<std::int64_t>(readLe64(p + 12U));
    return true;
}

[[nodiscard]] inline bool serializeDisconnect(std::span<std::byte> out,
                                              const DisconnectMessage& msg) noexcept {
    if (!writeControlHeader(out, ControlMessageType::DisconnectImmediate, 0U, 10U)) {
        return false;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    writeLe16(p + 0U, msg.reasonCode);
    writeLe64(p + 2U, static_cast<std::uint64_t>(msg.senderTimestampUs));
    return true;
}

[[nodiscard]] inline bool parseDisconnect(std::span<const std::byte> in,
                                          DisconnectMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::DisconnectImmediate ||
        len < 10U) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.reasonCode = readLe16(p + 0U);
    out.senderTimestampUs = static_cast<std::int64_t>(readLe64(p + 2U));
    return true;
}

[[nodiscard]] inline bool serializePermissionUpdate(std::span<std::byte> out,
                                                    const PermissionUpdateMessage& msg) noexcept {
    if (!writeControlHeader(out, ControlMessageType::PermissionUpdate, 0U, 8U)) {
        return false;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    writeLe32(p + 0U, msg.permissionMask);
    writeLe32(p + 4U, msg.epoch);
    return true;
}

[[nodiscard]] inline bool parsePermissionUpdate(std::span<const std::byte> in,
                                                PermissionUpdateMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::PermissionUpdate ||
        len < 8U) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.permissionMask = readLe32(p + 0U);
    out.epoch = readLe32(p + 4U);
    return true;
}

[[nodiscard]] inline bool serializeCursorVisibility(std::span<std::byte> out,
                                                    const CursorVisibilityMessage& msg) noexcept {
    if (!writeControlHeader(out, ControlMessageType::CursorVisibility, 0U, 8U)) {
        return false;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    p[0] = msg.visible ? std::byte{1} : std::byte{0};
    p[1] = std::byte{0};
    p[2] = std::byte{0};
    p[3] = std::byte{0};
    writeLe32(p + 4U, msg.sequence);
    return true;
}

[[nodiscard]] inline bool parseCursorVisibility(std::span<const std::byte> in,
                                                CursorVisibilityMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::CursorVisibility ||
        len < 8U) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.visible = (p[0] != std::byte{0});
    out.sequence = readLe32(p + 4U);
    return true;
}

[[nodiscard]] inline std::size_t serializeCursorShape(std::span<std::byte> out,
                                                      const CursorShapeMessage& msg) noexcept {
    if (msg.width == 0U || msg.height == 0U || msg.width > 256U || msg.height > 256U ||
        msg.payload.empty() || msg.payload.size() > kMaxCursorShapePayloadBytes) {
        return 0U;
    }
    const std::size_t bodyBytes = kCursorShapeHeaderBytes + msg.payload.size();
    const std::size_t totalBytes = kControlHeaderBytes + bodyBytes;
    if (out.size() < totalBytes || bodyBytes > 65535U) {
        return 0U;
    }
    if (!writeControlHeader(out, ControlMessageType::CursorShape, 0U,
                            static_cast<std::uint16_t>(bodyBytes))) {
        return 0U;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    writeLe64(p + 0U, msg.shapeHash);
    writeLe16(p + 8U, msg.width);
    writeLe16(p + 10U, msg.height);
    writeLe16(p + 12U, static_cast<std::uint16_t>(msg.hotspotX));
    writeLe16(p + 14U, static_cast<std::uint16_t>(msg.hotspotY));
    p[16] = static_cast<std::byte>(msg.shapeType);
    p[17] = static_cast<std::byte>(msg.encoding);
    p[18] = std::byte{0};
    p[19] = std::byte{0};
    writeLe32(p + 20U, static_cast<std::uint32_t>(msg.payload.size()));
    writeLe32(p + 24U, msg.sequence);
    std::memcpy(p + kCursorShapeHeaderBytes, msg.payload.data(), msg.payload.size());
    return totalBytes;
}

[[nodiscard]] inline bool parseCursorShape(std::span<const std::byte> in,
                                           CursorShapeMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::CursorShape ||
        len < kCursorShapeHeaderBytes) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.shapeHash = readLe64(p + 0U);
    out.width = readLe16(p + 8U);
    out.height = readLe16(p + 10U);
    out.hotspotX = static_cast<std::int16_t>(readLe16(p + 12U));
    out.hotspotY = static_cast<std::int16_t>(readLe16(p + 14U));
    out.shapeType = static_cast<std::uint8_t>(p[16]);
    const auto encRaw = static_cast<std::uint8_t>(p[17]);
    if (encRaw > static_cast<std::uint8_t>(CursorShapeEncoding::RleBgra)) {
        return false;
    }
    out.encoding = static_cast<CursorShapeEncoding>(encRaw);
    const std::uint32_t payloadLen = readLe32(p + 20U);
    out.sequence = readLe32(p + 24U);
    if (out.width == 0U || out.height == 0U || out.width > 256U || out.height > 256U ||
        payloadLen == 0U || payloadLen > kMaxCursorShapePayloadBytes ||
        static_cast<std::size_t>(len) < kCursorShapeHeaderBytes + payloadLen) {
        return false;
    }
    out.payload = std::span<const std::byte>(p + kCursorShapeHeaderBytes, payloadLen);
    return true;
}

[[nodiscard]] inline bool serializeCursorPosition(std::span<std::byte> out,
                                                  const CursorPositionMessage& msg) noexcept {
    if (!writeControlHeader(out, ControlMessageType::CursorPosition, 0U, 16U)) {
        return false;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    writeLe32(p + 0U, static_cast<std::uint32_t>(msg.x));
    writeLe32(p + 4U, static_cast<std::uint32_t>(msg.y));
    p[8] = msg.visible ? std::byte{1} : std::byte{0};
    p[9] = std::byte{0};
    p[10] = std::byte{0};
    p[11] = std::byte{0};
    writeLe32(p + 12U, msg.sequence);
    return true;
}

[[nodiscard]] inline bool parseCursorPosition(std::span<const std::byte> in,
                                              CursorPositionMessage& out) noexcept {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::CursorPosition ||
        len < 16U) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    out.x = static_cast<std::int32_t>(readLe32(p + 0U));
    out.y = static_cast<std::int32_t>(readLe32(p + 4U));
    out.visible = (p[8] != std::byte{0});
    out.sequence = readLe32(p + 12U);
    return true;
}

[[nodiscard]] inline bool serializeTelemetryReport(std::span<std::byte> out,
                                                   const TelemetryReportMessage& msg) noexcept {
    if (out.size() < kTelemetryReportBytes) {
        return false;
    }
    std::byte* p = out.data();
    writeLe64(p + 0U, static_cast<std::uint64_t>(msg.timestampUs));
    writeLe32(p + 8U, msg.rttUs);
    writeLe32(p + 12U, msg.glassToGlassUs);
    writeLe32(p + 16U, msg.fpsX100);
    writeLe32(p + 20U, msg.videoBitrateKbps);
    writeLe16(p + 24U, msg.lossPermille);
    writeLe16(p + 26U, msg.qualityTier);
    writeLe32(p + 28U, msg.fecRecoveredFrames);
    writeLe32(p + 32U, msg.droppedFrames);
    writeLe32(p + 36U, msg.flags);
    writeLe64(p + 40U, msg.reserved);
    return true;
}

[[nodiscard]] inline bool parseTelemetryReport(std::span<const std::byte> in,
                                               TelemetryReportMessage& out) noexcept {
    if (in.size() < kTelemetryReportBytes) {
        return false;
    }
    const std::byte* p = in.data();
    out.timestampUs = static_cast<std::int64_t>(readLe64(p + 0U));
    out.rttUs = readLe32(p + 8U);
    out.glassToGlassUs = readLe32(p + 12U);
    out.fpsX100 = readLe32(p + 16U);
    out.videoBitrateKbps = readLe32(p + 20U);
    out.lossPermille = readLe16(p + 24U);
    out.qualityTier = readLe16(p + 26U);
    out.fecRecoveredFrames = readLe32(p + 28U);
    out.droppedFrames = readLe32(p + 32U);
    out.flags = readLe32(p + 36U);
    out.reserved = readLe64(p + 40U);
    return true;
}

/// Serializes a QualityAlertMessage into `out`. Returns total written bytes (0 on failure).
[[nodiscard]] inline std::size_t serializeQualityAlert(std::span<std::byte> out,
                                                       const QualityAlertMessage& msg) noexcept {
    const std::size_t msgLen = std::min(msg.message.size(), kMaxQualityAlertMessageBytes);
    const std::size_t payloadLen = kQualityAlertFixedBytes + msgLen;
    if (!writeControlHeader(out, ControlMessageType::QualityAlert, 0U,
                            static_cast<std::uint16_t>(payloadLen))) {
        return 0U;
    }
    std::byte* p = out.data() + kControlHeaderBytes;
    p[0] = static_cast<std::byte>(msg.code);
    p[1] = static_cast<std::byte>(msg.severity);
    p[2] = static_cast<std::byte>(msg.activeTier);
    p[3] = static_cast<std::byte>(msg.preferredTier);
    p[4] = static_cast<std::byte>(msg.appliedAction);
    p[5] = std::byte{0};
    writeLe16(p + 6U, static_cast<std::uint16_t>(msgLen));
    writeLe32(p + 8U, msg.estimatedBandwidthKbps);
    writeLe32(p + 12U, msg.requiredBandwidthKbps);
    writeLe32(p + 16U, msg.targetBitrateKbps);
    writeLe16(p + 20U, msg.targetFps);
    writeLe16(p + 22U, msg.lossPermille);
    writeLe16(p + 24U, msg.rttMs);
    writeLe16(p + 26U, 0U);
    writeLe64(p + 28U, static_cast<std::uint64_t>(msg.timestampUs));
    if (msgLen > 0U) {
        std::memcpy(p + kQualityAlertFixedBytes, msg.message.data(), msgLen);
    }
    return kControlHeaderBytes + payloadLen;
}

/// Parses a QualityAlertMessage from `in`. Returns false on malformed/truncated buffers.
[[nodiscard]] inline bool parseQualityAlert(std::span<const std::byte> in,
                                            QualityAlertMessage& out) {
    ControlMessageType type{};
    std::uint16_t len = 0U;
    if (!peekControlMessageType(in, type, len) || type != ControlMessageType::QualityAlert ||
        len < kQualityAlertFixedBytes) {
        return false;
    }
    const std::byte* p = in.data() + kControlHeaderBytes;
    const std::uint16_t msgLen = readLe16(p + 6U);
    if (msgLen > kMaxQualityAlertMessageBytes ||
        static_cast<std::size_t>(len) < kQualityAlertFixedBytes + msgLen) {
        return false;
    }
    out.code = static_cast<QualityAlertCode>(std::to_integer<std::uint8_t>(p[0]));
    out.severity = static_cast<QualityAlertSeverity>(std::to_integer<std::uint8_t>(p[1]));
    out.activeTier = static_cast<core::QualityTier>(std::to_integer<std::uint8_t>(p[2]));
    out.preferredTier = static_cast<core::QualityTier>(std::to_integer<std::uint8_t>(p[3]));
    out.appliedAction = static_cast<core::DegradationAction>(std::to_integer<std::uint8_t>(p[4]));
    out.estimatedBandwidthKbps = readLe32(p + 8U);
    out.requiredBandwidthKbps = readLe32(p + 12U);
    out.targetBitrateKbps = readLe32(p + 16U);
    out.targetFps = readLe16(p + 20U);
    out.lossPermille = readLe16(p + 22U);
    out.rttMs = readLe16(p + 24U);
    out.timestampUs = static_cast<std::int64_t>(readLe64(p + 28U));
    out.message.assign(reinterpret_cast<const char*>(p + kQualityAlertFixedBytes), msgLen);
    return true;
}

} // namespace remoteplay::protocol
