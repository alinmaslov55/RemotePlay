#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Ids.hpp"
#include "remoteplay/guest/GuestSession.hpp"
#include "remoteplay/host/HostSession.hpp"
#include "remoteplay/media/CaptureMetadataUtils.hpp"
#include "remoteplay/media/GpuContext.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"
#include "remoteplay/network/NetworkRuntime.hpp"
#include "remoteplay/protocol/DataChannelProtocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <gtest/gtest.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace remoteplay::tests {
namespace {

using namespace std::chrono_literals;

[[nodiscard]] core::DeviceId makeDeviceId(std::uint8_t fill) noexcept {
    std::array<std::uint8_t, core::DeviceId::kSize> bytes{};
    bytes.fill(fill);
    return core::DeviceId(bytes);
}

[[nodiscard]] std::vector<std::byte> makeSyntheticCursorBgra(std::uint32_t w, std::uint32_t h,
                                                             std::uint8_t accentR,
                                                             std::uint8_t accentG,
                                                             std::uint8_t accentB) {
    std::vector<std::byte> px(static_cast<std::size_t>(w) * h * 4U, std::byte{0});
    // Draw a crisp arrow-like diagonal + border typical of real OS desktop cursors (90% sparse)
    for (std::uint32_t y = 0U; y < h; ++y) {
        for (std::uint32_t x = 0U; x <= std::min(y, w - 1U) && x < (w / 2U); ++x) {
            const std::size_t off = (static_cast<std::size_t>(y) * w + x) * 4U;
            const bool border = (x == 0U || x == y || y == h - 1U);
            px[off + 0U] = std::byte{border ? std::uint8_t{0} : accentB};
            px[off + 1U] = std::byte{border ? std::uint8_t{0} : accentG};
            px[off + 2U] = std::byte{border ? std::uint8_t{0} : accentR};
            px[off + 3U] = std::byte{0xFF};
        }
    }
    return px;
}

// ---------------------------------------------------------------------------
// Test 1: Monochrome / Color / MaskedColor Cursor Normalization + Bounding Box
// ---------------------------------------------------------------------------
TEST(Cap002CaptureRecoveryTest, CaptureMetadataUtils_NormalizesAllDxgiPointerShapesAndBoundingBox) {
    // 1. Monochrome 8x4 (rawHeight=8: 4 rows AND mask + 4 rows XOR mask, pitch=1 byte)
    // Row 0: pixel 0=(and=1,xor=0 -> transparent), pixel 1=(and=0,xor=0 -> black),
    //        pixel 2=(and=0,xor=1 -> white),       pixel 3=(and=1,xor=1 -> white XOR fallback)
    std::array<std::byte, 8> monoRaw{};
    monoRaw[0] = std::byte{0b10010000}; // AND row 0
    monoRaw[4] = std::byte{0b00110000}; // XOR row 0

    std::array<std::byte, 8 * 4 * 4> outBuf{};
    core::CursorShapeView monoView{};
    ASSERT_TRUE(media::normalizePointerShapeToBgra(core::CursorShapeType::Monochrome, 8U, 8U, 1U, 2,
                                                   1, monoRaw, outBuf, monoView));
    EXPECT_EQ(monoView.width, 8U);
    EXPECT_EQ(monoView.height, 4U);
    EXPECT_EQ(monoView.hotspotX, 2);
    EXPECT_EQ(monoView.hotspotY, 1);
    EXPECT_NE(monoView.shapeHash, 0U);

    // Pixel 0: transparent
    EXPECT_EQ(monoView.bgraPixels[3], std::byte{0});
    // Pixel 1: opaque black
    EXPECT_EQ(monoView.bgraPixels[4], std::byte{0});
    EXPECT_EQ(monoView.bgraPixels[7], std::byte{0xFF});
    // Pixel 2: opaque white
    EXPECT_EQ(monoView.bgraPixels[8], std::byte{0xFF});
    EXPECT_EQ(monoView.bgraPixels[11], std::byte{0xFF});
    // Pixel 3: XOR inverted -> opaque white
    EXPECT_EQ(monoView.bgraPixels[12], std::byte{0xFF});
    EXPECT_EQ(monoView.bgraPixels[15], std::byte{0xFF});

    // 2. MaskedColor 2x1: pixel 0 has alpha=0 (opaque replace), pixel 1 has alpha=0xFF, RGB=0
    // (transparent XOR no-op)
    std::array<std::byte, 8> maskedRaw{
        std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0xFF},
    };
    core::CursorShapeView maskedView{};
    ASSERT_TRUE(media::normalizePointerShapeToBgra(core::CursorShapeType::MaskedColorBgra, 2U, 1U,
                                                   8U, 0, 0, maskedRaw, outBuf, maskedView));
    EXPECT_EQ(maskedView.bgraPixels[0], std::byte{0x10});
    EXPECT_EQ(maskedView.bgraPixels[3], std::byte{0xFF});
    EXPECT_EQ(maskedView.bgraPixels[7], std::byte{0x00});
    EXPECT_NE(maskedView.shapeHash, monoView.shapeHash);

