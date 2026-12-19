#include "remoteplay/core/Logging.hpp"
#include "remoteplay/security/SecureKeystore.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <windows.h>
#include <dpapi.h>
#endif
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::security {

namespace {

constexpr std::array<std::uint8_t, 4> kVaultMagic = {'R', 'P', 'K', '1'};
constexpr std::string_view kDpapiEntropy = "RemotePlay.SecureKeystore.DPAPI.v1";

[[nodiscard]] bool isValidKeyName(std::string_view name) noexcept {
    if (name.empty() || name.size() > 64U) {
        return false;
    }
    for (const char ch : name) {
        const auto uc = static_cast<unsigned char>(ch);
        const bool ok = std::isalnum(uc) != 0 || ch == '_' || ch == '-' || ch == '.';
        if (!ok) {
            return false;
        }
    }
    if (name.find("..") != std::string_view::npos) {
        return false;
    }
    return true;
}

#ifdef _WIN32

[[nodiscard]] core::Status writeFileAtomicWin32(const std::filesystem::path& targetPath,
                                                std::span<const std::byte> ciphertext) {
    std::error_code ec;
    std::filesystem::create_directories(targetPath.parent_path(), ec);
    if (ec) {
        return core::makeError(core::ErrorCode::IoError,
                               "Failed to create keystore directory: " + ec.message());
    }

    std::filesystem::path tmpPath = targetPath;
    tmpPath += L".tmp";

    HANDLE hFile = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return core::makeError(core::ErrorCode::IoError,
                               "Failed to create temporary encrypted keystore file");
    }

    DWORD written = 0U;
    const auto totalBytes = static_cast<DWORD>(ciphertext.size());
    const BOOL writeOk = WriteFile(hFile, ciphertext.data(), totalBytes, &written, nullptr);
    const BOOL flushOk = writeOk ? FlushFileBuffers(hFile) : FALSE;
    CloseHandle(hFile);

    if (!writeOk || !flushOk || written != totalBytes) {
        DeleteFileW(tmpPath.c_str());
        return core::makeError(core::ErrorCode::IoError,
                               "Failed to write/flush encrypted keystore file");
    }

    if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmpPath.c_str());
        return core::makeError(core::ErrorCode::IoError,
                               "Failed to atomically replace encrypted keystore file");
    }

    return {};
}

class WindowsDpapiKeystore final : public ISecureKeystore {
public:
    explicit WindowsDpapiKeystore(std::filesystem::path directory)
        : directory_(std::move(directory)) {}

