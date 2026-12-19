#include "remoteplay/protocol/SessionControlProtocol.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace remoteplay::protocol {

namespace {

class ByteWriter final {
public:
    explicit ByteWriter(std::span<std::byte> buf) noexcept : buf_(buf) {}

    [[nodiscard]] bool ok() const noexcept {
        return !overflow_;
    }

    [[nodiscard]] std::size_t written() const noexcept {
        return pos_;
    }

    void writeU8(std::uint8_t v) noexcept {
        if (pos_ + 1U > buf_.size()) {
            overflow_ = true;
            return;
        }
        buf_[pos_++] = static_cast<std::byte>(v);
    }

    void writeBool(bool v) noexcept {
        writeU8(v ? 1U : 0U);
    }

    void writeU16(std::uint16_t v) noexcept {
        if (pos_ + 2U > buf_.size()) {
            overflow_ = true;
            return;
        }
        writeLe16(buf_.data() + pos_, v);
        pos_ += 2U;
    }

    void writeU32(std::uint32_t v) noexcept {
        if (pos_ + 4U > buf_.size()) {
            overflow_ = true;
            return;
        }
        writeLe32(buf_.data() + pos_, v);
        pos_ += 4U;
    }

    void writeF32(float v) noexcept {
        writeU32(std::bit_cast<std::uint32_t>(v));
    }

    void writeBytes(std::span<const std::uint8_t> bytes) noexcept {
        if (pos_ + bytes.size() > buf_.size()) {
            overflow_ = true;
            return;
        }
        if (!bytes.empty()) {
            std::memcpy(buf_.data() + pos_, bytes.data(), bytes.size());
            pos_ += bytes.size();
        }
    }

    void writeString(std::string_view s, std::size_t maxLen) noexcept {
        const std::size_t n = std::min(s.size(), maxLen);
        writeU16(static_cast<std::uint16_t>(n));
        if (pos_ + n > buf_.size()) {
            overflow_ = true;
            return;
        }
        if (n > 0U) {
            std::memcpy(buf_.data() + pos_, s.data(), n);
            pos_ += n;
        }
    }

private:
    std::span<std::byte> buf_;
    std::size_t pos_{0U};
    bool overflow_{false};
};

class ByteReader final {
public:
    explicit ByteReader(std::span<const std::byte> buf) noexcept : buf_(buf) {}

    [[nodiscard]] bool ok() const noexcept {
        return !underflow_;
    }

    [[nodiscard]] std::uint8_t readU8() noexcept {
        if (pos_ + 1U > buf_.size()) {
            underflow_ = true;
            return 0U;
        }
        return static_cast<std::uint8_t>(buf_[pos_++]);
    }

    [[nodiscard]] bool readBool() noexcept {
        return readU8() != 0U;
    }

    [[nodiscard]] std::uint16_t readU16() noexcept {
        if (pos_ + 2U > buf_.size()) {
            underflow_ = true;
            return 0U;
        }
        const std::uint16_t v = readLe16(buf_.data() + pos_);
        pos_ += 2U;
        return v;
    }

    [[nodiscard]] std::uint32_t readU32() noexcept {
        if (pos_ + 4U > buf_.size()) {
            underflow_ = true;
            return 0U;
        }
        const std::uint32_t v = readLe32(buf_.data() + pos_);
        pos_ += 4U;
        return v;
    }

    [[nodiscard]] float readF32() noexcept {
        return std::bit_cast<float>(readU32());
    }

    template <std::size_t N> [[nodiscard]] std::array<std::uint8_t, N> readFixedBytes() noexcept {
        std::array<std::uint8_t, N> out{};
        if (pos_ + N > buf_.size()) {
            underflow_ = true;
            return out;
        }
        std::memcpy(out.data(), buf_.data() + pos_, N);
        pos_ += N;
        return out;
    }