    // 3. ColorBgra with extra row stride padding
    std::array<std::byte, 24> colorRaw{};
    colorRaw[0] = std::byte{0xAA};
    colorRaw[3] = std::byte{0xFF};
    colorRaw[12] = std::byte{0x55}; // Row 1 starts at pitch=12
    colorRaw[15] = std::byte{0xFF};
    core::CursorShapeView colorView{};
    ASSERT_TRUE(media::normalizePointerShapeToBgra(core::CursorShapeType::ColorBgra, 2U, 2U, 12U,
                                                   99, 99, colorRaw, outBuf, colorView));
    EXPECT_EQ(colorView.hotspotX, 1); // Clamped to width-1
    EXPECT_EQ(colorView.hotspotY, 1); // Clamped to height-1
    EXPECT_EQ(colorView.bgraPixels[0], std::byte{0xAA});
    EXPECT_EQ(colorView.bgraPixels[8], std::byte{0x55}); // Tightly packed row 1

    // 4. Dirty + Move rect union bounding box
    const std::array<core::CaptureRect, 2> dirty = {
        core::CaptureRect{100, 50, 200, 120},
        core::CaptureRect{40, 200, 180, 300},
    };
    const std::array<core::CaptureMoveRect, 1> moves = {
        core::CaptureMoveRect{0, 0, core::CaptureRect{10, 20, 400, 150}},
    };
    const auto bbox = media::computeDirtyBoundingBox(dirty, moves);
    EXPECT_EQ(bbox, (core::CaptureRect{10, 20, 400, 300}));
    EXPECT_TRUE(media::computeDirtyBoundingBox({}, {}).empty());
}

// ---------------------------------------------------------------------------
// Test 2: Cursor BGRA32 RLE Codec Round-Trip + 50k Fuzz Bounds Check
// ---------------------------------------------------------------------------
TEST(Cap002CaptureRecoveryTest, CursorRleCodec_RoundTripCompressionAndFuzzBounds) {
    for (const std::uint32_t dim : {32U, 64U, 128U}) {
        const auto raw = makeSyntheticCursorBgra(dim, dim, 240U, 240U, 255U);
        std::vector<std::byte> encoded(protocol::kMaxCursorShapePayloadBytes);
        const std::size_t encBytes = media::rleEncodeCursorBgra(raw, encoded);
        ASSERT_GT(encBytes, 0U);
        // Even 128x128 HiDPI cursor (64 KiB raw) compresses comfortably inside Control channel cap!
        EXPECT_LE(encBytes, protocol::kMaxCursorShapePayloadBytes);
        EXPECT_LT(encBytes, raw.size() / 2U);

        std::vector<std::byte> decoded(raw.size());
        ASSERT_TRUE(media::rleDecodeCursorBgra(std::span<const std::byte>(encoded.data(), encBytes),
                                               static_cast<std::size_t>(dim) * dim, decoded));
        EXPECT_EQ(decoded, raw);
    }

    // 50,000 malformed random inputs must never crash or overrun output buffer
    std::mt19937 rng(0xCA9002U);
    std::array<std::byte, 256> fuzzIn{};
    std::array<std::byte, 64 * 4> fuzzOut{};
    for (int iter = 0; iter < 50000; ++iter) {
        const std::size_t len = rng() % fuzzIn.size();
        for (std::size_t i = 0U; i < len; ++i) {
            fuzzIn[i] = static_cast<std::byte>(rng() & 0xFFU);
        }
        (void)media::rleDecodeCursorBgra(std::span<const std::byte>(fuzzIn.data(), len), 64U,
                                         fuzzOut);
    }
}

