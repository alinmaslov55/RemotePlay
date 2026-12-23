#include "remoteplay/ui/UnifiedAppShell.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"
#include "remoteplay/media/CaptureTargets.hpp"
#include "remoteplay/protocol/LanDiscoveryProtocol.hpp"
#include "remoteplay/ui/SdlDxgiOverlayHost.hpp"
#include "remoteplay/ui/UiTheme.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>
#endif

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_sdl3.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {

namespace {

[[nodiscard]] ImVec4 toImVec4(RgbaColor c) noexcept {
    return ImVec4(c.r, c.g, c.b, c.a);
}

[[nodiscard]] const char* qualityTierLabel(core::QualityTier t) noexcept {
    switch (t) {
    case core::QualityTier::BitExactLossless:
        return "Tier 1: Bit-Exact Lossless (QP=0, 4:4:4)";
    case core::QualityTier::VisuallyLossless:
        return "Tier 2: Visually Lossless (10-bit 4:4:4)";
    case core::QualityTier::ConstrainedHighFidelity:
        return "Tier 3: Constrained High-Fidelity (WAN)";
    }
    return "Unknown";
}

[[nodiscard]] float calcButtonWidth(const char* label) noexcept {
    const ImGuiStyle& st = ImGui::GetStyle();
    return ImGui::CalcTextSize(label).x + (st.FramePadding.x * 2.0F);
}

[[nodiscard]] float calcSmallButtonWidth(const char* label) noexcept {
    const ImGuiStyle& st = ImGui::GetStyle();
    return ImGui::CalcTextSize(label).x + (st.FramePadding.x * 2.0F);
}

void pushHeadingFont(bool& pushed) noexcept {
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts != nullptr && io.Fonts->Fonts.Size > 1 && io.Fonts->Fonts[1] != nullptr) {
        ImGui::PushFont(io.Fonts->Fonts[1]);
        pushed = true;
    } else {
        pushed = false;
    }
}

void pushMonoCodeFont(bool& pushed) noexcept {
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts != nullptr && io.Fonts->Fonts.Size > 2 && io.Fonts->Fonts[2] != nullptr) {
        ImGui::PushFont(io.Fonts->Fonts[2]);
        pushed = true;
    } else {
        pushed = false;
    }
}

void popFontIf(bool pushed) noexcept {
    if (pushed) {
        ImGui::PopFont();
    }
}

} // namespace

struct UnifiedAppShell::Impl {
    UnifiedShellOptions options{};
    std::shared_ptr<UiStateBridge> bridge{};
    std::unique_ptr<ISystemTray> tray{};

    SDL_Window* window{nullptr};
    bool sdlVideoInitialized{false};
    bool windowVisible{false};
    bool quitRequested{false};
    bool settingsDrawerOpen{false};
    bool initialized{false};
    bool activeStreamingMode{false};
    float dpiScale{1.0F};
    std::int64_t lastLauncherRenderUs{0};
    ExternalEventCallback externalEventCb{};

#ifdef _WIN32
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice{};
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dContext{};
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain{};
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> mainRtv{};
#endif

    ImGuiContext* imguiContext{nullptr};
    bool imguiSdlInit{false};
    bool imguiDx11Init{false};

    std::uint32_t pendingResizeW{0U};
    std::uint32_t pendingResizeH{0U};
    float pendingDpiScale{0.0F};
    double startupMs{0.0};
    std::uint64_t renderedFrames{0U};

    // Equalized card height hints (updated from auto-sized content each frame)
    float prevIdleCardHeight{0.0F};
    float prevHostTopRowHeight{0.0F};

    // UI-thread local snapshot & form buffers (never accessed by background threads)
    UiStateSnapshot snapshot{};
    core::AppConfig draftConfig{};
    bool draftMinimizeToTray{true};
    bool draftInitialized{false};

    std::array<char, 128> hostAddrInput{"127.0.0.1"};
    std::array<char, 16> hostPortInput{"48910"};
    std::array<char, 24> pairingCodeInput{""};
    std::array<char, 64> killSwitchChordInput{"Ctrl+Alt+Shift+Pause"};

    std::uint64_t activeApprovalRequestId{0U};
    int approvalPresetIndex{0};
    bool approvalAlwaysTrust{false};
    std::int64_t copiedFeedbackUntilUs{0};

    [[nodiscard]] float s(float logicalPx) const noexcept {
        return std::round(logicalPx * dpiScale);
    }

#ifdef _WIN32
    void releaseRenderTarget() noexcept {
        if (d3dContext) {
            d3dContext->OMSetRenderTargets(0, nullptr, nullptr);
        }
        mainRtv.Reset();
    }

    [[nodiscard]] core::Status createRenderTarget() {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
        HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
        if (FAILED(hr) || !backBuffer) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "IDXGISwapChain::GetBuffer failed");
        }
        hr = d3dDevice->CreateRenderTargetView(backBuffer.Get(), nullptr, &mainRtv);
        if (FAILED(hr) || !mainRtv) {
            return core::makeError(core::ErrorCode::RendererError, "CreateRenderTargetView failed");
        }
        return {};
    }

    [[nodiscard]] core::Status initializeD3D11(HWND hwnd, std::uint32_t w, std::uint32_t h) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL createdLevel{};
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2U,
                                       D3D11_SDK_VERSION, &d3dDevice, &createdLevel, &d3dContext);
        if (FAILED(hr) || !d3dDevice || !d3dContext) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2U, D3D11_SDK_VERSION,
                                   &d3dDevice, &createdLevel, &d3dContext);
            if (FAILED(hr) || !d3dDevice || !d3dContext) {
                return core::makeError(core::ErrorCode::RendererError,
                                       "D3D11CreateDevice failed for UnifiedAppShell");
            }
        }

        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
        if (FAILED(d3dDevice.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
            FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "Failed to acquire IDXGIFactory2 for UnifiedAppShell");
        }

        DXGI_SWAP_CHAIN_DESC1 scDesc{};
        scDesc.Width = w > 0U ? w : 1180U;
        scDesc.Height = h > 0U ? h : 760U;
        scDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scDesc.SampleDesc.Count = 1U;
        scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scDesc.BufferCount = 2U;
        scDesc.Scaling = DXGI_SCALING_STRETCH;
        scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        hr = factory->CreateSwapChainForHwnd(d3dDevice.Get(), hwnd, &scDesc, nullptr, nullptr,
                                             &swapChain);
        if (FAILED(hr) || !swapChain) {
            return core::makeError(core::ErrorCode::RendererError,
                                   "CreateSwapChainForHwnd(FLIP_DISCARD) failed");
        }
        (void)factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        return createRenderTarget();
    }
