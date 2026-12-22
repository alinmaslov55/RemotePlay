#include "remoteplay/ui/UnifiedAppShell.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"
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
    double startupMs{0.0};
    std::uint64_t renderedFrames{0U};

    // UI-thread local snapshot & form buffers (never accessed by background threads)
    UiStateSnapshot snapshot{};
    core::AppConfig draftConfig{};
    bool draftMinimizeToTray{true};
    bool draftInitialized{false};

    std::array<char, 128> hostAddrInput{"127.0.0.1"};
    std::array<char, 16> hostPortInput{"48910"};
    std::array<char, 24> pairingCodeInput{""};
    std::array<char, 64> killSwitchChordInput{"Ctrl+Alt+Shift+Pause"};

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
        // 4 px unmistakable mode-colored accent stripe across the very top edge
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        dl->AddRectFilled(winPos, ImVec2(winPos.x + width, winPos.y + 4.0F),
                          ImGui::ColorConvertFloat4ToU32(toImVec4(pal.accent)));

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 6.0F);
        ImGui::BeginChild("##TopHeader", ImVec2(0.0F, 56.0F), true,
                          ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        // Brand + Mode Badge
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("RemotePlay");
        ImGui::SameLine(0.0F, 10.0F);
        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, toImVec4(pal.accent));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(pal.badgeText));
        ImGui::SmallButton(pal.badgeLabel.data());
        ImGui::PopStyleColor(4);

        // Segmented Host / Guest / Idle Mode Switcher
        ImGui::SameLine(0.0F, 24.0F);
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
        ImGui::SameLine(0.0F, 6.0F);
        drawModeBtn("Guest Mode", session::AppMode::Guest, UiCommandKind::SwitchToGuest);
        ImGui::SameLine(0.0F, 6.0F);
        drawModeBtn("Idle", session::AppMode::Idle, UiCommandKind::SwitchToIdle);

        // Right-aligned Device Identity Pill + Settings Drawer Toggle + Minimize to Tray
        const float rightControlsWidth = 430.0F;
        if (ImGui::GetWindowWidth() > rightControlsWidth + 460.0F) {
            ImGui::SameLine(ImGui::GetWindowWidth() - rightControlsWidth);
        } else {
            ImGui::SameLine(0.0F, 16.0F);
        }

        const std::string idLabel = snapshot.deviceName + "  [" + snapshot.visualFingerprint + "]";
        if (ImGui::Button(idLabel.c_str())) {
            ImGui::SetClipboardText(snapshot.visualFingerprint.c_str());
        }
        if (ImGui::IsItemHovered()) {
            ImGui::BeginTooltip();
            ImGui::Text("Device Visual Fingerprint (Click to Copy): %s",
                        snapshot.visualFingerprint.c_str());
            if (!snapshot.dtlsFingerprintSha256.empty()) {
                ImGui::Text("DTLS/TLS SHA-256: %s", snapshot.dtlsFingerprintSha256.c_str());
            }
            ImGui::Text("Profile: %s | Version: %.*s", snapshot.profileName.c_str(),
                        static_cast<int>(core::versionString().size()),
                        core::versionString().data());
            ImGui::EndTooltip();
        }

        ImGui::SameLine(0.0F, 8.0F);
        if (ImGui::Button(settingsDrawerOpen ? "Close Settings" : "Settings")) {
            settingsDrawerOpen = !settingsDrawerOpen;
        }
        if (tray && tray->isActive()) {
            ImGui::SameLine(0.0F, 6.0F);
            if (ImGui::Button("Tray")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::HideToTray;
                pushCommand(std::move(cmd));
            }
        }

        ImGui::EndChild();
    }

    void drawIdleWorkspace() {
        const float availW = ImGui::GetContentRegionAvail().x;
        const float cardW = std::max(260.0F, (availW - 16.0F) * 0.5F);
        const auto hostPal = paletteForMode(session::AppMode::Host);
        const auto guestPal = paletteForMode(session::AppMode::Guest);

        ImGui::Spacing();
        ImGui::TextUnformatted("Select Operating Mode");
        ImGui::TextDisabled("Single unified executable with strict Host / Guest engine isolation.");
        ImGui::Spacing();

        // Host launch card (Amber)
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(hostPal.accentSoftBg));
        ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(hostPal.accentBorder));
        ImGui::BeginChild("##IdleHostCard", ImVec2(cardW, 220.0F), true);
        ImGui::TextColored(toImVec4(hostPal.accent), "HOST MODE");
        ImGui::Spacing();
        ImGui::TextWrapped("Stream this PC with zero-copy DXGI capture, 4:4:4 10-bit / Bit-Exact "
                           "Lossless NVENC, and expiring single-use pairing codes.");
        ImGui::Spacing();
        ImGui::BulletText("DPAPI-protected Ed25519 identity & DTLS cert pinning");
        ImGui::BulletText("Background System Tray readiness + Emergency Kill Switch");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(hostPal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(hostPal.accentHover));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(hostPal.badgeText));
        if (ImGui::Button("Start Host Mode", ImVec2(180.0F, 36.0F))) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SwitchToHost;
            pushCommand(std::move(cmd));
        }
        ImGui::PopStyleColor(3);
        ImGui::EndChild();
        ImGui::PopStyleColor(2);

        ImGui::SameLine(0.0F, 16.0F);

        // Guest launch card (Cyan)
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(guestPal.accentSoftBg));
        ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(guestPal.accentBorder));
        ImGui::BeginChild("##IdleGuestCard", ImVec2(cardW, 220.0F), true);
        ImGui::TextColored(toImVec4(guestPal.accent), "GUEST MODE");
        ImGui::Spacing();
        ImGui::TextWrapped("Auto-discover LAN Hosts with zero IP typing or pair securely using an "
                           "8-character single-use code for sub-10 ms play.");
        ImGui::Spacing();
        ImGui::BulletText("Hardware D3D11VA / NVDEC 4:4:4 & HDR10 passthrough");
        ImGui::BulletText("Direct3D 11 Flip-Model VRR / ALLOW_TEARING presentation");
        ImGui::Spacing();
        ImGui::PushStyleColor(ImGuiCol_Button, toImVec4(guestPal.accent));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, toImVec4(guestPal.accentHover));
        ImGui::PushStyleColor(ImGuiCol_Text, toImVec4(guestPal.badgeText));
        if (ImGui::Button("Enter Guest Mode", ImVec2(180.0F, 36.0F))) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SwitchToGuest;
            pushCommand(std::move(cmd));
        }
        ImGui::PopStyleColor(3);
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    void drawHostWorkspace(const ModePalette& pal) {
        // Amber hero banner
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(pal.accentSoftBg));
        ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(pal.accentBorder));
        ImGui::BeginChild("##HostBanner", ImVec2(0.0F, 82.0F), true);
        ImGui::TextColored(
            toImVec4(pal.accent), "%.*s  |  State: %.*s", static_cast<int>(pal.bannerTitle.size()),
            pal.bannerTitle.data(),
            static_cast<int>(protocol::sessionStateName(snapshot.sessionState).size()),
            protocol::sessionStateName(snapshot.sessionState).data());
        ImGui::TextDisabled("%.*s", static_cast<int>(pal.bannerSubtitle.size()),
                            pal.bannerSubtitle.data());
        if (snapshot.hostSignalingPort > 0U) {
            ImGui::Text("LAN TLS 1.3 Port: %u   |   Active Guest: %s", snapshot.hostSignalingPort,
                        snapshot.activeGuestName.empty() ? "None (Listening)"
                                                         : snapshot.activeGuestName.c_str());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);

        ImGui::Spacing();

        // Pairing Code Card + Emergency Kill Switch
        ImGui::BeginChild("##HostPairingCard", ImVec2(0.0F, 140.0F), true);
        ImGui::TextColored(toImVec4(pal.accent), "Single-Use Pairing Code (5-Minute TTL)");
        ImGui::Separator();

        if (!snapshot.activePairingCode.empty()) {
            const std::int64_t nowUs = core::nowUs();
            const double remainSec =
                std::max(0.0, static_cast<double>(snapshot.pairingExpiresAtUs - nowUs) / 1e6);
            const double totalSec = std::max(1.0, static_cast<double>(snapshot.pairingExpiresAtUs -
                                                                      snapshot.pairingCreatedAtUs) /
                                                      1e6);
            const float frac = static_cast<float>(std::clamp(remainSec / totalSec, 0.0, 1.0));

            ImGui::Text("Active Code:  %s   (expires in %.0f s)",
                        snapshot.activePairingCode.c_str(), remainSec);
            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, toImVec4(pal.accent));
            ImGui::ProgressBar(frac, ImVec2(320.0F, 8.0F), "");
            ImGui::PopStyleColor();
            ImGui::SameLine();
            if (ImGui::Button("Copy Code")) {
                ImGui::SetClipboardText(snapshot.activePairingCode.c_str());
            }
            ImGui::SameLine();
            if (ImGui::Button("Regenerate")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::RegeneratePairingCode;
                pushCommand(std::move(cmd));
            }
            ImGui::SameLine();
            if (ImGui::Button("Invalidate")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::InvalidatePairingCode;
                pushCommand(std::move(cmd));
            }
        } else {
            ImGui::TextDisabled("No active pairing code. Generate one to pair a new Guest.");
            if (ImGui::Button("Generate Pairing Code")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::RegeneratePairingCode;
                pushCommand(std::move(cmd));
            }
        }

        // Live Fine-Grained Guest Permissions & Presets
        ImGui::Spacing();
        const std::uint32_t activeMask =
            (snapshot.hostActivePermissionsMask != 0U ||
             snapshot.sessionState == protocol::SessionState::Streaming)
                ? snapshot.hostActivePermissionsMask
                : snapshot.config.host.defaultPermissions.raw();
        core::PermissionFlags permFlags(activeMask);
        ImGui::TextColored(toImVec4(pal.accent), "Live Guest Permissions (SEC-004):");
        auto emitPermUpdate = [&](core::PermissionFlags nextFlags) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SetGuestPermissions;
            cmd.targetDeviceId = snapshot.activeGuestDeviceId;
            cmd.permissionMask = nextFlags.raw();
            pushCommand(std::move(cmd));
        };
        if (ImGui::SmallButton("Co-Op")) {
            emitPermUpdate(core::PermissionFlags::coOpGaming());
        }
        ImGui::SameLine(0.0F, 6.0F);
        if (ImGui::SmallButton("Full Remote")) {
            emitPermUpdate(core::PermissionFlags::fullRemoteGaming());
        }
        ImGui::SameLine(0.0F, 6.0F);
        if (ImGui::SmallButton("Spectator")) {
            emitPermUpdate(core::PermissionFlags::spectatorOnly());
        }
        ImGui::SameLine(0.0F, 6.0F);
        if (ImGui::SmallButton("Remote Admin")) {
            emitPermUpdate(core::PermissionFlags::remoteAdmin());
        }

        auto permCheckbox = [&](const char* label, core::Permission p) {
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
        permCheckbox("ViewScreen", core::Permission::ViewScreen);
        ImGui::SameLine(0.0F, 8.0F);
        permCheckbox("Audio", core::Permission::Audio);
        ImGui::SameLine(0.0F, 8.0F);
        permCheckbox("Keyboard", core::Permission::Keyboard);
        ImGui::SameLine(0.0F, 8.0F);
        permCheckbox("Mouse", core::Permission::Mouse);
        ImGui::SameLine(0.0F, 8.0F);
        permCheckbox("Gamepad", core::Permission::Gamepad);
        ImGui::SameLine(0.0F, 8.0F);
        permCheckbox("Clipboard", core::Permission::Clipboard);
        ImGui::SameLine(0.0F, 8.0F);
        permCheckbox("Voice", core::Permission::Voice);

        ImGui::Spacing();
        if (snapshot.emergencyInputKilled) {
            ImGui::TextColored(ImVec4(0.95F, 0.28F, 0.28F, 1.0F),
                               "EMERGENCY INPUT KILL ACTIVE — REMOTE INPUT HALTED (%s)",
                               snapshot.config.host.killSwitchChord.c_str());
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14F, 0.56F, 0.28F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18F, 0.68F, 0.34F, 1.0F));
            if (ImGui::Button("Resume Remote Input", ImVec2(200.0F, 30.0F))) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::ResumeRemoteInput;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.78F, 0.14F, 0.16F, 1.0F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.90F, 0.20F, 0.22F, 1.0F));
            if (ImGui::Button("KILL REMOTE INPUT", ImVec2(200.0F, 30.0F))) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::TriggerEmergencyKillSwitch;
                pushCommand(std::move(cmd));
            }
            ImGui::PopStyleColor(2);
        }
        ImGui::SameLine(0.0F, 8.0F);
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55F, 0.10F, 0.12F, 1.0F));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72F, 0.16F, 0.18F, 1.0F));
        if (ImGui::Button("Terminate All Sessions", ImVec2(200.0F, 30.0F))) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::TerminateAllSessions;
            pushCommand(std::move(cmd));
        }
        ImGui::PopStyleColor(2);
        if (!snapshot.config.host.killSwitchChord.empty()) {
            ImGui::SameLine(0.0F, 10.0F);
            ImGui::TextDisabled("Hotkey: %s", snapshot.config.host.killSwitchChord.c_str());
        }
        ImGui::EndChild();

        ImGui::Spacing();

        // Trusted Devices Management Table
        ImGui::BeginChild("##HostTrustedCard", ImVec2(0.0F, 0.0F), true);
        ImGui::TextColored(toImVec4(pal.accent), "Trusted Guests (%zu)",
                           snapshot.trustedDevices.size());
        ImGui::Separator();

        if (snapshot.trustedDevices.empty()) {
            ImGui::TextDisabled(
                "No trusted Guests paired yet. Paired devices appear here for one-click "
                "reconnect and instant revocation.");
        } else if (ImGui::BeginTable("##TrustedTable", 3,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Device Name");
            ImGui::TableSetupColumn("Visual Fingerprint");
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 120.0F);
            ImGui::TableHeadersRow();

            for (std::size_t i = 0U; i < snapshot.trustedDevices.size(); ++i) {
                const auto& dev = snapshot.trustedDevices[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(dev.deviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(dev.visualFingerprint.c_str());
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

    void drawGuestWorkspace(const ModePalette& pal) {
        // Cyan hero banner
        ImGui::PushStyleColor(ImGuiCol_ChildBg, toImVec4(pal.accentSoftBg));
        ImGui::PushStyleColor(ImGuiCol_Border, toImVec4(pal.accentBorder));
        ImGui::BeginChild("##GuestBanner", ImVec2(0.0F, 82.0F), true);
        ImGui::TextColored(
            toImVec4(pal.accent), "%.*s  |  State: %.*s", static_cast<int>(pal.bannerTitle.size()),
            pal.bannerTitle.data(),
            static_cast<int>(protocol::sessionStateName(snapshot.sessionState).size()),
            protocol::sessionStateName(snapshot.sessionState).data());
        ImGui::TextDisabled("%.*s", static_cast<int>(pal.bannerSubtitle.size()),
                            pal.bannerSubtitle.data());
        if (!snapshot.connectedHostName.empty()) {
            ImGui::Text("Connected Host: %s   |   %s", snapshot.connectedHostName.c_str(),
                        snapshot.activeCodecSummary.c_str());
            ImGui::SameLine(0.0F, 16.0F);
            if (ImGui::SmallButton("Disconnect")) {
                UiCommand cmd{};
                cmd.kind = UiCommandKind::DisconnectSession;
                pushCommand(std::move(cmd));
            }
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);

        ImGui::Spacing();

        // Direct Connect / Pairing Code & Viewport Mode Card
        ImGui::BeginChild("##GuestConnectCard", ImVec2(0.0F, 152.0F), true);
        ImGui::TextColored(toImVec4(pal.accent),
                           "Direct LAN Connect, Pairing Code & Stream Viewport");
        ImGui::Separator();

        ImGui::SetNextItemWidth(175.0F);
        ImGui::InputText("Host IP", hostAddrInput.data(), hostAddrInput.size());
        ImGui::SameLine(0.0F, 10.0F);
        ImGui::SetNextItemWidth(74.0F);
        ImGui::InputText("Port", hostPortInput.data(), hostPortInput.size());
        ImGui::SameLine(0.0F, 10.0F);
        ImGui::SetNextItemWidth(130.0F);
        ImGui::InputText("Pairing Code", pairingCodeInput.data(), pairingCodeInput.size());

        int vpMode = static_cast<int>(snapshot.preferredViewportMode);
        const char* vpModes[] = {"Windowed", "Borderless Fullscreen (0-Copy)",
                                 "Exclusive Fullscreen"};
        ImGui::SetNextItemWidth(250.0F);
        if (ImGui::Combo("Viewport Mode", &vpMode, vpModes, 3)) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::SetViewportDisplayMode;
            cmd.viewportMode = static_cast<ViewportDisplayMode>(vpMode);
            pushCommand(std::move(cmd));
        }

        const auto parsedPort = static_cast<std::uint16_t>(std::atoi(hostPortInput.data()));
        ImGui::SameLine(0.0F, 12.0F);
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
        ImGui::SameLine(0.0F, 8.0F);
        if (ImGui::Button("Pair with Code")) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::PairWithHost;
            cmd.hostAddress = hostAddrInput.data();
            cmd.hostPort = parsedPort;
            cmd.pairingCode = pairingCodeInput.data();
            pushCommand(std::move(cmd));
        }
        ImGui::TextDisabled("Hotkeys — Release Mouse: %s  |  HUD: %s  |  Fullscreen: %s  |  "
                            "Disconnect: %s",
                            snapshot.viewportHotkeys.releaseMouseChord.c_str(),
                            snapshot.viewportHotkeys.toggleHudChord.c_str(),
                            snapshot.viewportHotkeys.cycleFullscreenChord.c_str(),
                            snapshot.viewportHotkeys.disconnectChord.c_str());
        ImGui::EndChild();

        ImGui::Spacing();

        // Saved Trusted Hosts (One-Click Reconnect)
        ImGui::BeginChild("##GuestSavedHostsCard", ImVec2(0.0F, 145.0F), true);
        ImGui::TextColored(toImVec4(pal.accent), "Saved Trusted Hosts (%zu)",
                           snapshot.savedHosts.size());
        ImGui::Separator();
        if (snapshot.savedHosts.empty()) {
            ImGui::TextDisabled(
                "No saved Hosts yet. Pair once with a 5-minute code for one-click reconnect.");
        } else if (ImGui::BeginTable("##SavedHostsTable", 4,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Host Name");
            ImGui::TableSetupColumn("Last Address");
            ImGui::TableSetupColumn("Visual Fingerprint");
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 150.0F);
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
                ImGui::SameLine(0.0F, 6.0F);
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

        // Discovered LAN Hosts List (mDNS / UDP multicast)
        ImGui::BeginChild("##GuestDiscoveryCard", ImVec2(0.0F, 0.0F), true);
        ImGui::TextColored(toImVec4(pal.accent), "Discovered LAN Hosts (%zu)",
                           snapshot.discoveredHosts.size());
        ImGui::SameLine(0.0F, 16.0F);
        if (ImGui::SmallButton("Refresh")) {
            UiCommand cmd{};
            cmd.kind = UiCommandKind::RefreshLanHosts;
            pushCommand(std::move(cmd));
        }
        ImGui::Separator();

        if (snapshot.discoveredHosts.empty()) {
            ImGui::TextDisabled("Listening for _remoteplay._udp.local (mDNS) and UDP multicast "
                                "beacons...");
        } else if (ImGui::BeginTable("##LanHostsTable", 4,
                                     ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                         ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Host Name");
            ImGui::TableSetupColumn("Address");
            ImGui::TableSetupColumn("Capabilities");
            ImGui::TableSetupColumn("Action", ImGuiTableColumnFlags_WidthFixed, 155.0F);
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
                ImGui::SameLine(0.0F, 6.0F);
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

    void drawSettingsDrawer() {
        if (!draftInitialized) {
            draftConfig = snapshot.config;
            draftMinimizeToTray = snapshot.minimizeToTrayOnClose;
            std::snprintf(killSwitchChordInput.data(), killSwitchChordInput.size(), "%s",
                          draftConfig.host.killSwitchChord.c_str());
            draftInitialized = true;
        }

        ImGui::BeginChild("##SettingsDrawer", ImVec2(330.0F, 0.0F), true);
        ImGui::TextUnformatted("Settings & Quality Policy");
        ImGui::Separator();
        ImGui::Spacing();

        int prefIdx = static_cast<int>(draftConfig.quality.preferredTier);
        const char* tiers[] = {
            qualityTierLabel(core::QualityTier::BitExactLossless),
            qualityTierLabel(core::QualityTier::VisuallyLossless),
            qualityTierLabel(core::QualityTier::ConstrainedHighFidelity),
        };
        if (ImGui::Combo("Preferred Tier", &prefIdx, tiers, 3)) {
            draftConfig.quality.preferredTier = static_cast<core::QualityTier>(prefIdx);
        }

        int minIdx = static_cast<int>(draftConfig.quality.minimumTier);
        if (ImGui::Combo("Minimum Floor", &minIdx, tiers, 3)) {
            draftConfig.quality.minimumTier = static_cast<core::QualityTier>(minIdx);
        }

        ImGui::Spacing();
        ImGui::Checkbox("Native 1:1 Pixel Mapping", &draftConfig.quality.requireNative1to1);
        ImGui::Checkbox("Allow VRR / Immediate Tearing", &draftConfig.quality.allowTearingVrr);
        ImGui::Checkbox("Prefer Lossless Raw PCM Audio", &draftConfig.quality.preferLosslessAudio);
        ImGui::Checkbox("Prefer Direct LAN (Zero Server)", &draftConfig.network.preferLanDirect);
        ImGui::Checkbox("Minimize to System Tray on Close", &draftMinimizeToTray);

        ImGui::Spacing();
        ImGui::SetNextItemWidth(-1.0F);
        ImGui::InputText("##KillSwitchChord", killSwitchChordInput.data(),
                         killSwitchChordInput.size());
        ImGui::TextDisabled("Host Kill Switch (e.g. Ctrl+Alt+Shift+Pause / Ctrl+Alt+F12)");

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        if (ImGui::Button("Save Settings", ImVec2(-1.0F, 34.0F))) {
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
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        constexpr ImGuiWindowFlags kRootFlags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;

        const auto pal = paletteForMode(snapshot.mode);
        ImGui::Begin("##RemotePlayRoot", nullptr, kRootFlags);

        drawHeaderBar(pal, vp->Size.x);

        if (!snapshot.statusBanner.empty()) {
            const ImVec4 bannerColor = snapshot.statusBannerIsError
                                           ? ImVec4(0.95F, 0.35F, 0.35F, 1.0F)
                                           : toImVec4(pal.accent);
            ImGui::TextColored(bannerColor, "%s", snapshot.statusBanner.c_str());
        }

        const float drawerWidth = settingsDrawerOpen ? 342.0F : 0.0F;
        const float workspaceWidth =
            std::max(300.0F, ImGui::GetContentRegionAvail().x - drawerWidth);
        ImGui::BeginChild("##ModeWorkspace", ImVec2(workspaceWidth, 0.0F), false);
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
            ImGui::SameLine(0.0F, 12.0F);
            drawSettingsDrawer();
        }

        ImGui::End();
        ImGui::Render();

        const float clearColor[4] = {0.059F, 0.067F, 0.090F, 1.00F};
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

    SDL_WindowFlags winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (options.startHidden) {
        winFlags |= SDL_WINDOW_HIDDEN;
    }

    impl_->window =
        SDL_CreateWindow(options.windowTitle.c_str(), static_cast<int>(options.initialWidth),
                         static_cast<int>(options.initialHeight), winFlags);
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

    int pixW = static_cast<int>(options.initialWidth);
    int pixH = static_cast<int>(options.initialHeight);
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
    applyRemotePlayDarkTheme(scale > 0.0F ? scale : 1.0F);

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
                "UnifiedAppShell initialized in {:.2f} ms (working_set={:.1f} MB, tray={})",
                impl_->startupMs,
                static_cast<double>(currentProcessWorkingSetBytes()) / (1024.0 * 1024.0),
                isTrayActive() ? "active" : "off");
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
            return e.motion.windowID;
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
    // While streaming video in a Guest viewport, throttle launcher repaints to ~30 Hz so DXGI
    // presentation on the video viewport gets full priority.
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