// ---------------------------------------------------------------------------
// Test 3: DataChannelProtocol CursorShape & CursorPosition Round-Trip
// ---------------------------------------------------------------------------
TEST(Cap002CaptureRecoveryTest, DataChannelProtocol_CursorShapeAndPosition_RoundTripAndBounds) {
    const auto raw = makeSyntheticCursorBgra(32U, 32U, 255U, 255U, 255U);
    std::array<std::byte, protocol::kMaxCursorShapePayloadBytes> rle{};
    const std::size_t rleLen = media::rleEncodeCursorBgra(raw, rle);
    ASSERT_GT(rleLen, 0U);

    protocol::CursorShapeMessage tx{};
    tx.shapeHash = 0x1122334455667788ULL;
    tx.width = 32U;
    tx.height = 32U;
    tx.hotspotX = 4;
    tx.hotspotY = 6;
    tx.shapeType = static_cast<std::uint8_t>(core::CursorShapeType::ColorBgra);
    tx.encoding = protocol::CursorShapeEncoding::RleBgra;
    tx.sequence = 7U;
    tx.payload = std::span<const std::byte>(rle.data(), rleLen);

    std::vector<std::byte> wire(protocol::kControlHeaderBytes + protocol::kCursorShapeHeaderBytes +
                                rleLen);
    const std::size_t n = protocol::serializeCursorShape(wire, tx);
    ASSERT_EQ(n, wire.size());

    protocol::CursorShapeMessage rx{};
    ASSERT_TRUE(protocol::parseCursorShape(wire, rx));
    EXPECT_EQ(rx.shapeHash, tx.shapeHash);
    EXPECT_EQ(rx.width, 32U);
    EXPECT_EQ(rx.height, 32U);
    EXPECT_EQ(rx.hotspotX, 4);
    EXPECT_EQ(rx.hotspotY, 6);
    EXPECT_EQ(rx.encoding, protocol::CursorShapeEncoding::RleBgra);
    EXPECT_EQ(rx.sequence, 7U);
    EXPECT_EQ(rx.payload.size(), rleLen);

    // Truncated packet rejected cleanly
    EXPECT_FALSE(protocol::parseCursorShape(std::span<const std::byte>(wire.data(), n - 1U), rx));

    protocol::CursorPositionMessage posTx{1234, 567, true, 42U};
    std::array<std::byte, protocol::kCursorPositionBytes> posWire{};
    ASSERT_TRUE(protocol::serializeCursorPosition(posWire, posTx));
    protocol::CursorPositionMessage posRx{};
    ASSERT_TRUE(protocol::parseCursorPosition(posWire, posRx));
    EXPECT_EQ(posRx.x, 1234);
    EXPECT_EQ(posRx.y, 567);
    EXPECT_TRUE(posRx.visible);
    EXPECT_EQ(posRx.sequence, 42U);
}

// ---------------------------------------------------------------------------
// Deterministic Scripted Pipeline Mocks for 20-Transition E2E Recovery Stress
// ---------------------------------------------------------------------------
struct ScriptedTransition {
    bool displayModeChanged{false};
    bool deviceRemoved{false};
    std::uint32_t width{1920U};
    std::uint32_t height{1080U};
    bool hdr{false};
};

class ScriptedGpuContext final : public media::IGpuContext {
public:
    explicit ScriptedGpuContext(media::DisplayOutputInfo initial) : display_(std::move(initial)) {}

    core::Result<std::vector<media::DisplayOutputInfo>> enumerateDisplays() const override {
        return std::vector<media::DisplayOutputInfo>{display_};
    }

    core::Status initializeForMonitor(std::uint32_t) override {
        ++initCount;
        initialized_ = true;
        return {};
    }

    core::Status initializeForAdapter(std::uint32_t) override {
        ++initCount;
        initialized_ = true;
        return {};
    }

    core::NativeGpuDeviceHandle nativeDevice() const noexcept override {
        core::NativeGpuDeviceHandle h{};
        h.device = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xD3D11000U + initCount));
        h.immediateContext =
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xC0000000U + initCount));
        h.backend = core::GpuBackend::D3D11;
        return h;
    }

    const media::DisplayOutputInfo& activeDisplay() const noexcept override {
        return display_;
    }

    bool isInitialized() const noexcept override {
        return initialized_;
    }

    void shutdown() noexcept override {
        initialized_ = false;
    }

    void setNextDisplay(const media::DisplayOutputInfo& next) {
        display_ = next;
    }

    std::atomic<std::uint32_t> initCount{0U};

private:
    media::DisplayOutputInfo display_{};
    bool initialized_{false};
};

class ScriptedCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        initialized_ = true;
        return {};
    }

    void enqueueTransition(ScriptedTransition t) {
        std::lock_guard<std::mutex> lock(mtx_);
        pendingTransitions_.push_back(t);
    }

    void setCursorShape(const std::vector<std::byte>& bgra, std::uint32_t w, std::uint32_t h,
                        std::int32_t hx, std::int32_t hy, bool visible) {
        std::lock_guard<std::mutex> lock(mtx_);
        cursorBgra_ = bgra;
        cursor_.visible = visible;
        cursor_.width = w;
        cursor_.height = h;
        cursor_.hotspotX = hx;
        cursor_.hotspotY = hy;
        cursor_.shapeType = core::CursorShapeType::ColorBgra;
        cursor_.shapeHash = media::computeCursorShapeHash(core::CursorShapeType::ColorBgra, w, h,
                                                          hx, hy, cursorBgra_);
        cursorView_ = core::CursorShapeView{
            .width = w,
            .height = h,
            .pitch = w * 4U,
            .hotspotX = hx,
            .hotspotY = hy,
            .type = core::CursorShapeType::ColorBgra,
            .shapeHash = cursor_.shapeHash,
            .bgraPixels = cursorBgra_,
        };
    }

    void setStaticDesktopMode(bool isStatic) noexcept {
        staticDesktop_.store(isStatic, std::memory_order_release);
    }

    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        {
            std::lock_guard<std::mutex> lock(mtx_);
            if (!pendingTransitions_.empty() && framesSinceTransition_ >= 1U) {
                activeTransition_ = pendingTransitions_.front();
                pendingTransitions_.pop_front();
                framesSinceTransition_ = 0U;
                return core::makeError(core::ErrorCode::CaptureAccessLost,
                                       "Simulated DXGI_ERROR_ACCESS_LOST");
            }
        }

        if (staticDesktop_.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(3ms);
            ++staticSkipped_;
            return std::optional<core::GpuVideoFrame>{std::nullopt};
        }

        std::this_thread::sleep_for(2ms);
        std::lock_guard<std::mutex> lock(mtx_);
        ++framesSinceTransition_;
        ++frameIdx_;

        core::GpuVideoFrame f{};
        f.surface.texture =
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(0x1000U + frameIdx_));
        f.surface.backend = core::GpuBackend::D3D11;
        f.surface.pixelFormat = curHdr_ ? core::PixelFormat::Rgb10A2 : core::PixelFormat::Bgra8;
        f.surface.width = curWidth_;
        f.surface.height = curHeight_;
        f.colorSpace = curHdr_ ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                               : core::ColorSpaceInfo::sdrBt709Full444();
        f.frameIndex = frameIdx_;
        f.captureTimestampUs = core::nowUs();
        f.dirtyRectCount = 1U;
        return std::optional<core::GpuVideoFrame>{f};
    }

    void releaseFrame() noexcept override {}

    core::Result<media::CaptureRecoveryResult> recover(std::uint32_t) override {
        const std::int64_t t0 = core::nowUs();
        std::this_thread::sleep_for(2ms); // Realistic fast DXGI re-duplication time
        std::lock_guard<std::mutex> lock(mtx_);
        const ScriptedTransition tr = activeTransition_;

        media::CaptureRecoveryResult res{};
        res.recoveryMs = static_cast<double>(core::nowUs() - t0) / 1000.0;
        res.deviceRemoved = tr.deviceRemoved;
        res.displayModeChanged = tr.displayModeChanged || tr.deviceRemoved;
        res.recovered = !tr.deviceRemoved;
        curWidth_ = tr.width;
        curHeight_ = tr.height;
        curHdr_ = tr.hdr;
        res.width = curWidth_;
        res.height = curHeight_;
        res.refreshRateNum = 240000U;
        res.refreshRateDen = 1000U;
        res.colorSpace = curHdr_ ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                                 : core::ColorSpaceInfo::sdrBt709Full444();

        if (gpuCtx_ != nullptr && tr.deviceRemoved) {
            media::DisplayOutputInfo nextDisp = gpuCtx_->activeDisplay();
            nextDisp.width = curWidth_;
            nextDisp.height = curHeight_;
            nextDisp.colorSpace = res.colorSpace;
            gpuCtx_->setNextDisplay(nextDisp);
        }

        ++recoveryCount_;
        maxRecoveryMs_ = std::max(maxRecoveryMs_, res.recoveryMs);
        lastRecoveryMs_ = res.recoveryMs;
        return res;
    }

    core::CursorMetadata latestCursor() const noexcept override {
        std::lock_guard<std::mutex> lock(mtx_);
        return cursor_;
    }

    std::optional<core::CursorShapeView> latestCursorShape() const noexcept override {
        std::lock_guard<std::mutex> lock(mtx_);
        return cursorView_;
    }

    media::CaptureRuntimeStats stats() const noexcept override {
        std::lock_guard<std::mutex> lock(mtx_);
        media::CaptureRuntimeStats s{};
        s.framesCaptured = frameIdx_;
        s.staticFramesSkipped = staticSkipped_.load(std::memory_order_relaxed);
        s.recoveryCount = recoveryCount_;
        s.lastRecoveryMs = lastRecoveryMs_;
        return s;
    }

    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        std::lock_guard<std::mutex> lock(mtx_);
        return curHdr_ ? core::ColorSpaceInfo::hdr10Bt2020Full444()
                       : core::ColorSpaceInfo::sdrBt709Full444();
    }

    void shutdown() noexcept override {
        initialized_ = false;
    }

    void attachGpuContext(ScriptedGpuContext* ctx) {
        gpuCtx_ = ctx;
    }

    std::uint64_t recoveryCount() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return recoveryCount_;
    }

    double maxRecoveryMs() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return maxRecoveryMs_;
    }

