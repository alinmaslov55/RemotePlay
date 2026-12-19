#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IGpuColorProcessor.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/media/SessionFidelityNegotiator.hpp"
#include "remoteplay/protocol/SessionControlProtocol.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace remoteplay::session_tests {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] core::DeviceId makeDeviceId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 37U) + static_cast<std::uint8_t>(i * 11U));
    }
    return core::DeviceId(raw);
}

[[nodiscard]] core::SessionId makeSessionId(std::uint8_t seed) noexcept {
    std::array<std::uint8_t, core::SessionId::kSize> raw{};
    for (std::size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<std::uint8_t>((seed * 53U) + static_cast<std::uint8_t>(i * 13U));
    }
    return core::SessionId(raw);
}

[[nodiscard]] media::EncoderCapabilities makeFullNvencCapabilities() noexcept {
    media::EncoderCapabilities caps{};
    caps.h264 = media::CodecCapabilities{
        .supported = true,
        .supports444 = true,
        .supports10Bit = false,
        .supportsBitExactLossless = true,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 4096U,
        .maxHeight = 4096U,
        .maxFps = 240U,
    };
    caps.hevc = media::CodecCapabilities{
        .supported = true,
        .supports444 = true,
        .supports10Bit = true,
        .supportsBitExactLossless = true,
        .supportsDirectBgraInput = true,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 8192U,
        .maxHeight = 8192U,
        .maxFps = 240U,
    };
    caps.av1 = media::CodecCapabilities{
        .supported = true,
        .supports444 = false,
        .supports10Bit = true,
        .supportsBitExactLossless = false,
        .supportsDirectBgraInput = false,
        .supportsReferenceInvalidation = true,
        .supportsIntraRefresh = true,
        .maxWidth = 8192U,
        .maxHeight = 4320U,
        .maxFps = 120U,
    };
    caps.syncAggregatesFromCodecs();
    return caps;
}

[[nodiscard]] media::DecoderCapabilities makeFullNvdecCapabilities() noexcept {
    media::DecoderCapabilities caps{};
    caps.activeBackend = media::DecoderBackend::NvdecCuda;
    caps.isHardwareAccelerated = true;
    caps.supportsH264 = true;
    caps.supportsHevc = true;
    caps.supportsAv1 = true;
    caps.supports444 = true;
    caps.supportsH264_444 = true;
    caps.supportsHevc_444 = true;
    caps.supportsAv1_444 = false;
    caps.supports10Bit = true;
    caps.supportsBitExactLossless = true;
    caps.maxWidth = 8192U;
    caps.maxHeight = 8192U;
    return caps;
}

// ---------------------------------------------------------------------------
// Deterministic Zero-Copy Synthetic Pipeline Mocks for E2E Session Tests
// ---------------------------------------------------------------------------

class SyntheticVideoCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        initialized_.store(true, std::memory_order_release);
        return {};
    }

    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        if (!initialized_.load(std::memory_order_acquire)) {
            return core::makeError(core::ErrorCode::NotInitialized, "capture not initialized");
        }
        std::this_thread::sleep_for(4ms);
        const std::uint64_t idx = ++nextFrameIdx_;
        core::GpuVideoFrame f{};
        f.frameIndex = idx;
        f.captureTimestampUs = core::nowUs();
        f.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
        f.surface.texture = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000U + idx));
        return std::optional<core::GpuVideoFrame>(f);
    }

    void releaseFrame() noexcept override {}

    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }

    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }

    void shutdown() noexcept override {
        initialized_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> initialized_{false};
    std::atomic<std::uint64_t> nextFrameIdx_{0U};
};

class SyntheticGpuColorProcessor final : public media::IGpuColorProcessor {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::ColorProcessConfig& cfg) override {
        activeConfig_ = cfg;
        return {};
    }

    core::Result<media::ProcessedGpuFrame> process(const core::GpuVideoFrame& input) override {
        media::ProcessedGpuFrame out{};
        out.frame = input;
        out.frame.colorSpace = activeConfig_.outputColorSpace;
        out.bypassedShader = activeConfig_.allowDirectNvencBypass;
        return out;
    }

    core::Status reconfigure(const media::ColorProcessConfig& cfg) override {
        activeConfig_ = cfg;
        ++reconfigureCount_;
        return {};
    }

    double lastGpuExecutionTimeUs() const noexcept override {
        return activeConfig_.allowDirectNvencBypass ? 0.0 : 120.0;
    }

    void shutdown() noexcept override {}

private:
    media::ColorProcessConfig activeConfig_{};
    std::atomic<std::uint32_t> reconfigureCount_{0U};
};

class SyntheticVideoEncoder final : public media::IVideoEncoder {
public:
    explicit SyntheticVideoEncoder(media::EncoderCapabilities caps) : caps_(caps) {}

    core::Status initialize(core::NativeGpuDeviceHandle,
                            const core::VideoProfile& profile) override {
        profile_ = profile;
        payloadBuf_.resize(4096U);
        return {};
    }

    media::EncoderCapabilities capabilities() const noexcept override {
        return caps_;
    }