#endif

    void pushCommand(UiCommand cmd) noexcept {
        if (bridge) {
            (void)bridge->pushCommand(std::move(cmd));
        }
    }

    void handleTrayAction(TrayAction action) noexcept {
        UiCommand cmd{};
        switch (action) {
        case TrayAction::ShowOrRestore:
            cmd.kind = UiCommandKind::ShowMainWindow;
            break;
        case TrayAction::HideToTray:
            cmd.kind = UiCommandKind::HideToTray;
            break;
        case TrayAction::SwitchToHost:
            cmd.kind = UiCommandKind::SwitchToHost;
            break;
        case TrayAction::SwitchToGuest:
            cmd.kind = UiCommandKind::SwitchToGuest;
            break;
        case TrayAction::SwitchToIdle:
            cmd.kind = UiCommandKind::SwitchToIdle;
            break;
        case TrayAction::EmergencyKillSwitchOrDisconnect:
            cmd.kind = (snapshot.mode == session::AppMode::Host)
                           ? UiCommandKind::TriggerEmergencyKillSwitch
                           : UiCommandKind::DisconnectSession;
            break;
        case TrayAction::TerminateAllSessions:
            cmd.kind = UiCommandKind::TerminateAllSessions;
            break;
        case TrayAction::ExitApplication:
            cmd.kind = UiCommandKind::QuitApplication;
            break;
        }
        pushCommand(std::move(cmd));
    }

    void drawHeaderBar(const ModePalette& pal, float width) {
        // Unmistakable mode-colored accent stripe across the very top edge
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const float stripeH = std::max(3.0F, s(3.5F));
        dl->AddRectFilled(winPos, ImVec2(winPos.x + width, winPos.y + stripeH),
                          ImGui::ColorConvertFloat4ToU32(toImVec4(pal.accent)));

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + stripeH + s(2.0F));

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(14.0F), s(10.0F)));
        ImGui::BeginChild("##TopHeader", ImVec2(0.0F, 0.0F),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        const ImGuiStyle& st = ImGui::GetStyle();
        const float spacing = s(8.0F);

        // Brand + Mode Badge
        ImGui::AlignTextToFramePadding();
        bool pushedHeading = false;
        pushHeadingFont(pushedHeading);
        ImGui::TextUnformatted("RemotePlay");
        popFontIf(pushedHeading);

        ImGui::SameLine(0.0F, s(10.0F));
        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(pal.badgeText));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, s(12.0F));
        ImGui::Button(pal.badgeLabel.data());
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);

        // Segmented Host / Guest / Idle Mode Switcher
        ImGui::SameLine(0.0F, s(20.0F));
        auto drawModeBtn = [&](const char* label, session::AppMode targetMode, UiCommandKind kind) {
            const bool active = (snapshot.mode == targetMode);
            const auto targetPal = paletteForMode(targetMode);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(targetPal.accent));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(targetPal.accentHover));
                ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(targetPal.badgeText));
            }
            if (ImGui::Button(label)) {
                UiCommand cmd{};
                cmd.kind = kind;
                pushCommand(std::move(cmd));
            }
            if (active) {
                ImGui::PopStyleColor(3);
            }
        };

        drawModeBtn("Host Mode", session::AppMode::Host, UiCommandKind::SwitchToHost);
        ImGui::SameLine(0.0F, s(6.0F));
        drawModeBtn("Guest Mode", session::AppMode::Guest, UiCommandKind::SwitchToGuest);
        ImGui::SameLine(0.0F, s(6.0F));
        drawModeBtn("Idle", session::AppMode::Idle, UiCommandKind::SwitchToIdle);

        // Exact dynamic right-alignment so Settings & Tray NEVER clip off-screen at any DPI/width
        const char* settingsLabel = settingsDrawerOpen ? "Close Settings" : "Settings";
        const bool showTrayBtn = (tray && tray->isActive());
        const float settingsW = calcButtonWidth(settingsLabel);
        const float trayW = showTrayBtn ? (calcButtonWidth("Tray") + spacing) : 0.0F;

        const std::string fullIdLabel =
            snapshot.deviceName + "  [" + snapshot.visualFingerprint + "]";
        const std::string shortIdLabel = "[" + snapshot.visualFingerprint + "]";

        const float fullIdW = calcButtonWidth(fullIdLabel.c_str());
        const float shortIdW = calcButtonWidth(shortIdLabel.c_str());

        const float contentRightEdge = ImGui::GetWindowWidth() - st.WindowPadding.x;
        const float leftCursorEnd = ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x;
        const float availRight = contentRightEdge - leftCursorEnd - s(16.0F);

        const float fullRightTotal = fullIdW + spacing + settingsW + trayW;
        const float shortRightTotal = shortIdW + spacing + settingsW + trayW;

        const std::string* chosenIdLabel = &fullIdLabel;
        float rightTotal = fullRightTotal;
        bool wrapToSecondRow = false;

        if (fullRightTotal <= availRight) {
            chosenIdLabel = &fullIdLabel;
            rightTotal = fullRightTotal;
        } else if (shortRightTotal <= availRight) {
            chosenIdLabel = &shortIdLabel;
            rightTotal = shortRightTotal;
        } else {
            chosenIdLabel = &fullIdLabel;
            rightTotal = fullRightTotal;
            wrapToSecondRow = true;
        }

        if (!wrapToSecondRow) {
            const float targetX = std::max(leftCursorEnd + s(12.0F), contentRightEdge - rightTotal);
            ImGui::SameLine(targetX);
        } else {
            ImGui::Spacing();
        }

        if (ImGui::Button(chosenIdLabel->c_str())) {
            ImGui::SetClipboardText(snapshot.visualFingerprint.c_str());
        }
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::Text("Device: %s", snapshot.deviceName.c_str());
            ImGui::Text("Visual Fingerprint (Click to Copy): %s",
                        snapshot.visualFingerprint.c_str());
            if (!snapshot.dtlsFingerprintSha256.empty()) {
                ImGui::Text("DTLS/TLS SHA-256: %s", snapshot.dtlsFingerprintSha256.c_str());
            }
            ImGui::Text("Profile: %s  |  Version: %.*s", snapshot.profileName.c_str(),
                        static_cast<int>(core::versionString().size()),
                        core::versionString().data());
            ImGui::EndTooltip();
        }

        ImGui::SameLine(0.0F, spacing);
        if (settingsDrawerOpen) {
            ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(pal.accent));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(pal.accentHover));
            ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(pal.badgeText));
        }
        if (ImGui::Button(settingsLabel)) {
            settingsDrawerOpen = !settingsDrawerOpen;
        }
        if (settingsDrawerOpen) {
            ImGui::PopStyleColor(3);
        }

        if (showTrayBtn) {
            ImGui::SameLine(0.0F, spacing);
            if (ImGui::Button("Tray")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::HideToTray;
                pushCommand(std::move(cmd));
            }
        }

        (void)st;
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    void drawIdleWorkspace() {
        const auto hostPal = paletteForMode(session::AppMode::Host);
        const auto guestPal = paletteForMode(session::AppMode::Guest);

        ImGui::Spacing();
        bool pushedHeading = false;
        pushHeadingFont(pushedHeading);
        ImGui::TextUnformatted("Select Operating Mode");
        popFontIf(pushedHeading);
        ImGui::TextDisabled("Single unified executable with strict Host / Guest engine isolation.");
        ImGui::Spacing();
        ImGui::Spacing();

        const float minCardH = std::max(s(220.0F), prevIdleCardHeight);
        float maxMeasuredH = 0.0F;

        const bool narrowLayout = (ImGui::GetContentRegionAvail().x < s(680.0F));
        const int cols = narrowLayout ? 1 : 2;

        if (ImGui::BeginTable("##IdleModeCards", cols, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();

            // Host launch card (Amber)
            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(hostPal.accentSoftBg));
            ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(hostPal.accentBorder));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(20.0F), s(18.0F)));
            ImGui::BeginChild("##IdleHostCard", ImVec2(0.0F, 0.0F),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

            pushHeadingFont(pushedHeading);
            ImGui::TextColored(toImVec4(hostPal.accent), "HOST MODE");
            popFontIf(pushedHeading);
            ImGui::Spacing();
            ImGui::TextWrapped(
                "Stream this PC with zero-copy DXGI / WGC capture, 4:4:4 10-bit / Bit-Exact "
                "Lossless hardware encoding (NVENC / AMF / QSV), and single-use pairing codes.");
            ImGui::Spacing();
            ImGui::BulletText("DPAPI-protected Ed25519 identity & DTLS cert pinning");
            ImGui::BulletText("Per-Guest live permission engine & Emergency Kill Switch");
            ImGui::BulletText("Background System Tray readiness with 0%% idle GPU cost");
            ImGui::Spacing();
            ImGui::Spacing();

            ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(hostPal.accent));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(hostPal.accentHover));
            ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(hostPal.badgeText));
            if (ImGui::Button("Start Host Mode", ImVec2(s(200.0F), s(38.0F)))) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::SwitchToHost;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(3);

            const float hostH = ImGui::GetCursorPosY() + s(18.0F);
            maxMeasuredH = std::max(maxMeasuredH, hostH);
            if (!narrowLayout && (minCardH - hostH) > (ImGui::GetStyle().ItemSpacing.y + 1.0F)) {
                ImGui::Dummy(ImVec2(0.0F, minCardH - hostH - ImGui::GetStyle().ItemSpacing.y));
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);

            // Guest launch card (Cyan)
            if (narrowLayout) {
                ImGui::TableNextRow();
            }
            ImGui::TableNextColumn();
            ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(guestPal.accentSoftBg));
            ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(guestPal.accentBorder));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(s(20.0F), s(18.0F)));
            ImGui::BeginChild("##IdleGuestCard", ImVec2(0.0F, 0.0F),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

            pushHeadingFont(pushedHeading);
            ImGui::TextColored(toImVec4(guestPal.accent), "GUEST MODE");
            popFontIf(pushedHeading);
            ImGui::Spacing();
            ImGui::TextWrapped(
                "Auto-discover LAN Hosts with zero IP typing or pair securely using an "
                "8-character single-use code for ultra-low-latency streaming.");
            ImGui::Spacing();
            ImGui::BulletText("Hardware D3D11VA / NVDEC 4:4:4 & HDR10 passthrough");
            ImGui::BulletText("Direct3D 11 Flip-Model VRR / ALLOW_TEARING presentation");
            ImGui::BulletText("1000 Hz+ raw mouse input & sub-15 ms WASAPI audio sync");
            ImGui::Spacing();
            ImGui::Spacing();

            ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(guestPal.accent));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(guestPal.accentHover));
            ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(guestPal.badgeText));
            if (ImGui::Button("Enter Guest Mode", ImVec2(s(200.0F), s(38.0F)))) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::SwitchToGuest;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(3);

            const float guestH = ImGui::GetCursorPosY() + s(18.0F);
            maxMeasuredH = std::max(maxMeasuredH, guestH);
            if (!narrowLayout && (minCardH - guestH) > (ImGui::GetStyle().ItemSpacing.y + 1.0F)) {
                ImGui::Dummy(ImVec2(0.0F, minCardH - guestH - ImGui::GetStyle().ItemSpacing.y));
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);

            ImGui::EndTable();
        }
        prevIdleCardHeight = maxMeasuredH;
    }

    void drawHostWorkspace(const ModePalette& pal) {
        const std::int64_t nowUs = core::nowUs();
        const bool isGuestConnected =
            snapshot.hostOnline && (snapshot.sessionState == protocol::SessionState::Handshaking ||
                                    snapshot.sessionState == protocol::SessionState::Negotiating ||
                                    snapshot.sessionState == protocol::SessionState::Streaming ||
                                    snapshot.sessionState == protocol::SessionState::Reconnecting ||
                                    !snapshot.activeGuestName.empty());

        // 1. Amber Host Control Center Hero Banner (auto-height, zero scrollbars)
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(pal.accentSoftBg));
        ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(pal.accentBorder));
        ImGui::BeginChild("##HostBanner", ImVec2(0.0F, 0.0F),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        bool pushedHeading = false;
        ImGui::AlignTextToFramePadding();
        pushHeadingFont(pushedHeading);
        ImGui::TextColored(toImVec4(pal.accent), "%.*s", static_cast<int>(pal.bannerTitle.size()),
                           pal.bannerTitle.data());
        popFontIf(pushedHeading);

        ImGui::SameLine(0.0F, s(12.0F));
        ImGui::TextDisabled("|  %s", snapshot.hostOnline
                                         ? protocol::sessionStateName(snapshot.sessionState).data()
                                         : "Offline");

        ImGui::SameLine(0.0F, s(18.0F));
        if (snapshot.hostOnline) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14F, 0.52F, 0.28F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.66F, 0.24F, 0.16F, 1.0F));
            if (ImGui::Button("ONLINE (Go Offline)")) {
                snapshot.hostOnline = false;
                snapshot.sessionState = protocol::SessionState::Idle;
                UiCommand cmd{};
                cmd.kind = UiCommandKind::SetHostOnline;
                cmd.flag = false;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.32F, 0.34F, 0.40F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(pal.accent));
            if (ImGui::Button("OFFLINE (Go Online)")) {
                snapshot.hostOnline = true;
                UiCommand cmd{};
                cmd.kind = UiCommandKind::SetHostOnline;
                cmd.flag = true;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);
        }

        const float approvalCheckW =
            ImGui::CalcTextSize("Require Connection Approval").x + s(34.0F);
        if (ImGui::GetContentRegionAvail().x > approvalCheckW + s(24.0F)) {
            ImGui::SameLine(0.0F, s(16.0F));
        }
        bool requireApproval = !snapshot.hostAllowUnattendedTrusted;
        if (ImGui::Checkbox("Require Connection Approval", &requireApproval)) {
            snapshot.hostAllowUnattendedTrusted = !requireApproval;
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SetAllowUnattendedTrusted;
            cmd.flag = snapshot.hostAllowUnattendedTrusted;
            pushCommand(std::move(cmd));
        }

        ImGui::Spacing();
        if (snapshot.hostOnline) {
            const char* capBackendLabel = (snapshot.hostActiveCaptureBackend ==
                                           media::VideoCaptureBackend::WindowsGraphicsCapture)
                                              ? "WGC (Zero-Copy)"
                                              : "DXGI Desktop Duplication";
            ImGui::TextWrapped(
                "TLS 1.3 Port: %u   |   Capture: %s (Monitor %u)   |   Active Guest: %s",
                snapshot.hostSignalingPort, capBackendLabel, snapshot.hostActiveMonitorIndex,
                isGuestConnected
                    ? (snapshot.activeGuestName.empty() ? "Connecting..."
                                                        : snapshot.activeGuestName.c_str())
                    : "None (Ready)");
        } else {
            ImGui::TextDisabled("Host is OFFLINE — 0 listening sockets, capture devices, or "
                                "encoder handles active.");
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);

        ImGui::Spacing();

        // 2. Capture Source Bar (auto-height, responsive combo width)
        ImGui::BeginChild("##HostCaptureSourceBar", ImVec2(0.0F, 0.0F),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(toImVec4(pal.accent), "Capture Source");
        ImGui::SameLine(0.0F, s(12.0F));

        std::string currentSourceLabel =
            "Monitor " + std::to_string(snapshot.hostActiveMonitorIndex);
        if (snapshot.hostActiveWindowHandle.valid()) {
            currentSourceLabel = "Window";
            for (const auto& w : snapshot.hostWindows) {
                if (w.handle.ptr == snapshot.hostActiveWindowHandle.ptr) {
                    currentSourceLabel = "Window: " + w.title;
                    break;
                }
            }
        } else {
            for (const auto& m : snapshot.hostMonitors) {
                if (m.monitorIndex == snapshot.hostActiveMonitorIndex) {
                    currentSourceLabel = "Monitor " + std::to_string(m.monitorIndex) + ": " +
                                         std::to_string(m.width) + "x" + std::to_string(m.height) +
                                         "@" + std::to_string(m.refreshRateHz) + "Hz" +
                                         (m.hdrEnabled ? " [HDR]" : "");
                    break;
                }
            }
        }

        const float refreshBtnW = calcButtonWidth("Refresh Sources") + s(12.0F);
        const float switchTextW = (snapshot.hostLastCaptureSwitchMs > 0.0) ? s(145.0F) : 0.0F;
        const float comboW = std::clamp(
            ImGui::GetContentRegionAvail().x - refreshBtnW - switchTextW, s(220.0F), s(520.0F));

        ImGui::SetNextItemWidth(comboW);
        if (ImGui::BeginCombo("##CaptureSourceCombo", currentSourceLabel.c_str())) {
            for (const auto& m : snapshot.hostMonitors) {
                const std::string itemLbl =
                    "Monitor " + std::to_string(m.monitorIndex) + " (" + std::to_string(m.width) +
                    "x" + std::to_string(m.height) + "@" + std::to_string(m.refreshRateHz) + "Hz" +
                    (m.hdrEnabled ? " HDR" : "") + ") — " + m.adapterName;
                const bool selected = !snapshot.hostActiveWindowHandle.valid() &&
                                      (m.monitorIndex == snapshot.hostActiveMonitorIndex);
                if (ImGui::Selectable(itemLbl.c_str(), selected)) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::SelectCaptureTarget;
                    cmd.monitorIndex = m.monitorIndex;
                    cmd.captureBackend = snapshot.config.host.preferWgcCapture
                                             ? media::VideoCaptureBackend::WindowsGraphicsCapture
                                             : media::VideoCaptureBackend::Auto;
                    pushCommand(std::move(cmd));
                }
            }
            if (!snapshot.hostWindows.empty()) {
                ImGui::Separator();
                for (const auto& w : snapshot.hostWindows) {
                    const std::string itemLbl = "Window: " + w.title + " [" + w.processName + " " +
                                                std::to_string(w.width) + "x" +
                                                std::to_string(w.height) + "]";
                    const bool selected = (w.handle.ptr == snapshot.hostActiveWindowHandle.ptr);
                    if (ImGui::Selectable(itemLbl.c_str(), selected)) {
                        UiCommand cmd{};
                        cmd.kind = UiCommandKind::SelectCaptureTarget;
                        cmd.targetWindow = w.handle;
                        cmd.captureBackend = media::VideoCaptureBackend::WindowsGraphicsCapture;
                        pushCommand(std::move(cmd));
                    }
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine(0.0F, s(8.0F));
        if (ImGui::Button("Refresh Sources")) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::RefreshCaptureTargets;
            pushCommand(std::move(cmd));
        }
        if (snapshot.hostLastCaptureSwitchMs > 0.0) {
            ImGui::SameLine(0.0F, s(12.0F));
            ImGui::TextDisabled("Last switch: %.1f ms", snapshot.hostLastCaptureSwitchMs);
        }
        ImGui::EndChild();

        ImGui::Spacing();

        // 3. Top Control Row: Pairing Card + Emergency Safety & Kill Switch (auto-sized, equalized)
        const bool narrowTopRow = (ImGui::GetContentRegionAvail().x < s(740.0F));
        const int topCols = narrowTopRow ? 1 : 2;
        const float minTopH = std::max(s(128.0F), prevHostTopRowHeight);
        float maxTopH = 0.0F;

        if (ImGui::BeginTable("##HostTopCards", topCols, ImGuiTableFlags_SizingStretchSame)) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::BeginChild("##HostPairingCard", ImVec2(0.0F, 0.0F),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::TextColored(toImVec4(pal.accent), "Single-Use Pairing Code (5-Min TTL)");
            ImGui::Separator();
            ImGui::Spacing();

            if (!snapshot.hostOnline) {
                ImGui::TextDisabled("Go Online to generate or accept pairing codes.");
            } else if (!snapshot.activePairingCode.empty()) {
                const double remainSec =
                    std::max(0.0, static_cast<double>(snapshot.pairingExpiresAtUs - nowUs) / 1e6);
                const double totalSec =
                    std::max(1.0, static_cast<double>(snapshot.pairingExpiresAtUs -
                                                      snapshot.pairingCreatedAtUs) /
                                      1e6);
                const float frac = static_cast<float>(std::clamp(remainSec / totalSec, 0.0, 1.0));

                bool pushedCode = false;
                pushMonoCodeFont(pushedCode);
                ImGui::TextUnformatted(snapshot.activePairingCode.c_str());
                popFontIf(pushedCode);
                ImGui::SameLine(0.0F, s(14.0F));
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("%.0f s left  |  %u tries", remainSec,
                                    snapshot.pairingRemainingAttempts);

                ImGui::PushStyleColor(ImGuiCol_PlotHistogram, toImVec4(pal.accent));
                ImGui::ProgressBar(frac, ImVec2(-FLT_MIN, s(6.0F)), "");
                ImGui::PopStyleColor();
                ImGui::Spacing();

                const bool showCopied = (nowUs < copiedFeedbackUntilUs);
                if (ImGui::Button(showCopied ? "Copied!" : "Copy Code")) {
                    ImGui::SetClipboardText(snapshot.activePairingCode.c_str());
                    copiedFeedbackUntilUs = nowUs + 2'000'000LL;
                }
                ImGui::SameLine(0.0F, s(8.0F));
                if (ImGui::Button("Regenerate")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::RegeneratePairingCode;
                    pushCommand(std::move(cmd));
                }
                ImGui::SameLine(0.0F, s(8.0F));
                if (ImGui::Button("Invalidate")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::InvalidatePairingCode;
                    pushCommand(std::move(cmd));
                }
            } else {
                ImGui::TextDisabled("No active pairing code.");
                ImGui::Spacing();
                if (ImGui::Button("Generate Pairing Code")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::RegeneratePairingCode;
                    pushCommand(std::move(cmd));
                }
            }

            const float pairH = ImGui::GetCursorPosY() + s(14.0F);
            maxTopH = std::max(maxTopH, pairH);
            if (!narrowTopRow && (minTopH - pairH) > (ImGui::GetStyle().ItemSpacing.y + 1.0F)) {
                ImGui::Dummy(ImVec2(0.0F, minTopH - pairH - ImGui::GetStyle().ItemSpacing.y));
            }
            ImGui::EndChild();

            if (narrowTopRow) {
                ImGui::TableNextRow();
            }
            ImGui::TableNextColumn();
            ImGui::BeginChild("##HostSafetyCard", ImVec2(0.0F, 0.0F),
                              ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            ImGui::TextColored(ImVec4(0.96F, 0.36F, 0.36F, 1.0F),
                               "Emergency Kill Switch & Session Cutoff");
            ImGui::Separator();
            ImGui::Spacing();

            if (snapshot.emergencyInputKilled) {
                ImGui::TextColored(ImVec4(0.95F, 0.28F, 0.28F, 1.0F), "REMOTE INPUT DISABLED (%s)",
                                   snapshot.config.host.killSwitchChord.c_str());
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14F, 0.56F, 0.28F, 1.0F));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18F, 0.68F, 0.34F, 1.0F));
                if (ImGui::Button("Resume Remote Input")) {
                    snapshot.emergencyInputKilled = false;
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::ResumeRemoteInput;
                    pushCommand(std::move(cmd));
                }
                ImGui::PopStyleColor(2);
            } else {
                ImGui::TextDisabled("Global Hotkey: %s",
                                    snapshot.config.host.killSwitchChord.c_str());
                ImGui::Spacing();
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.78F, 0.14F, 0.16F, 1.0F));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90F, 0.20F, 0.22F, 1.0F));
                if (ImGui::Button("EMERGENCY DISABLE INPUT")) {
                    snapshot.emergencyInputKilled = true;
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::TriggerEmergencyKillSwitch;
                    pushCommand(std::move(cmd));
                }
                ImGui::PopStyleColor(2);
            }

            const float termBtnW = calcButtonWidth("Terminate All Sessions") + s(12.0F);
            if (ImGui::GetContentRegionAvail().x > termBtnW) {
                ImGui::SameLine(0.0F, s(8.0F));
            }
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55F, 0.10F, 0.12F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72F, 0.16F, 0.18F, 1.0F));
            if (ImGui::Button("Terminate All Sessions")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::TerminateAllSessions;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);

            const float safetyH = ImGui::GetCursorPosY() + s(14.0F);
            maxTopH = std::max(maxTopH, safetyH);
            if (!narrowTopRow && (minTopH - safetyH) > (ImGui::GetStyle().ItemSpacing.y + 1.0F)) {
                ImGui::Dummy(ImVec2(0.0F, minTopH - safetyH - ImGui::GetStyle().ItemSpacing.y));
            }
            ImGui::EndChild();
            ImGui::EndTable();
        }
        prevHostTopRowHeight = maxTopH;

        ImGui::Spacing();

        // 4. Active Guest Card & Live Per-Guest Permissions (auto-height, zero clipping)
        ImGui::BeginChild("##HostActiveGuestCard", ImVec2(0.0F, 0.0F),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        if (isGuestConnected) {
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(toImVec4(pal.accent), "Active Guest: %s",
                               snapshot.activeGuestName.empty() ? "Connected Guest"
                                                                : snapshot.activeGuestName.c_str());
            if (!snapshot.hostActiveGuestVisualFingerprint.empty()) {
                ImGui::SameLine(0.0F, s(10.0F));
                ImGui::TextDisabled("[%s]", snapshot.hostActiveGuestVisualFingerprint.c_str());
            }

            ImGui::SameLine(0.0F, s(12.0F));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20F, 0.25F, 0.34F, 1.0F));
            ImGui::SmallButton(("Slot P" + std::to_string(snapshot.hostActiveGuestSlot)).c_str());
            ImGui::PopStyleColor();

            ImGui::SameLine(0.0F, s(6.0F));
            ImVec4 routeCol(0.45F, 0.48F, 0.54F, 1.0F);
            if (snapshot.hostTransportRoute == host::TransportRouteKind::DirectLanP2P) {
                routeCol = ImVec4(0.14F, 0.56F, 0.32F, 1.0F);
            } else if (snapshot.hostTransportRoute == host::TransportRouteKind::DirectWanP2P) {
                routeCol = ImVec4(0.12F, 0.52F, 0.68F, 1.0F);
            } else if (snapshot.hostTransportRoute == host::TransportRouteKind::TurnRelay) {
                routeCol = ImVec4(0.74F, 0.44F, 0.12F, 1.0F);
            }
            ImGui::PushStyleColor(ImGuiCol_Button, routeCol);
            const auto routeName = host::transportRouteKindName(snapshot.hostTransportRoute);
            ImGui::SmallButton(std::string(routeName).c_str());
            ImGui::PopStyleColor();

            if (snapshot.hostSessionStartedAtUs > 0 && nowUs >= snapshot.hostSessionStartedAtUs) {
                const auto totalSec =
                    static_cast<std::uint64_t>((nowUs - snapshot.hostSessionStartedAtUs) / 1e6);
                const std::uint64_t hrs = totalSec / 3600U;
                const std::uint64_t mins = (totalSec % 3600U) / 60U;
                const std::uint64_t secs = totalSec % 60U;
                ImGui::SameLine(0.0F, s(12.0F));
                if (hrs > 0U) {
                    ImGui::Text("Timer: %02llu:%02llu:%02llu", static_cast<unsigned long long>(hrs),
                                static_cast<unsigned long long>(mins),
                                static_cast<unsigned long long>(secs));
                } else {
                    ImGui::Text("Timer: %02llu:%02llu", static_cast<unsigned long long>(mins),
                                static_cast<unsigned long long>(secs));
                }
            }

            ImGui::SameLine(0.0F, s(16.0F));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76F, 0.16F, 0.18F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90F, 0.22F, 0.24F, 1.0F));
            if (ImGui::SmallButton("Terminate Connection")) {
                snapshot.activeGuestName.clear();
                snapshot.activeGuestDeviceId = core::DeviceId{};
                snapshot.hostSessionStartedAtUs = 0;
                snapshot.sessionState = protocol::SessionState::DiscoveringOrSignaling;
                UiCommand cmd{};
                cmd.kind = UiCommandKind::DisconnectActiveGuest;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);

            ImGui::Separator();
            const double mbps = static_cast<double>(snapshot.bitrateKbps) / 1000.0;
            ImGui::TextWrapped(
                "Codec: %s  |  FPS: %.1f  |  RTT: %u ms  |  Bitrate: %.2f Mbps  |  Frames: %llu "
                "(Drops: %llu)  |  Audio: %llu  |  Blocked Input: %llu",
                snapshot.activeCodecSummary.empty() ? "Negotiating..."
                                                    : snapshot.activeCodecSummary.c_str(),
                snapshot.fps, snapshot.hostRttMs, mbps,
                static_cast<unsigned long long>(snapshot.hostFramesEncoded),
                static_cast<unsigned long long>(snapshot.droppedFrames),
                static_cast<unsigned long long>(snapshot.hostAudioFramesSent),
                static_cast<unsigned long long>(snapshot.hostInputPacketsDropped));
        } else {
            ImGui::TextColored(toImVec4(pal.accent), "Active Guest: None Connected");
            ImGui::SameLine(0.0F, s(12.0F));
            ImGui::TextDisabled(
                snapshot.hostOnline
                    ? "(Configure default session permissions below or await incoming request)"
                    : "(Host Offline)");
            ImGui::Separator();
        }

        const std::uint32_t activeMask =
            (isGuestConnected || snapshot.hostActivePermissionsMask != 0U)
                ? snapshot.hostActivePermissionsMask
                : snapshot.config.host.defaultPermissions.raw();
        core::PermissionFlags permFlags(activeMask);
        ImGui::Spacing();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(isGuestConnected ? "Live Per-Guest Permissions:"
                                                : "Default New-Guest Permissions:");
        ImGui::SameLine(0.0F, s(12.0F));
        auto emitPermUpdate = [&](core::PermissionFlags nextFlags) {
            snapshot.hostActivePermissionsMask = nextFlags.raw();
            snapshot.config.host.defaultPermissions = nextFlags;
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SetGuestPermissions;
            cmd.targetDeviceId = snapshot.activeGuestDeviceId;
            cmd.permissionMask = nextFlags.raw();
            pushCommand(std::move(cmd));
        };
        if (ImGui::SmallButton("Co-Op")) {
            emitPermUpdate(core::PermissionFlags::coOpGaming());
        }
        ImGui::SameLine(0.0F, s(6.0F));
        if (ImGui::SmallButton("Spectator")) {
            emitPermUpdate(core::PermissionFlags::spectatorOnly());
        }
        ImGui::SameLine(0.0F, s(6.0F));
        if (ImGui::SmallButton("Full Control")) {
            emitPermUpdate(core::PermissionFlags::fullRemoteGaming());
        }
        ImGui::SameLine(0.0F, s(6.0F));
        if (ImGui::SmallButton("Remote Admin")) {
            emitPermUpdate(core::PermissionFlags::remoteAdmin());
        }

        ImGui::Spacing();
        auto permCheckbox = [&](const char* label, core::Permission p, bool sameLineIfFits) {
            const float needed = ImGui::CalcTextSize(label).x + s(38.0F);
            if (sameLineIfFits && ImGui::GetContentRegionAvail().x > needed) {
                ImGui::SameLine(0.0F, s(12.0F));
            }
            bool granted = permFlags.has(p);
            if (ImGui::Checkbox(label, &granted)) {
                core::PermissionFlags updated = permFlags;
                if (granted) {
                    updated.grant(p);
                } else {
                    updated.revoke(p);
                }
                emitPermUpdate(updated);
            }
        };
        permCheckbox("Screen", core::Permission::ViewScreen, false);
        permCheckbox("Audio", core::Permission::Audio, true);
        permCheckbox("Keyboard", core::Permission::Keyboard, true);
        permCheckbox("Mouse", core::Permission::Mouse, true);
        permCheckbox("Gamepad", core::Permission::Gamepad, true);
        permCheckbox("Clipboard", core::Permission::Clipboard, true);
        permCheckbox("Voice", core::Permission::Voice, true);
        ImGui::EndChild();

        ImGui::Spacing();

        // 5. Trusted & Known Devices Management Table (auto-height with minimum fill)
        const float trustedMinH = std::max(s(140.0F), ImGui::GetContentRegionAvail().y);
        ImGui::BeginChild("##HostTrustedCard", ImVec2(0.0F, trustedMinH), ImGuiChildFlags_Borders);
        ImGui::TextColored(toImVec4(pal.accent), "Trusted Guests (%zu)",
                           snapshot.trustedDevices.size());
        ImGui::Separator();
        ImGui::Spacing();

        if (snapshot.trustedDevices.empty()) {
            ImGui::TextDisabled(
                "No trusted Guests paired yet. Paired devices appear here for unattended "
                "reconnect and instant revocation.");
        } else if (ImGui::BeginTable("##TrustedTable", 4,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            const float statusColW = ImGui::CalcTextSize("Connected (Slot P4)").x + s(24.0F);
            const float actionColW = calcSmallButtonWidth("Revoke & Drop") + s(24.0F);
            ImGui::TableSetupColumn("Device Name");
            ImGui::TableSetupColumn("Visual Fingerprint");
            ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, statusColW);
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, actionColW);
            ImGui::TableHeadersRow();

            for (std::size_t i = 0U; i < snapshot.trustedDevices.size(); ++i) {
                const auto& dev = snapshot.trustedDevices[i];
                const bool activeThisDev = isGuestConnected &&
                                           !snapshot.activeGuestDeviceId.isZero() &&
                                           dev.deviceId == snapshot.activeGuestDeviceId;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(dev.deviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(dev.visualFingerprint.c_str());
                ImGui::TableNextColumn();
                if (activeThisDev) {
                    ImGui::TextColored(ImVec4(0.28F, 0.88F, 0.48F, 1.0F), "Connected (Slot P%u)",
                                       snapshot.hostActiveGuestSlot);
                } else {
                    ImGui::TextDisabled("Trusted / Idle");
                }
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("Revoke & Drop")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::RevokeTrustedDevice;
                    cmd.targetDeviceId = dev.deviceId;
                    pushCommand(std::move(cmd));
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
    }

    void drawIncomingApprovalModal() {
        if (!snapshot.pendingApproval.has_value()) {
            activeApprovalRequestId = 0U;
            return;
        }
        const auto& req = *snapshot.pendingApproval;
        constexpr const char* kModalTitle = "Incoming Connection Request##ApprovalModal";
        if (activeApprovalRequestId != req.requestId) {
            activeApprovalRequestId = req.requestId;
            approvalPresetIndex = 0;
            approvalAlwaysTrust = false;
            ImGui::OpenPopup(kModalTitle);
        }

        if (ImGui::BeginPopupModal(kModalTitle, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            const std::int64_t nowUs = core::nowUs();
            const double remainSec =
                std::max(0.0, static_cast<double>(req.expiresAtUs - nowUs) / 1e6);
            const double totalSec =
                std::max(1.0, static_cast<double>(req.expiresAtUs - req.requestedAtUs) / 1e6);

            bool pushedHeading = false;
            pushHeadingFont(pushedHeading);
            ImGui::TextColored(ImVec4(0.95F, 0.68F, 0.16F, 1.0F), "Guest '%s' wants to connect",
                               req.guestName.c_str());
            popFontIf(pushedHeading);

            if (!req.visualFingerprint.empty()) {
                ImGui::Text("Fingerprint: %s", req.visualFingerprint.c_str());
            }
            ImGui::TextDisabled("Trust: %s   |   Expires in %.0f s",
                                req.isTrustedDevice ? "Verified Trusted Device" : "Session Peer",
                                remainSec);
            ImGui::ProgressBar(static_cast<float>(std::clamp(remainSec / totalSec, 0.0, 1.0)),
                               ImVec2(s(380.0F), s(8.0F)), "");

            ImGui::Spacing();
            const char* presetLabels[] = {
                "Co-Op (Screen + Audio + Gamepad)",
                "Spectator Only (Screen + Audio)",
                "Full Control (Screen + Audio + KBM + Gamepad)",
            };
            ImGui::TextDisabled("Initial Permissions");
            ImGui::SetNextItemWidth(s(380.0F));
            ImGui::Combo("##InitialPerms", &approvalPresetIndex, presetLabels, 3);
            ImGui::Checkbox("Allow future connections from trusted devices unattended",
                            &approvalAlwaysTrust);

            ImGui::Spacing();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14F, 0.56F, 0.28F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18F, 0.68F, 0.34F, 1.0F));
            if (ImGui::Button("Approve Connection", ImVec2(s(185.0F), s(34.0F)))) {
                core::PermissionFlags chosen = core::PermissionFlags::coOpGaming();
                if (approvalPresetIndex == 1) {
                    chosen = core::PermissionFlags::spectatorOnly();
                } else if (approvalPresetIndex == 2) {
                    chosen = core::PermissionFlags::fullRemoteGaming();
                }
                UiCommand cmd{};
                cmd.kind = UiCommandKind::ResolveConnectionApproval;
                cmd.requestId = req.requestId;
                cmd.flag = true;
                cmd.secondaryFlag = approvalAlwaysTrust;
                cmd.permissionMask = chosen.raw();
                pushCommand(std::move(cmd));
                snapshot.pendingApproval.reset();
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(2);

            ImGui::SameLine(0.0F, s(10.0F));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.74F, 0.16F, 0.18F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.88F, 0.22F, 0.24F, 1.0F));
            if (ImGui::Button("Reject", ImVec2(s(185.0F), s(34.0F)))) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::ResolveConnectionApproval;
                cmd.requestId = req.requestId;
                cmd.flag = false;
                pushCommand(std::move(cmd));
                snapshot.pendingApproval.reset();
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopStyleColor(2);
            ImGui::EndPopup();
        }
    }

    void drawGuestWorkspace(const ModePalette& pal) {
        // 1. Cyan Hero Banner (auto-height, zero scrollbar)
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(pal.accentSoftBg));
        ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(pal.accentBorder));
        ImGui::BeginChild("##GuestBanner", ImVec2(0.0F, 0.0F),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        bool pushedHeading = false;
        pushHeadingFont(pushedHeading);
        ImGui::TextColored(toImVec4(pal.accent), "%.*s", static_cast<int>(pal.bannerTitle.size()),
                           pal.bannerTitle.data());
        popFontIf(pushedHeading);

        ImGui::SameLine(0.0F, s(12.0F));
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(
            "|  State: %.*s",
            static_cast<int>(protocol::sessionStateName(snapshot.sessionState).size()),
            protocol::sessionStateName(snapshot.sessionState).data());
        ImGui::TextDisabled("%.*s", static_cast<int>(pal.bannerSubtitle.size()),
                            pal.bannerSubtitle.data());

        if (!snapshot.connectedHostName.empty()) {
            ImGui::Spacing();
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Connected Host: %s   |   %s", snapshot.connectedHostName.c_str(),
                        snapshot.activeCodecSummary.c_str());
            ImGui::SameLine(0.0F, s(16.0F));
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.76F, 0.16F, 0.18F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90F, 0.22F, 0.24F, 1.0F));
            if (ImGui::SmallButton("Disconnect")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::DisconnectSession;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);

        ImGui::Spacing();

        // 2. Direct Connect / Pairing Code & Viewport Mode Card (auto-height, clean labeled grid)
        ImGui::BeginChild("##GuestConnectCard", ImVec2(0.0F, 0.0F),
                          ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::TextColored(toImVec4(pal.accent),
                           "Direct LAN Connect, Pairing Code & Stream Viewport");
        ImGui::Separator();
        ImGui::Spacing();

        // Row 1: Crisp 3-column labeled form inputs (Host IP / Port / Pairing Code)
        if (ImGui::BeginTable("##GuestConnectFields", 3, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("HostIpCol", ImGuiTableColumnFlags_WidthStretch, 2.2F);
            ImGui::TableSetupColumn("PortCol", ImGuiTableColumnFlags_WidthStretch, 0.9F);
            ImGui::TableSetupColumn("CodeCol", ImGuiTableColumnFlags_WidthStretch, 1.5F);

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("Host IP / Hostname");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##HostIp", hostAddrInput.data(), hostAddrInput.size());

            ImGui::TableNextColumn();
            ImGui::TextDisabled("Port");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputText("##HostPort", hostPortInput.data(), hostPortInput.size());

            ImGui::TableNextColumn();
            ImGui::TextDisabled("8-Char Pairing Code");
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##PairingCode", "XXXX-XXXX", pairingCodeInput.data(),
                                     pairingCodeInput.size());

            ImGui::EndTable();
        }

        ImGui::Spacing();

        // Row 2: Viewport Mode dropdown (wide enough for full label) + Action CTAs
        int vpMode = static_cast<int>(snapshot.preferredViewportMode);
        const char* vpModes[] = {"Windowed", "Borderless Fullscreen (0-Copy)",
                                 "Exclusive Fullscreen"};
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Viewport Mode");
        ImGui::SameLine(0.0F, s(10.0F));
        const float comboTargetW =
            std::min(ImGui::GetContentRegionAvail().x,
                     ImGui::CalcTextSize("Borderless Fullscreen (0-Copy)").x + s(54.0F));
        ImGui::SetNextItemWidth(comboTargetW);
        if (ImGui::Combo("##ViewportModeCombo", &vpMode, vpModes, 3)) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SetViewportDisplayMode;
            cmd.viewportMode = static_cast<ViewportDisplayMode>(vpMode);
            pushCommand(std::move(cmd));
        }

        const auto parsedPort = static_cast<std::uint16_t>(std::atoi(hostPortInput.data()));
        const float buttonsTotalW =
            calcButtonWidth("Connect Trusted") + calcButtonWidth("Pair with Code") + s(24.0F);
        if (ImGui::GetContentRegionAvail().x > buttonsTotalW) {
            ImGui::SameLine(0.0F, s(14.0F));
        } else {
            ImGui::Spacing();
        }

        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(pal.accentHover));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(pal.badgeText));
        if (ImGui::Button("Connect Trusted")) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::ConnectToHost;
            cmd.hostAddress = hostAddrInput.data();
            cmd.hostPort = parsedPort;
            cmd.pairingCode = pairingCodeInput.data();
            pushCommand(std::move(cmd));
        }
        ImGui::PopStyleColor(3);

        ImGui::SameLine(0.0F, s(8.0F));
        if (ImGui::Button("Pair with Code")) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::PairWithHost;
            cmd.hostAddress = hostAddrInput.data();
            cmd.hostPort = parsedPort;
            cmd.pairingCode = pairingCodeInput.data();
            pushCommand(std::move(cmd));
        }

        ImGui::Spacing();
        ImGui::TextWrapped(
            "Hotkeys — Release Mouse: %s  |  HUD: %s  |  Fullscreen: %s  |  Disconnect: %s",
            snapshot.viewportHotkeys.releaseMouseChord.c_str(),
            snapshot.viewportHotkeys.toggleHudChord.c_str(),
            snapshot.viewportHotkeys.cycleFullscreenChord.c_str(),
            snapshot.viewportHotkeys.disconnectChord.c_str());
        ImGui::EndChild();

        ImGui::Spacing();

        // 3. Saved Trusted Hosts (auto-height when compact, clean scroll when > 5 hosts)
        const ImGuiChildFlags savedFlags =
            (snapshot.savedHosts.size() <= 5U)
                ? (ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)
                : ImGuiChildFlags_Borders;
        const ImVec2 savedSize =
            (snapshot.savedHosts.size() <= 5U) ? ImVec2(0.0F, 0.0F) : ImVec2(0.0F, s(220.0F));
        ImGui::BeginChild("##GuestSavedHostsCard", savedSize, savedFlags);
        ImGui::TextColored(toImVec4(pal.accent), "Saved Trusted Hosts (%zu)",
                           snapshot.savedHosts.size());
        ImGui::Separator();
        ImGui::Spacing();

        if (snapshot.savedHosts.empty()) {
            ImGui::TextDisabled(
                "No saved Hosts yet. Pair once with a 5-minute code for one-click reconnect.");
        } else if (ImGui::BeginTable("##SavedHostsTable", 4,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            const float savedActionW =
                calcSmallButtonWidth("Connect") + calcSmallButtonWidth("Forget") + s(28.0F);
            ImGui::TableSetupColumn("Host Name");
            ImGui::TableSetupColumn("Last Address");
            ImGui::TableSetupColumn("Visual Fingerprint");
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, savedActionW);
            ImGui::TableHeadersRow();

            for (std::size_t i = 0U; i < snapshot.savedHosts.size(); ++i) {
                const auto& sh = snapshot.savedHosts[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sh.deviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s:%u", sh.lastAddress.c_str(), sh.lastPort);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sh.visualFingerprint.c_str());
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(1000U + i));
                if (ImGui::SmallButton("Connect")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::ConnectToHost;
                    cmd.targetDeviceId = sh.deviceId;
                    cmd.hostAddress = sh.lastAddress;
                    cmd.hostPort = sh.lastPort;
                    cmd.expectedTlsFingerprint = sh.tlsFingerprintSha256;
                    pushCommand(std::move(cmd));
                }
                ImGui::SameLine(0.0F, s(6.0F));
                if (ImGui::SmallButton("Forget")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::ForgetSavedHost;
                    cmd.targetDeviceId = sh.deviceId;
                    pushCommand(std::move(cmd));
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();

        ImGui::Spacing();

        // 4. Discovered LAN Hosts List (fills remaining vertical space cleanly)
        const float discMinH = std::max(s(170.0F), ImGui::GetContentRegionAvail().y);
        ImGui::BeginChild("##GuestDiscoveryCard", ImVec2(0.0F, discMinH), ImGuiChildFlags_Borders);
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(toImVec4(pal.accent), "Discovered LAN Hosts (%zu)",
                           snapshot.discoveredHosts.size());
        ImGui::SameLine(0.0F, s(14.0F));
        if (ImGui::SmallButton("Refresh")) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::RefreshLanHosts;
            pushCommand(std::move(cmd));
        }
        ImGui::Separator();
        ImGui::Spacing();

        if (snapshot.discoveredHosts.empty()) {
            ImGui::TextDisabled("Listening for _remoteplay._udp.local (mDNS) and UDP multicast "
                                "beacons...");
        } else if (ImGui::BeginTable("##LanHostsTable", 4,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            const float lanActionW =
                calcSmallButtonWidth("Pair") + calcSmallButtonWidth("Connect") + s(28.0F);
            ImGui::TableSetupColumn("Host Name");
            ImGui::TableSetupColumn("Address");
            ImGui::TableSetupColumn("Capabilities");
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, lanActionW);
            ImGui::TableHeadersRow();

            for (std::size_t i = 0U; i < snapshot.discoveredHosts.size(); ++i) {
                const auto& h = snapshot.discoveredHosts[i];
                std::string capsStr;
                if ((h.capabilityFlags & protocol::kLanCapLossless) != 0U)
                    capsStr += "Lossless ";
                if ((h.capabilityFlags & protocol::kLanCapYuv444) != 0U)
                    capsStr += "4:4:4 ";
                if ((h.capabilityFlags & protocol::kLanCap10Bit) != 0U)
                    capsStr += "10-bit ";
                if ((h.capabilityFlags & protocol::kLanCapHdr10) != 0U)
                    capsStr += "HDR10";
                if (capsStr.empty())
                    capsStr = "SDR";

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(h.deviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s:%u", h.address.c_str(), h.signalingPort);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(capsStr.c_str());
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::SmallButton("Pair")) {
                    std::snprintf(hostAddrInput.data(), hostAddrInput.size(), "%s",
                                  h.address.c_str());
                    std::snprintf(hostPortInput.data(), hostPortInput.size(), "%u",
                                  static_cast<unsigned>(h.signalingPort));
                    if (pairingCodeInput[0] != '\0') {
                        UiCommand cmd{};
                        cmd.kind = UiCommandKind::PairWithHost;
                        cmd.targetDeviceId = h.deviceId;
                        cmd.hostAddress = h.address;
                        cmd.hostPort = h.signalingPort;
                        cmd.pairingCode = pairingCodeInput.data();
                        cmd.expectedTlsFingerprint = h.tlsFingerprintSha256;
                        pushCommand(std::move(cmd));
                    }
                }
                ImGui::SameLine(0.0F, s(6.0F));
                if (ImGui::SmallButton("Connect")) {
                    UiCommand cmd{};
                    cmd.kind = UiCommandKind::ConnectToHost;
                    cmd.targetDeviceId = h.deviceId;
                    cmd.hostAddress = h.address;
                    cmd.hostPort = h.signalingPort;
                    cmd.expectedTlsFingerprint = h.tlsFingerprintSha256;
                    pushCommand(std::move(cmd));
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndChild();
    }

    void drawSettingsDrawer(float drawerWidth) {
        if (!draftInitialized) {
            draftConfig = snapshot.config;
            draftMinimizeToTray = snapshot.minimizeToTrayOnClose;
            std::snprintf(killSwitchChordInput.data(), killSwitchChordInput.size(), "%s",
                          draftConfig.host.killSwitchChord.c_str());
            draftInitialized = true;
        }

        ImGui::BeginChild("##SettingsDrawer", ImVec2(drawerWidth, 0.0F), ImGuiChildFlags_Borders);
        bool pushedHeading = false;
        pushHeadingFont(pushedHeading);
        ImGui::TextUnformatted("Settings & Quality Policy");
        popFontIf(pushedHeading);
        ImGui::Separator();
        ImGui::Spacing();

        const char* tiers[] = {
            qualityTierLabel(core::QualityTier::BitExactLossless),
            qualityTierLabel(core::QualityTier::VisuallyLossless),
            qualityTierLabel(core::QualityTier::ConstrainedHighFidelity),
        };

        ImGui::TextDisabled("Preferred Fidelity Tier");
        int prefIdx = static_cast<int>(draftConfig.quality.preferredTier);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##PreferredTier", &prefIdx, tiers, 3)) {
            draftConfig.quality.preferredTier = static_cast<core::QualityTier>(prefIdx);
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Minimum Quality Floor (No Silent Degrade)");
        int minIdx = static_cast<int>(draftConfig.quality.minimumTier);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##MinimumFloor", &minIdx, tiers, 3)) {
            draftConfig.quality.minimumTier = static_cast<core::QualityTier>(minIdx);
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Congestion / Degradation Policy");
        const char* degActions[] = {
            "Hold Quality & Warn (Zero Degradation)",
            "Step Down to Visually Lossless (Keep 4:4:4)",
            "Reduce FPS Before Quality (Preserve Pixels)",
        };
        int degIdx = static_cast<int>(draftConfig.quality.degradationAction);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##DegradationAction", &degIdx, degActions, 3)) {
            draftConfig.quality.degradationAction = static_cast<core::DegradationAction>(degIdx);
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Guest Presentation Scaling Mode");
        const char* scaleModes[] = {
            "1:1 Native Pixel (Zero Blur)",
            "Integer Scaling (2x / 3x Crisp)",
            "Lanczos-2 High-Quality Scaling",
            "Bilinear Aspect Fit",
        };
        int scaleIdx = std::clamp<int>(static_cast<int>(draftConfig.guest.scalingMode), 0, 3);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##GuestScalingMode", &scaleIdx, scaleModes, 4)) {
            draftConfig.guest.scalingMode = static_cast<std::uint8_t>(scaleIdx);
            draftConfig.quality.requireNative1to1 = (scaleIdx == 0);
        }

        ImGui::Spacing();
        ImGui::TextDisabled("Guest Frame Pacing");
        const char* pacingModes[] = {
            "Immediate / VRR Tearing (Lowest Latency)",
            "Smooth Fixed-Refresh Pacer",
        };
        int pacingIdx = std::clamp<int>(static_cast<int>(draftConfig.guest.framePacingMode), 0, 1);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::Combo("##GuestFramePacing", &pacingIdx, pacingModes, 2)) {
            draftConfig.guest.framePacingMode = static_cast<std::uint8_t>(pacingIdx);
        }

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();

        ImGui::Checkbox("Native 1:1 Pixel Mapping", &draftConfig.quality.requireNative1to1);
        ImGui::Checkbox("Allow VRR / Immediate Tearing", &draftConfig.quality.allowTearingVrr);
        ImGui::Checkbox("GPU Hardware Cursor Overlay (HDR10 / FSE)",
                        &draftConfig.guest.enableGpuCursorOverlay);
        ImGui::Checkbox("Prefer Lossless Raw PCM Audio", &draftConfig.quality.preferLosslessAudio);
        ImGui::Checkbox("Prefer Direct LAN (Zero Server)", &draftConfig.network.preferLanDirect);
        ImGui::Checkbox("Allow Trusted Guests Unattended",
                        &draftConfig.host.allowUnattendedTrusted);
        ImGui::Checkbox("Exclude RemotePlay Window from Capture",
                        &draftConfig.host.excludeSelfFromCapture);
        ImGui::Checkbox("Prefer WGC Capture (Optimus / Hybrid GPU)",
                        &draftConfig.host.preferWgcCapture);
        ImGui::Checkbox("Minimize to System Tray on Close", &draftMinimizeToTray);

        ImGui::Spacing();
        ImGui::TextDisabled("Host Emergency Kill Switch Hotkey");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputText("##KillSwitchChord", killSwitchChordInput.data(),
                         killSwitchChordInput.size());
        ImGui::TextWrapped("Example: Ctrl+Alt+Shift+Pause or Ctrl+Alt+F12");

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        if (ImGui::Button("Save Settings", ImVec2(-FLT_MIN, s(36.0F)))) {
            draftConfig.host.killSwitchChord = killSwitchChordInput.data();
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SaveSettings;
            cmd.updatedConfig = draftConfig;
            cmd.minimizeToTrayOnClose = draftMinimizeToTray;
            pushCommand(std::move(cmd));
        }

        ImGui::EndChild();
    }

    void renderUiFrame() {
#ifdef _WIN32
        if (!d3dDevice || !d3dContext || !swapChain || !mainRtv || !imguiContext) {
            return;
        }

        if (pendingResizeW > 0U && pendingResizeH > 0U) {
            releaseRenderTarget();
            const HRESULT hr = swapChain->ResizeBuffers(0U, pendingResizeW, pendingResizeH,
                                                        DXGI_FORMAT_UNKNOWN, 0U);
            if (SUCCEEDED(hr)) {
                (void)createRenderTarget();
            }
            pendingResizeW = 0U;
            pendingResizeH = 0U;
            if (!mainRtv) {
                return;
            }
        }

        ImGui::SetCurrentContext(imguiContext);
        if (pendingDpiScale > 0.0F && std::fabs(pendingDpiScale - dpiScale) > 0.01F) {
            dpiScale = pendingDpiScale;
            pendingDpiScale = 0.0F;
            applyRemotePlayDarkTheme(dpiScale);
            prevIdleCardHeight = 0.0F;
            prevHostTopRowHeight = 0.0F;
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        constexpr ImGuiWindowFlags kRootFlags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

        const auto pal = paletteForMode(snapshot.mode);
        ImGui::Begin("##RemotePlayRoot", nullptr, kRootFlags);

        drawHeaderBar(pal, vp->Size.x);
        ImGui::Spacing();

        if (!snapshot.statusBanner.empty()) {
            const ImVec4 bannerColor = snapshot.statusBannerIsError
                                           ? ImVec4(0.95F, 0.35F, 0.35F, 1.0F)
                                           : toImVec4(pal.accent);
            ImGui::TextColored(bannerColor, "%s", snapshot.statusBanner.c_str());
            ImGui::Spacing();
        }

        const float availX = ImGui::GetContentRegionAvail().x;
        const float drawerGap = s(12.0F);
        const float drawerWidth =
            settingsDrawerOpen ? std::min(s(360.0F), std::max(s(260.0F), availX * 0.40F)) : 0.0F;
        const float workspaceWidth =
            settingsDrawerOpen ? std::max(s(320.0F), availX - drawerWidth - drawerGap) : 0.0F;

        ImGui::BeginChild("##ModeWorkspace", ImVec2(workspaceWidth, 0.0F), ImGuiChildFlags_None);
        switch (snapshot.mode) {
        case session::AppMode::Host:
            drawHostWorkspace(pal);
            break;
        case session::AppMode::Guest:
            drawGuestWorkspace(pal);
            break;
        case session::AppMode::Idle:
            drawIdleWorkspace();
            break;
        }
        ImGui::EndChild();

        if (settingsDrawerOpen) {
            ImGui::SameLine(0.0F, drawerGap);
            drawSettingsDrawer(drawerWidth);
        }

        drawIncomingApprovalModal();

        ImGui::End();
        ImGui::Render();

        const float clearColor[4] = {0.047F, 0.055F, 0.078F, 1.00F};
        ID3D11RenderTargetView* rtv = mainRtv.Get();
        d3dContext->OMSetRenderTargets(1U, &rtv, nullptr);
        d3dContext->ClearRenderTargetView(rtv, clearColor);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        (void)swapChain->Present(options.enableVsync ? 1U : 0U, 0U);
        ++renderedFrames;
#endif
    }

    void teardown() noexcept {
        if (tray) {
            tray->shutdown();
            tray.reset();
        }
        if (imguiContext != nullptr) {
            ImGui::SetCurrentContext(imguiContext);
            if (imguiDx11Init) {
                ImGui_ImplDX11_Shutdown();
                imguiDx11Init = false;
            }
            if (imguiSdlInit) {
                ImGui_ImplSDL3_Shutdown();
                imguiSdlInit = false;
            }
            ImGui::DestroyContext(imguiContext);
            imguiContext = nullptr;
        }
#ifdef _WIN32
        releaseRenderTarget();
        swapChain.Reset();
        d3dContext.Reset();
        d3dDevice.Reset();
#endif
        if (window != nullptr) {
            SDL_DestroyWindow(window);
            window = nullptr;
        }
        if (sdlVideoInitialized) {
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            sdlVideoInitialized = false;
        }
        windowVisible = false;
        initialized = false;
    }
};

UnifiedAppShell::UnifiedAppShell() : impl_(std::make_unique<Impl>()) {}

UnifiedAppShell::~UnifiedAppShell() {
    shutdown();
}

core::Status UnifiedAppShell::initialize(const UnifiedShellOptions& options,
                                         std::shared_ptr<UiStateBridge> bridge) {
    shutdown();

    const std::int64_t tStartUs = core::nowUs();
    impl_->options = options;
    impl_->bridge = bridge ? std::move(bridge) : std::make_shared<UiStateBridge>();
    impl_->quitRequested = false;
    impl_->renderedFrames = 0U;

    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        return core::makeError(core::ErrorCode::RendererError,
                               std::string("SDL_InitSubSystem(SDL_INIT_VIDEO) failed: ") +
                                   SDL_GetError());
    }
    impl_->sdlVideoInitialized = true;

    // Scale initial window size for Windows HiDPI displays while fitting comfortably inside the
    // monitor's usable work area (avoiding cramped 1180x760 physical boxes on 150%-200% screens).
    float initScale = 1.0F;
    const SDL_DisplayID primaryDisplay = SDL_GetPrimaryDisplay();
    if (primaryDisplay != 0U) {
        const float contentScale = SDL_GetDisplayContentScale(primaryDisplay);
        if (contentScale >= 0.75F && contentScale <= 3.0F) {
            initScale = contentScale;
        }
    }

    int targetWinW =
        static_cast<int>(std::round(static_cast<float>(options.initialWidth) * initScale));
    int targetWinH =
        static_cast<int>(std::round(static_cast<float>(options.initialHeight) * initScale));
    if (primaryDisplay != 0U) {
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(primaryDisplay, &usable) && usable.w > 0 && usable.h > 0) {
            targetWinW = std::min(targetWinW, static_cast<int>(usable.w * 0.88F));
            targetWinH = std::min(targetWinH, static_cast<int>(usable.h * 0.88F));
        }
    }

    SDL_WindowFlags winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (options.startHidden) {
        winFlags |= SDL_WINDOW_HIDDEN;
    }

    impl_->window = SDL_CreateWindow(options.windowTitle.c_str(), targetWinW, targetWinH, winFlags);
    if (impl_->window == nullptr) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError,
                               std::string("SDL_CreateWindow failed: ") + SDL_GetError());
    }
    impl_->windowVisible = !options.startHidden;

