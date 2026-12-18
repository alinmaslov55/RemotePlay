#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"

// Confirm none of the 8 platform interfaces leak Windows / OS headers.
#if defined(_WINDOWS_) || defined(WINAPI) || defined(ID3D11Texture2D)
#error "OS-specific headers leaked into platform interface headers!"
#endif

#include <gtest/gtest.h>

namespace {

using namespace remoteplay;

class MockVideoCapture final : public media::IVideoCapture {
public:
    core::Status initialize(core::NativeGpuDeviceHandle,
                            const media::VideoCaptureConfig&) override {
        return {};
    }
    core::Result<std::optional<core::GpuVideoFrame>> acquireFrame(std::uint32_t) override {
        return std::optional<core::GpuVideoFrame>{std::nullopt};
    }
    void releaseFrame() noexcept override {}
    core::CursorMetadata latestCursor() const noexcept override {
        return {};
    }
    core::ColorSpaceInfo outputColorSpace() const noexcept override {
        return core::ColorSpaceInfo::sdrBt709Full444();
    }
    void shutdown() noexcept override {}
};

class MockVideoEncoder final : public media::IVideoEncoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, const core::VideoProfile&) override {
        return {};
    }
    media::EncoderCapabilities capabilities() const noexcept override {
        return {.supportsHevc = true, .supports444 = true, .supportsBitExactLossless = true};
    }
    core::Status encode(const core::GpuVideoFrame&, const media::EncodeHints&,
                        media::EncodedPacketCallback) override {
        return {};
    }
    core::Status reconfigure(const core::VideoProfile&) override {
        return {};
    }
    void requestIdr() noexcept override {}
    void invalidateReferenceFrame(std::uint64_t) noexcept override {}
    void shutdown() noexcept override {}
};

class MockVideoDecoder final : public media::IVideoDecoder {
public:
    core::Status initialize(core::NativeGpuDeviceHandle, core::VideoCodec,
                            const core::ColorSpaceInfo&) override {
        return {};
    }
    media::DecoderCapabilities capabilities() const noexcept override {
        return {.supportsHevc = true, .supports444 = true, .supportsBitExactLossless = true};
    }
    core::Status decode(const core::EncodedVideoPacket&, media::DecodedFrameCallback) override {
        return {};
    }
    void reset() noexcept override {}
    void shutdown() noexcept override {}
};

class MockVideoRenderer final : public media::IVideoRenderer {
public:
    core::Status initialize(core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                            const media::VideoRendererConfig&) override {
        return {};
    }
    core::Status resize(std::uint32_t, std::uint32_t) override {
        return {};
    }
    core::Status present(const core::GpuVideoFrame&, const media::PresentHints&) override {
        return {};
    }
    void updateCursor(const core::CursorMetadata&) noexcept override {}
    void shutdown() noexcept override {}
};

class MockAudioCapture final : public media::IAudioCapture {
public:
    core::Status initialize(const media::AudioCaptureConfig& cfg) override {
        profile_ = cfg.profile;
        return {};
    }
    core::Status start(media::AudioFrameCallback) override {
        return {};
    }
    void stop() noexcept override {}
    core::AudioProfile activeProfile() const noexcept override {
        return profile_;
    }

private:
    core::AudioProfile profile_{};
};

class MockAudioRenderer final : public media::IAudioRenderer {
public:
    core::Status initialize(const core::AudioProfile&, bool) override {
        return {};
    }
    core::Status submitFrame(const core::AudioFrameView&) override {
        return {};
    }
    std::uint32_t bufferedDurationUs() const noexcept override {
        return 2500;
    }
    void shutdown() noexcept override {}
};

class MockInputInjector final : public input::IInputInjector {
public:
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
    void releaseAllRemoteInputs() noexcept override {}
};

class MockVirtualGamepad final : public input::IVirtualGamepad {
public:
    core::Status connect(std::uint8_t) override {
        connected_ = true;
        return {};
    }
    void disconnect() noexcept override {
        connected_ = false;
    }
    bool isConnected() const noexcept override {
        return connected_;
    }
    core::Status updateState(const input::GamepadStateInput&) override {
        return {};
    }
    void setRumbleCallback(input::GamepadRumbleCallback) override {}

private:
    bool connected_{false};
};

TEST(InterfacesTest, AllEightPlatformInterfacesCompileAndInvokeCleanly) {
    MockVideoCapture cap;
    MockVideoEncoder enc;
    MockVideoDecoder dec;
    MockVideoRenderer ren;
    MockAudioCapture acap;
    MockAudioRenderer aren;
    MockInputInjector inj;
    MockVirtualGamepad pad;

    EXPECT_TRUE(cap.initialize({}, {}).has_value());
    EXPECT_TRUE(enc.capabilities().supportsBitExactLossless);
    EXPECT_TRUE(dec.capabilities().supports444);
    EXPECT_TRUE(ren.resize(1920, 1080).has_value());
    EXPECT_TRUE(acap.initialize({}).has_value());
    EXPECT_EQ(aren.bufferedDurationUs(), 2500U);
    EXPECT_TRUE(inj.mouseMoveRelative(5, -3).has_value());
    EXPECT_TRUE(pad.connect(1).has_value());
    EXPECT_TRUE(pad.isConnected());
    pad.disconnect();
    EXPECT_FALSE(pad.isConnected());
}

} // namespace
