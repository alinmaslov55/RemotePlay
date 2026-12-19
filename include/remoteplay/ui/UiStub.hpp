#pragma once

#include "remoteplay/core/CliOptions.hpp"
#include "remoteplay/security/DeviceIdentity.hpp"
#include "remoteplay/security/PairingCode.hpp"
#include "remoteplay/security/SavedHostStore.hpp"
#include "remoteplay/security/TrustedDeviceStore.hpp"
#include "remoteplay/session/ApplicationController.hpp"

#include <filesystem>
#include <memory>
#include <string_view>

namespace remoteplay::ui {

/// Optional runtime services wired into the unified SDL3 + Dear ImGui desktop shell.
struct UnifiedAppContext {
    std::filesystem::path configPath{};
    std::shared_ptr<security::DeviceIdentity> localDeviceIdentity{};
    security::DevicePublicIdentity localPublicIdentity{};
    std::shared_ptr<security::PairingCodeManager> pairingCodeManager{};
    std::shared_ptr<security::TrustedDeviceStore> trustedDeviceStore{};
    std::shared_ptr<security::SavedHostStore> savedHostStore{};
};

/// Launches the unified SDL3 + Dear ImGui application shell driven by ApplicationController.
[[nodiscard]] int runUnifiedApp(session::ApplicationController& controller,
                                const core::CliOptions& options,
                                const UnifiedAppContext& context = {});

/// Returns the linked Dear ImGui version string.
[[nodiscard]] std::string_view imguiVersionString() noexcept;

} // namespace remoteplay::ui
