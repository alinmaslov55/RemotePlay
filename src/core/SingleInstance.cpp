#include "remoteplay/core/SingleInstance.hpp"

#include "remoteplay/core/CliOptions.hpp"
#include "remoteplay/core/Logging.hpp"

#include <chrono>
#include <future>
#include <nlohmann/json.hpp>
#include <thread>
#include <vector>

#ifdef _WIN32
// clang-format off
#include <windows.h>
#include <sddl.h>
// clang-format on
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace remoteplay::core {

namespace {

using Json = nlohmann::json;

constexpr std::size_t kMaxIpcMessageBytes = 4096;

[[nodiscard]] std::string serializeActivation(const IpcActivationCommand& cmd) {
    Json j;
    j["bringToFront"] = cmd.bringToFront;
    j["connectCode"] = cmd.connectCode;
    if (cmd.requestedMode.has_value()) {
        switch (*cmd.requestedMode) {
        case StartupMode::Host:
            j["requestedMode"] = "host";
            break;
        case StartupMode::Guest:
            j["requestedMode"] = "guest";
            break;
        case StartupMode::Idle:
            j["requestedMode"] = "idle";
            break;
        }
    }
    return j.dump();
}

[[nodiscard]] std::optional<IpcActivationCommand> deserializeActivation(std::string_view raw) {
    try {
        const auto j = Json::parse(raw);
        if (!j.is_object()) {
            return std::nullopt;
        }
        IpcActivationCommand cmd{};
        cmd.bringToFront = j.value("bringToFront", true);
        cmd.connectCode = j.value("connectCode", std::string{});
        if (j.contains("requestedMode") && j["requestedMode"].is_string()) {
            const auto modeStr = j["requestedMode"].get<std::string>();
            if (modeStr == "host") {
                cmd.requestedMode = StartupMode::Host;
            } else if (modeStr == "guest") {
                cmd.requestedMode = StartupMode::Guest;
            } else if (modeStr == "idle") {
                cmd.requestedMode = StartupMode::Idle;
            }
        }
        return cmd;
    } catch (...) {
        return std::nullopt;
    }
}

#ifdef _WIN32

[[nodiscard]] std::wstring makeWideName(std::wstring_view prefix, std::string_view profile) {
    std::wstring out(prefix);
    out.reserve(prefix.size() + profile.size());
    for (const char ch : profile) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    return out;
}

/// Builds a Windows security descriptor restricting pipe access to the current user SID.
class UserOnlySecurityDescriptor {
public:
    UserOnlySecurityDescriptor() {
        HANDLE token = nullptr;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
            return;
        }

        DWORD requiredLen = 0;
        ::GetTokenInformation(token, TokenUser, nullptr, 0, &requiredLen);
        if (requiredLen == 0) {
            ::CloseHandle(token);
            return;
        }

        std::vector<std::byte> tokenBuf(requiredLen);
        if (::GetTokenInformation(token, TokenUser, tokenBuf.data(), requiredLen, &requiredLen) ==
            FALSE) {
            ::CloseHandle(token);
            return;
        }
        ::CloseHandle(token);

        const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenBuf.data());
        LPWSTR sidStr = nullptr;
        if (::ConvertSidToStringSidW(tokenUser->User.Sid, &sidStr) == FALSE || sidStr == nullptr) {
            return;
        }

        const std::wstring sddl = std::wstring(L"D:(A;;GA;;;") + sidStr + L")";
        ::LocalFree(sidStr);

        if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                                   &sd_, nullptr) != FALSE) {
            sa_.nLength = sizeof(SECURITY_ATTRIBUTES);
            sa_.lpSecurityDescriptor = sd_;
            sa_.bInheritHandle = FALSE;
            valid_ = true;
        }
    }

    ~UserOnlySecurityDescriptor() {
        if (sd_ != nullptr) {
            ::LocalFree(sd_);
        }
    }

    UserOnlySecurityDescriptor(const UserOnlySecurityDescriptor&) = delete;
    UserOnlySecurityDescriptor& operator=(const UserOnlySecurityDescriptor&) = delete;

    [[nodiscard]] SECURITY_ATTRIBUTES* get() noexcept {
        return valid_ ? &sa_ : nullptr;
    }

private:
    PSECURITY_DESCRIPTOR sd_{nullptr};
    SECURITY_ATTRIBUTES sa_{};
    bool valid_{false};
};

#endif

} // namespace

