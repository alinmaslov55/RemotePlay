#include "remoteplay/core/Logging.hpp"
#include "remoteplay/input/PipeSecurity.hpp"
#include "remoteplay/input/WindowsInputInjector.hpp"
#include "remoteplay/protocol/ElevationPipeProtocol.hpp"
#include "remoteplay/protocol/InputProtocol.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <span>
#include <string>
#include <vector>
#include <windows.h>
#include <wtsapi32.h>

namespace {

constexpr wchar_t kServiceName[] = L"RemotePlayService";
constexpr wchar_t kServiceDisplayName[] = L"RemotePlay Elevation Input Helper";

std::atomic<bool> g_stopRequested{false};
SERVICE_STATUS_HANDLE g_statusHandle{nullptr};
SERVICE_STATUS g_serviceStatus{};
HANDLE g_stopEvent{nullptr};

void reportServiceStatus(DWORD currentState, DWORD win32ExitCode, DWORD waitHint) noexcept {
    if (g_statusHandle == nullptr) {
        return;
    }
    static DWORD checkPoint = 1;
    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = currentState;
    g_serviceStatus.dwWin32ExitCode = win32ExitCode;
    g_serviceStatus.dwWaitHint = waitHint;
    g_serviceStatus.dwControlsAccepted =
        (currentState == SERVICE_START_PENDING) ? 0 : SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_serviceStatus.dwCheckPoint =
        (currentState == SERVICE_RUNNING || currentState == SERVICE_STOPPED) ? 0 : checkPoint++;
    (void)::SetServiceStatus(g_statusHandle, &g_serviceStatus);
}

void WINAPI serviceCtrlHandler(DWORD ctrlCode) noexcept {
    if (ctrlCode == SERVICE_CONTROL_STOP || ctrlCode == SERVICE_CONTROL_SHUTDOWN) {
        g_stopRequested.store(true, std::memory_order_release);
        if (g_stopEvent != nullptr) {
            (void)::SetEvent(g_stopEvent);
        }
        reportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 1000);
    }
}

BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) noexcept {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true, std::memory_order_release);
        if (g_stopEvent != nullptr) {
            (void)::SetEvent(g_stopEvent);
        }
        return TRUE;
    }
    return FALSE;
}

