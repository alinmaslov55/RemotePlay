#pragma once

#include "remoteplay/input/IInputInjector.hpp"
#include "remoteplay/input/IVirtualGamepad.hpp"
#include "remoteplay/media/IAudioCapture.hpp"
#include "remoteplay/media/IAudioRenderer.hpp"
#include "remoteplay/media/IVideoCapture.hpp"
#include "remoteplay/media/IVideoDecoder.hpp"
#include "remoteplay/media/IVideoEncoder.hpp"
#include "remoteplay/media/IVideoRenderer.hpp"

#include <gmock/gmock.h>

namespace remoteplay::test {

class MockVideoCapture : public media::IVideoCapture {
public:
    MOCK_METHOD(core::Status, initialize,
                (core::NativeGpuDeviceHandle, const media::VideoCaptureConfig&), (override));
    MOCK_METHOD(core::Result<std::optional<core::GpuVideoFrame>>, acquireFrame, (std::uint32_t),
                (override));
    MOCK_METHOD(void, releaseFrame, (), (noexcept, override));
    MOCK_METHOD(core::CursorMetadata, latestCursor, (), (const, noexcept, override));
    MOCK_METHOD(core::ColorSpaceInfo, outputColorSpace, (), (const, noexcept, override));
    MOCK_METHOD(void, shutdown, (), (noexcept, override));
};

class MockVideoEncoder : public media::IVideoEncoder {
public:
    MOCK_METHOD(core::Status, initialize, (core::NativeGpuDeviceHandle, const core::VideoProfile&),
                (override));
    MOCK_METHOD(media::EncoderCapabilities, capabilities, (), (const, noexcept, override));
    MOCK_METHOD(core::Status, encode,
                (const core::GpuVideoFrame&, const media::EncodeHints&,
                 media::EncodedPacketCallback),
                (override));
    MOCK_METHOD(core::Status, reconfigure, (const core::VideoProfile&), (override));
    MOCK_METHOD(void, requestIdr, (), (noexcept, override));
    MOCK_METHOD(void, invalidateReferenceFrame, (std::uint64_t), (noexcept, override));
    MOCK_METHOD(void, shutdown, (), (noexcept, override));
};

class MockVideoDecoder : public media::IVideoDecoder {
public:
    MOCK_METHOD(core::Status, initialize,
                (core::NativeGpuDeviceHandle, core::VideoCodec, const core::ColorSpaceInfo&),
                (override));
    MOCK_METHOD(media::DecoderCapabilities, capabilities, (), (const, noexcept, override));
    MOCK_METHOD(core::Status, decode,
                (const core::EncodedVideoPacket&, media::DecodedFrameCallback), (override));
    MOCK_METHOD(void, reset, (), (noexcept, override));
    MOCK_METHOD(void, shutdown, (), (noexcept, override));
};

class MockVideoRenderer : public media::IVideoRenderer {
public:
    MOCK_METHOD(core::Status, initialize,
                (core::NativeWindowHandle, core::NativeGpuDeviceHandle,
                 const media::VideoRendererConfig&),
                (override));
    MOCK_METHOD(core::Status, resize, (std::uint32_t, std::uint32_t), (override));
    MOCK_METHOD(core::Status, present, (const core::GpuVideoFrame&, const media::PresentHints&),
                (override));
    MOCK_METHOD(void, updateCursor, (const core::CursorMetadata&), (noexcept, override));
    MOCK_METHOD(void, shutdown, (), (noexcept, override));
};

class MockAudioCapture : public media::IAudioCapture {
public:
    MOCK_METHOD(core::Status, initialize, (const media::AudioCaptureConfig&), (override));
    MOCK_METHOD(core::Status, start, (media::AudioFrameCallback), (override));
    MOCK_METHOD(void, stop, (), (noexcept, override));
    MOCK_METHOD(core::AudioProfile, activeProfile, (), (const, noexcept, override));
};

class MockAudioRenderer : public media::IAudioRenderer {
public:
    MOCK_METHOD(core::Status, initialize, (const core::AudioProfile&, bool), (override));
    MOCK_METHOD(core::Status, submitFrame, (const core::AudioFrameView&), (override));
    MOCK_METHOD(std::uint32_t, bufferedDurationUs, (), (const, noexcept, override));
    MOCK_METHOD(void, shutdown, (), (noexcept, override));
};

class MockInputInjector : public input::IInputInjector {
public:
    MOCK_METHOD(core::Status, keyDown, (std::uint16_t, bool), (override));
    MOCK_METHOD(core::Status, keyUp, (std::uint16_t, bool), (override));
    MOCK_METHOD(core::Status, mouseMoveRelative, (std::int32_t, std::int32_t), (override));
    MOCK_METHOD(core::Status, mouseMoveAbsolute, (std::uint16_t, std::uint16_t, std::uint32_t),
                (override));
    MOCK_METHOD(core::Status, mouseButton, (input::MouseButton, bool), (override));
    MOCK_METHOD(core::Status, mouseWheel, (std::int16_t, std::int16_t), (override));
    MOCK_METHOD(void, releaseAllRemoteInputs, (), (noexcept, override));
};

class MockVirtualGamepad : public input::IVirtualGamepad {
public:
    MOCK_METHOD(core::Status, connect, (std::uint8_t), (override));
    MOCK_METHOD(void, disconnect, (), (noexcept, override));
    MOCK_METHOD(bool, isConnected, (), (const, noexcept, override));
    MOCK_METHOD(core::Status, updateState, (const input::GamepadStateInput&), (override));
    MOCK_METHOD(void, setRumbleCallback, (input::GamepadRumbleCallback), (override));
};

} // namespace remoteplay::test