    core::Status encode(const core::GpuVideoFrame& frame, const media::EncodeHints& hints,
                        media::EncodedPacketCallback onPacket) override {
        // Embed deterministic pattern containing frameIndex and active constQp for verification
        for (std::size_t i = 0U; i < payloadBuf_.size(); ++i) {
            payloadBuf_[i] =
                static_cast<std::byte>(((frame.frameIndex * 31U) + i + profile_.constQp) & 0xFFU);
        }
        core::EncodedVideoPacket pkt{};
        pkt.payload = payloadBuf_;
        pkt.codec = profile_.codec;
        pkt.colorSpace = profile_.colorSpace;
        pkt.frameIndex = frame.frameIndex;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.isIdr = hints.forceIdr || (frame.frameIndex == 1U);
        onPacket(pkt);
        return {};
    }

    core::Status reconfigure(const core::VideoProfile& profile) override {
        profile_ = profile;
        return {};
    }

    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}

private:
    media::EncoderCapabilities caps_{};
    core::VideoProfile profile_{};
    std::vector<std::byte> payloadBuf_{};
};

class SyntheticVideoDecoder final : public media::IVideoDecoder {
public:
    explicit SyntheticVideoDecoder(media::DecoderCapabilities caps) : caps_(caps) {}

    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec codec,
                            const core::ColorSpaceInfo& cs) override {
        activeCodec_ = codec;
        activeCs_ = cs;
        return {};
    }

    media::DecoderCapabilities capabilities() const noexcept override {
        return caps_;
    }

    core::Status decode(const core::EncodedVideoPacket& packet,
                        media::DecodedFrameCallback onDecodedFrame) override {
        core::GpuVideoFrame out{};
        out.frameIndex = packet.frameIndex;
        out.captureTimestampUs = packet.captureTimestampUs;
        out.colorSpace = activeCs_;
        out.surface.texture =
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x8000U + packet.frameIndex));
        onDecodedFrame(out);
        return {};
    }

    void reset() noexcept override {}
    void shutdown() noexcept override {}

private:
    media::DecoderCapabilities caps_{};
    core::VideoCodec activeCodec_{core::VideoCodec::Hevc};
    core::ColorSpaceInfo activeCs_{};
};

class SyntheticVideoRenderer final : public media::IVideoRenderer {
public:
    explicit SyntheticVideoRenderer(std::shared_ptr<std::atomic<std::uint64_t>> presentedCounter)
        : presentedCounter_(std::move(presentedCounter)) {}

    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }

    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }

    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        if (presentedCounter_) {
            presentedCounter_->fetch_add(1U, std::memory_order_relaxed);
        }
        return {};
    }

    void updateCursor(const core::CursorMetadata&) noexcept override {}
    void shutdown() noexcept override {}

private:
    std::shared_ptr<std::atomic<std::uint64_t>> presentedCounter_;
};

class SyntheticAudioCapture final : public media::IAudioCapture {
public:
    ~SyntheticAudioCapture() override {
        stop();
    }

    core::Status initialize(const media::AudioCaptureConfig& cfg) override {
        profile_ = cfg.profile;
        return {};
    }

    core::Status start(media::AudioFrameCallback onFrame) override {
        stop();
        worker_ = std::jthread([this, cb = std::move(onFrame)](std::stop_token st) {
            std::array<std::byte, 480> pcm{};
            for (std::size_t i = 0; i < pcm.size(); ++i) {
                pcm[i] = static_cast<std::byte>(i & 0xFFU);
            }
            while (!st.stop_requested()) {
                core::AudioFrameView view{};
                view.samples = pcm;
                view.format = profile_;
                view.sampleFrames = 120U;
                view.captureTimestampUs = core::nowUs();
                cb(view);
                std::this_thread::sleep_for(5ms);
            }
        });
        return {};
    }

    void stop() noexcept override {
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

    core::AudioProfile activeProfile() const noexcept override {
        return profile_;
    }

private:
    core::AudioProfile profile_{};
    std::jthread worker_{};
};

class SyntheticAudioRenderer final : public media::IAudioRenderer {
public:
    explicit SyntheticAudioRenderer(std::shared_ptr<std::atomic<std::uint64_t>> audioCounter)
        : audioCounter_(std::move(audioCounter)) {}

    core::Status initialize(const core::AudioProfile&, bool) override {
        return {};
    }

    core::Status submitFrame(const core::AudioFrameView&) override {
        if (audioCounter_) {
            audioCounter_->fetch_add(1U, std::memory_order_relaxed);
        }
        return {};
    }

    std::uint32_t bufferedDurationUs() const noexcept override {
        return 2500U;
    }

    void shutdown() noexcept override {}

private:
    std::shared_ptr<std::atomic<std::uint64_t>> audioCounter_;
};

class TrackingInputInjector final : public input::IInputInjector {
public:
    explicit TrackingInputInjector(std::shared_ptr<std::atomic<std::uint32_t>> releaseCounter)
        : releaseCounter_(std::move(releaseCounter)) {}