    core::Status storeSecret(std::string_view keyName,
                             std::span<const std::byte> plaintext) override {
        if (!isValidKeyName(keyName)) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Invalid keystore key name (path traversal or illegal chars)");
        }
        if (plaintext.empty()) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Cannot store empty secret in keystore");
        }

        DATA_BLOB inBlob{};
        inBlob.cbData = static_cast<DWORD>(plaintext.size());
        inBlob.pbData = reinterpret_cast<BYTE*>(const_cast<std::byte*>(plaintext.data()));

        DATA_BLOB entropyBlob{};
        entropyBlob.cbData = static_cast<DWORD>(kDpapiEntropy.size());
        entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy.data()));

        DATA_BLOB outBlob{};
        if (!CryptProtectData(&inBlob, L"RemotePlay Device Identity", &entropyBlob, nullptr,
                              nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
            return core::makeError(core::ErrorCode::InternalError,
                                   "Windows DPAPI CryptProtectData failed");
        }

        std::vector<std::byte> vaultBytes(kVaultMagic.size() + outBlob.cbData);
        std::memcpy(vaultBytes.data(), kVaultMagic.data(), kVaultMagic.size());
        std::memcpy(vaultBytes.data() + kVaultMagic.size(), outBlob.pbData, outBlob.cbData);

        SecureZeroMemory(outBlob.pbData, outBlob.cbData);
        LocalFree(outBlob.pbData);

        const auto path = keyPath(keyName);
        if (auto st = writeFileAtomicWin32(path, vaultBytes); !st.has_value()) {
            return st;
        }

        RP_LOG_INFO(core::LogCategory::Security, "Stored DPAPI-encrypted secret slot '{}' cleanly",
                    keyName);
        return {};
    }

    core::Result<SecureByteBuffer> loadSecret(std::string_view keyName) const override {
        if (!isValidKeyName(keyName)) {
            return core::makeError(core::ErrorCode::InvalidArgument,
                                   "Invalid keystore key name (path traversal or illegal chars)");
        }

        const auto path = keyPath(keyName);
        std::ifstream ifs(path, std::ios::binary | std::ios::ate);
        if (!ifs.is_open()) {
            return core::makeError(core::ErrorCode::FileNotFound,
                                   "Encrypted keystore slot does not exist");
        }

        const std::streamsize fileSize = ifs.tellg();
        if (fileSize <= static_cast<std::streamsize>(kVaultMagic.size())) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Encrypted keystore file is truncated or corrupted");
        }

        std::vector<std::uint8_t> raw(static_cast<std::size_t>(fileSize));
        ifs.seekg(0, std::ios::beg);
        if (!ifs.read(reinterpret_cast<char*>(raw.data()), fileSize)) {
            return core::makeError(core::ErrorCode::IoError,
                                   "Failed to read encrypted keystore file");
        }

        if (std::memcmp(raw.data(), kVaultMagic.data(), kVaultMagic.size()) != 0) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Encrypted keystore magic header mismatch");
        }

        DATA_BLOB inBlob{};
        inBlob.cbData = static_cast<DWORD>(raw.size() - kVaultMagic.size());
        inBlob.pbData = raw.data() + kVaultMagic.size();

        DATA_BLOB entropyBlob{};
        entropyBlob.cbData = static_cast<DWORD>(kDpapiEntropy.size());
        entropyBlob.pbData = reinterpret_cast<BYTE*>(const_cast<char*>(kDpapiEntropy.data()));

        DATA_BLOB outBlob{};
        if (!CryptUnprotectData(&inBlob, nullptr, &entropyBlob, nullptr, nullptr,
                                CRYPTPROTECT_UI_FORBIDDEN, &outBlob)) {
            return core::makeError(core::ErrorCode::AuthFailed,
                                   "Windows DPAPI CryptUnprotectData failed (tampered or wrong "
                                   "user context)");
        }

        SecureByteBuffer plaintext(outBlob.cbData);
        if (outBlob.cbData > 0U) {
            std::memcpy(plaintext.data(), outBlob.pbData, outBlob.cbData);
        }
        SecureZeroMemory(outBlob.pbData, outBlob.cbData);
        LocalFree(outBlob.pbData);

        return plaintext;
    }

    bool exists(std::string_view keyName) const noexcept override {
        if (!isValidKeyName(keyName)) {
            return false;
        }
        std::error_code ec;
        return std::filesystem::exists(keyPath(keyName), ec);
    }

    core::Status removeSecret(std::string_view keyName) override {
        if (!isValidKeyName(keyName)) {
            return core::makeError(core::ErrorCode::InvalidArgument, "Invalid keystore key name");
        }
        std::error_code ec;
        std::filesystem::remove(keyPath(keyName), ec);
        if (ec) {
            return core::makeError(core::ErrorCode::IoError,
                                   "Failed to remove keystore slot: " + ec.message());
        }
        return {};
    }

private:
    [[nodiscard]] std::filesystem::path keyPath(std::string_view keyName) const {
        return directory_ / (std::string(keyName) + ".rpkey");
    }

    std::filesystem::path directory_;
};

#endif

} // namespace

std::unique_ptr<ISecureKeystore> createPlatformKeystore(const std::filesystem::path& directory) {
#ifdef _WIN32
    return std::make_unique<WindowsDpapiKeystore>(directory);
#else
    (void)directory;
    return nullptr;
#endif
}

std::filesystem::path defaultKeystoreDirectory() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (len > 0U && len < MAX_PATH) {
        return std::filesystem::path(buf) / L"RemotePlay" / L"keys";
    }
#endif
    return std::filesystem::temp_directory_path() / "RemotePlay" / "keys";
}

} // namespace remoteplay::security
