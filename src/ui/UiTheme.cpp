#include "remoteplay/ui/UiTheme.hpp"

#include <cmath>
#include <filesystem>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <imgui.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {

ModePalette paletteForMode(session::AppMode mode) noexcept {
    switch (mode) {
    case session::AppMode::Host:
        // Unmistakable Warm Amber / Gold signature for HOST MODE (broadcasting this PC)
        return ModePalette{
            .badgeLabel = "HOST MODE",
            .bannerTitle = "HOSTING THIS PC",
            .bannerSubtitle = "Broadcasting zero-copy desktop video & accepting authorized Guests",
            .accent = {0.961F, 0.620F, 0.043F, 1.00F},       // #F59E0B
            .accentHover = {0.984F, 0.749F, 0.141F, 1.00F},  // #FBBF24
            .accentSoftBg = {0.200F, 0.145F, 0.045F, 0.92F}, // Deep amber tint
            .accentBorder = {0.961F, 0.620F, 0.043F, 0.65F},
            .badgeText = {0.060F, 0.065F, 0.080F, 1.00F},
        };
    case session::AppMode::Guest:
        // Unmistakable Electric Cyan / Sky signature for GUEST MODE (controlling remote PC)
        return ModePalette{
            .badgeLabel = "GUEST MODE",
            .bannerTitle = "GUEST VIEWER",
            .bannerSubtitle = "Discover LAN Hosts or connect directly for ultra-low-latency play",
            .accent = {0.024F, 0.714F, 0.831F, 1.00F},       // #06B6D4
            .accentHover = {0.133F, 0.827F, 0.933F, 1.00F},  // #22D3EE
            .accentSoftBg = {0.035F, 0.165F, 0.205F, 0.92F}, // Deep cyan tint
            .accentBorder = {0.024F, 0.714F, 0.831F, 0.65F},
            .badgeText = {0.050F, 0.075F, 0.095F, 1.00F},
        };
    case session::AppMode::Idle:
        break;
    }
    // Cool Steel-Slate neutral hub palette for IDLE
    return ModePalette{
        .badgeLabel = "IDLE",
        .bannerTitle = "READY",
        .bannerSubtitle = "Choose Host Mode to stream this PC or Guest Mode to connect remotely",
        .accent = {0.392F, 0.455F, 0.545F, 1.00F},       // #64748B
        .accentHover = {0.580F, 0.639F, 0.722F, 1.00F},  // #94A3B8
        .accentSoftBg = {0.105F, 0.125F, 0.160F, 0.92F}, // Cool slate tint
        .accentBorder = {0.392F, 0.455F, 0.545F, 0.45F},
        .badgeText = {0.950F, 0.965F, 0.985F, 1.00F},
    };
}

float colorDistanceRgb(RgbaColor a, RgbaColor b) noexcept {
    const float dr = a.r - b.r;
    const float dg = a.g - b.g;
    const float db = a.b - b.b;
    return std::sqrt((dr * dr) + (dg * dg) + (db * db));
}

void applyRemotePlayDarkTheme(float dpiScale) {
    if (dpiScale < 0.75F || dpiScale > 3.0F) {
        dpiScale = 1.0F;
    }

    ImGuiStyle& style = ImGui::GetStyle();
    ImGui::StyleColorsDark(&style);

    style.WindowRounding = 8.0F;
    style.ChildRounding = 8.0F;
    style.FrameRounding = 6.0F;
    style.PopupRounding = 8.0F;
    style.ScrollbarRounding = 8.0F;
    style.GrabRounding = 6.0F;
    style.TabRounding = 6.0F;
    style.WindowBorderSize = 1.0F;
    style.ChildBorderSize = 1.0F;
    style.FrameBorderSize = 1.0F;
    style.WindowPadding = ImVec2(16.0F, 14.0F);
    style.FramePadding = ImVec2(12.0F, 7.0F);
    style.ItemSpacing = ImVec2(10.0F, 8.0F);
    style.ItemInnerSpacing = ImVec2(8.0F, 6.0F);
    style.ScrollbarSize = 12.0F;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = ImVec4(0.935F, 0.949F, 0.973F, 1.00F);
    c[ImGuiCol_TextDisabled] = ImVec4(0.550F, 0.600F, 0.680F, 1.00F);
    c[ImGuiCol_WindowBg] = ImVec4(0.059F, 0.067F, 0.090F, 1.00F); // #0F1117 obsidian
    c[ImGuiCol_ChildBg] = ImVec4(0.086F, 0.102F, 0.133F, 1.00F);  // #161A22 card
    c[ImGuiCol_PopupBg] = ImVec4(0.095F, 0.112F, 0.149F, 0.98F);
    c[ImGuiCol_Border] = ImVec4(0.200F, 0.235F, 0.305F, 0.65F);
    c[ImGuiCol_FrameBg] = ImVec4(0.118F, 0.141F, 0.188F, 1.00F);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.155F, 0.185F, 0.245F, 1.00F);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.185F, 0.220F, 0.290F, 1.00F);
    c[ImGuiCol_TitleBg] = ImVec4(0.059F, 0.067F, 0.090F, 1.00F);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.086F, 0.102F, 0.133F, 1.00F);
    c[ImGuiCol_Button] = ImVec4(0.145F, 0.175F, 0.235F, 1.00F);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.205F, 0.245F, 0.325F, 1.00F);
    c[ImGuiCol_ButtonActive] = ImVec4(0.245F, 0.295F, 0.390F, 1.00F);
    c[ImGuiCol_Header] = ImVec4(0.155F, 0.188F, 0.255F, 0.85F);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.205F, 0.245F, 0.335F, 0.95F);
    c[ImGuiCol_HeaderActive] = ImVec4(0.250F, 0.300F, 0.405F, 1.00F);
    c[ImGuiCol_Separator] = ImVec4(0.220F, 0.255F, 0.330F, 0.55F);
    c[ImGuiCol_CheckMark] = ImVec4(0.133F, 0.827F, 0.933F, 1.00F);
    c[ImGuiCol_SliderGrab] = ImVec4(0.133F, 0.827F, 0.933F, 1.00F);
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.110F, 0.132F, 0.178F, 1.00F);
    c[ImGuiCol_TableBorderStrong] = ImVec4(0.200F, 0.235F, 0.305F, 0.70F);
    c[ImGuiCol_TableBorderLight] = ImVec4(0.160F, 0.188F, 0.245F, 0.50F);
    c[ImGuiCol_TableRowBg] = ImVec4(0.000F, 0.000F, 0.000F, 0.00F);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1.000F, 1.000F, 1.000F, 0.025F);

    style.ScaleAllSizes(dpiScale);

    // Load crisp Segoe UI on Windows when available (falls back cleanly to embedded ImGui font)
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
#ifdef _WIN32
    const std::filesystem::path segoePath = L"C:\\Windows\\Fonts\\segoeui.ttf";
    std::error_code ec;
    if (std::filesystem::exists(segoePath, ec)) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 16.0F * dpiScale);
    } else {
        io.Fonts->AddFontDefault();
    }
#else
    io.Fonts->AddFontDefault();
#endif
}

} // namespace remoteplay::ui