    core::Status keyDown(std::uint16_t, bool) override {
        return {};
    }
    core::Status keyUp(std::uint16_t, bool) override {
        return {};
    }
    core::Status mouseMoveRelative(std::int32_t, std::int32_t) override {
        return {};
    }
    core::Status mouseMoveAbsolute(std::uint16_t, std::uint16_t, std::uint32_t) override {
        return {};
    }
    core::Status mouseButton(input::MouseButton, bool) override {
        return {};
    }
    core::Status mouseWheel(std::int16_t, std::int16_t) override {
        return {};
    }
    void releaseAllRemoteInputs() noexcept override {
        if (releaseCounter_) {
            releaseCounter_->fetch_add(1U, std::memory_order_relaxed);
        }
    }

private:
    std::shared_ptr<std::atomic<std::uint32_t>> releaseCounter_;
};

// ---------------------------------------------------------------------------
// Test 1: 7-State Session State Machine Transitions & Callback Safety
// ---------------------------------------------------------------------------
TEST(SessionStateNegotiationTest, StateMachine_ValidAndInvalidTransitions_And_CallbackOrdering) {
    protocol::SessionStateMachine sm;
    std::vector<protocol::SessionState> history;
    sm.setStateChangedCallback(
        [&](protocol::SessionState, protocol::SessionState to, std::string_view) {
            // Re-entrantly read currentState() inside callback to prove lock is released before
            // invoke
            EXPECT_EQ(sm.currentState(), to);
            history.push_back(to);
        });

    EXPECT_EQ(sm.currentState(), protocol::SessionState::Idle);
    // Illegal jump Idle -> Streaming must be rejected
    EXPECT_FALSE(sm.transitionTo(protocol::SessionState::Streaming, "illegal").has_value());
    EXPECT_EQ(sm.currentState(), protocol::SessionState::Idle);

    // Legal full 7-state progression
    ASSERT_TRUE(
        sm.transitionTo(protocol::SessionState::DiscoveringOrSignaling, "browse").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Handshaking, "offer").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Negotiating, "caps").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Streaming, "ack").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Negotiating, "reconfigure").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Streaming, "resumed").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Reconnecting, "heartbeat").has_value());
    ASSERT_TRUE(sm.transitionTo(protocol::SessionState::Terminated, "stopped").has_value());

    // Illegal jump from Terminated -> Streaming
    EXPECT_FALSE(sm.transitionTo(protocol::SessionState::Streaming, "illegal").has_value());
    // Reset from Terminated -> Idle
    ASSERT_TRUE(sm.reset().has_value());
    EXPECT_EQ(sm.currentState(), protocol::SessionState::Idle);
    EXPECT_EQ(history.size(), 9U);
}