private:
    mutable std::mutex mtx_{};
    ScriptedGpuContext* gpuCtx_{nullptr};
    std::deque<ScriptedTransition> pendingTransitions_{};
    ScriptedTransition activeTransition_{};
    std::uint32_t curWidth_{1920U};
    std::uint32_t curHeight_{1080U};
    bool curHdr_{false};
    std::uint64_t frameIdx_{0U};
    std::uint64_t framesSinceTransition_{0U};
    std::uint64_t recoveryCount_{0U};
    double lastRecoveryMs_{0.0};
    double maxRecoveryMs_{0.0};
    std::atomic<bool> staticDesktop_{false};
    std::atomic<std::uint64_t> staticSkipped_{0U};
    core::CursorMetadata cursor_{};
    std::vector<std::byte> cursorBgra_{};
    std::optional<core::CursorShapeView> cursorView_{};
    bool initialized_{false};
};

class PassThroughMockColorProcessor final : public media::IGpuColorProcessor {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::ColorProcessConfig&) override {
        return {};
    }
    core::Result<media::ProcessedGpuFrame> process(const core::GpuVideoFrame& input) override {
        media::ProcessedGpuFrame out{};
        out.frame = input;
        out.bypassedShader = true;
        return out;
    }
    core::Status reconfigure(const media::ColorProcessConfig&) override {
        return {};
    }
    double lastGpuExecutionTimeUs() const noexcept override {
        return 0.0;
    }
    void shutdown() noexcept override {}
};

class FastMockEncoder final : public media::IVideoEncoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const core::VideoProfile& profile) override {
        profile_ = profile;
        return {};
    }

    media::EncoderCapabilities capabilities() const noexcept override {
        media::EncoderCapabilities caps{};
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        caps.maxWidth = 3840U;
        caps.maxHeight = 2160U;
        caps.maxFps = 240U;
        caps.hevc.supported = true;
        caps.hevc.supports444 = true;
        caps.hevc.supports10Bit = true;
        caps.hevc.supportsBitExactLossless = true;
        caps.hevc.maxWidth = 3840U;
        caps.hevc.maxHeight = 2160U;
        caps.hevc.maxFps = 240U;
        caps.syncAggregatesFromCodecs();
        return caps;
    }

    core::Status encode(const core::GpuVideoFrame& frame, const media::EncodeHints& hints,
                        media::EncodedPacketCallback onEncoded) override {
        // Minimal valid HEVC Annex-B IDR/trail payload so RTP packetizer & mock decoder pass
        static constexpr std::array<std::byte, 12> kIdr = {
            std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x01},
            std::byte{0x26}, std::byte{0x01}, std::byte{0xAA}, std::byte{0xBB},
            std::byte{0xCC}, std::byte{0xDD}, std::byte{0xEE}, std::byte{0xFF},
        };
        core::EncodedVideoPacket pkt{};
        pkt.payload = kIdr;
        pkt.codec = profile_.codec;
        pkt.colorSpace = frame.colorSpace;
        pkt.frameIndex = frame.frameIndex;
        pkt.captureTimestampUs = frame.captureTimestampUs;
        pkt.encodeCompleteTimestampUs = core::nowUs();
        pkt.isIdr = hints.forceIdr || (frame.frameIndex == 1U);
        if (onEncoded) {
            onEncoded(pkt);
        }
        return {};
    }

    core::Status reconfigure(const core::VideoProfile& newProfile) override {
        profile_ = newProfile;
        return {};
    }

    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}

private:
    core::VideoProfile profile_{};
};