#ifdef _WIN32
    auto hwndRes = extractNativeWindowHandle(impl_->window);
    if (!hwndRes.has_value()) {
        shutdown();
        return std::unexpected(std::move(hwndRes.error()));
    }

    int pixW = targetWinW;
    int pixH = targetWinH;
    (void)SDL_GetWindowSizeInPixels(impl_->window, &pixW, &pixH);

    if (auto st = impl_->initializeD3D11(static_cast<HWND>(hwndRes->ptr),
                                         static_cast<std::uint32_t>(pixW),
                                         static_cast<std::uint32_t>(pixH));
        !st.has_value()) {
        shutdown();
        return st;
    }

    IMGUI_CHECKVERSION();
    impl_->imguiContext = ImGui::CreateContext();
    if (impl_->imguiContext == nullptr) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError, "ImGui::CreateContext failed");
    }
    ImGui::SetCurrentContext(impl_->imguiContext);
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;

    const float scale = SDL_GetWindowDisplayScale(impl_->window);
    impl_->dpiScale = (scale >= 0.75F && scale <= 3.0F) ? scale : 1.0F;
    applyRemotePlayDarkTheme(impl_->dpiScale);

    if (!ImGui_ImplSDL3_InitForD3D(impl_->window)) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError, "ImGui_ImplSDL3_InitForD3D failed");
    }
    impl_->imguiSdlInit = true;

    if (!ImGui_ImplDX11_Init(impl_->d3dDevice.Get(), impl_->d3dContext.Get())) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError, "ImGui_ImplDX11_Init failed");
    }
    impl_->imguiDx11Init = true;