// ---------------------------------------------------------------------------
// Test 2: Session Control Protocol Round-Trip & Fuzz Bounds
// ---------------------------------------------------------------------------
TEST(SessionStateNegotiationTest, SessionControlProtocol_RoundTrip_And_MalformedBounds) {
    media::DisplayOutputInfo hostDisp{};
    hostDisp.width = 3840U;
    hostDisp.height = 2160U;
    hostDisp.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();

    protocol::AudioCapabilityWire audioCaps{};
    audioCaps.supportsRawPcm = true;
    audioCaps.supportsOpus = true;
    audioCaps.supports24Bit = true;
    audioCaps.maxChannels = 2U;
    audioCaps.maxSampleRateHz = 48000U;

    core::QualityPolicy policy{};
    policy.preferredTier = core::QualityTier::BitExactLossless;
    policy.minimumTier = core::QualityTier::VisuallyLossless;

    const auto offer =
        media::buildHostCapabilitiesOffer(makeSessionId(1U), makeDeviceId(2U), hostDisp,
                                          makeFullNvencCapabilities(), audioCaps, policy, 0U);

    std::array<std::byte, 2048> buf{};
    const std::size_t offerLen = protocol::serializeHostCapabilitiesOffer(buf, offer);
    ASSERT_GT(offerLen, protocol::kControlHeaderBytes);
    protocol::SessionCommandKind kind{};
    ASSERT_TRUE(
        protocol::peekSessionCommandKind(std::span<const std::byte>(buf.data(), offerLen), kind));
    EXPECT_EQ(kind, protocol::SessionCommandKind::HostCapabilitiesOffer);

    protocol::HostCapabilitiesOffer parsedOffer{};
    ASSERT_TRUE(protocol::parseHostCapabilitiesOffer(
        std::span<const std::byte>(buf.data(), offerLen), parsedOffer));
    EXPECT_EQ(parsedOffer, offer);

    // GuestCapabilitiesResponse round-trip
    const auto resp =
        media::buildGuestCapabilitiesResponse(offer.sessionId, makeDeviceId(3U), hostDisp,
                                              makeFullNvdecCapabilities(), audioCaps, policy);
    const std::size_t respLen = protocol::serializeGuestCapabilitiesResponse(buf, resp);
    ASSERT_GT(respLen, protocol::kControlHeaderBytes);
    protocol::GuestCapabilitiesResponse parsedResp{};
    ASSERT_TRUE(protocol::parseGuestCapabilitiesResponse(
        std::span<const std::byte>(buf.data(), respLen), parsedResp));
    EXPECT_EQ(parsedResp, resp);

    // NegotiatedConfigCommit round-trip
    auto negRes = media::negotiateSessionFidelity(offer, resp);
    ASSERT_TRUE(negRes.has_value()) << negRes.error().message;
    const auto commit = media::toNegotiatedConfigCommit(offer.sessionId, 3U, *negRes);
    const std::size_t commitLen = protocol::serializeNegotiatedConfigCommit(buf, commit);
    ASSERT_GT(commitLen, protocol::kControlHeaderBytes);
    protocol::NegotiatedConfigCommit parsedCommit{};
    ASSERT_TRUE(protocol::parseNegotiatedConfigCommit(
        std::span<const std::byte>(buf.data(), commitLen), parsedCommit));
    EXPECT_EQ(parsedCommit, commit);

    // NegotiatedConfigAck round-trip
    protocol::NegotiatedConfigAck ack{};
    ack.sessionId = offer.sessionId;
    ack.reconfigureEpoch = 3U;
    ack.ready = true;
    ack.errorDetail = "";
    const std::size_t ackLen = protocol::serializeNegotiatedConfigAck(buf, ack);
    ASSERT_GT(ackLen, protocol::kControlHeaderBytes);
    protocol::NegotiatedConfigAck parsedAck{};
    ASSERT_TRUE(protocol::parseNegotiatedConfigAck(std::span<const std::byte>(buf.data(), ackLen),
                                                   parsedAck));
    EXPECT_EQ(parsedAck, ack);

    // ReconfigureRequest round-trip
    protocol::ReconfigureRequest req{};
    req.sessionId = offer.sessionId;
    req.requestedEpoch = 4U;
    req.requestIdrOnly = false;
    req.requestedPolicy.preferredTier = core::QualityTier::VisuallyLossless;
    const std::size_t reqLen = protocol::serializeReconfigureRequest(buf, req);
    ASSERT_GT(reqLen, protocol::kControlHeaderBytes);
    protocol::ReconfigureRequest parsedReq{};
    ASSERT_TRUE(protocol::parseReconfigureRequest(std::span<const std::byte>(buf.data(), reqLen),
                                                  parsedReq));
    EXPECT_EQ(parsedReq, req);

    // Truncation fuzzing across commit buffer: must safely return false with zero OOB reads
    for (std::size_t trunc = 0U; trunc < commitLen; ++trunc) {
        protocol::NegotiatedConfigCommit tmp{};
        EXPECT_FALSE(protocol::parseNegotiatedConfigCommit(
            std::span<const std::byte>(buf.data(), trunc), tmp));
    }
}