class FastMockDecoder final : public media::IVideoDecoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo& cs) override {
        colorSpace_ = cs;
        return {};
    }

    media::DecoderCapabilities capabilities() const noexcept override {
        media::DecoderCapabilities caps{};
        caps.isHardwareAccelerated = true;
        caps.supportsH264 = true;
        caps.supportsHevc = true;
        caps.supports444 = true;
        caps.supportsH264_444 = true;
        caps.supportsHevc_444 = true;
        caps.supports10Bit = true;
        caps.supportsBitExactLossless = true;
        caps.maxWidth = 3840U;
        caps.maxHeight = 2160U;
        return caps;
    }

    core::Status decode(const core::EncodedVideoPacket& packet,
                        media::DecodedFrameCallback onDecoded) override {
        core::GpuVideoFrame f{};
        f.surface.texture = reinterpret_cast<void*>(static_cast<std::uintptr_t>(0xBEEF0000U));
        f.surface.backend = core::GpuBackend::D3D11;
        f.surface.pixelFormat = core::PixelFormat::Y410;
        f.surface.width = 1920U;
        f.surface.height = 1080U;
        f.colorSpace = packet.colorSpace;
        f.frameIndex = packet.frameIndex;
        f.captureTimestampUs = packet.captureTimestampUs;
        if (onDecoded) {
            onDecoded(f);
        }
        return {};
    }

    void reset() noexcept override {}
    void shutdown() noexcept override {}

private:
    core::ColorSpaceInfo colorSpace_{};
};

class FastMockRenderer final : public media::IVideoRenderer {
public:
    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }
    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        ++presentedFrames;
        return {};
    }
    core::Status presentBlank(const media::PresentHints&) override {
        return {};
    }
    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }
    core::Status setExclusiveFullscreen(bool) override {
        return {};
    }
    void setOverlayCallback(media::OverlayRenderCallback) override {}
    void updateCursor(const core::CursorMetadata&) noexcept override {}
    media::RendererStats stats() const noexcept override {
        media::RendererStats s{};
        s.presentedFrames = presentedFrames.load(std::memory_order_relaxed);
        return s;
    }
    void shutdown() noexcept override {}

    std::atomic<std::uint64_t> presentedFrames{0U};
};

