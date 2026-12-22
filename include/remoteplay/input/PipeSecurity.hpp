#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace remoteplay::input {

/// Returns the per-session Windows Named Pipe path for RemotePlayService:
/// e.g. `\\.\pipe\RemotePlayInputService_v1_<sessionId>`.
[[nodiscard]] std::wstring defaultElevationPipeName(std::uint32_t sessionId = 0U);

struct PipeClientVerificationResult {
    bool verified{false};
    std::uint32_t clientPid{0U};
    std::uint32_t clientSessionId{0U};
    bool signatureTrusted{false};
    std::string imagePathUtf8{};
    std::string rejectReason{};
};

/// Server-side Named Pipe DACL owner holding explicit SYSTEM + interactive Host user SID ACL.
struct LockedPipeSecurityAttributes {
    void* nativeSecurityDescriptor{nullptr};
    void* nativeAcl{nullptr};
    void* activeUserSid{nullptr};
    void* systemSid{nullptr};
    std::uint32_t sessionId{0U};

    LockedPipeSecurityAttributes() = default;
    ~LockedPipeSecurityAttributes() noexcept;

    LockedPipeSecurityAttributes(const LockedPipeSecurityAttributes&) = delete;
    LockedPipeSecurityAttributes& operator=(const LockedPipeSecurityAttributes&) = delete;
};

[[nodiscard]] core::Status
createLockedPipeSecurityAttributes(LockedPipeSecurityAttributes& outAttrs,
                                   std::uint32_t targetSessionId = 0U);

/// Creates a DACL-locked server Named Pipe instance (PIPE_REJECT_REMOTE_CLIENTS, SYSTEM +
/// interactive Host user SID only). Returns opaque native HANDLE (INVALID_HANDLE_VALUE on error).
[[nodiscard]] core::Result<void*>
createDaclLockedServerPipe(const std::wstring& pipeName, const LockedPipeSecurityAttributes& attrs,
                           std::uint32_t bufferSizeBytes = 4096U);

/// Strictly validates a connected Named Pipe client: verifies client PID, impersonates to check
/// token user SID against `attrs` + session ID, resolves executable image path, and verifies
/// WinVerifyTrust Authenticode signature (unless `allowUnsignedDev == true`).
[[nodiscard]] PipeClientVerificationResult
verifyConnectedPipeClient(void* pipeHandle, const LockedPipeSecurityAttributes& attrs,
                          bool allowUnsignedDev = false);

} // namespace remoteplay::input