// ---------------------------------------------------------------------------
// Test 3: Deterministic Fidelity Negotiator & Hardware Mismatch Explanations
// ---------------------------------------------------------------------------
TEST(SessionStateNegotiationTest,
     FidelityNegotiator_TierSelection_HardwareMismatchExplanation_And_FloorEnforcement) {
    media::DisplayOutputInfo hdrDisp{};
    hdrDisp.width = 3840U;
    hdrDisp.height = 2160U;
    hdrDisp.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();

    media::DisplayOutputInfo sdrDisp{};
    sdrDisp.width = 2560U;
    sdrDisp.height = 1440U;
    sdrDisp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    protocol::AudioCapabilityWire audioCaps{};
    core::QualityPolicy losslessPref{};
    losslessPref.preferredTier = core::QualityTier::BitExactLossless;
    losslessPref.minimumTier = core::QualityTier::VisuallyLossless;
    losslessPref.preferLosslessAudio = true;

    const auto hostHdr =
        media::buildHostCapabilitiesOffer(makeSessionId(10U), makeDeviceId(11U), hdrDisp,
                                          makeFullNvencCapabilities(), audioCaps, losslessPref, 0U);

    // Case A: Both sides support NVENC + NVDEC 4:4:4 Lossless + HDR10
    {
        const auto guestHdr = media::buildGuestCapabilitiesResponse(
            hostHdr.sessionId, makeDeviceId(12U), hdrDisp, makeFullNvdecCapabilities(), audioCaps,
            losslessPref);
        auto res = media::negotiateSessionFidelity(hostHdr, guestHdr);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(res->activePreset, media::FidelityPreset::BitExactLossless);
        EXPECT_EQ(res->videoProfile.codec, core::VideoCodec::Hevc);
        EXPECT_EQ(res->videoProfile.constQp, 0U);
        EXPECT_EQ(res->videoProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv444);
        EXPECT_EQ(res->videoProfile.colorSpace.bitDepth, 10U);
        EXPECT_TRUE(res->hdr10PassthroughActive);
        EXPECT_TRUE(res->hostColorProcessConfig.allowDirectNvencBypass);
        EXPECT_EQ(res->audioProfile.codec, core::AudioCodec::RawPcm);
        EXPECT_FALSE(res->degradedFromPreferred);
        EXPECT_FALSE(res->hardwareMismatchDetected);
    }

    // Case B: Guest supports HEVC 10-bit 4:4:4 visually lossless but lacks QP=0 lossless
    {
        auto guestCaps = makeFullNvdecCapabilities();
        guestCaps.supportsBitExactLossless = false;
        const auto guestResp = media::buildGuestCapabilitiesResponse(
            hostHdr.sessionId, makeDeviceId(13U), sdrDisp, guestCaps, audioCaps, losslessPref);
        auto res = media::negotiateSessionFidelity(hostHdr, guestResp);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(res->activePreset, media::FidelityPreset::VisuallyLossless_444_10bit);
        EXPECT_EQ(res->videoProfile.codec, core::VideoCodec::Hevc);
        EXPECT_EQ(res->videoProfile.constQp, 14U);
        EXPECT_EQ(res->videoProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv444);
        EXPECT_FALSE(res->hdr10PassthroughActive);
        EXPECT_TRUE(res->degradedFromPreferred);
        EXPECT_TRUE(res->hardwareMismatchDetected);
        EXPECT_NE(res->explanation.find("Bit-Exact Lossless"), std::string::npos);
        EXPECT_NE(res->explanation.find("HDR10 disabled"), std::string::npos);
    }

    // Case C: Guest GPU only supports 4:2:0 10-bit HEVC + minimumTier = ConstrainedHighFidelity
    {
        core::QualityPolicy allowConstrained{};
        allowConstrained.preferredTier = core::QualityTier::BitExactLossless;
        allowConstrained.minimumTier = core::QualityTier::ConstrainedHighFidelity;

        const auto hostConstrained = media::buildHostCapabilitiesOffer(
            makeSessionId(14U), makeDeviceId(15U), sdrDisp, makeFullNvencCapabilities(), audioCaps,
            allowConstrained, 50000U);

        media::DecoderCapabilities legacyDec{};
        legacyDec.isHardwareAccelerated = true;
        legacyDec.supportsH264 = true;
        legacyDec.supportsHevc = true;
        legacyDec.supports10Bit = true;
        legacyDec.supports444 = false;
        legacyDec.supportsHevc_444 = false;
        legacyDec.supportsBitExactLossless = false;

        const auto guestLegacy =
            media::buildGuestCapabilitiesResponse(hostConstrained.sessionId, makeDeviceId(16U),
                                                  sdrDisp, legacyDec, audioCaps, allowConstrained);

        auto res = media::negotiateSessionFidelity(hostConstrained, guestLegacy);
        ASSERT_TRUE(res.has_value()) << res.error().message;
        EXPECT_EQ(res->activePreset, media::FidelityPreset::ConstrainedHighFidelity);
        EXPECT_EQ(res->videoProfile.codec, core::VideoCodec::Hevc);
        EXPECT_EQ(res->videoProfile.colorSpace.chroma, core::ChromaSubsampling::Yuv420);
        EXPECT_EQ(res->hostColorProcessConfig.outputFormat, core::PixelFormat::P010);
        EXPECT_FALSE(res->hostColorProcessConfig.allowDirectNvencBypass);
        EXPECT_TRUE(res->hardwareMismatchDetected);
        EXPECT_NE(res->explanation.find("4:4:4"), std::string::npos);
    }

    // Case D: Strict minimumTier = BitExactLossless MUST refuse silent degradation (Unsupported)
    {
        core::QualityPolicy strictLossless{};
        strictLossless.preferredTier = core::QualityTier::BitExactLossless;
        strictLossless.minimumTier = core::QualityTier::BitExactLossless;

        const auto hostStrict = media::buildHostCapabilitiesOffer(
            makeSessionId(17U), makeDeviceId(18U), sdrDisp, makeFullNvencCapabilities(), audioCaps,
            strictLossless, 0U);
        auto guestNoLossless = makeFullNvdecCapabilities();
        guestNoLossless.supportsBitExactLossless = false;

        const auto guestResp =
            media::buildGuestCapabilitiesResponse(hostStrict.sessionId, makeDeviceId(19U), sdrDisp,
                                                  guestNoLossless, audioCaps, strictLossless);

        auto res = media::negotiateSessionFidelity(hostStrict, guestResp);
        ASSERT_FALSE(res.has_value());
        EXPECT_EQ(res.error().code, core::ErrorCode::Unsupported);
        EXPECT_NE(res.error().message.find("Refusing silent quality degradation"),
                  std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// Test 4: Full E2E HostSession + GuestSession LAN Discovery, Negotiation,
//         Video+Audio Streaming, and Live Mid-Session Reconfigure
// ---------------------------------------------------------------------------
TEST(SessionStateNegotiationTest,
     EndToEnd_HostAndGuestSession_LanDiscovery_Negotiate_StreamVideoAndAudio_Reconfigure) {
    const core::DeviceId hostId = makeDeviceId(0x41U);
    const core::DeviceId guestId = makeDeviceId(0x42U);
    constexpr std::uint16_t kTestBeaconPort = 48921U;

    media::DisplayOutputInfo display{};
    display.width = 1920U;
    display.height = 1080U;
    display.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    auto presentedFrames = std::make_shared<std::atomic<std::uint64_t>>(0U);
    auto renderedAudioFrames = std::make_shared<std::atomic<std::uint64_t>>(0U);

    std::mutex m;
    std::condition_variable cv;
    std::vector<protocol::SessionState> hostStates;
    std::vector<protocol::SessionState> guestStates;
    std::uint32_t latestGuestEpoch = 0U;

    host::HostSession hostSession;
    hostSession.setStateChangedCallback(
        [&](protocol::SessionState, protocol::SessionState to, std::string_view) {
            std::lock_guard<std::mutex> lock(m);
            hostStates.push_back(to);
            cv.notify_all();
        });

    host::HostSessionConfig hostCfg{};
    hostCfg.hostDeviceId = hostId;
    hostCfg.hostDeviceName = "SES001-Host";
    hostCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;
    hostCfg.qualityPolicy.minimumTier = core::QualityTier::VisuallyLossless;
    hostCfg.qualityPolicy.preferLosslessAudio = true;
    hostCfg.udpBeaconPort = kTestBeaconPort;
    hostCfg.enablePacketPacing = false;
    hostCfg.enableHeartbeatMonitor = false;

    host::HostSessionDependencies hostDeps{};
    hostDeps.displayOverride = display;
    hostDeps.encoderCapabilitiesOverride = makeFullNvencCapabilities();
    hostDeps.videoCapture = std::make_unique<SyntheticVideoCapture>();
    hostDeps.colorProcessor = std::make_unique<SyntheticGpuColorProcessor>();
    hostDeps.videoEncoder = std::make_unique<SyntheticVideoEncoder>(makeFullNvencCapabilities());
    hostDeps.audioCapture = std::make_unique<SyntheticAudioCapture>();

    ASSERT_TRUE(hostSession.start(hostCfg, std::move(hostDeps)).has_value());
    EXPECT_EQ(hostSession.state(), protocol::SessionState::DiscoveringOrSignaling);

    guest::GuestSession guestSession;
    guestSession.setStateChangedCallback(
        [&](protocol::SessionState, protocol::SessionState to, std::string_view) {
            std::lock_guard<std::mutex> lock(m);
            guestStates.push_back(to);
            cv.notify_all();
        });
    guestSession.setConfigCommittedCallback([&](const protocol::NegotiatedConfigCommit& c) {
        std::lock_guard<std::mutex> lock(m);
        latestGuestEpoch = c.reconfigureEpoch;
        cv.notify_all();
    });

    guest::GuestSessionConfig guestCfg{};
    guestCfg.guestDeviceId = guestId;
    guestCfg.guestDeviceName = "SES001-Guest";
    guestCfg.qualityPolicy = hostCfg.qualityPolicy;
    guestCfg.udpBeaconPort = kTestBeaconPort;
    guestCfg.discoveryTimeoutMs = 1500U;
    guestCfg.enableHeartbeatMonitor = false;

    guest::GuestSessionDependencies guestDeps{};
    guestDeps.displayOverride = display;
    guestDeps.decoderCapabilitiesOverride = makeFullNvdecCapabilities();
    guestDeps.videoDecoder = std::make_unique<SyntheticVideoDecoder>(makeFullNvdecCapabilities());
    guestDeps.videoRenderer = std::make_unique<SyntheticVideoRenderer>(presentedFrames);
    guestDeps.audioRenderer = std::make_unique<SyntheticAudioRenderer>(renderedAudioFrames);

    ASSERT_TRUE(
        guestSession.connectViaLanDiscovery(guestCfg, std::move(guestDeps), hostId).has_value());

    // Wait for BOTH Host and Guest to reach Streaming
    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, 2500ms, [&]() {
            return hostSession.state() == protocol::SessionState::Streaming &&
                   guestSession.state() == protocol::SessionState::Streaming &&
                   latestGuestEpoch >= 1U;
        })) << "Host/Guest did not reach Streaming state";
    }

    // Verify BitExactLossless + RawPcm audio was negotiated automatically
    auto hostNeg = hostSession.negotiatedConfig();
    ASSERT_TRUE(hostNeg.has_value());
    EXPECT_EQ(hostNeg->activePreset, media::FidelityPreset::BitExactLossless);
    EXPECT_EQ(hostNeg->videoProfile.codec, core::VideoCodec::Hevc);
    EXPECT_EQ(hostNeg->videoProfile.constQp, 0U);
    EXPECT_EQ(hostNeg->audioProfile.codec, core::AudioCodec::RawPcm);

    // Wait for >= 15 live video frames + >= 5 audio frames to flow end-to-end
    const auto streamDeadline = std::chrono::steady_clock::now() + 2000ms;
    while (std::chrono::steady_clock::now() < streamDeadline &&
           (presentedFrames->load(std::memory_order_relaxed) < 15U ||
            renderedAudioFrames->load(std::memory_order_relaxed) < 5U)) {
        std::this_thread::sleep_for(5ms);
    }
    const std::uint64_t framesBeforeReconfig = presentedFrames->load(std::memory_order_relaxed);
    EXPECT_GE(framesBeforeReconfig, 15U);
    EXPECT_GE(renderedAudioFrames->load(std::memory_order_relaxed), 5U);

    // Trigger live mid-session reconfigure: BitExactLossless -> VisuallyLossless_444_10bit
    core::QualityPolicy newPolicy = hostCfg.qualityPolicy;
    newPolicy.preferredTier = core::QualityTier::VisuallyLossless;
    newPolicy.minimumTier = core::QualityTier::VisuallyLossless;
    ASSERT_TRUE(hostSession.reconfigure(newPolicy).has_value());

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, 2000ms, [&]() {
            return latestGuestEpoch >= 2U &&
                   hostSession.state() == protocol::SessionState::Streaming &&
                   guestSession.state() == protocol::SessionState::Streaming;
        })) << "Mid-session reconfigure did not complete";
    }

    auto commitAfter = guestSession.activeCommit();
    ASSERT_TRUE(commitAfter.has_value());
    EXPECT_EQ(commitAfter->reconfigureEpoch, 2U);
    EXPECT_EQ(commitAfter->activeTier, core::QualityTier::VisuallyLossless);
    EXPECT_EQ(commitAfter->videoProfile.constQp, 14U);

    // Confirm streaming continues seamlessly after reconfigure
    const auto postDeadline = std::chrono::steady_clock::now() + 1500ms;
    while (std::chrono::steady_clock::now() < postDeadline &&
           presentedFrames->load(std::memory_order_relaxed) < framesBeforeReconfig + 8U) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_GE(presentedFrames->load(std::memory_order_relaxed), framesBeforeReconfig + 8U);

    std::cout << "[SES-001 E2E Stream & Reconfigure] frames_presented="
              << presentedFrames->load(std::memory_order_relaxed)
              << ", audio_rendered=" << renderedAudioFrames->load(std::memory_order_relaxed)
              << ", final_epoch=" << commitAfter->reconfigureEpoch << ", explanation=\""
              << commitAfter->explanation << "\"\n";

    // Clean teardown and zero lingering resources / threads verification
    guestSession.stop();
    hostSession.stop();

    EXPECT_EQ(guestSession.state(), protocol::SessionState::Terminated);
    EXPECT_EQ(hostSession.state(), protocol::SessionState::Terminated);
    EXPECT_EQ(guestSession.activeThreadCount(), 0U);
    EXPECT_EQ(guestSession.activeResourceCount(), 0U);
    EXPECT_EQ(hostSession.activeThreadCount(), 0U);
    EXPECT_EQ(hostSession.activeResourceCount(), 0U);
}

