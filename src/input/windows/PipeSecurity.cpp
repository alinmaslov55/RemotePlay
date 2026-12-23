#include "remoteplay/input/PipeSecurity.hpp"

#include <aclapi.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <memory>
#include <sddl.h>
#include <softpub.h>
#include <windows.h>
#include <wintrust.h>
#include <wtsapi32.h>

namespace remoteplay::input {

namespace {

[[nodiscard]] std::string wideToUtf8(const wchar_t* wstr) {
    if (wstr == nullptr || wstr[0] == L'\0') {
        return {};
    }
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed - 1), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, wstr, -1, out.data(), needed, nullptr, nullptr);
    return out;
}

[[nodiscard]] core::Status queryUserSidFromToken(HANDLE token, PSID& outSidCopy) {
    DWORD len = 0;
    (void)::GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    if (len == 0) {
        return core::makeError(core::ErrorCode::PermissionDenied,
                               "GetTokenInformation(TokenUser) size query failed");
    }
    auto buf = std::make_unique<std::uint8_t[]>(len);
    if (::GetTokenInformation(token, TokenUser, buf.get(), len, &len) == FALSE) {
        return core::makeError(core::ErrorCode::PermissionDenied,
                               "GetTokenInformation(TokenUser) failed");
    }
    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf.get());
    const DWORD sidLen = ::GetLengthSid(tu->User.Sid);
    PSID sidCopy = ::LocalAlloc(LPTR, sidLen);
    if (sidCopy == nullptr || ::CopySid(sidLen, sidCopy, tu->User.Sid) == FALSE) {
        if (sidCopy != nullptr) {
            ::LocalFree(sidCopy);
        }
        return core::makeError(core::ErrorCode::InternalError, "CopySid failed for user SID");
    }
    outSidCopy = sidCopy;
    return {};
}

[[nodiscard]] bool equalsIcase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < a.size(); ++i) {
        const wchar_t ca = (a[i] == L'/') ? L'\\' : static_cast<wchar_t>(std::towlower(a[i]));
        const wchar_t cb = (b[i] == L'/') ? L'\\' : static_cast<wchar_t>(std::towlower(b[i]));
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::pair<std::wstring_view, std::wstring_view>
splitDirAndFile(std::wstring_view fullPath) noexcept {
    const std::size_t slashPos = fullPath.find_last_of(L"\\/");
    if (slashPos == std::wstring_view::npos) {
        return {std::wstring_view{}, fullPath};
    }
    return {fullPath.substr(0U, slashPos), fullPath.substr(slashPos + 1U)};
}

[[nodiscard]] bool verifyAuthenticodeFile(const wchar_t* imagePath) noexcept {
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = imagePath;

    GUID policyGuid = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA trustData{};
    trustData.cbStruct = sizeof(trustData);
    trustData.dwUIChoice = WTD_UI_NONE;
    trustData.fdwRevocationChecks = WTD_REVOKE_NONE;
    trustData.dwUnionChoice = WTD_CHOICE_FILE;
    trustData.pFile = &fileInfo;
    trustData.dwStateAction = WTD_STATEACTION_VERIFY;
    trustData.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;

    const LONG status =
        ::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policyGuid, &trustData);

    trustData.dwStateAction = WTD_STATEACTION_CLOSE;
    (void)::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policyGuid, &trustData);

    return status == ERROR_SUCCESS;
}

} // namespace

std::wstring defaultElevationPipeName(std::uint32_t sessionId) {
    DWORD resolvedSession = sessionId;
    if (resolvedSession == 0U) {
        (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &resolvedSession);
        if (resolvedSession == 0U) {
            const DWORD activeConsole = ::WTSGetActiveConsoleSessionId();
            if (activeConsole != 0xFFFFFFFFUL) {
                resolvedSession = activeConsole;
            }
        }
    }
    return L"\\\\.\\pipe\\RemotePlayInputService_v1_" + std::to_wstring(resolvedSession);
}

LockedPipeSecurityAttributes::~LockedPipeSecurityAttributes() noexcept {
    if (nativeAcl != nullptr) {
        ::LocalFree(nativeAcl);
        nativeAcl = nullptr;
    }
    if (nativeSecurityDescriptor != nullptr) {
        ::LocalFree(nativeSecurityDescriptor);
        nativeSecurityDescriptor = nullptr;
    }
    if (activeUserSid != nullptr) {
        ::LocalFree(activeUserSid);
        activeUserSid = nullptr;
    }
    if (systemSid != nullptr) {
        ::FreeSid(systemSid);
        systemSid = nullptr;
    }
}