void runPipeServerLoop(const std::wstring& pipeName, bool allowUnsignedDev, bool switchDesktops) {
    remoteplay::input::LockedPipeSecurityAttributes pipeAttrs{};
    if (auto st = remoteplay::input::createLockedPipeSecurityAttributes(pipeAttrs);
        !st.has_value()) {
        RP_LOG_ERROR(remoteplay::core::LogCategory::Security,
                     "RemotePlayService failed to build Named Pipe DACL: {}", st.error().message);
        return;
    }

    remoteplay::input::InputInjectorConfig injCfg{};
    injCfg.forceDirectSendInputOnly = true;
    injCfg.tryElevationServicePipe = false;
    remoteplay::input::WindowsInputInjector injector(injCfg);
    injector.setSwitchToInputDesktop(switchDesktops);

    RP_LOG_INFO(remoteplay::core::LogCategory::Input,
                "RemotePlayService listening on DACL-locked pipe (allow_unsigned_dev={})",
                allowUnsignedDev);

    std::array<std::byte, remoteplay::protocol::kMaxElevationPipeFrameBytes> rxBuf{};

    while (!g_stopRequested.load(std::memory_order_acquire)) {
        auto pipeRes = remoteplay::input::createDaclLockedServerPipe(pipeName, pipeAttrs);
        if (!pipeRes.has_value()) {
            RP_LOG_ERROR(remoteplay::core::LogCategory::Security, "CreateNamedPipe failed: {}",
                         pipeRes.error().message);
            ::Sleep(250);
            continue;
        }

        HANDLE pipe = static_cast<HANDLE>(*pipeRes);
        OVERLAPPED ov{};
        ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);

        bool connected = (::ConnectNamedPipe(pipe, &ov) != FALSE);
        if (!connected) {
            const DWORD err = ::GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = true;
            } else if (err == ERROR_IO_PENDING && ov.hEvent != nullptr) {
                const HANDLE waits[2] = {ov.hEvent,
                                         g_stopEvent != nullptr ? g_stopEvent : ov.hEvent};
                const DWORD waitCount = (g_stopEvent != nullptr) ? 2U : 1U;
                const DWORD waitRes = ::WaitForMultipleObjects(waitCount, waits, FALSE, 250);
                if (waitRes == WAIT_OBJECT_0) {
                    DWORD dummy = 0;
                    connected = (::GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE);
                } else {
                    (void)::CancelIo(pipe);
                }
            }
        }
        if (ov.hEvent != nullptr) {
            ::CloseHandle(ov.hEvent);
        }

        if (!connected) {
            ::CloseHandle(pipe);
            continue;
        }

        const auto verification =
            remoteplay::input::verifyConnectedPipeClient(pipe, pipeAttrs, allowUnsignedDev);
        if (!verification.verified) {
            RP_LOG_WARN(remoteplay::core::LogCategory::Security,
                        "Rejected unauthorized pipe client PID={}: {}", verification.clientPid,
                        verification.rejectReason);
            (void)::DisconnectNamedPipe(pipe);
            ::CloseHandle(pipe);
            continue;
        }

        RP_LOG_INFO(remoteplay::core::LogCategory::Security,
                    "Verified pipe client PID={} (signed={}, path='{}')", verification.clientPid,
                    verification.signatureTrusted, verification.imagePathUtf8);

        HANDLE readEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        while (!g_stopRequested.load(std::memory_order_acquire) && readEvent != nullptr) {
            (void)::ResetEvent(readEvent);
            OVERLAPPED readOv{};
            readOv.hEvent = readEvent;
            DWORD bytesRead = 0;
            BOOL ok = ::ReadFile(pipe, rxBuf.data(), static_cast<DWORD>(rxBuf.size()), &bytesRead,
                                 &readOv);
            if (ok == FALSE) {
                const DWORD err = ::GetLastError();
                if (err != ERROR_IO_PENDING) {
                    break;
                }
                const HANDLE waits[2] = {readEvent,
                                         g_stopEvent != nullptr ? g_stopEvent : readEvent};
                const DWORD waitCount = (g_stopEvent != nullptr) ? 2U : 1U;
                bool readDone = false;
                while (!g_stopRequested.load(std::memory_order_acquire)) {
                    const DWORD waitRes = ::WaitForMultipleObjects(waitCount, waits, FALSE, 250);
                    if (waitRes == WAIT_OBJECT_0) {
                        ok = ::GetOverlappedResult(pipe, &readOv, &bytesRead, FALSE);
                        readDone = true;
                        break;
                    }
                    if (waitRes == WAIT_OBJECT_0 + 1U) {
                        (void)::CancelIo(pipe);
                        ok = FALSE;
                        readDone = true;
                        break;
                    }
                    if (waitRes != WAIT_TIMEOUT) {
                        (void)::CancelIo(pipe);
                        ok = FALSE;
                        readDone = true;
                        break;
                    }
                }
                if (!readDone) {
                    (void)::CancelIo(pipe);
                    break;
                }
            }
            if (ok == FALSE || bytesRead == 0) {
                break;
            }

            remoteplay::protocol::ElevationPipeFrameHeader hdr{};
            std::span<const std::byte> payload{};
            if (!remoteplay::protocol::parseElevationPipeFrame(
                    std::span<const std::byte>(rxBuf.data(), bytesRead), hdr, payload)) {
                continue;
            }

            if (hdr.op == remoteplay::protocol::ElevatedPipeOp::ReleaseAll) {
                injector.releaseAllRemoteInputs();
            } else if (hdr.op == remoteplay::protocol::ElevatedPipeOp::InjectInput) {
                remoteplay::protocol::InputWirePacket pkt{};
                if (remoteplay::protocol::parseInputPacket(payload, pkt)) {
                    (void)injector.injectWirePacketDirect(pkt);
                }
            }
        }
        if (readEvent != nullptr) {
            ::CloseHandle(readEvent);
        }

        injector.releaseAllRemoteInputs();
        (void)::DisconnectNamedPipe(pipe);
        ::CloseHandle(pipe);
    }
}

[[nodiscard]] bool launchInputAgentInConsoleSession(bool allowUnsignedDev,
                                                    PROCESS_INFORMATION& outPi) {
    const DWORD activeSession = ::WTSGetActiveConsoleSessionId();
    if (activeSession == 0xFFFFFFFFUL) {
        return false;
    }

    HANDLE currentToken = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_ALL_ACCESS, &currentToken) == FALSE) {
        return false;
    }

    HANDLE dupToken = nullptr;
    const BOOL dupOk = ::DuplicateTokenEx(currentToken, MAXIMUM_ALLOWED, nullptr,
                                          SecurityIdentification, TokenPrimary, &dupToken);
    ::CloseHandle(currentToken);
    if (dupOk == FALSE || dupToken == nullptr) {
        return false;
    }

    if (::SetTokenInformation(dupToken, TokenSessionId, const_cast<DWORD*>(&activeSession),
                              sizeof(activeSession)) == FALSE) {
        ::CloseHandle(dupToken);
        return false;
    }

    wchar_t exePath[MAX_PATH * 2]{};
    (void)::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));

    std::wstring cmdLine = L"\"" + std::wstring(exePath) + L"\" --input-agent";
    if (allowUnsignedDev) {
        cmdLine += L" --allow-unsigned-dev";
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t desktopName[] = L"winsta0\\default";
    si.lpDesktop = desktopName;

    const BOOL created = ::CreateProcessAsUserW(
        dupToken, exePath, cmdLine.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &outPi);
    ::CloseHandle(dupToken);
    return created != FALSE;
}

