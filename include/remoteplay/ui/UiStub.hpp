#pragma once

#include <string_view>

namespace remoteplay::ui {

/// Launches the unified SDL3 + Dear ImGui application shell (stub for FND-001).
[[nodiscard]] int runUnifiedApp(int argc, char* argv[]);

/// Returns the linked Dear ImGui version string.
[[nodiscard]] std::string_view imguiVersionString() noexcept;

} // namespace remoteplay::ui