// ---------------------------------------------------------------------------
// Test 4: 20 Consecutive Alt-Tab / Resolution / HDR / TDR Transitions (0 Drops)
// ---------------------------------------------------------------------------
TEST(Cap002CaptureRecoveryTest,
     HostSession_SeamlessRecoveryAcross20ConsecutiveAltTabResHdrAndTdrTransitions) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    media::DisplayOutputInfo initialDisp{};
    initialDisp.width = 1920U;
    initialDisp.height = 1080U;
    initialDisp.refreshRateNum = 240000U;
    initialDisp.refreshRateDen = 1000U;
    initialDisp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    auto gpuCtx = std::make_unique<ScriptedGpuContext>(initialDisp);
    ScriptedGpuContext* gpuCtxRaw = gpuCtx.get();
    ASSERT_TRUE(gpuCtx->initializeForMonitor(0U).has_value());

    auto cap = std::make_unique<ScriptedCapture>();
    ScriptedCapture* capRaw = cap.get();
    capRaw->attachGpuContext(gpuCtxRaw);

    host::HostSession hostSess;
    std::atomic<bool> hostDropped{false};
    hostSess.setStateChangedCallback(
        [&](protocol::SessionState, protocol::SessionState to, std::string_view) {
            if (to == protocol::SessionState::Reconnecting) {
                hostDropped.store(true, std::memory_order_release);
            }
        });

    host::HostSessionConfig hCfg{};
    hCfg.hostDeviceId = makeDeviceId(0xA0U);
    hCfg.hostDeviceName = "CAP002-Stress-Host";
    hCfg.enableLanDiscovery = false;
    hCfg.enableAudioCapture = false;
    hCfg.enableInputInjection = false;
    hCfg.allowLoopback = true;
    hCfg.allowUnattendedTrusted = true;
    hCfg.captureRecoveryTimeoutMs = 180U;

    host::HostSessionDependencies hDeps{};
    hDeps.gpuContext = std::move(gpuCtx);
    hDeps.videoCapture = std::move(cap);
    hDeps.colorProcessor = std::make_unique<PassThroughMockColorProcessor>();
    hDeps.videoEncoder = std::make_unique<FastMockEncoder>();
    hDeps.encoderCapabilitiesOverride = hDeps.videoEncoder->capabilities();
    hDeps.displayOverride = initialDisp;

    ASSERT_TRUE(hostSess.start(hCfg, std::move(hDeps)).has_value());

    guest::GuestSession guestSess;
    std::atomic<bool> guestDropped{false};
    guestSess.setStateChangedCallback(
        [&](protocol::SessionState, protocol::SessionState to, std::string_view) {
            if (to == protocol::SessionState::Reconnecting) {
                guestDropped.store(true, std::memory_order_release);
            }
        });

    guest::GuestSessionConfig gCfg{};
    gCfg.guestDeviceId = makeDeviceId(0xB0U);
    gCfg.guestDeviceName = "CAP002-Stress-Guest";
    gCfg.enableAudioPlayback = false;

    guest::GuestSessionDependencies gDeps{};
    gDeps.videoDecoder = std::make_unique<FastMockDecoder>();
    auto rend = std::make_unique<FastMockRenderer>();
    FastMockRenderer* rendRaw = rend.get();
    gDeps.videoRenderer = std::move(rend);
    gDeps.decoderCapabilitiesOverride = gDeps.videoDecoder->capabilities();
    media::DisplayOutputInfo guestDisp = initialDisp;
    guestDisp.width = 3840U;
    guestDisp.height = 2160U;
    guestDisp.colorSpace = core::ColorSpaceInfo::hdr10Bt2020Full444();
    gDeps.displayOverride = guestDisp;

    ASSERT_TRUE(guestSess
                    .connectDirect(gCfg, "127.0.0.1", hostSess.signalingPort(),
                                   hostSess.tlsFingerprintSha256(), std::move(gDeps))
                    .has_value());

    // Wait for initial Streaming state + first rendered frame
    const auto waitStreaming = [&]() {
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (hostSess.state() == protocol::SessionState::Streaming &&
                guestSess.state() == protocol::SessionState::Streaming) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    ASSERT_TRUE(waitStreaming());

    // Enqueue 20 consecutive mixed transitions:
    // - Alt-Tab / FSE (same mode, Tier-A in-place recovery)
    // - Resolution switch (1080p -> 1440p -> 4K -> 1080p, Tier-B reconfigure)
    // - HDR10 toggle (SDR <-> HDR10, Tier-B reconfigure)
    // - GPU TDR reset (deviceRemoved=true, Tier-B full GPU rebuild)
    constexpr int kTransitions = 20;
    std::uint32_t expectedTierBReconfigures = 0U;
    std::uint32_t curW = 1920U;
    std::uint32_t curH = 1080U;
    bool curHdr = false;

    for (int i = 0; i < kTransitions; ++i) {
        ScriptedTransition tr{};
        const int kind = i % 4;
        if (kind == 0) {
            // Alt-Tab / FSE switch (same mode, Tier-A)
            tr.displayModeChanged = false;
            tr.deviceRemoved = false;
            tr.width = curW;
            tr.height = curH;
            tr.hdr = curHdr;
        } else if (kind == 1) {
            // Resolution switch (Tier-B)
            curW = (curW == 1920U) ? 2560U : ((curW == 2560U) ? 3840U : 1920U);
            curH = (curW == 1920U) ? 1080U : ((curW == 2560U) ? 1440U : 2160U);
            tr.displayModeChanged = true;
            tr.width = curW;
            tr.height = curH;
            tr.hdr = curHdr;
            ++expectedTierBReconfigures;
        } else if (kind == 2) {
            // SDR <-> HDR10 toggle (Tier-B)
            curHdr = !curHdr;
            tr.displayModeChanged = true;
            tr.width = curW;
            tr.height = curH;
            tr.hdr = curHdr;
            ++expectedTierBReconfigures;
        } else {
            // GPU TDR reset (Tier-B GPU rebuild)
            tr.deviceRemoved = true;
            tr.displayModeChanged = true;
            tr.width = curW;
            tr.height = curH;
            tr.hdr = curHdr;
            ++expectedTierBReconfigures;
        }
        capRaw->enqueueTransition(tr);
    }

    const auto stressDeadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < stressDeadline) {
        if (capRaw->recoveryCount() >= static_cast<std::uint64_t>(kTransitions) &&
            hostSess.stats().reconfigureEpoch >= (1U + expectedTierBReconfigures) &&
            hostSess.state() == protocol::SessionState::Streaming &&
            guestSess.state() == protocol::SessionState::Streaming) {
            break;
        }
        std::this_thread::sleep_for(10ms);
    }

    EXPECT_FALSE(hostDropped.load(std::memory_order_acquire));
    EXPECT_FALSE(guestDropped.load(std::memory_order_acquire));
    EXPECT_EQ(capRaw->recoveryCount(), static_cast<std::uint64_t>(kTransitions));
    EXPECT_LT(capRaw->maxRecoveryMs(), 200.0);
    EXPECT_GE(hostSess.stats().reconfigureEpoch, 1U + expectedTierBReconfigures);
    EXPECT_EQ(hostSess.state(), protocol::SessionState::Streaming);
    EXPECT_EQ(guestSess.state(), protocol::SessionState::Streaming);
    EXPECT_GE(gpuCtxRaw->initCount.load(), 1U + 5U); // Initial + 5 TDR rebuilds

    // Confirm Guest continues presenting fresh frames after all 20 consecutive transitions
    const std::uint64_t beforeFrames = rendRaw->presentedFrames.load(std::memory_order_relaxed);
    const auto postDeadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < postDeadline &&
           rendRaw->presentedFrames.load(std::memory_order_relaxed) < beforeFrames + 3U) {
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_GE(rendRaw->presentedFrames.load(std::memory_order_relaxed), beforeFrames + 3U);

    std::cout << "[CAP-002 20-Transition Stress] recoveries=" << capRaw->recoveryCount()
              << ", max_recovery_ms=" << capRaw->maxRecoveryMs()
              << ", final_epoch=" << hostSess.stats().reconfigureEpoch
              << ", tdr_gpu_rebuilds=" << (gpuCtxRaw->initCount.load() - 1U)
              << ", session_drops=0\n";

    guestSess.stop();
    hostSess.stop();
}