void WINAPI serviceMain(DWORD, LPWSTR*) {
    g_statusHandle = ::RegisterServiceCtrlHandlerW(kServiceName, serviceCtrlHandler);
    if (g_statusHandle == nullptr) {
        return;
    }

    g_stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    reportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);

    // Spawn SYSTEM input agent inside active console WinSta0 so SendInput reaches Admin & UAC UIs.
    while (!g_stopRequested.load(std::memory_order_acquire)) {
        PROCESS_INFORMATION pi{};
        if (launchInputAgentInConsoleSession(false, pi)) {
            const HANDLE waits[2] = {pi.hProcess, g_stopEvent};
            const DWORD waitRes = ::WaitForMultipleObjects(2, waits, FALSE, INFINITE);
            if (waitRes != WAIT_OBJECT_0 && g_stopRequested.load(std::memory_order_acquire)) {
                (void)::TerminateProcess(pi.hProcess, 0);
            }
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        } else {
            (void)::WaitForSingleObject(g_stopEvent, 1000);
        }
    }

    if (g_stopEvent != nullptr) {
        ::CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    reportServiceStatus(SERVICE_STOPPED, NO_ERROR, 0);
}

int installWindowsService() {
    wchar_t exePath[MAX_PATH * 2]{};
    (void)::GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(std::size(exePath)));
    const std::wstring binPath = L"\"" + std::wstring(exePath) + L"\"";

    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (scm == nullptr) {
        std::cerr << "OpenSCManagerW failed (Administrator required), err=" << ::GetLastError()
                  << "\n";
        return 1;
    }

    SC_HANDLE svc =
        ::CreateServiceW(scm, kServiceName, kServiceDisplayName, SERVICE_ALL_ACCESS,
                         SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                         binPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (svc == nullptr) {
        std::cerr << "CreateServiceW failed, err=" << ::GetLastError() << "\n";
        ::CloseServiceHandle(scm);
        return 1;
    }

    std::cout << "Installed RemotePlayService cleanly.\n";
    ::CloseServiceHandle(svc);
    ::CloseServiceHandle(scm);
    return 0;
}

int uninstallWindowsService() {
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm == nullptr) {
        std::cerr << "OpenSCManagerW failed (Administrator required), err=" << ::GetLastError()
                  << "\n";
        return 1;
    }
    SC_HANDLE svc = ::OpenServiceW(scm, kServiceName, DELETE | SERVICE_STOP);
    if (svc == nullptr) {
        std::cerr << "OpenServiceW failed, err=" << ::GetLastError() << "\n";
        ::CloseServiceHandle(scm);
        return 1;
    }
    SERVICE_STATUS ss{};
    (void)::ControlService(svc, SERVICE_CONTROL_STOP, &ss);
    const BOOL ok = ::DeleteService(svc);
    ::CloseServiceHandle(svc);
    ::CloseServiceHandle(scm);
    if (ok == FALSE) {
        std::cerr << "DeleteService failed, err=" << ::GetLastError() << "\n";
        return 1;
    }
    std::cout << "Uninstalled RemotePlayService cleanly.\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    bool consoleMode = false;
    bool inputAgentMode = false;
    bool allowUnsignedDev = false;
    std::wstring customPipe;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--console") {
            consoleMode = true;
        } else if (arg == "--input-agent") {
            inputAgentMode = true;
        } else if (arg == "--allow-unsigned-dev") {
            allowUnsignedDev = true;
        } else if (arg == "--install") {
            return installWindowsService();
        } else if (arg == "--uninstall") {
            return uninstallWindowsService();
        } else if (arg.rfind("--pipe=", 0) == 0) {
            const std::string narrow = arg.substr(7);
            customPipe.assign(narrow.begin(), narrow.end());
        }
    }

    if (consoleMode || inputAgentMode) {
        g_stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        (void)::SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

        const std::wstring pipeName =
            customPipe.empty() ? remoteplay::input::defaultElevationPipeName() : customPipe;
        runPipeServerLoop(pipeName, allowUnsignedDev, /*switchDesktops=*/inputAgentMode);

        if (g_stopEvent != nullptr) {
            ::CloseHandle(g_stopEvent);
            g_stopEvent = nullptr;
        }
        return 0;
    }

    SERVICE_TABLE_ENTRYW dispatchTable[] = {
        {const_cast<LPWSTR>(kServiceName), serviceMain},
        {nullptr, nullptr},
    };
    if (::StartServiceCtrlDispatcherW(dispatchTable) == FALSE) {
        if (::GetLastError() == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            std::cerr << "RemotePlayService: use --console, --install, or --uninstall when "
                         "launching interactively.\n";
            return 1;
        }
    }
    return 0;
}