struct SingleInstanceGuard::Impl {
    std::string profile{};
    bool isPrimary{false};
    IpcActivationCallback callback{};
    std::jthread ipcThread{};

#ifdef _WIN32
    HANDLE mutexHandle{nullptr};
    HANDLE stopEvent{nullptr};
#else
    int lockFd{-1};
    int listenFd{-1};
    std::string socketPath{};
#endif

    void stopAndCloseAll() noexcept {
#ifdef _WIN32
        if (stopEvent != nullptr) {
            ::SetEvent(stopEvent);
        }
        if (ipcThread.joinable()) {
            ipcThread.request_stop();
            ipcThread.join();
        }
        if (stopEvent != nullptr) {
            ::CloseHandle(stopEvent);
            stopEvent = nullptr;
        }
        if (mutexHandle != nullptr) {
            ::CloseHandle(mutexHandle);
            mutexHandle = nullptr;
        }
#else
        if (ipcThread.joinable()) {
            ipcThread.request_stop();
            if (listenFd >= 0) {
                ::shutdown(listenFd, SHUT_RDWR);
                ::close(listenFd);
                listenFd = -1;
            }
            ipcThread.join();
        }
        if (!socketPath.empty()) {
            ::unlink(socketPath.c_str());
            socketPath.clear();
        }
        if (lockFd >= 0) {
            ::close(lockFd);
            lockFd = -1;
        }
#endif
        isPrimary = false;
        callback = nullptr;
    }
};

SingleInstanceGuard::SingleInstanceGuard() : impl_(std::make_unique<Impl>()) {}

SingleInstanceGuard::~SingleInstanceGuard() {
    release();
}

SingleInstanceGuard::SingleInstanceGuard(SingleInstanceGuard&&) noexcept = default;
SingleInstanceGuard& SingleInstanceGuard::operator=(SingleInstanceGuard&&) noexcept = default;

Result<bool> SingleInstanceGuard::acquire(std::string_view profile) {
    if (!isValidProfileName(profile)) {
        return makeError(ErrorCode::InvalidArgument,
                         "Invalid profile name for single-instance lock: " + std::string(profile));
    }

    release();
    impl_->profile = std::string(profile);

#ifdef _WIN32
    const auto mutexName = makeWideName(L"Local\\RemotePlay_Instance_", profile);
    HANDLE hMutex = ::CreateMutexW(nullptr, FALSE, mutexName.c_str());
    if (hMutex == nullptr) {
        return makeError(ErrorCode::IoError,
                         "CreateMutexW failed for profile: " + std::string(profile));
    }

    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        ::CloseHandle(hMutex);
        impl_->isPrimary = false;
        return false;
    }

    impl_->mutexHandle = hMutex;
    impl_->isPrimary = true;
    return true;
#else
    const auto lockPath = "/tmp/remoteplay_" + std::string(profile) + ".lock";
    const int fd = ::open(lockPath.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        return makeError(ErrorCode::IoError, "Failed to open lock file: " + lockPath);
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        impl_->isPrimary = false;
        return false;
    }
    impl_->lockFd = fd;
    impl_->isPrimary = true;
    return true;
#endif
}