#endif

    if (options.enableSystemTray) {
        impl_->tray = createPlatformSystemTray();
        if (impl_->tray) {
            auto traySt = impl_->tray->initialize(
                [this](TrayAction action) { impl_->handleTrayAction(action); });
            if (!traySt.has_value()) {
                RP_LOG_WARN(core::LogCategory::Ui,
                            "System tray unavailable (continuing without tray): {}",
                            traySt.error().message);
                impl_->tray.reset();
            }
        }
    }

    impl_->initialized = true;
    impl_->startupMs = static_cast<double>(core::nowUs() - tStartUs) / 1000.0;

    RP_LOG_INFO(core::LogCategory::Ui,
                "UnifiedAppShell initialized in {:.2f} ms (working_set={:.1f} MB, dpi={:.2f}x, "
                "tray={})",
                impl_->startupMs,
                static_cast<double>(currentProcessWorkingSetBytes()) / (1024.0 * 1024.0),
                impl_->dpiScale, isTrayActive() ? "active" : "off");
    return {};
}

void UnifiedAppShell::setExternalEventCallback(ExternalEventCallback callback) {
    if (impl_) {
        impl_->externalEventCb = std::move(callback);
    }
}

void UnifiedAppShell::setActiveStreamingMode(bool active) noexcept {
    if (impl_) {
        impl_->activeStreamingMode = active;
    }
}