// ---------------------------------------------------------------------------
// Test 5: Cursor Shape Delivery on Static Desktop (Zero Redundant Video Encode)
// ---------------------------------------------------------------------------
TEST(Cap002CaptureRecoveryTest, HostToGuest_CursorShapeDeliveredOnStaticDesktopWithZeroEncode) {
    ASSERT_TRUE(network::initializeNetworkRuntime().has_value());

    media::DisplayOutputInfo disp{};
    disp.width = 1920U;
    disp.height = 1080U;
    disp.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();

    auto cap = std::make_unique<ScriptedCapture>();
    ScriptedCapture* capRaw = cap.get();
    capRaw->setStaticDesktopMode(true);

    host::HostSession hostSess;
    host::HostSessionConfig hCfg{};
    hCfg.hostDeviceId = makeDeviceId(0xD1U);
    hCfg.hostDeviceName = "CAP002-Cursor-Host";
    hCfg.enableLanDiscovery = false;
    hCfg.enableAudioCapture = false;
    hCfg.enableInputInjection = false;
    hCfg.allowLoopback = true;
    hCfg.allowUnattendedTrusted = true;

    host::HostSessionDependencies hDeps{};
    hDeps.videoCapture = std::move(cap);
    hDeps.videoEncoder = std::make_unique<FastMockEncoder>();
    hDeps.encoderCapabilitiesOverride = hDeps.videoEncoder->capabilities();
    hDeps.displayOverride = disp;
    ASSERT_TRUE(hostSess.start(hCfg, std::move(hDeps)).has_value());

    std::mutex curMtx;
    std::optional<core::CursorShapeData> receivedShape;
    std::atomic<int> shapeUpdates{0};

    guest::GuestSession guestSess;
    guestSess.setCursorShapeCallback([&](const core::CursorShapeData& shape) {
        std::lock_guard<std::mutex> lock(curMtx);
        receivedShape = shape;
        shapeUpdates.fetch_add(1, std::memory_order_acq_rel);
    });

    guest::GuestSessionConfig gCfg{};
    gCfg.guestDeviceId = makeDeviceId(0xD2U);
    gCfg.guestDeviceName = "CAP002-Cursor-Guest";
    gCfg.enableAudioPlayback = false;

    guest::GuestSessionDependencies gDeps{};
    gDeps.videoDecoder = std::make_unique<FastMockDecoder>();
    gDeps.videoRenderer = std::make_unique<FastMockRenderer>();
    gDeps.decoderCapabilitiesOverride = gDeps.videoDecoder->capabilities();
    gDeps.displayOverride = disp;

    ASSERT_TRUE(guestSess
                    .connectDirect(gCfg, "127.0.0.1", hostSess.signalingPort(),
                                   hostSess.tlsFingerprintSha256(), std::move(gDeps))
                    .has_value());

    const auto expectedBgra = makeSyntheticCursorBgra(32U, 32U, 0U, 200U, 255U);
    capRaw->setCursorShape(expectedBgra, 32U, 32U, 3, 5, true);

    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline &&
           shapeUpdates.load(std::memory_order_acquire) == 0) {
        std::this_thread::sleep_for(5ms);
    }

    EXPECT_EQ(shapeUpdates.load(std::memory_order_acquire), 1);
    EXPECT_EQ(hostSess.stats().framesEncoded, 0U); // Static desktop: 0 redundant video encodes!
    EXPECT_GT(hostSess.stats().staticFramesSkipped, 0U);

    {
        std::lock_guard<std::mutex> lock(curMtx);
        ASSERT_TRUE(receivedShape.has_value());
        EXPECT_EQ(receivedShape->width, 32U);
        EXPECT_EQ(receivedShape->height, 32U);
        EXPECT_EQ(receivedShape->hotspotX, 3);
        EXPECT_EQ(receivedShape->hotspotY, 5);
        EXPECT_EQ(receivedShape->bgraPixels, expectedBgra);
    }

    guestSess.stop();
    hostSess.stop();
}

} // namespace
} // namespace remoteplay::tests