    [[nodiscard]] std::string readString(std::size_t maxLen) {
        const std::uint16_t len = readU16();
        if (!ok() || len > maxLen || pos_ + len > buf_.size()) {
            underflow_ = true;
            return {};
        }
        std::string s(len, '\0');
        if (len > 0U) {
            std::memcpy(s.data(), buf_.data() + pos_, len);
            pos_ += len;
        }
        return s;
    }

private:
    std::span<const std::byte> buf_;
    std::size_t pos_{0U};
    bool underflow_{false};
};

void writeColorSpace(ByteWriter& w, const core::ColorSpaceInfo& cs) noexcept {
    w.writeU8(static_cast<std::uint8_t>(cs.primaries));
    w.writeU8(static_cast<std::uint8_t>(cs.transfer));
    w.writeU8(static_cast<std::uint8_t>(cs.range));
    w.writeU8(cs.bitDepth);
    w.writeU8(static_cast<std::uint8_t>(cs.chroma));
    w.writeBool(cs.hdr.enabled);
    w.writeF32(cs.hdr.minLuminanceNits);
    w.writeF32(cs.hdr.maxLuminanceNits);
    w.writeU16(cs.hdr.maxContentLightLevel);
    w.writeU16(cs.hdr.maxFrameAverageLightLevel);
}

[[nodiscard]] bool readColorSpace(ByteReader& r, core::ColorSpaceInfo& cs) noexcept {
    const auto primaries = r.readU8();
    const auto transfer = r.readU8();
    const auto range = r.readU8();
    const auto bitDepth = r.readU8();
    const auto chroma = r.readU8();
    const bool hdrEnabled = r.readBool();
    const float minLum = r.readF32();
    const float maxLum = r.readF32();
    const std::uint16_t maxCll = r.readU16();
    const std::uint16_t maxFall = r.readU16();

    if (!r.ok() || primaries > static_cast<std::uint8_t>(core::ColorPrimaries::DisplayP3) ||
        transfer > static_cast<std::uint8_t>(core::TransferFunction::Linear) ||
        range > static_cast<std::uint8_t>(core::ColorRange::Limited) ||
        chroma > static_cast<std::uint8_t>(core::ChromaSubsampling::Rgb)) {
        return false;
    }
    cs.primaries = static_cast<core::ColorPrimaries>(primaries);
    cs.transfer = static_cast<core::TransferFunction>(transfer);
    cs.range = static_cast<core::ColorRange>(range);
    cs.bitDepth = bitDepth;
    cs.chroma = static_cast<core::ChromaSubsampling>(chroma);
    cs.hdr.enabled = hdrEnabled;
    cs.hdr.minLuminanceNits = minLum;
    cs.hdr.maxLuminanceNits = maxLum;
    cs.hdr.maxContentLightLevel = maxCll;
    cs.hdr.maxFrameAverageLightLevel = maxFall;
    return true;
}

void writeCodecCap(ByteWriter& w, const CodecCapabilityWire& c) noexcept {
    std::uint8_t bits = 0U;
    if (c.supported)
        bits |= (1U << 0U);
    if (c.supports444)
        bits |= (1U << 1U);
    if (c.supports10Bit)
        bits |= (1U << 2U);
    if (c.supportsBitExactLossless)
        bits |= (1U << 3U);
    if (c.supportsDirectBgraInput)
        bits |= (1U << 4U);
    if (c.supportsReferenceInvalidation)
        bits |= (1U << 5U);
    if (c.supportsIntraRefresh)
        bits |= (1U << 6U);
    w.writeU8(bits);
    w.writeU32(c.maxWidth);
    w.writeU32(c.maxHeight);
    w.writeU32(c.maxFps);
}

[[nodiscard]] bool readCodecCap(ByteReader& r, CodecCapabilityWire& c) noexcept {
    const std::uint8_t bits = r.readU8();
    c.supported = (bits & (1U << 0U)) != 0U;
    c.supports444 = (bits & (1U << 1U)) != 0U;
    c.supports10Bit = (bits & (1U << 2U)) != 0U;
    c.supportsBitExactLossless = (bits & (1U << 3U)) != 0U;
    c.supportsDirectBgraInput = (bits & (1U << 4U)) != 0U;
    c.supportsReferenceInvalidation = (bits & (1U << 5U)) != 0U;
    c.supportsIntraRefresh = (bits & (1U << 6U)) != 0U;
    c.maxWidth = r.readU32();
    c.maxHeight = r.readU32();
    c.maxFps = r.readU32();
    return r.ok();
}

void writeAudioCap(ByteWriter& w, const AudioCapabilityWire& a) noexcept {
    std::uint8_t bits = 0U;
    if (a.supportsRawPcm)
        bits |= (1U << 0U);
    if (a.supportsOpus)
        bits |= (1U << 1U);
    if (a.supports24Bit)
        bits |= (1U << 2U);
    if (a.supportsFloat32)
        bits |= (1U << 3U);
    w.writeU8(bits);
    w.writeU8(a.maxChannels);
    w.writeU32(a.maxSampleRateHz);
}

[[nodiscard]] bool readAudioCap(ByteReader& r, AudioCapabilityWire& a) noexcept {
    const std::uint8_t bits = r.readU8();
    a.supportsRawPcm = (bits & (1U << 0U)) != 0U;
    a.supportsOpus = (bits & (1U << 1U)) != 0U;
    a.supports24Bit = (bits & (1U << 2U)) != 0U;
    a.supportsFloat32 = (bits & (1U << 3U)) != 0U;
    a.maxChannels = r.readU8();
    a.maxSampleRateHz = r.readU32();
    return r.ok();
}

void writeQualityPolicy(ByteWriter& w, const core::QualityPolicy& p) noexcept {
    w.writeU8(static_cast<std::uint8_t>(p.preferredTier));
    w.writeU8(static_cast<std::uint8_t>(p.minimumTier));
    w.writeU8(static_cast<std::uint8_t>(p.degradationAction));
    std::uint8_t bits = 0U;
    if (p.requireNative1to1)
        bits |= (1U << 0U);
    if (p.allowTearingVrr)
        bits |= (1U << 1U);
    if (p.preferLosslessAudio)
        bits |= (1U << 2U);
    if (p.allowSoftwareFallback)
        bits |= (1U << 3U);
    w.writeU8(bits);
}

[[nodiscard]] bool readQualityPolicy(ByteReader& r, core::QualityPolicy& p) noexcept {
    const auto pref = r.readU8();
    const auto minT = r.readU8();
    const auto deg = r.readU8();
    const auto bits = r.readU8();
    if (!r.ok() || pref > static_cast<std::uint8_t>(core::QualityTier::ConstrainedHighFidelity) ||
        minT > static_cast<std::uint8_t>(core::QualityTier::ConstrainedHighFidelity) ||
        deg > static_cast<std::uint8_t>(core::DegradationAction::ReduceFpsBeforeQuality)) {
        return false;
    }
    p.preferredTier = static_cast<core::QualityTier>(pref);
    p.minimumTier = static_cast<core::QualityTier>(minT);
    p.degradationAction = static_cast<core::DegradationAction>(deg);
    p.requireNative1to1 = (bits & (1U << 0U)) != 0U;
    p.allowTearingVrr = (bits & (1U << 1U)) != 0U;
    p.preferLosslessAudio = (bits & (1U << 2U)) != 0U;
    p.allowSoftwareFallback = (bits & (1U << 3U)) != 0U;
    return true;
}

[[nodiscard]] bool extractSessionPayload(std::span<const std::byte> in,
                                         SessionCommandKind expectedKind,
                                         std::span<const std::byte>& outPayload) noexcept {
    ControlMessageType msgType{};
    std::uint16_t payloadLen = 0U;
    if (!peekControlMessageType(in, msgType, payloadLen) ||
        msgType != ControlMessageType::SessionCommand) {
        return false;
    }
    const auto kind = static_cast<SessionCommandKind>(static_cast<std::uint8_t>(in[4]));
    if (kind != expectedKind) {
        return false;
    }
    outPayload = in.subspan(kControlHeaderBytes, payloadLen);
    return true;
}

[[nodiscard]] std::size_t finalizeControlPacket(std::span<std::byte> out, SessionCommandKind kind,
                                                const ByteWriter& writer) noexcept {
    if (!writer.ok() || writer.written() > 0xFFFFU) {
        return 0U;
    }
    const auto payloadLen = static_cast<std::uint16_t>(writer.written());
    if (!writeControlHeader(out, ControlMessageType::SessionCommand,
                            static_cast<std::uint8_t>(kind), payloadLen)) {
        return 0U;
    }
    return kControlHeaderBytes + payloadLen;
}

} // namespace

