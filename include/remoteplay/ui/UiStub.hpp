#pragma once

#include "remoteplay/core/CliOptions.hpp"
#include "remoteplay/session/ApplicationController.hpp"

#include <string_view>

namespace remoteplay::ui {

/// Launches the unified SDL3 + Dear ImGui application shell driven by ApplicationController.
[[nodiscard]] int runUnifiedApp(session::ApplicationController& controller,
                                const core::CliOptions& options);

/// Returns the linked Dear ImGui version string.
[[nodiscard]] std::string_view imguiVersionString() noexcept;

} // namespace remoteplay::ui
