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
            .accentSoftBg = {0.165F, 0.120F, 0.042F, 0.94F}, // Deep amber surface
            .accentBorder = {0.961F, 0.620F, 0.043F, 0.60F},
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
            .accentSoftBg = {0.032F, 0.140F, 0.175F, 0.94F}, // Deep cyan surface
            .accentBorder = {0.024F, 0.714F, 0.831F, 0.60F},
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
        .accentSoftBg = {0.095F, 0.115F, 0.150F, 0.94F}, // Cool slate surface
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
    style = ImGuiStyle(); // Reset before scaling so dynamic DPI changes never compound
    ImGui::StyleColorsDark(&style);

    style.WindowRounding = 10.0F;
    style.ChildRounding = 10.0F;
    style.FrameRounding = 6.0F;
    style.PopupRounding = 8.0F;
    style.ScrollbarRounding = 8.0F;
    style.GrabRounding = 6.0F;
    style.TabRounding = 6.0F;
    style.WindowBorderSize = 1.0F;
    style.ChildBorderSize = 1.0F;
    style.FrameBorderSize = 1.0F;
    style.WindowPadding = ImVec2(16.0F, 14.0F);
    style.FramePadding = ImVec2(11.0F, 6.0F);
    style.ItemSpacing = ImVec2(10.0F, 8.0F);
    style.ItemInnerSpacing = ImVec2(8.0F, 6.0F);
    style.CellPadding = ImVec2(8.0F, 6.0F);
    style.ScrollbarSize = 11.0F;

    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = ImVec4(0.945F, 0.957F, 0.978F, 1.00F);
    c[ImGuiCol_TextDisabled] = ImVec4(0.560F, 0.615F, 0.700F, 1.00F);
    c[ImGuiCol_WindowBg] = ImVec4(0.047F, 0.055F, 0.078F, 1.00F); // #0C0E14 deep obsidian
    c[ImGuiCol_ChildBg] = ImVec4(0.078F, 0.094F, 0.129F, 1.00F);  // #141821 elevated card
    c[ImGuiCol_PopupBg] = ImVec4(0.090F, 0.108F, 0.145F, 0.98F);
    c[ImGuiCol_Border] = ImVec4(0.205F, 0.245F, 0.320F, 0.60F);
    c[ImGuiCol_FrameBg] = ImVec4(0.110F, 0.133F, 0.180F, 1.00F);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.148F, 0.180F, 0.242F, 1.00F);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.180F, 0.218F, 0.292F, 1.00F);
    c[ImGuiCol_TitleBg] = ImVec4(0.047F, 0.055F, 0.078F, 1.00F);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.078F, 0.094F, 0.129F, 1.00F);
    c[ImGuiCol_Button] = ImVec4(0.145F, 0.178F, 0.240F, 1.00F);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.205F, 0.248F, 0.335F, 1.00F);
    c[ImGuiCol_ButtonActive] = ImVec4(0.245F, 0.298F, 0.398F, 1.00F);
    c[ImGuiCol_Header] = ImVec4(0.155F, 0.190F, 0.260F, 0.85F);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.205F, 0.250F, 0.340F, 0.95F);
    c[ImGuiCol_HeaderActive] = ImVec4(0.250F, 0.305F, 0.410F, 1.00F);
    c[ImGuiCol_Separator] = ImVec4(0.220F, 0.260F, 0.340F, 0.50F);
    c[ImGuiCol_CheckMark] = ImVec4(0.133F, 0.827F, 0.933F, 1.00F);
    c[ImGuiCol_SliderGrab] = ImVec4(0.133F, 0.827F, 0.933F, 1.00F);
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.102F, 0.125F, 0.172F, 1.00F);
    c[ImGuiCol_TableBorderStrong] = ImVec4(0.205F, 0.245F, 0.320F, 0.65F);
    c[ImGuiCol_TableBorderLight] = ImVec4(0.155F, 0.185F, 0.245F, 0.45F);
    c[ImGuiCol_TableRowBg] = ImVec4(0.000F, 0.000F, 0.000F, 0.00F);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1.000F, 1.000F, 1.000F, 0.025F);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0.055F, 0.065F, 0.090F, 0.60F);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.240F, 0.285F, 0.370F, 0.85F);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.320F, 0.380F, 0.485F, 0.95F);
    c[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.400F, 0.470F, 0.590F, 1.00F);

    style.ScaleAllSizes(dpiScale);

    // Load crisp DPI-scaled Segoe UI font hierarchy on Windows:
    //   Fonts[0]: Body Regular (15.5 * dpiScale)
    //   Fonts[1]: Heading Semibold (19.0 * dpiScale)
    //   Fonts[2]: Code / Pairing Monospace Bold (20.0 * dpiScale)
    ImGuiIO& io = ImGui::GetIO();
    io.Fonts->Clear();
#ifdef _WIN32
    const std::filesystem::path segoeRegular = L"C:\\Windows\\Fonts\\segoeui.ttf";
    const std::filesystem::path segoeSemibold = L"C:\\Windows\\Fonts\\seguisb.ttf";
    const std::filesystem::path consolasBold = L"C:\\Windows\\Fonts\\consolab.ttf";
    std::error_code ec;
    if (std::filesystem::exists(segoeRegular, ec)) {
        io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\segoeui.ttf", 15.5F * dpiScale);
        if (std::filesystem::exists(segoeSemibold, ec)) {
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\seguisb.ttf", 19.0F * dpiScale);
        }
        if (std::filesystem::exists(consolasBold, ec)) {
            io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\consolab.ttf", 20.0F * dpiScale);
        }
    } else {
        io.Fonts->AddFontDefault();
    }
#else
    io.Fonts->AddFontDefault();
#endif
}

} // namespace remoteplay::ui