// ---------------------------------------------------------------------------
// SessionStateMachine
// ---------------------------------------------------------------------------
std::string_view sessionStateName(SessionState state) noexcept {
    switch (state) {
    case SessionState::Idle:
        return "Idle";
    case SessionState::DiscoveringOrSignaling:
        return "DiscoveringOrSignaling";
    case SessionState::Handshaking:
        return "Handshaking";
    case SessionState::Negotiating:
        return "Negotiating";
    case SessionState::Streaming:
        return "Streaming";
    case SessionState::Reconnecting:
        return "Reconnecting";
    case SessionState::Terminated:
        return "Terminated";
    }
    return "Unknown";
}

bool isValidSessionTransition(SessionState from, SessionState to) noexcept {
    if (from == to) {
        return true;
    }
    switch (from) {
    case SessionState::Idle:
        return to == SessionState::DiscoveringOrSignaling || to == SessionState::Handshaking ||
               to == SessionState::Terminated;
    case SessionState::DiscoveringOrSignaling:
        return to == SessionState::Handshaking || to == SessionState::Terminated ||
               to == SessionState::Idle;
    case SessionState::Handshaking:
        return to == SessionState::Negotiating || to == SessionState::Reconnecting ||
               to == SessionState::Terminated;
    case SessionState::Negotiating:
        return to == SessionState::Streaming || to == SessionState::Reconnecting ||
               to == SessionState::Terminated;
    case SessionState::Streaming:
        return to == SessionState::Negotiating || to == SessionState::Reconnecting ||
               to == SessionState::Terminated;
    case SessionState::Reconnecting:
        return to == SessionState::DiscoveringOrSignaling || to == SessionState::Handshaking ||
               to == SessionState::Negotiating || to == SessionState::Streaming ||
               to == SessionState::Terminated;
    case SessionState::Terminated:
        return to == SessionState::Idle;
    }
    return false;
}