// ---------------------------------------------------------------------------
// Test 5: E2E Hardware Mismatch Refusal Surfaces Explanation to Guest
// ---------------------------------------------------------------------------
TEST(SessionStateNegotiationTest, EndToEnd_HardwareMismatchRefusal_And_ExplanationSurfacedToGuest) {
    const core::DeviceId hostId = makeDeviceId(0x51U);
    const core::DeviceId guestId = makeDeviceId(0x52U);

    media::DisplayOutputInfo display{};
    display.width = 1920U;
    display.height = 1080U;
    display.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    std::mutex m;
    std::condition_variable cv;
    std::string guestRejectedExplanation;

    host::HostSession hostSession;
    host::HostSessionConfig hostCfg{};
    hostCfg.hostDeviceId = hostId;
    hostCfg.bindAddress = "127.0.0.1";
    hostCfg.enableLanDiscovery = false;
    hostCfg.qualityPolicy.preferredTier = core::QualityTier::BitExactLossless;
    hostCfg.qualityPolicy.minimumTier = core::QualityTier::BitExactLossless;
    hostCfg.enableHeartbeatMonitor = false;

    host::HostSessionDependencies hostDeps{};
    hostDeps.displayOverride = display;
    hostDeps.encoderCapabilitiesOverride = makeFullNvencCapabilities();
    hostDeps.videoCapture = std::make_unique<SyntheticVideoCapture>();
    hostDeps.colorProcessor = std::make_unique<SyntheticGpuColorProcessor>();
    hostDeps.videoEncoder = std::make_unique<SyntheticVideoEncoder>(makeFullNvencCapabilities());

    ASSERT_TRUE(hostSession.start(hostCfg, std::move(hostDeps)).has_value());

    guest::GuestSession guestSession;
    guestSession.setNegotiationRejectedCallback([&](std::string_view explanation) {
        std::lock_guard<std::mutex> lock(m);
        guestRejectedExplanation = std::string(explanation);
        cv.notify_all();
    });

    guest::GuestSessionConfig guestCfg{};
    guestCfg.guestDeviceId = guestId;
    guestCfg.qualityPolicy = hostCfg.qualityPolicy;
    guestCfg.enableHeartbeatMonitor = false;

    // Guest GPU lacks lossless decode while minimumTier requires BitExactLossless
    auto legacyGuestCaps = makeFullNvdecCapabilities();
    legacyGuestCaps.supportsBitExactLossless = false;

    guest::GuestSessionDependencies guestDeps{};
    guestDeps.displayOverride = display;
    guestDeps.decoderCapabilitiesOverride = legacyGuestCaps;
    guestDeps.videoDecoder = std::make_unique<SyntheticVideoDecoder>(legacyGuestCaps);

    ASSERT_TRUE(guestSession
                    .connectDirect(guestCfg, "127.0.0.1", hostSession.signalingPort(),
                                   hostSession.tlsFingerprintSha256(), std::move(guestDeps))
                    .has_value());

    {
        std::unique_lock<std::mutex> lock(m);
        ASSERT_TRUE(cv.wait_for(lock, 2000ms, [&]() { return !guestRejectedExplanation.empty(); }))
            << "Guest did not receive hardware mismatch rejection explanation";
    }

    EXPECT_NE(guestRejectedExplanation.find("Hardware mismatch"), std::string::npos);
    EXPECT_NE(guestRejectedExplanation.find("Refusing silent quality degradation"),
              std::string::npos);

    guestSession.stop();
    hostSession.stop();
    EXPECT_EQ(guestSession.activeThreadCount(), 0U);
    EXPECT_EQ(guestSession.activeResourceCount(), 0U);
    EXPECT_EQ(hostSession.activeThreadCount(), 0U);
    EXPECT_EQ(hostSession.activeResourceCount(), 0U);
}

