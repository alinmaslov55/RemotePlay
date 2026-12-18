#include "remoteplay/core/ThreadUtils.hpp"

#include <string>

#ifdef _WIN32
// clang-format off
#include <windows.h>
#include <avrt.h>
// clang-format on
#endif

namespace remoteplay::core {

std::string_view mmcssProfileName(ThreadRole role) noexcept {
    switch (role) {
    case ThreadRole::Audio:
        return "Pro Audio";
    case ThreadRole::Render:
        return "DisplayPostProcessing";
    case ThreadRole::Capture:
    case ThreadRole::Encode:
    case ThreadRole::Decode:
    case ThreadRole::Network:
    case ThreadRole::Input:
        return "Games";
    case ThreadRole::Default:
        return "";
    }
    return "";
}

void setCurrentThreadName(std::string_view name) noexcept {
    if (name.empty()) {
        return;
    }

#ifdef _WIN32
    std::wstring wide;
    wide.reserve(name.size());
    for (const char ch : name) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }
    (void)::SetThreadDescription(::GetCurrentThread(), wide.c_str());
#endif
}

ScopedThreadPriority::ScopedThreadPriority(ThreadRole role, std::string_view threadName) noexcept
    : role_(role) {
    if (!threadName.empty()) {
        setCurrentThreadName(threadName);
    }

#ifdef _WIN32
    const auto profile = mmcssProfileName(role);
    if (profile.empty()) {
        return;
    }

    std::wstring wideProfile;
    wideProfile.reserve(profile.size());
    for (const char ch : profile) {
        wideProfile.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
    }

    DWORD taskIndex = 0;
    HANDLE handle = ::AvSetMmThreadCharacteristicsW(wideProfile.c_str(), &taskIndex);
    if (handle != nullptr) {
        nativeMmcssHandle_ = handle;
        elevated_ = true;
        if (role == ThreadRole::Audio || role == ThreadRole::Input) {
            (void)::AvSetMmThreadPriority(handle, AVRT_PRIORITY_CRITICAL);
        } else {
            (void)::AvSetMmThreadPriority(handle, AVRT_PRIORITY_HIGH);
        }
    }
#endif
}

ScopedThreadPriority::~ScopedThreadPriority() noexcept {
#ifdef _WIN32
    if (nativeMmcssHandle_ != nullptr) {
        ::AvRevertMmThreadCharacteristics(static_cast<HANDLE>(nativeMmcssHandle_));
        nativeMmcssHandle_ = nullptr;
    }
#endif
    elevated_ = false;
}

} // namespace remoteplay::core