void SessionStateMachine::setStateChangedCallback(StateChangedCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    onStateChanged_ = std::move(callback);
}

core::Status SessionStateMachine::transitionTo(SessionState next, std::string_view reason) {
    StateChangedCallback cb;
    SessionState prev = SessionState::Idle;
    std::string reasonCopy;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        prev = state_;
        if (prev == next) {
            return {};
        }
        if (!isValidSessionTransition(prev, next)) {
            return core::makeError(
                core::ErrorCode::InvalidArgument,
                "Illegal SessionState transition: " + std::string(sessionStateName(prev)) + " -> " +
                    std::string(sessionStateName(next)));
        }
        state_ = next;
        lastReason_ = std::string(reason);
        reasonCopy = lastReason_;
        ++transitionCount_;
        cb = onStateChanged_;
    }

    if (cb) {
        cb(prev, next, reasonCopy);
    }
    return {};
}

core::Status SessionStateMachine::reset() noexcept {
    StateChangedCallback cb;
    SessionState prev = SessionState::Idle;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        prev = state_;
        if (prev == SessionState::Idle) {
            return {};
        }
        if (prev != SessionState::Terminated) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "SessionStateMachine::reset() requires Terminated or Idle "
                                   "state");
        }
        state_ = SessionState::Idle;
        lastReason_.clear();
        ++transitionCount_;
        cb = onStateChanged_;
    }

    if (cb) {
        cb(prev, SessionState::Idle, "reset");
    }
    return {};
}

SessionState SessionStateMachine::currentState() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

std::string SessionStateMachine::lastReason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lastReason_;
}

std::uint64_t SessionStateMachine::transitionCount() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return transitionCount_;
}

// ---------------------------------------------------------------------------
// Wire Serialization & Parsing
// ---------------------------------------------------------------------------
bool peekSessionCommandKind(std::span<const std::byte> in, SessionCommandKind& outKind) noexcept {
    ControlMessageType msgType{};
    std::uint16_t payloadLen = 0U;
    if (!peekControlMessageType(in, msgType, payloadLen) ||
        msgType != ControlMessageType::SessionCommand) {
        return false;
    }
    const auto rawKind = static_cast<std::uint8_t>(in[4]);
    if (rawKind < static_cast<std::uint8_t>(SessionCommandKind::HostCapabilitiesOffer) ||
        rawKind > static_cast<std::uint8_t>(SessionCommandKind::KeyframeRequest)) {
        return false;
    }
    outKind = static_cast<SessionCommandKind>(rawKind);
    return true;
}