// ---------------------------------------------------------------------------
// Test 6: Repeated Start -> Stream -> Teardown Cycles (Zero Leaks / Threads)
// ---------------------------------------------------------------------------
TEST(SessionStateNegotiationTest,
     Lifecycle_RepeatedStartStreamTeardown_ZeroLingeringThreadsOrResources) {
    media::DisplayOutputInfo display{};
    display.width = 1920U;
    display.height = 1080U;
    display.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    constexpr int kCycles = 10;
    for (int i = 0; i < kCycles; ++i) {
        auto presented = std::make_shared<std::atomic<std::uint64_t>>(0U);
        auto inputReleases = std::make_shared<std::atomic<std::uint32_t>>(0U);

        host::HostSession hostSession;
        host::HostSessionConfig hostCfg{};
        hostCfg.hostDeviceId = makeDeviceId(static_cast<std::uint8_t>(0x60 + i * 2));
        hostCfg.bindAddress = "127.0.0.1";
        hostCfg.enableLanDiscovery = false;
        hostCfg.enablePacketPacing = false;
        hostCfg.enableHeartbeatMonitor = false;

        host::HostSessionDependencies hostDeps{};
        hostDeps.displayOverride = display;
        hostDeps.encoderCapabilitiesOverride = makeFullNvencCapabilities();
        hostDeps.videoCapture = std::make_unique<SyntheticVideoCapture>();
        hostDeps.colorProcessor = std::make_unique<SyntheticGpuColorProcessor>();
        hostDeps.videoEncoder =
            std::make_unique<SyntheticVideoEncoder>(makeFullNvencCapabilities());
        hostDeps.inputInjector = std::make_unique<TrackingInputInjector>(inputReleases);

        ASSERT_TRUE(hostSession.start(hostCfg, std::move(hostDeps)).has_value()) << "cycle=" << i;

        guest::GuestSession guestSession;
        guest::GuestSessionConfig guestCfg{};
        guestCfg.guestDeviceId = makeDeviceId(static_cast<std::uint8_t>(0x61 + i * 2));
        guestCfg.enableHeartbeatMonitor = false;

        guest::GuestSessionDependencies guestDeps{};
        guestDeps.displayOverride = display;
        guestDeps.decoderCapabilitiesOverride = makeFullNvdecCapabilities();
        guestDeps.videoDecoder =
            std::make_unique<SyntheticVideoDecoder>(makeFullNvdecCapabilities());
        guestDeps.videoRenderer = std::make_unique<SyntheticVideoRenderer>(presented);

        ASSERT_TRUE(guestSession
                        .connectDirect(guestCfg, "127.0.0.1", hostSession.signalingPort(),
                                       hostSession.tlsFingerprintSha256(), std::move(guestDeps))
                        .has_value())
            << "cycle=" << i;

        const auto deadline = std::chrono::steady_clock::now() + 2000ms;
        while (std::chrono::steady_clock::now() < deadline &&
               presented->load(std::memory_order_relaxed) < 2U) {
            std::this_thread::sleep_for(5ms);
        }
        EXPECT_GE(presented->load(std::memory_order_relaxed), 2U) << "cycle=" << i;

        guestSession.stop();
        hostSession.stop();

        EXPECT_EQ(guestSession.activeThreadCount(), 0U) << "cycle=" << i;
        EXPECT_EQ(guestSession.activeResourceCount(), 0U) << "cycle=" << i;
        EXPECT_EQ(hostSession.activeThreadCount(), 0U) << "cycle=" << i;
        EXPECT_EQ(hostSession.activeResourceCount(), 0U) << "cycle=" << i;
        EXPECT_GE(inputReleases->load(std::memory_order_relaxed), 1U) << "cycle=" << i;
    }
}

} // namespace
} // namespace remoteplay::session_tests