Status SingleInstanceGuard::startIpcServer(IpcActivationCallback onActivate) {
    if (!impl_->isPrimary) {
        return makeError(ErrorCode::InvalidState,
                         "Cannot start IPC server without owning the primary instance lock");
    }

    impl_->callback = std::move(onActivate);

#ifdef _WIN32
    if (impl_->ipcThread.joinable()) {
        return makeError(ErrorCode::AlreadyInitialized, "IPC server already running");
    }

    impl_->stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (impl_->stopEvent == nullptr) {
        return makeError(ErrorCode::IoError, "Failed to create IPC stop event");
    }

    const auto pipeName = makeWideName(L"\\\\.\\pipe\\RemotePlay_IPC_", impl_->profile);
    std::promise<Status> readyPromise;
    auto readyFuture = readyPromise.get_future();

    impl_->ipcThread = std::jthread([this, pipeName, ready = std::move(readyPromise)](
                                        std::stop_token stopToken) mutable {
        UserOnlySecurityDescriptor secDesc;
        bool signaledReady = false;

        auto signalReadyOnce = [&](Status st) {
            if (!signaledReady) {
                signaledReady = true;
                ready.set_value(std::move(st));
            }
        };

        while (!stopToken.stop_requested()) {
            HANDLE pipe =
                ::CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
                                   PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 4, 0,
                                   static_cast<DWORD>(kMaxIpcMessageBytes), 0, secDesc.get());

            if (pipe == INVALID_HANDLE_VALUE) {
                signalReadyOnce(makeError(ErrorCode::IoError, "CreateNamedPipeW failed"));
                break;
            }

            signalReadyOnce({});

            HANDLE ioEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (ioEvent == nullptr) {
                ::CloseHandle(pipe);
                break;
            }

            OVERLAPPED ov{};
            ov.hEvent = ioEvent;
            bool connected = false;

            if (::ConnectNamedPipe(pipe, &ov) != FALSE) {
                connected = true;
            } else {
                const DWORD err = ::GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    connected = true;
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = {impl_->stopEvent, ioEvent};
                    const DWORD waitRes = ::WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (waitRes == WAIT_OBJECT_0 + 1) {
                        DWORD unused = 0;
                        connected = ::GetOverlappedResult(pipe, &ov, &unused, FALSE) != FALSE;
                    } else {
                        ::CancelIoEx(pipe, &ov);
                    }
                }
            }

            if (connected && !stopToken.stop_requested()) {
                std::string payload(kMaxIpcMessageBytes, '\0');
                ::ResetEvent(ioEvent);
                OVERLAPPED readOv{};
                readOv.hEvent = ioEvent;
                DWORD bytesRead = 0;
                bool readOk = false;

                if (::ReadFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &bytesRead,
                               &readOv) != FALSE) {
                    readOk = true;
                } else if (::GetLastError() == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = {impl_->stopEvent, ioEvent};
                    const DWORD waitRes = ::WaitForMultipleObjects(2, waitHandles, FALSE, 1000);
                    if (waitRes == WAIT_OBJECT_0 + 1) {
                        readOk = ::GetOverlappedResult(pipe, &readOv, &bytesRead, FALSE) != FALSE;
                    } else {
                        ::CancelIoEx(pipe, &readOv);
                    }
                }

                if (readOk && bytesRead > 0) {
                    payload.resize(bytesRead);
                    if (const auto parsed = deserializeActivation(payload);
                        parsed.has_value() && impl_->callback) {
                        impl_->callback(*parsed);
                    }
                }
                ::DisconnectNamedPipe(pipe);
            }

            ::CloseHandle(ioEvent);
            ::CloseHandle(pipe);
        }

        signalReadyOnce(makeError(ErrorCode::InternalError, "IPC thread exited before ready"));
    });

    return readyFuture.get();
#else
    return {};
#endif
}

Status SingleInstanceGuard::sendActivationToPrimary(std::string_view profile,
                                                    const IpcActivationCommand& command) {
    if (!isValidProfileName(profile)) {
        return makeError(ErrorCode::InvalidArgument, "Invalid profile name for IPC send");
    }

    const std::string payload = serializeActivation(command);
    if (payload.size() > kMaxIpcMessageBytes) {
        return makeError(ErrorCode::InvalidArgument, "IPC activation payload too large");
    }

#ifdef _WIN32
    const auto pipeName = makeWideName(L"\\\\.\\pipe\\RemotePlay_IPC_", profile);
    HANDLE pipe = INVALID_HANDLE_VALUE;

    for (int attempt = 0; attempt < 5; ++attempt) {
        pipe =
            ::CreateFileW(pipeName.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE) {
            break;
        }
        const DWORD err = ::GetLastError();
        if (err == ERROR_PIPE_BUSY) {
            ::WaitNamedPipeW(pipeName.c_str(), 200);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }

    if (pipe == INVALID_HANDLE_VALUE) {
        return makeError(ErrorCode::ConnectionRefused,
                         "Unable to connect to primary RemotePlay IPC pipe for profile: " +
                             std::string(profile));
    }

    DWORD written = 0;
    const BOOL ok =
        ::WriteFile(pipe, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
    ::FlushFileBuffers(pipe);
    ::CloseHandle(pipe);

    if (ok == FALSE || written != payload.size()) {
        return makeError(ErrorCode::IoError, "Failed to write activation payload to primary IPC");
    }
    return {};
#else
    return makeError(ErrorCode::Unsupported, "POSIX IPC transport not yet implemented");
#endif
}

bool SingleInstanceGuard::isPrimary() const noexcept {
    return impl_ && impl_->isPrimary;
}

std::string_view SingleInstanceGuard::profile() const noexcept {
    return impl_ ? std::string_view(impl_->profile) : std::string_view{};
}

void SingleInstanceGuard::release() noexcept {
    if (impl_) {
        impl_->stopAndCloseAll();
    }
}

} // namespace remoteplay::core
