#include "remoteplay/core/Error.hpp"

namespace remoteplay::core {

std::string_view errorCodeName(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::Ok:
        return "Ok";
    case ErrorCode::InvalidArgument:
        return "InvalidArgument";
    case ErrorCode::NotInitialized:
        return "NotInitialized";
    case ErrorCode::AlreadyInitialized:
        return "AlreadyInitialized";
    case ErrorCode::Unsupported:
        return "Unsupported";
    case ErrorCode::Timeout:
        return "Timeout";
    case ErrorCode::OutOfMemory:
        return "OutOfMemory";
    case ErrorCode::InternalError:
        return "InternalError";
    case ErrorCode::IoError:
        return "IoError";
    case ErrorCode::FileNotFound:
        return "FileNotFound";
    case ErrorCode::ConfigParseError:
        return "ConfigParseError";
    case ErrorCode::ConfigVersionUnsupported:
        return "ConfigVersionUnsupported";
    case ErrorCode::CaptureFailed:
        return "CaptureFailed";
    case ErrorCode::CaptureAccessLost:
        return "CaptureAccessLost";
    case ErrorCode::EncoderError:
        return "EncoderError";
    case ErrorCode::DecoderError:
        return "DecoderError";
    case ErrorCode::RendererError:
        return "RendererError";
    case ErrorCode::AudioError:
        return "AudioError";
    case ErrorCode::GpuDeviceLost:
        return "GpuDeviceLost";
    case ErrorCode::NetworkError:
        return "NetworkError";
    case ErrorCode::ConnectionRefused:
        return "ConnectionRefused";
    case ErrorCode::Disconnected:
        return "Disconnected";
    case ErrorCode::InputError:
        return "InputError";
    case ErrorCode::DeviceNotFound:
        return "DeviceNotFound";
    case ErrorCode::PermissionDenied:
        return "PermissionDenied";
    case ErrorCode::AuthFailed:
        return "AuthFailed";
    case ErrorCode::PairingExpired:
        return "PairingExpired";
    case ErrorCode::SessionExpired:
        return "SessionExpired";
    case ErrorCode::InvalidState:
        return "InvalidState";
    case ErrorCode::SelfLoopBlocked:
        return "SelfLoopBlocked";
    }
    return "Unknown";
}

} // namespace remoteplay::core