void UnifiedAppShell::setExcludeFromCapture(bool exclude) noexcept {
    if (!impl_ || impl_->window == nullptr) {
        return;
    }
    if (auto hwndRes = extractNativeWindowHandle(impl_->window); hwndRes.has_value()) {
        (void)media::setWindowExcludedFromCapture(*hwndRes, exclude);
    }
}

void UnifiedAppShell::showTrayNotification(std::string_view title, std::string_view message,
                                           bool warning) noexcept {
    if (impl_ && impl_->tray && impl_->tray->isActive()) {
        impl_->tray->showToastNotification(title, message, warning);
    }
}

bool UnifiedAppShell::stepFrame(const CommandDrainCallback& onCommand,
                                std::uint32_t waitTimeoutMs) {
    if (!impl_->initialized || impl_->quitRequested) {
        return false;
    }

    // 1. Pump Windows System Tray messages (works even when SDL window is hidden in tray)
    if (impl_->tray) {
        impl_->tray->pumpEvents();
    }

    // 2. Pump SDL3 events (bounded wait when idle so CPU stays low; non-blocking while streaming)
    const SDL_WindowID shellWinId =
        (impl_->window != nullptr) ? SDL_GetWindowID(impl_->window) : 0U;

    auto extractEventWindowId = [](const SDL_Event& e) noexcept -> SDL_WindowID {
        if (e.type >= SDL_EVENT_WINDOW_FIRST && e.type <= SDL_EVENT_WINDOW_LAST) {
            return e.window.windowID;
        }
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            return e.key.windowID;
        case SDL_EVENT_TEXT_INPUT:
        case SDL_EVENT_TEXT_EDITING:
            return e.text.windowID;
        case SDL_EVENT_MOUSE_MOTION:
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            return e.button.windowID;
        case SDL_EVENT_MOUSE_WHEEL:
            return e.wheel.windowID;
        default:
            return 0U;
        }
    };

    auto handleEv = [&](const SDL_Event& e) {
        if (e.type == SDL_EVENT_QUIT) {
            impl_->quitRequested = true;
            return;
        }

        const SDL_WindowID evWinId = extractEventWindowId(e);
        const bool isOtherWindow = (shellWinId != 0U && evWinId != 0U && evWinId != shellWinId);
        if (isOtherWindow) {
            if (impl_->externalEventCb) {
                impl_->externalEventCb(&e);
            }
            return;
        }

        if (impl_->imguiContext != nullptr) {
            ImGui::SetCurrentContext(impl_->imguiContext);
            ImGui_ImplSDL3_ProcessEvent(&e);
        }
        if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
            if (impl_->snapshot.minimizeToTrayOnClose &&
                impl_->snapshot.mode == session::AppMode::Host && isTrayActive()) {
                hideToTray();
            } else {
                impl_->quitRequested = true;
            }
        } else if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
            impl_->pendingResizeW = static_cast<std::uint32_t>(std::max(1, e.window.data1));
            impl_->pendingResizeH = static_cast<std::uint32_t>(std::max(1, e.window.data2));
        } else if (e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED && impl_->window != nullptr) {
            const float newScale = SDL_GetWindowDisplayScale(impl_->window);
            if (newScale >= 0.75F && newScale <= 3.0F) {
                impl_->pendingDpiScale = newScale;
            }
        }
    };

    SDL_Event ev{};
    if (waitTimeoutMs > 0U && SDL_WaitEventTimeout(&ev, static_cast<int>(waitTimeoutMs))) {
        handleEv(ev);
        while (SDL_PollEvent(&ev)) {
            handleEv(ev);
        }
    } else {
        while (SDL_PollEvent(&ev)) {
            handleEv(ev);
        }
    }

    // 3. Acquire latest lock-free snapshot from engine/controller threads (O(1) wait-free)
    if (impl_->bridge && impl_->bridge->acquireLatestSnapshot(impl_->snapshot)) {
        if (!impl_->draftInitialized) {
            impl_->draftConfig = impl_->snapshot.config;
            impl_->draftMinimizeToTray = impl_->snapshot.minimizeToTrayOnClose;
            impl_->draftInitialized = true;
        }
        if (impl_->tray) {
            impl_->tray->updateStatus(impl_->snapshot.mode, impl_->snapshot.sessionState);
        }
    }

    // 4. Drain lock-free UI/tray commands
    UiCommand cmd{};
    while (impl_->bridge && impl_->bridge->popCommand(cmd)) {
        if (cmd.kind == UiCommandKind::ShowMainWindow) {
            showWindow();
        } else if (cmd.kind == UiCommandKind::HideToTray) {
            hideToTray();
        } else if (cmd.kind == UiCommandKind::QuitApplication) {
            impl_->quitRequested = true;
        }
        if (onCommand) {
            onCommand(cmd);
        }
    }

    if (impl_->quitRequested) {
        return false;
    }

    // 5. Render Direct3D 11 + Dear ImGui frame ONLY when visible (0% GPU cost when hidden in tray).
    if (impl_->windowVisible) {
        const std::int64_t nowUs = core::nowUs();
        if (!impl_->activeStreamingMode || (nowUs - impl_->lastLauncherRenderUs) >= 33'000LL) {
            impl_->renderUiFrame();
            impl_->lastLauncherRenderUs = nowUs;
        }
    }
    return true;
}

