#include "remoteplay/ui/UiStub.hpp"

#include "remoteplay/core/Version.hpp"
#include "remoteplay/session/SessionStub.hpp"

#include <SDL3/SDL_version.h>
#include <imgui.h>
#include <spdlog/spdlog.h>

namespace remoteplay::ui {

int runUnifiedApp(int /*argc*/, char* /*argv*/[]) {
    IMGUI_CHECKVERSION();
    ImGuiContext* ctx = ImGui::CreateContext();
    if (ctx == nullptr) {
        return 1;
    }

    spdlog::info("RemotePlay v{} (SDL3 {}, ImGui {}) scaffold ready.", core::versionString(),
                 SDL_GetVersion(), ImGui::GetVersion());

    const auto mode = session::defaultMode();
    ImGui::DestroyContext(ctx);
    return mode == session::AppMode::Idle ? 0 : 1;
}

std::string_view imguiVersionString() noexcept {
    return ImGui::GetVersion();
}

} // namespace remoteplay::ui