core::Status createLockedPipeSecurityAttributes(LockedPipeSecurityAttributes& outAttrs,
                                                std::uint32_t targetSessionId) {
    outAttrs.~LockedPipeSecurityAttributes();
    new (&outAttrs) LockedPipeSecurityAttributes();

    DWORD session = targetSessionId;
    if (session == 0U) {
        (void)::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
        if (session == 0U) {
            const DWORD consoleSid = ::WTSGetActiveConsoleSessionId();
            if (consoleSid != 0xFFFFFFFFUL) {
                session = consoleSid;
            }
        }
    }
    outAttrs.sessionId = session;

    HANDLE userToken = nullptr;
    if (::WTSQueryUserToken(session, &userToken) == FALSE) {
        // Fallback when not running as LocalSystem (interactive --console / unit test):
        // bind the pipe exclusively to the current interactive process user SID.
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &userToken) == FALSE) {
            return core::makeError(core::ErrorCode::PermissionDenied,
                                   "Failed to resolve Host user token for Named Pipe DACL");
        }
    }

    PSID userSidCopy = nullptr;
    auto sidSt = queryUserSidFromToken(userToken, userSidCopy);
    ::CloseHandle(userToken);
    if (!sidSt.has_value()) {
        return sidSt;
    }
    outAttrs.activeUserSid = userSidCopy;

    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID sysSid = nullptr;
    if (::AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SYSTEM_RID, 0, 0, 0, 0, 0, 0, 0,
                                   &sysSid) == FALSE) {
        return core::makeError(core::ErrorCode::InternalError,
                               "AllocateAndInitializeSid(SYSTEM) failed");
    }
    outAttrs.systemSid = sysSid;

    EXPLICIT_ACCESSW ea[2]{};
    // 1. NT AUTHORITY\SYSTEM -> Full control
    ea[0].grfAccessPermissions = GENERIC_ALL;
    ea[0].grfAccessMode = SET_ACCESS;
    ea[0].grfInheritance = NO_INHERITANCE;
    ea[0].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[0].Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea[0].Trustee.ptstrName = static_cast<LPWSTR>(sysSid);

    // 2. Authenticated interactive Host user SID -> Read/Write pipe client access
    ea[1].grfAccessPermissions = GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE;
    ea[1].grfAccessMode = SET_ACCESS;
    ea[1].grfInheritance = NO_INHERITANCE;
    ea[1].Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea[1].Trustee.TrusteeType = TRUSTEE_IS_USER;
    ea[1].Trustee.ptstrName = static_cast<LPWSTR>(userSidCopy);

    PACL acl = nullptr;
    const DWORD aclRes = ::SetEntriesInAclW(2, ea, nullptr, &acl);
    if (aclRes != ERROR_SUCCESS || acl == nullptr) {
        return core::makeError(core::ErrorCode::InternalError,
                               "SetEntriesInAclW failed for RemotePlay pipe");
    }
    outAttrs.nativeAcl = acl;

    auto* sd =
        static_cast<PSECURITY_DESCRIPTOR>(::LocalAlloc(LPTR, SECURITY_DESCRIPTOR_MIN_LENGTH));
    if (sd == nullptr ||
        ::InitializeSecurityDescriptor(sd, SECURITY_DESCRIPTOR_REVISION) == FALSE ||
        ::SetSecurityDescriptorDacl(sd, TRUE, acl, FALSE) == FALSE) {
        if (sd != nullptr) {
            ::LocalFree(sd);
        }
        return core::makeError(core::ErrorCode::InternalError,
                               "InitializeSecurityDescriptor/SetSecurityDescriptorDacl failed");
    }
    outAttrs.nativeSecurityDescriptor = sd;
    return {};
}

