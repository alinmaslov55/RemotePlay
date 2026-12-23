#pragma once

#include "remoteplay/core/Error.hpp"

#include <cstdint>
#include <string>
#include <string_view>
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
/// token user SID against `attrs` + session ID, resolves executable image path (pinning to the
/// service's own install directory in production mode), and verifies WinVerifyTrust Authenticode
/// signature (unless `allowUnsignedDev == true`).
[[nodiscard]] PipeClientVerificationResult
verifyConnectedPipeClient(void* pipeHandle, const LockedPipeSecurityAttributes& attrs,
                          bool allowUnsignedDev = false);

/// Pure path policy helper verifying that `clientPath` is an authorized RemotePlay executable.
/// In production (`allowUnsignedDev == false`), requires basename `remoteplay.exe` AND an exact
/// parent-directory match with `serverPath` so a user cannot copy a third-party signed binary to
/// `%TEMP%\remoteplay.exe` to bypass verification.
[[nodiscard]] bool isAuthorizedElevationClientPath(std::wstring_view clientPath,
                                                   std::wstring_view serverPath,
                                                   bool allowUnsignedDev) noexcept;

} // namespace remoteplay::input