std::size_t serializeHostCapabilitiesOffer(std::span<std::byte> out,
                                           const HostCapabilitiesOffer& msg) noexcept {
    if (out.size() <= kControlHeaderBytes) {
        return 0U;
    }
    ByteWriter w(out.subspan(kControlHeaderBytes));
    w.writeBytes(msg.sessionId.bytes());
    w.writeBytes(msg.hostDeviceId.bytes());
    w.writeU32(msg.displayWidth);
    w.writeU32(msg.displayHeight);
    w.writeU32(msg.refreshRateNumerator);
    w.writeU32(msg.refreshRateDenominator);
    writeColorSpace(w, msg.displayColorSpace);
    writeCodecCap(w, msg.h264);
    writeCodecCap(w, msg.hevc);
    writeCodecCap(w, msg.av1);
    writeAudioCap(w, msg.audio);
    writeQualityPolicy(w, msg.policy);
    w.writeU32(msg.maxBandwidthKbps);
    return finalizeControlPacket(out, SessionCommandKind::HostCapabilitiesOffer, w);
}

bool parseHostCapabilitiesOffer(std::span<const std::byte> in,
                                HostCapabilitiesOffer& out) noexcept {
    std::span<const std::byte> payload;
    if (!extractSessionPayload(in, SessionCommandKind::HostCapabilitiesOffer, payload)) {
        return false;
    }
    ByteReader r(payload);
    out.sessionId = core::SessionId(r.readFixedBytes<core::SessionId::kSize>());
    out.hostDeviceId = core::DeviceId(r.readFixedBytes<core::DeviceId::kSize>());
    out.displayWidth = r.readU32();
    out.displayHeight = r.readU32();
    out.refreshRateNumerator = r.readU32();
    out.refreshRateDenominator = r.readU32();
    if (!readColorSpace(r, out.displayColorSpace) || !readCodecCap(r, out.h264) ||
        !readCodecCap(r, out.hevc) || !readCodecCap(r, out.av1) || !readAudioCap(r, out.audio) ||
        !readQualityPolicy(r, out.policy)) {
        return false;
    }
    out.maxBandwidthKbps = r.readU32();
    return r.ok();
}

std::size_t serializeGuestCapabilitiesResponse(std::span<std::byte> out,
                                               const GuestCapabilitiesResponse& msg) noexcept {
    if (out.size() <= kControlHeaderBytes) {
        return 0U;
    }
    ByteWriter w(out.subspan(kControlHeaderBytes));
    w.writeBytes(msg.sessionId.bytes());
    w.writeBytes(msg.guestDeviceId.bytes());
    w.writeU32(msg.displayWidth);
    w.writeU32(msg.displayHeight);
    w.writeU32(msg.refreshRateNumerator);
    w.writeU32(msg.refreshRateDenominator);

    std::uint16_t flags = 0U;
    if (msg.displaySupportsHdr10)
        flags |= (1U << 0U);
    if (msg.displaySupports10Bit)
        flags |= (1U << 1U);
    if (msg.displaySupportsVrrTearing)
        flags |= (1U << 2U);
    if (msg.supportsH264)
        flags |= (1U << 3U);
    if (msg.supportsHevc)
        flags |= (1U << 4U);
    if (msg.supportsAv1)
        flags |= (1U << 5U);
    if (msg.supportsH264_444)
        flags |= (1U << 6U);
    if (msg.supportsHevc_444)
        flags |= (1U << 7U);
    if (msg.supportsAv1_444)
        flags |= (1U << 8U);
    if (msg.supports10Bit)
        flags |= (1U << 9U);
    if (msg.supportsBitExactLossless)
        flags |= (1U << 10U);
    if (msg.allowSoftwareFallback)
        flags |= (1U << 11U);
    w.writeU16(flags);
    w.writeU32(msg.maxDecodeWidth);
    w.writeU32(msg.maxDecodeHeight);
    writeAudioCap(w, msg.audio);
    writeQualityPolicy(w, msg.policy);
    return finalizeControlPacket(out, SessionCommandKind::GuestCapabilitiesResponse, w);
}