void UnifiedAppShell::runLoop(const CommandDrainCallback& onCommand) {
    runLoop(onCommand, {});
}

void UnifiedAppShell::runLoop(const CommandDrainCallback& onCommand,
                              const LoopTickCallback& onTick) {
    while (stepFrame(onCommand,
                     impl_->activeStreamingMode ? 0U : (impl_->windowVisible ? 16U : 50U))) {
        if (onTick) {
            onTick();
        }
    }
}

void UnifiedAppShell::showWindow() noexcept {
    if (impl_->window != nullptr) {
        SDL_ShowWindow(impl_->window);
        SDL_RestoreWindow(impl_->window);
        SDL_RaiseWindow(impl_->window);
        impl_->windowVisible = true;
    }
}

void UnifiedAppShell::hideToTray() noexcept {
    if (impl_->window != nullptr) {
        SDL_HideWindow(impl_->window);
        impl_->windowVisible = false;
    }
}

void UnifiedAppShell::setSettingsDrawerOpen(bool open) noexcept {
    if (impl_) {
        impl_->settingsDrawerOpen = open;
    }
}

void UnifiedAppShell::shutdown() noexcept {
    if (impl_) {
        impl_->teardown();
    }
}

bool UnifiedAppShell::isInitialized() const noexcept {
    return impl_ && impl_->initialized;
}

bool UnifiedAppShell::isWindowVisible() const noexcept {
    return impl_ && impl_->windowVisible;
}

bool UnifiedAppShell::isTrayActive() const noexcept {
    return impl_ && impl_->tray && impl_->tray->isActive();
}

bool UnifiedAppShell::isSettingsDrawerOpen() const noexcept {
    return impl_ && impl_->settingsDrawerOpen;
}

double UnifiedAppShell::coldStartupMs() const noexcept {
    return impl_ ? impl_->startupMs : 0.0;
}

std::uint64_t UnifiedAppShell::renderedFrameCount() const noexcept {
    return impl_ ? impl_->renderedFrames : 0U;
}

UiStateBridge& UnifiedAppShell::bridge() noexcept {
    return *impl_->bridge;
}

std::uint64_t UnifiedAppShell::currentProcessWorkingSetBytes() noexcept {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        return static_cast<std::uint64_t>(pmc.WorkingSetSize);
    }
#endif
    return 0U;
}

} // namespace remoteplay::ui
