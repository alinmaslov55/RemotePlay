#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace remoteplay::core {

/// Subsystem-partitioned error codes for Result<T> / Status error propagation.
enum class ErrorCode : std::uint32_t {
    Ok = 0,

    // General / Core (100-199)
    InvalidArgument = 100,
    NotInitialized = 101,
    AlreadyInitialized = 102,
    Unsupported = 103,
    Timeout = 104,
    OutOfMemory = 105,
    InternalError = 199,

    // I/O & Config (200-299)
    IoError = 200,
    FileNotFound = 201,
    ConfigParseError = 202,
    ConfigVersionUnsupported = 203,

    // Media / GPU (300-399)
    CaptureFailed = 300,
    CaptureAccessLost = 301,
    EncoderError = 302,
    DecoderError = 303,
    RendererError = 304,
    AudioError = 305,
    GpuDeviceLost = 306,

    // Network (400-499)
    NetworkError = 400,
    ConnectionRefused = 401,
    Disconnected = 402,

    // Input / Virtual Devices (500-599)
    InputError = 500,
    DeviceNotFound = 501,

    // Security & Session (600-699)
    PermissionDenied = 600,
    AuthFailed = 601,
    PairingExpired = 602,
    SessionExpired = 603,
    InvalidState = 604,
    SelfLoopBlocked = 605,
};

/// Returns a stable human-readable identifier for an ErrorCode.
[[nodiscard]] std::string_view errorCodeName(ErrorCode code) noexcept;

/// Structured error value returned inside std::expected.
struct Error {
    ErrorCode code{ErrorCode::InternalError};
    std::string message{};

    [[nodiscard]] bool operator==(const Error&) const = default;
};

/// Convenience helper to build an unexpected Error cleanly.
[[nodiscard]] inline std::unexpected<Error> makeError(ErrorCode code, std::string message = {}) {
    return std::unexpected<Error>(Error{code, std::move(message)});
}

template <typename T> using Result = std::expected<T, Error>;

using Status = std::expected<void, Error>;

} // namespace remoteplay::core