bool parseGuestCapabilitiesResponse(std::span<const std::byte> in,
                                    GuestCapabilitiesResponse& out) noexcept {
    std::span<const std::byte> payload;
    if (!extractSessionPayload(in, SessionCommandKind::GuestCapabilitiesResponse, payload)) {
        return false;
    }
    ByteReader r(payload);
    out.sessionId = core::SessionId(r.readFixedBytes<core::SessionId::kSize>());
    out.guestDeviceId = core::DeviceId(r.readFixedBytes<core::DeviceId::kSize>());
    out.displayWidth = r.readU32();
    out.displayHeight = r.readU32();
    out.refreshRateNumerator = r.readU32();
    out.refreshRateDenominator = r.readU32();
    const std::uint16_t flags = r.readU16();
    out.displaySupportsHdr10 = (flags & (1U << 0U)) != 0U;
    out.displaySupports10Bit = (flags & (1U << 1U)) != 0U;
    out.displaySupportsVrrTearing = (flags & (1U << 2U)) != 0U;
    out.supportsH264 = (flags & (1U << 3U)) != 0U;
    out.supportsHevc = (flags & (1U << 4U)) != 0U;
    out.supportsAv1 = (flags & (1U << 5U)) != 0U;
    out.supportsH264_444 = (flags & (1U << 6U)) != 0U;
    out.supportsHevc_444 = (flags & (1U << 7U)) != 0U;
    out.supportsAv1_444 = (flags & (1U << 8U)) != 0U;
    out.supports10Bit = (flags & (1U << 9U)) != 0U;
    out.supportsBitExactLossless = (flags & (1U << 10U)) != 0U;
    out.allowSoftwareFallback = (flags & (1U << 11U)) != 0U;
    out.maxDecodeWidth = r.readU32();
    out.maxDecodeHeight = r.readU32();
    if (!readAudioCap(r, out.audio) || !readQualityPolicy(r, out.policy)) {
        return false;
    }
    return r.ok();
}

std::size_t serializeNegotiatedConfigCommit(std::span<std::byte> out,
                                            const NegotiatedConfigCommit& msg) noexcept {
    if (out.size() <= kControlHeaderBytes) {
        return 0U;
    }
    ByteWriter w(out.subspan(kControlHeaderBytes));
    w.writeBytes(msg.sessionId.bytes());
    w.writeU32(msg.reconfigureEpoch);

    std::uint8_t flags = 0U;
    if (msg.accepted)
        flags |= (1U << 0U);
    if (msg.hdr10PassthroughActive)
        flags |= (1U << 1U);
    if (msg.softwareDecodeActive)
        flags |= (1U << 2U);
    if (msg.degradedFromPreferred)
        flags |= (1U << 3U);
    if (msg.hardwareMismatchDetected)
        flags |= (1U << 4U);
    w.writeU8(flags);
    w.writeU8(static_cast<std::uint8_t>(msg.activeTier));

    // VideoProfile
    w.writeU32(msg.videoProfile.width);
    w.writeU32(msg.videoProfile.height);
    w.writeU32(msg.videoProfile.refreshRateNumerator);
    w.writeU32(msg.videoProfile.refreshRateDenominator);
    w.writeU8(static_cast<std::uint8_t>(msg.videoProfile.codec));
    writeColorSpace(w, msg.videoProfile.colorSpace);
    w.writeU32(msg.videoProfile.bitrateKbps);
    w.writeU8(msg.videoProfile.constQp);
    w.writeBool(msg.videoProfile.intraRefreshEnabled);
    w.writeU8(msg.videoProfile.fecPercent);

    // AudioProfile
    w.writeU8(static_cast<std::uint8_t>(msg.audioProfile.codec));
    w.writeU32(msg.audioProfile.sampleRateHz);
    w.writeU8(msg.audioProfile.channels);
    w.writeU8(static_cast<std::uint8_t>(msg.audioProfile.sampleFormat));
    w.writeU32(msg.audioProfile.frameDurationUs);
    w.writeU32(msg.audioProfile.bitrateKbps);

    w.writeString(msg.explanation, kMaxSessionExplanationBytes);
    return finalizeControlPacket(out, SessionCommandKind::NegotiatedConfigCommit, w);
}

