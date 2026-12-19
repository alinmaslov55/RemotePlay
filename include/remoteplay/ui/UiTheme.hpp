#pragma once

#include "remoteplay/session/SessionStub.hpp"

#include <string_view>

namespace remoteplay::ui {

/// Normalized RGBA color [0.0, 1.0] isolating Dear ImGui types from public headers.
struct RgbaColor {
    float r{0.0F};
    float g{0.0F};
    float b{0.0F};
    float a{1.0F};
};

/// Per-mode visual identity palette ensuring unmistakable distinction between Host and Guest modes.
struct ModePalette {
    std::string_view badgeLabel{};
    std::string_view bannerTitle{};
    std::string_view bannerSubtitle{};
    RgbaColor accent{};
    RgbaColor accentHover{};
    RgbaColor accentSoftBg{};
    RgbaColor accentBorder{};
    RgbaColor badgeText{};
};

/// Returns the distinct mode visual identity palette:
/// - Idle: Cool Steel-Slate (#64748B)
/// - Host Mode: Warm Amber / Gold (#F59E0B) — broadcasting this PC
/// - Guest Mode: Electric Cyan / Sky (#06B6D4) — viewing/controlling remote PC
[[nodiscard]] ModePalette paletteForMode(session::AppMode mode) noexcept;

/// Computes Euclidean RGB distance between two colors (for automated contrast/distinction checks).
[[nodiscard]] float colorDistanceRgb(RgbaColor a, RgbaColor b) noexcept;

/// Applies RemotePlay's dark-mode-first ImGui style & DPI-scaled crisp typography to the active
/// ImGui context.
void applyRemotePlayDarkTheme(float dpiScale = 1.0F);

} // namespace remoteplay::ui
