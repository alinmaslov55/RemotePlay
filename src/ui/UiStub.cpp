#include "remoteplay/ui/UiStub.hpp"

#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"

#include <SDL3/SDL_version.h>
#include <imgui.h>

namespace remoteplay::ui {

int runUnifiedApp(session::ApplicationController& controller, const core::CliOptions& options) {
    IMGUI_CHECKVERSION();
    ImGuiContext* ctx = ImGui::CreateContext();
    if (ctx == nullptr) {
        return 1;
    }

    RP_LOG_INFO(core::LogCategory::Ui,
                "RemotePlay v{} UI shell ready (SDL3 {}, ImGui {}, profile='{}', mode={})",
                core::versionString(), SDL_GetVersion(), ImGui::GetVersion(), options.profile,
                static_cast<int>(controller.currentMode()));

    ImGui::DestroyContext(ctx);
    return 0;
}

std::string_view imguiVersionString() noexcept {
    return ImGui::GetVersion();
}

} // namespace remoteplay::ui