core::Result<void*> createDaclLockedServerPipe(const std::wstring& pipeName,
                                               const LockedPipeSecurityAttributes& attrs,
                                               std::uint32_t bufferSizeBytes) {
    if (attrs.nativeSecurityDescriptor == nullptr) {
        return std::unexpected(core::makeError(core::ErrorCode::InvalidArgument,
                                               "LockedPipeSecurityAttributes not initialized"));
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = attrs.nativeSecurityDescriptor;
    sa.bInheritHandle = FALSE;

    const DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | WRITE_DAC;
    const DWORD pipeMode =
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;

    HANDLE pipe = ::CreateNamedPipeW(pipeName.c_str(), openMode, pipeMode, 4, bufferSizeBytes,
                                     bufferSizeBytes, 50, &sa);
    if (pipe == INVALID_HANDLE_VALUE) {
        return std::unexpected(core::makeError(core::ErrorCode::PermissionDenied,
                                               "CreateNamedPipeW failed with Win32 error " +
                                                   std::to_string(::GetLastError())));
    }
    return static_cast<void*>(pipe);
}

PipeClientVerificationResult verifyConnectedPipeClient(void* pipeHandle,
                                                       const LockedPipeSecurityAttributes& attrs,
                                                       bool allowUnsignedDev) {
    PipeClientVerificationResult result{};
    if (pipeHandle == nullptr || pipeHandle == INVALID_HANDLE_VALUE) {
        result.rejectReason = "Invalid pipe handle";
        return result;
    }

    ULONG clientPid = 0;
    if (::GetNamedPipeClientProcessId(pipeHandle, &clientPid) == FALSE || clientPid == 0) {
        result.rejectReason = "GetNamedPipeClientProcessId failed";
        return result;
    }
    result.clientPid = static_cast<std::uint32_t>(clientPid);

    DWORD clientSession = 0;
    if (::ProcessIdToSessionId(clientPid, &clientSession) == FALSE) {
        result.rejectReason = "ProcessIdToSessionId failed";
        return result;
    }
    result.clientSessionId = static_cast<std::uint32_t>(clientSession);
    if (attrs.sessionId != 0U && result.clientSessionId != attrs.sessionId) {
        result.rejectReason = "Client session ID mismatch";
        return result;
    }

    HANDLE proc = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
    if (proc == nullptr) {
        result.rejectReason = "OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION) failed";
        return result;
    }

    HANDLE clientToken = nullptr;
    if (::OpenProcessToken(proc, TOKEN_QUERY, &clientToken) == FALSE || clientToken == nullptr) {
        // Fallback to pipe impersonation if process token is restricted and a frame was already
        // read
        if (::ImpersonateNamedPipeClient(pipeHandle) == FALSE) {
            ::CloseHandle(proc);
            result.rejectReason = "OpenProcessToken and ImpersonateNamedPipeClient failed";
            return result;
        }
        const BOOL gotTok =
            ::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY, TRUE, &clientToken);
        ::RevertToSelf();
        if (gotTok == FALSE || clientToken == nullptr) {
            ::CloseHandle(proc);
            result.rejectReason = "OpenThreadToken failed during client impersonation";
            return result;
        }
    }

    PSID clientSid = nullptr;
    auto sidSt = queryUserSidFromToken(clientToken, clientSid);
    ::CloseHandle(clientToken);
    if (!sidSt.has_value()) {
        ::CloseHandle(proc);
        result.rejectReason = sidSt.error().message;
        return result;
    }

    const bool matchesUser =
        (attrs.activeUserSid != nullptr && ::EqualSid(clientSid, attrs.activeUserSid) != FALSE);
    const bool matchesSystem =
        (attrs.systemSid != nullptr && ::EqualSid(clientSid, attrs.systemSid) != FALSE);
    ::LocalFree(clientSid);

    if (!matchesUser && !matchesSystem) {
        ::CloseHandle(proc);
        result.rejectReason = "Client SID does not match Host user or SYSTEM";
        return result;
    }

    wchar_t imagePath[MAX_PATH * 2]{};
    DWORD pathLen = static_cast<DWORD>(std::size(imagePath));
    const BOOL gotPath = ::QueryFullProcessImageNameW(proc, 0, imagePath, &pathLen);
    ::CloseHandle(proc);
    if (gotPath == FALSE || pathLen == 0) {
        result.rejectReason = "QueryFullProcessImageNameW failed for pipe client PID";
        return result;
    }
    result.imagePathUtf8 = wideToUtf8(imagePath);

    wchar_t serverPath[MAX_PATH * 2]{};
    const DWORD serverLen =
        ::GetModuleFileNameW(nullptr, serverPath, static_cast<DWORD>(std::size(serverPath)));
    const std::wstring_view serverView(serverPath, serverLen);

    if (!isAuthorizedElevationClientPath(std::wstring_view(imagePath, pathLen), serverView,
                                         allowUnsignedDev)) {
        result.rejectReason =
            "Client executable image is not an authorized RemotePlay binary in the install "
            "directory";
        return result;
    }

    result.signatureTrusted = verifyAuthenticodeFile(imagePath);
    if (!result.signatureTrusted && !allowUnsignedDev) {
        result.rejectReason = "Client binary signature failed WinVerifyTrust policy";
        return result;
    }

    result.verified = true;
    return result;
}

bool isAuthorizedElevationClientPath(std::wstring_view clientPath, std::wstring_view serverPath,
                                     bool allowUnsignedDev) noexcept {
    const auto [clientDir, clientFile] = splitDirAndFile(clientPath);
    const auto [serverDir, serverFile] = splitDirAndFile(serverPath);
    (void)serverFile;

    if (allowUnsignedDev) {
        return equalsIcase(clientFile, L"remoteplay.exe") ||
               equalsIcase(clientFile, L"rp_tests.exe");
    }

    if (!equalsIcase(clientFile, L"remoteplay.exe")) {
        return false;
    }
    if (clientDir.empty() || serverDir.empty()) {
        return false;
    }
    return equalsIcase(clientDir, serverDir);
}

} // namespace remoteplay::input