bool parseNegotiatedConfigCommit(std::span<const std::byte> in, NegotiatedConfigCommit& out) {
    std::span<const std::byte> payload;
    if (!extractSessionPayload(in, SessionCommandKind::NegotiatedConfigCommit, payload)) {
        return false;
    }
    ByteReader r(payload);
    out.sessionId = core::SessionId(r.readFixedBytes<core::SessionId::kSize>());
    out.reconfigureEpoch = r.readU32();
    const std::uint8_t flags = r.readU8();
    out.accepted = (flags & (1U << 0U)) != 0U;
    out.hdr10PassthroughActive = (flags & (1U << 1U)) != 0U;
    out.softwareDecodeActive = (flags & (1U << 2U)) != 0U;
    out.degradedFromPreferred = (flags & (1U << 3U)) != 0U;
    out.hardwareMismatchDetected = (flags & (1U << 4U)) != 0U;

    const auto tier = r.readU8();
    if (!r.ok() || tier > static_cast<std::uint8_t>(core::QualityTier::ConstrainedHighFidelity)) {
        return false;
    }
    out.activeTier = static_cast<core::QualityTier>(tier);

    out.videoProfile.width = r.readU32();
    out.videoProfile.height = r.readU32();
    out.videoProfile.refreshRateNumerator = r.readU32();
    out.videoProfile.refreshRateDenominator = r.readU32();
    const auto vCodec = r.readU8();
    if (!r.ok() || vCodec > static_cast<std::uint8_t>(core::VideoCodec::Av1)) {
        return false;
    }
    out.videoProfile.codec = static_cast<core::VideoCodec>(vCodec);
    if (!readColorSpace(r, out.videoProfile.colorSpace)) {
        return false;
    }
    out.videoProfile.bitrateKbps = r.readU32();
    out.videoProfile.constQp = r.readU8();
    out.videoProfile.intraRefreshEnabled = r.readBool();
    out.videoProfile.fecPercent = r.readU8();

    const auto aCodec = r.readU8();
    out.audioProfile.sampleRateHz = r.readU32();
    out.audioProfile.channels = r.readU8();
    const auto aFmt = r.readU8();
    out.audioProfile.frameDurationUs = r.readU32();
    out.audioProfile.bitrateKbps = r.readU32();
    if (!r.ok() || aCodec > static_cast<std::uint8_t>(core::AudioCodec::Opus) ||
        aFmt > static_cast<std::uint8_t>(core::AudioSampleFormat::Float32)) {
        return false;
    }
    out.audioProfile.codec = static_cast<core::AudioCodec>(aCodec);
    out.audioProfile.sampleFormat = static_cast<core::AudioSampleFormat>(aFmt);

    out.explanation = r.readString(kMaxSessionExplanationBytes);
    return r.ok();
}

std::size_t serializeNegotiatedConfigAck(std::span<std::byte> out,
                                         const NegotiatedConfigAck& msg) noexcept {
    if (out.size() <= kControlHeaderBytes) {
        return 0U;
    }
    ByteWriter w(out.subspan(kControlHeaderBytes));
    w.writeBytes(msg.sessionId.bytes());
    w.writeU32(msg.reconfigureEpoch);
    w.writeBool(msg.ready);
    w.writeString(msg.errorDetail, kMaxSessionErrorDetailBytes);
    return finalizeControlPacket(out, SessionCommandKind::NegotiatedConfigAck, w);
}

bool parseNegotiatedConfigAck(std::span<const std::byte> in, NegotiatedConfigAck& out) {
    std::span<const std::byte> payload;
    if (!extractSessionPayload(in, SessionCommandKind::NegotiatedConfigAck, payload)) {
        return false;
    }
    ByteReader r(payload);
    out.sessionId = core::SessionId(r.readFixedBytes<core::SessionId::kSize>());
    out.reconfigureEpoch = r.readU32();
    out.ready = r.readBool();
    out.errorDetail = r.readString(kMaxSessionErrorDetailBytes);
    return r.ok();
}

std::size_t serializeReconfigureRequest(std::span<std::byte> out,
                                        const ReconfigureRequest& msg) noexcept {
    if (out.size() <= kControlHeaderBytes) {
        return 0U;
    }
    ByteWriter w(out.subspan(kControlHeaderBytes));
    w.writeBytes(msg.sessionId.bytes());
    w.writeU32(msg.requestedEpoch);
    w.writeBool(msg.requestIdrOnly);
    writeQualityPolicy(w, msg.requestedPolicy);
    return finalizeControlPacket(out, SessionCommandKind::ReconfigureRequest, w);
}

bool parseReconfigureRequest(std::span<const std::byte> in, ReconfigureRequest& out) noexcept {
    std::span<const std::byte> payload;
    if (!extractSessionPayload(in, SessionCommandKind::ReconfigureRequest, payload)) {
        return false;
    }
    ByteReader r(payload);
    out.sessionId = core::SessionId(r.readFixedBytes<core::SessionId::kSize>());
    out.requestedEpoch = r.readU32();
    out.requestIdrOnly = r.readBool();
    if (!readQualityPolicy(r, out.requestedPolicy)) {
        return false;
    }
    return r.ok();
}

} // namespace remoteplay::protocol
