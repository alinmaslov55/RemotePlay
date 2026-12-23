#include "remoteplay/ui/GuestStreamViewport.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/media/VideoRendererFactory.hpp"
#include "remoteplay/ui/SdlDxgiOverlayHost.hpp"
#include "remoteplay/ui/UiTheme.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#include <SDL3/SDL.h>
#include <imgui.h>
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {

namespace {

[[nodiscard]] std::string toUpperTrimmed(std::string_view sv) {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
        sv.remove_prefix(1U);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
        sv.remove_suffix(1U);
    }
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

[[nodiscard]] std::uint8_t modifiersFromSdl(SDL_Keymod mod) noexcept {
    std::uint8_t bits = 0U;
    if ((mod & SDL_KMOD_CTRL) != 0U) {
        bits |= static_cast<std::uint8_t>(KeyModifier::Ctrl);
    }
    if ((mod & SDL_KMOD_ALT) != 0U) {
        bits |= static_cast<std::uint8_t>(KeyModifier::Alt);
    }
    if ((mod & SDL_KMOD_SHIFT) != 0U) {
        bits |= static_cast<std::uint8_t>(KeyModifier::Shift);
    }
    if ((mod & SDL_KMOD_GUI) != 0U) {
        bits |= static_cast<std::uint8_t>(KeyModifier::Super);
    }
    return bits;
}

} // namespace

std::string_view viewportDisplayModeName(ViewportDisplayMode mode) noexcept {
    switch (mode) {
    case ViewportDisplayMode::Windowed:
        return "Windowed";
    case ViewportDisplayMode::BorderlessFullscreen:
        return "Borderless Fullscreen";
    case ViewportDisplayMode::ExclusiveFullscreen:
        return "Exclusive Fullscreen";
    }
    return "Windowed";
}

bool HotkeyChord::matches(std::uint8_t activeModifiers,
                          std::string_view pressedKeyName) const noexcept {
    if (!valid() || activeModifiers != modifiers) {
        return false;
    }
    if (pressedKeyName.size() != keyName.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < keyName.size(); ++i) {
        if (std::toupper(static_cast<unsigned char>(pressedKeyName[i])) !=
            static_cast<unsigned char>(keyName[i])) {
            return false;
        }
    }
    return true;
}

std::optional<HotkeyChord> parseHotkeyChord(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }

    HotkeyChord chord{};
    std::size_t start = 0U;
    while (start <= text.size()) {
        std::size_t plus = text.find('+', start);
        if (plus == std::string_view::npos) {
            plus = text.size();
        }
        const std::string token = toUpperTrimmed(text.substr(start, plus - start));
        if (!token.empty()) {
            if (token == "CTRL" || token == "CONTROL") {
                chord.modifiers |= static_cast<std::uint8_t>(KeyModifier::Ctrl);
            } else if (token == "ALT") {
                chord.modifiers |= static_cast<std::uint8_t>(KeyModifier::Alt);
            } else if (token == "SHIFT") {
                chord.modifiers |= static_cast<std::uint8_t>(KeyModifier::Shift);
            } else if (token == "SUPER" || token == "WIN" || token == "CMD" || token == "META") {
                chord.modifiers |= static_cast<std::uint8_t>(KeyModifier::Super);
            } else {
                if (!chord.keyName.empty()) {
                    return std::nullopt; // multiple non-modifier keys invalid
                }
                chord.keyName = token;
            }
        }
        if (plus == text.size()) {
            break;
        }
        start = plus + 1U;
    }

    if (!chord.valid()) {
        return std::nullopt;
    }
    return chord;
}

struct GuestStreamViewport::Impl {
    GuestViewportConfig config{};
    GuestViewportHudInfo hudInfo{};
    ActionCallback onAction{};

    SDL_Window* window{nullptr};
    SDL_Cursor* remoteCursor{nullptr};
    std::uint64_t activeRemoteCursorHash{0U};
    bool sdlVideoInit{false};
    core::NativeWindowHandle windowHandle{};

    std::unique_ptr<media::IGpuContext> gpuContext{};
    std::unique_ptr<media::IVideoRenderer> renderer{};
    ImGuiD3D11Overlay overlay{};

    input::GuestInputPipeline inputPipeline{};
    input::GuestInputPipeline::SendCallback userInputSink{};
    bool pendingEscapeChordHandled{false};
    bool pendingReleaseGrabChord{false};

    std::optional<HotkeyChord> releaseMouseChord{};
    std::optional<HotkeyChord> toggleHudChord{};
    std::optional<HotkeyChord> cycleFullscreenChord{};
    std::optional<HotkeyChord> disconnectChord{};

    ViewportDisplayMode currentMode{ViewportDisplayMode::Windowed};
    bool cursorLocked{false};
    bool hudVisible{true};
    bool viewScreenGranted{true};
    bool connected{true};
    bool blanked{false};
    bool windowClosed{false};
    bool initialized{false};

    void emitAction(ViewportAction action) {
        if (onAction) {
            onAction(action);
        }
    }

    void drawInStreamOverlay() {
        if (!overlay.isInitialized()) {
            return;
        }

        const auto cyan = paletteForMode(session::AppMode::Guest);

        if (blanked || !viewScreenGranted || !connected) {
            // Centered clear status card over pure black backbuffer
            const ImGuiViewport* vp = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(
                ImVec2(vp->Pos.x + vp->Size.x * 0.5F, vp->Pos.y + vp->Size.y * 0.5F),
                ImGuiCond_Always, ImVec2(0.5F, 0.5F));
            ImGui::SetNextWindowBgAlpha(0.88F);
            constexpr ImGuiWindowFlags kBlankFlags =
                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
                ImGuiWindowFlags_NoNav;
            if (ImGui::Begin("##ViewportBlankNotice", nullptr, kBlankFlags)) {
                ImGui::TextColored(ImVec4(cyan.accent.r, cyan.accent.g, cyan.accent.b, 1.0F), "%s",
                                   !viewScreenGranted ? "SCREEN VIEW PAUSED BY HOST"
                                                      : "STREAM DISCONNECTED");
                if (!hudInfo.blankReason.empty()) {
                    ImGui::TextUnformatted(hudInfo.blankReason.c_str());
                }
            }
            ImGui::End();
            return;
        }

        if (!hudVisible) {
            return;
        }

        ImGui::SetNextWindowPos(ImVec2(14.0F, 14.0F), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.72F);
        constexpr ImGuiWindowFlags kHudFlags =
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing |
            ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoInputs;
        if (ImGui::Begin("##GuestStreamHud", nullptr, kHudFlags)) {
            ImGui::TextColored(ImVec4(cyan.accent.r, cyan.accent.g, cyan.accent.b, 1.0F),
                               "GUEST STREAM  |  %s  (%.*s)",
                               hudInfo.hostName.empty() ? "Host" : hudInfo.hostName.c_str(),
                               static_cast<int>(viewportDisplayModeName(currentMode).size()),
                               viewportDisplayModeName(currentMode).data());
            if (!hudInfo.codecSummary.empty()) {
                const auto rStats = renderer ? renderer->stats() : media::RendererStats{};
                const auto scaleLbl = media::videoScalingModeName(rStats.activeScalingMode);
                ImGui::Text("%s  |  %.1f FPS (jitter %.2f ms)  |  %.2f ms RTT  |  %u kbps  |  %.*s",
                            hudInfo.codecSummary.c_str(), hudInfo.fps, rStats.frameTimeJitterMs,
                            hudInfo.rttMs, hudInfo.bitrateKbps, static_cast<int>(scaleLbl.size()),
                            scaleLbl.data());
            }
            if (!hudInfo.permissionsSummary.empty()) {
                ImGui::TextDisabled("Permissions: %s", hudInfo.permissionsSummary.c_str());
            }
            const auto inpStats = inputPipeline.stats();
            const char* inputModeLabel = "ABS Cursor";
            if (cursorLocked) {
                inputModeLabel = "LOCKED (Raw Rel)";
            } else if (inpStats.grabState.manualReleased ||
                       inpStats.activeEffectiveMode == input::MouseTrackingMode::Relative) {
                inputModeLabel = "FREE (Click to Grab)";
            }
            ImGui::TextDisabled("Input: %s  |  Release: %s  |  HUD: %s  |  Fullscreen: %s  |  "
                                "Disconnect: %s",
                                inputModeLabel, config.hotkeys.releaseMouseChord.c_str(),
                                config.hotkeys.toggleHudChord.c_str(),
                                config.hotkeys.cycleFullscreenChord.c_str(),
                                config.hotkeys.disconnectChord.c_str());
        }
        ImGui::End();
    }

    [[nodiscard]] core::Status clearAndPresentBlank(std::string_view reason) {
        blanked = true;
        hudInfo.blankReason = std::string(reason);
        if (!renderer) {
            return {};
        }

        const bool renderOverlay = overlay.isInitialized();
        if (renderOverlay) {
            overlay.beginFrame();
            drawInStreamOverlay();
        }
        media::PresentHints hints{};
        hints.allowTearing = config.allowTearingVrr;
        hints.renderOverlayHud = renderOverlay;
        return renderer->presentBlank(hints);
    }

    void applyCursorLockState(bool locked, bool grabKeyboardToo = false) noexcept {
        if (remoteCursor != nullptr) {
            SDL_SetCursor(SDL_GetDefaultCursor());
            SDL_DestroyCursor(remoteCursor);
            remoteCursor = nullptr;
            activeRemoteCursorHash = 0U;
        }
        if (window != nullptr) {
            (void)SDL_SetWindowRelativeMouseMode(window, locked);
            (void)SDL_SetWindowMouseGrab(window, locked);
            (void)SDL_SetWindowKeyboardGrab(window, locked || grabKeyboardToo);
        }
        if (cursorLocked == locked) {
            return;
        }
        cursorLocked = locked;
        emitAction(locked ? ViewportAction::CursorLocked : ViewportAction::CursorReleased);
    }

    void applyGrabStateFromPipeline(const input::GuestGrabState& gs) noexcept {
        applyCursorLockState(gs.relativeMouse, gs.grabKeyboard);
    }

    void updateInputViewportBounds() noexcept {
        if (window == nullptr) {
            return;
        }
        int winW = 0;
        int winH = 0;
        SDL_GetWindowSize(window, &winW, &winH);
        const float w = static_cast<float>(std::max(1, winW));
        const float h = static_cast<float>(std::max(1, winH));
        input::VideoContentRect content{0.0F, 0.0F, w, h, 0U};

        if (renderer) {
            const auto rs = renderer->stats();
            if (rs.contentWidth > 0.5F && rs.contentHeight > 0.5F) {
                int pixW = 0;
                int pixH = 0;
                SDL_GetWindowSizeInPixels(window, &pixW, &pixH);
                const float scaleX = (pixW > 0) ? (w / static_cast<float>(pixW)) : 1.0F;
                const float scaleY = (pixH > 0) ? (h / static_cast<float>(pixH)) : 1.0F;
                content.x = rs.contentX * scaleX;
                content.y = rs.contentY * scaleY;
                content.width = rs.contentWidth * scaleX;
                content.height = rs.contentHeight * scaleY;
            }
        }
        inputPipeline.setViewportBounds(w, h, content);
    }

    void configureSdlRawInputHints() noexcept {
        (void)SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE, "0");
        (void)SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SPEED_SCALE, "1.0");
        (void)SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_WARP_MOTION, "0");
        (void)SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_MODE_CENTER, "1");
        (void)SDL_SetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD, "1");
        (void)SDL_SetHint(SDL_HINT_WINDOWS_RAW_KEYBOARD_EXCLUDE_HOTKEYS, "0");
    }

    void teardown() noexcept {
        inputPipeline.setEnabled(false, core::nowUs());
        inputPipeline.setSendCallback(nullptr);
        inputPipeline.setGrabStateCallback(nullptr);
        if (window != nullptr && cursorLocked) {
            (void)SDL_SetWindowRelativeMouseMode(window, false);
            (void)SDL_SetWindowMouseGrab(window, false);
            (void)SDL_SetWindowKeyboardGrab(window, false);
            cursorLocked = false;
        }

        if (renderer) {
            (void)renderer->setExclusiveFullscreen(false);
            renderer->setOverlayCallback(nullptr);
        }

        overlay.shutdown();

        if (renderer) {
            renderer->shutdown();
            renderer.reset();
        }
        if (gpuContext) {
            gpuContext->shutdown();
            gpuContext.reset();
        }
        if (remoteCursor != nullptr) {
            SDL_SetCursor(SDL_GetDefaultCursor());
            SDL_DestroyCursor(remoteCursor);
            remoteCursor = nullptr;
            activeRemoteCursorHash = 0U;
        }
        if (window != nullptr) {
            (void)SDL_SetWindowFullscreen(window, false);
            SDL_DestroyWindow(window);
            window = nullptr;
        }
        if (sdlVideoInit) {
            SDL_QuitSubSystem(SDL_INIT_VIDEO);
            sdlVideoInit = false;
        }

        windowHandle = {};
        currentMode = ViewportDisplayMode::Windowed;
        blanked = false;
        windowClosed = false;
        initialized = false;
    }
};

GuestStreamViewport::GuestStreamViewport() : impl_(std::make_unique<Impl>()) {}

GuestStreamViewport::~GuestStreamViewport() {
    shutdown();
}

void GuestStreamViewport::setActionCallback(ActionCallback callback) {
    impl_->onAction = std::move(callback);
}

void GuestStreamViewport::setInputSink(InputSendCallback callback) {
    impl_->userInputSink = std::move(callback);
    impl_->inputPipeline.setSendCallback(impl_->userInputSink);
}

void GuestStreamViewport::setHostCursorVisible(bool visible) noexcept {
    if (impl_->initialized) {
        impl_->inputPipeline.setHostCursorVisible(visible, core::nowUs());
    }
}

void GuestStreamViewport::setRemoteCursorShape(const core::CursorShapeData& shape) noexcept {
    if (!impl_->initialized || impl_->window == nullptr || shape.width == 0U ||
        shape.height == 0U || shape.shapeHash == 0U ||
        shape.bgraPixels.size() !=
            static_cast<std::size_t>(shape.width) * static_cast<std::size_t>(shape.height) * 4U) {
        return;
    }
    if (impl_->renderer) {
        impl_->renderer->updateCursorShape(shape);
    }
    if (shape.shapeHash == impl_->activeRemoteCursorHash) {
        return;
    }

    SDL_Surface* surf = SDL_CreateSurfaceFrom(
        static_cast<int>(shape.width), static_cast<int>(shape.height), SDL_PIXELFORMAT_BGRA32,
        const_cast<void*>(static_cast<const void*>(shape.bgraPixels.data())),
        static_cast<int>(shape.width * 4U));
    if (surf == nullptr) {
        return;
    }

    const int hotX = std::clamp<int>(shape.hotspotX, 0, static_cast<int>(shape.width - 1U));
    const int hotY = std::clamp<int>(shape.hotspotY, 0, static_cast<int>(shape.height - 1U));
    SDL_Cursor* nextCursor = SDL_CreateColorCursor(surf, hotX, hotY);
    SDL_DestroySurface(surf);
    if (nextCursor == nullptr) {
        return;
    }

    (void)SDL_SetCursor(nextCursor);
    if (impl_->remoteCursor != nullptr) {
        SDL_DestroyCursor(impl_->remoteCursor);
    }
    impl_->remoteCursor = nextCursor;
    impl_->activeRemoteCursorHash = shape.shapeHash;
}

void GuestStreamViewport::setInputPermissions(bool keyboardAllowed, bool mouseAllowed) noexcept {
    if (impl_->initialized) {
        impl_->inputPipeline.setInputPermissions(keyboardAllowed, mouseAllowed, core::nowUs());
    }
}

void GuestStreamViewport::tickInputCapture() noexcept {
    if (impl_->initialized) {
        impl_->inputPipeline.tick(core::nowUs());
    }
}

core::Status GuestStreamViewport::initialize(const GuestViewportConfig& config,
                                             std::unique_ptr<media::IGpuContext> gpuContext,
                                             std::unique_ptr<media::IVideoRenderer> renderer) {
    shutdown();

    impl_->config = config;
    impl_->hudVisible = config.showHudInitially;
    impl_->viewScreenGranted = true;
    impl_->connected = true;
    impl_->blanked = false;
    impl_->windowClosed = false;

    impl_->releaseMouseChord = parseHotkeyChord(config.hotkeys.releaseMouseChord);
    impl_->toggleHudChord = parseHotkeyChord(config.hotkeys.toggleHudChord);
    impl_->cycleFullscreenChord = parseHotkeyChord(config.hotkeys.cycleFullscreenChord);
    impl_->disconnectChord = parseHotkeyChord(config.hotkeys.disconnectChord);

    impl_->configureSdlRawInputHints();

    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        return core::makeError(core::ErrorCode::RendererError,
                               std::string("SDL_InitSubSystem failed in GuestStreamViewport: ") +
                                   SDL_GetError());
    }
    impl_->sdlVideoInit = true;

    SDL_WindowFlags winFlags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (config.startHidden) {
        winFlags |= SDL_WINDOW_HIDDEN;
    }

    impl_->window = SDL_CreateWindow(config.windowTitle.c_str(), static_cast<int>(config.width),
                                     static_cast<int>(config.height), winFlags);
    if (impl_->window == nullptr) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError,
                               std::string("SDL_CreateWindow failed in GuestStreamViewport: ") +
                                   SDL_GetError());
    }

    auto hwndRes = extractNativeWindowHandle(impl_->window);
    if (!hwndRes.has_value()) {
        shutdown();
        return std::unexpected(std::move(hwndRes.error()));
    }
    impl_->windowHandle = *hwndRes;

    impl_->gpuContext = gpuContext ? std::move(gpuContext) : media::createPlatformGpuContext();
    if (!impl_->gpuContext) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError,
                               "Failed to create platform IGpuContext for GuestStreamViewport");
    }
    if (!impl_->gpuContext->isInitialized()) {
        if (auto st = impl_->gpuContext->initializeBestDecodeAdapter(0U); !st.has_value()) {
            shutdown();
            return st;
        }
    }

    impl_->renderer = renderer ? std::move(renderer) : media::createPlatformVideoRenderer();
    if (!impl_->renderer) {
        shutdown();
        return core::makeError(core::ErrorCode::RendererError,
                               "Failed to create platform IVideoRenderer for GuestStreamViewport");
    }

    int pixW = static_cast<int>(config.width);
    int pixH = static_cast<int>(config.height);
    (void)SDL_GetWindowSizeInPixels(impl_->window, &pixW, &pixH);

    media::VideoRendererConfig rendCfg{};
    rendCfg.viewportWidth = static_cast<std::uint32_t>(std::max(1, pixW));
    rendCfg.viewportHeight = static_cast<std::uint32_t>(std::max(1, pixH));
    rendCfg.allowTearingVrr = config.allowTearingVrr;
    rendCfg.requireNative1to1 = config.requireNative1to1;
    rendCfg.scalingMode = config.scalingMode;
    rendCfg.framePacingMode = config.framePacingMode;
    rendCfg.enableGpuCursorOverlay = config.enableGpuCursorOverlay;
    rendCfg.enableHdr10 = config.enableHdr10;
    rendCfg.prefer10BitOutput = config.prefer10BitOutput;

    if (auto st = impl_->renderer->initialize(impl_->windowHandle,
                                              impl_->gpuContext->nativeDevice(), rendCfg);
        !st.has_value()) {
        shutdown();
        return st;
    }

    // Wire zero-copy same-pass Dear ImGui overlay into the active D3D11 backbuffer pass
    if (auto ovSt = impl_->overlay.initialize(impl_->window, impl_->gpuContext->nativeDevice());
        ovSt.has_value()) {
        impl_->renderer->setOverlayCallback([this](const media::OverlayRenderTarget& target) {
            impl_->overlay.renderInActivePass(target);
        });
    }

    impl_->initialized = true;

    input::GuestInputPipelineConfig inpCfg{};
    inpCfg.mouseMode =
        config.autoMouseModeSwitch ? config.mouseMode : input::MouseTrackingMode::Relative;
    inpCfg.grabSystemShortcuts = config.grabSystemShortcuts;
    inpCfg.mouseCoalesceWindowUs = 1000LL;
    inpCfg.stateSyncIntervalUs = 250'000LL;
    impl_->inputPipeline.setConfig(inpCfg);
    impl_->inputPipeline.setSendCallback(impl_->userInputSink);
    impl_->inputPipeline.setGrabStateCallback([this](const input::GuestGrabState& gs) {
        if (impl_->initialized) {
            impl_->applyGrabStateFromPipeline(gs);
        }
    });
    impl_->updateInputViewportBounds();
    impl_->inputPipeline.setEnabled(true, core::nowUs());
    const bool hasSdlFocus = (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_INPUT_FOCUS) != 0U;
    impl_->inputPipeline.setViewportFocused(hasSdlFocus, core::nowUs());

    if (!config.startHidden && config.displayMode != ViewportDisplayMode::Windowed) {
        if (auto dmSt = setDisplayMode(config.displayMode); !dmSt.has_value()) {
            RP_LOG_WARN(core::LogCategory::Ui,
                        "Initial display mode '{}' unavailable; staying Windowed: {}",
                        viewportDisplayModeName(config.displayMode), dmSt.error().message);
        }
    }

    // Immediately submit a pure-black waiting frame (+ same-pass HUD) so DWM never flashes an
    // uninitialized white swapchain surface before Host frame #1 arrives.
    if (impl_->renderer) {
        const bool renderOverlay = impl_->overlay.isInitialized() && impl_->hudVisible;
        if (renderOverlay) {
            impl_->overlay.beginFrame();
            impl_->drawInStreamOverlay();
        }
        media::PresentHints hints{};
        hints.allowTearing = config.allowTearingVrr;
        hints.renderOverlayHud = renderOverlay;
        (void)impl_->renderer->presentBlank(hints);
    }

    RP_LOG_INFO(core::LogCategory::Ui,
                "GuestStreamViewport initialized ({}x{}, mode={}, zero-copy DXGI Flip-Model)",
                rendCfg.viewportWidth, rendCfg.viewportHeight,
                viewportDisplayModeName(impl_->currentMode));
    return {};
}

void GuestStreamViewport::show() noexcept {
    if (!impl_->initialized || impl_->window == nullptr) {
        return;
    }
    (void)SDL_ShowWindow(impl_->window);
    (void)SDL_RaiseWindow(impl_->window);
    impl_->updateInputViewportBounds();
    const bool hasSdlFocus = (SDL_GetWindowFlags(impl_->window) & SDL_WINDOW_INPUT_FOCUS) != 0U;
    impl_->inputPipeline.setViewportFocused(hasSdlFocus, core::nowUs());
}

void GuestStreamViewport::setHudInfo(const GuestViewportHudInfo& info) {
    impl_->hudInfo = info;
}

core::Status GuestStreamViewport::setDisplayMode(ViewportDisplayMode mode) {
    if (!impl_->initialized || impl_->window == nullptr || !impl_->renderer) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestStreamViewport is not initialized");
    }
    if (mode == impl_->currentMode) {
        return {};
    }

    // Always exit Exclusive Fullscreen cleanly before switching modes
    if (impl_->currentMode == ViewportDisplayMode::ExclusiveFullscreen) {
        (void)impl_->renderer->setExclusiveFullscreen(false);
    }

    switch (mode) {
    case ViewportDisplayMode::Windowed: {
        (void)SDL_SetWindowFullscreen(impl_->window, false);
        break;
    }
    case ViewportDisplayMode::BorderlessFullscreen: {
        (void)SDL_SetWindowFullscreenMode(impl_->window, nullptr);
        if (!SDL_SetWindowFullscreen(impl_->window, true)) {
            return core::makeError(core::ErrorCode::RendererError,
                                   std::string("SDL_SetWindowFullscreen(borderless) failed: ") +
                                       SDL_GetError());
        }
        break;
    }
    case ViewportDisplayMode::ExclusiveFullscreen: {
        (void)SDL_SetWindowFullscreen(impl_->window, true);
        if (auto st = impl_->renderer->setExclusiveFullscreen(true); !st.has_value()) {
            // Graceful fallback to Borderless DirectFlip (still 0 extra compositor copies!)
            RP_LOG_WARN(core::LogCategory::Ui,
                        "DXGI Exclusive Fullscreen unavailable ({}); falling back to Borderless "
                        "DirectFlip",
                        st.error().message);
            impl_->currentMode = ViewportDisplayMode::BorderlessFullscreen;
            impl_->emitAction(ViewportAction::DisplayModeChanged);
            return st;
        }
        break;
    }
    }

    impl_->currentMode = mode;

    int pixW = 0;
    int pixH = 0;
    if (SDL_GetWindowSizeInPixels(impl_->window, &pixW, &pixH) && pixW > 0 && pixH > 0) {
        (void)impl_->renderer->resize(static_cast<std::uint32_t>(pixW),
                                      static_cast<std::uint32_t>(pixH));
    }

    impl_->emitAction(ViewportAction::DisplayModeChanged);
    return {};
}

core::Status GuestStreamViewport::resize(std::uint32_t width, std::uint32_t height) {
    if (!impl_->initialized || !impl_->renderer) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestStreamViewport is not initialized");
    }
    if (width == 0U || height == 0U) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "Viewport resize dimensions must be non-zero");
    }
    if (impl_->window != nullptr && impl_->currentMode == ViewportDisplayMode::Windowed) {
        (void)SDL_SetWindowSize(impl_->window, static_cast<int>(width), static_cast<int>(height));
    }
    impl_->updateInputViewportBounds();
    return impl_->renderer->resize(width, height);
}

void GuestStreamViewport::setCursorLocked(bool locked) noexcept {
    if (!impl_->initialized) {
        return;
    }
    if (locked && (!impl_->connected || !impl_->viewScreenGranted)) {
        return; // Never lock cursor on a disconnected or ViewScreen-revoked canvas
    }
    if (locked) {
        impl_->inputPipeline.activateCapture(core::nowUs());
    } else {
        impl_->inputPipeline.handleLocalHotkeyTriggered(0U, true, core::nowUs());
    }
    impl_->applyCursorLockState(locked, impl_->config.grabSystemShortcuts);
}

void GuestStreamViewport::handleFocusChanged(bool focused) noexcept {
    if (!impl_->initialized) {
        return;
    }
    impl_->inputPipeline.setViewportFocused(focused, core::nowUs());
    if (!focused) {
        // Automatic cursor unlock on focus loss so Alt-Tab / UAC never traps the user's mouse
        impl_->applyCursorLockState(false, false);
    }
}

bool GuestStreamViewport::processKeyChord(std::uint8_t activeModifiers, std::string_view keyName) {
    if (!impl_->initialized) {
        return false;
    }

    impl_->pendingEscapeChordHandled = false;
    impl_->pendingReleaseGrabChord = false;

    if (impl_->releaseMouseChord.has_value() &&
        impl_->releaseMouseChord->matches(activeModifiers, keyName)) {
        impl_->pendingEscapeChordHandled = true;
        impl_->pendingReleaseGrabChord = true;
        impl_->inputPipeline.handleLocalHotkeyTriggered(0U, true, core::nowUs());
        impl_->applyCursorLockState(false, false);
        return true;
    }
    if (impl_->toggleHudChord.has_value() &&
        impl_->toggleHudChord->matches(activeModifiers, keyName)) {
        impl_->pendingEscapeChordHandled = true;
        impl_->hudVisible = !impl_->hudVisible;
        impl_->emitAction(ViewportAction::HudToggled);
        return true;
    }
    if (impl_->cycleFullscreenChord.has_value() &&
        impl_->cycleFullscreenChord->matches(activeModifiers, keyName)) {
        impl_->pendingEscapeChordHandled = true;
        const auto nextMode = (impl_->currentMode == ViewportDisplayMode::Windowed)
                                  ? ViewportDisplayMode::BorderlessFullscreen
                                  : ViewportDisplayMode::Windowed;
        (void)setDisplayMode(nextMode);
        return true;
    }
    if (impl_->disconnectChord.has_value() &&
        impl_->disconnectChord->matches(activeModifiers, keyName)) {
        impl_->pendingEscapeChordHandled = true;
        impl_->pendingReleaseGrabChord = true;
        impl_->inputPipeline.handleLocalHotkeyTriggered(0U, true, core::nowUs());
        impl_->applyCursorLockState(false, false);
        impl_->emitAction(ViewportAction::DisconnectRequested);
        return true;
    }
    return false;
}

core::Status GuestStreamViewport::setViewScreenGranted(bool granted) {
    if (!impl_->initialized) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestStreamViewport is not initialized");
    }
    impl_->viewScreenGranted = granted;
    impl_->hudInfo.viewScreenGranted = granted;
    impl_->inputPipeline.setEnabled(granted && impl_->connected, core::nowUs());

    if (!granted) {
        // Instant cursor unlock + immediate pure-black swapchain clear
        impl_->applyCursorLockState(false, false);
        return impl_->clearAndPresentBlank("Host revoked ViewScreen permission.");
    }

    if (impl_->connected) {
        impl_->blanked = false;
        impl_->hudInfo.blankReason.clear();
    }
    return {};
}

core::Status GuestStreamViewport::notifyDisconnected(std::string_view reason) {
    if (!impl_->initialized) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestStreamViewport is not initialized");
    }
    impl_->connected = false;
    impl_->hudInfo.connected = false;
    impl_->inputPipeline.setEnabled(false, core::nowUs());
    impl_->applyCursorLockState(false, false);
    return impl_->clearAndPresentBlank(reason);
}

core::Status GuestStreamViewport::presentFrame(const core::GpuVideoFrame& frame) {
    if (!impl_->initialized || !impl_->renderer) {
        return core::makeError(core::ErrorCode::NotInitialized,
                               "GuestStreamViewport is not initialized");
    }

    // Never display stale or unauthorized video frames while disconnected or ViewScreen revoked
    if (!impl_->connected || !impl_->viewScreenGranted || impl_->blanked) {
        return {};
    }

    const bool renderOverlay = impl_->overlay.isInitialized() && impl_->hudVisible;
    if (renderOverlay) {
        impl_->overlay.beginFrame();
        impl_->drawInStreamOverlay();
    }

    media::PresentHints hints{};
    hints.allowTearing = impl_->config.allowTearingVrr;
    hints.renderOverlayHud = renderOverlay;
    auto st = impl_->renderer->present(frame, hints);
    if (st.has_value()) {
        impl_->updateInputViewportBounds();
    }
    return st;
}

bool GuestStreamViewport::handleSdlEvent(const void* sdlEventPtr) {
    if (!impl_->initialized || impl_->windowClosed) {
        return false;
    }
    if (sdlEventPtr == nullptr) {
        return true;
    }

    const auto& ev = *static_cast<const SDL_Event*>(sdlEventPtr);
    const SDL_WindowID ownId = (impl_->window != nullptr) ? SDL_GetWindowID(impl_->window) : 0U;

    auto extractWinId = [](const SDL_Event& e) noexcept -> SDL_WindowID {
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

    const SDL_WindowID evWinId = extractWinId(ev);
    if (ownId != 0U && evWinId != 0U && evWinId != ownId) {
        return true;
    }

    (void)impl_->overlay.processEvent(&ev);

    switch (ev.type) {
    case SDL_EVENT_QUIT:
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
        impl_->windowClosed = true;
        impl_->applyCursorLockState(false);
        impl_->emitAction(ViewportAction::WindowClosed);
        return false;

    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
        const auto w = static_cast<std::uint32_t>(std::max(1, ev.window.data1));
        const auto h = static_cast<std::uint32_t>(std::max(1, ev.window.data2));
        impl_->updateInputViewportBounds();
        (void)impl_->renderer->resize(w, h);
        break;
    }

    case SDL_EVENT_WINDOW_FOCUS_LOST:
    case SDL_EVENT_WINDOW_MINIMIZED:
        handleFocusChanged(false);
        break;

    case SDL_EVENT_WINDOW_FOCUS_GAINED:
        handleFocusChanged(true);
        break;

    case SDL_EVENT_MOUSE_MOTION:
        if (impl_->connected && impl_->viewScreenGranted) {
            impl_->inputPipeline.onMouseMotion(input::RawMouseMotionInput{
                .x = ev.motion.x,
                .y = ev.motion.y,
                .dx = static_cast<std::int32_t>(std::llround(ev.motion.xrel)),
                .dy = static_cast<std::int32_t>(std::llround(ev.motion.yrel)),
                .timestampUs = core::nowUs(),
            });
        }
        break;

    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        const bool pressed = (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        if (pressed && impl_->connected && impl_->viewScreenGranted) {
            impl_->inputPipeline.activateCapture(core::nowUs());
            if (impl_->config.autoLockCursorOnFocus && !impl_->cursorLocked &&
                (!impl_->config.autoMouseModeSwitch ||
                 impl_->inputPipeline.effectiveMouseMode() == input::MouseTrackingMode::Relative)) {
                setCursorLocked(true);
            }
        }
        if (impl_->connected && impl_->viewScreenGranted) {
            impl_->inputPipeline.onMouseButton(input::RawMouseButtonInput{
                .sdlButton = ev.button.button,
                .down = pressed,
                .x = ev.button.x,
                .y = ev.button.y,
                .timestampUs = core::nowUs(),
            });
        }
        break;
    }

    case SDL_EVENT_MOUSE_WHEEL:
        if (impl_->connected && impl_->viewScreenGranted) {
            const float sign = (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? -1.0F : 1.0F;
            const auto dx = static_cast<std::int16_t>(std::clamp(
                std::lround(static_cast<double>(ev.wheel.x) * sign * 120.0), -32768L, 32767L));
            const auto dy = static_cast<std::int16_t>(std::clamp(
                std::lround(static_cast<double>(ev.wheel.y) * sign * 120.0), -32768L, 32767L));
            impl_->inputPipeline.onMouseWheel(input::RawMouseWheelInput{
                .deltaX = dx,
                .deltaY = dy,
                .highResolution = true,
                .timestampUs = core::nowUs(),
            });
        }
        break;

    case SDL_EVENT_KEY_DOWN: {
        bool matchedChord = false;
        const char* name = SDL_GetKeyName(ev.key.key);
        if (name != nullptr && name[0] != '\0') {
            matchedChord = processKeyChord(modifiersFromSdl(ev.key.mod), name);
        }
        if (matchedChord) {
            impl_->inputPipeline.suppressKeyUpOnce(static_cast<std::uint16_t>(ev.key.scancode));
        } else if (impl_->connected && impl_->viewScreenGranted) {
            impl_->inputPipeline.onKeyEvent(input::RawKeyEventInput{
                .sdlScancode = static_cast<std::uint16_t>(ev.key.scancode),
                .down = true,
                .repeat = ev.key.repeat,
                .timestampUs = core::nowUs(),
            });
        }
        break;
    }

    case SDL_EVENT_KEY_UP:
        if (impl_->connected && impl_->viewScreenGranted) {
            impl_->inputPipeline.onKeyEvent(input::RawKeyEventInput{
                .sdlScancode = static_cast<std::uint16_t>(ev.key.scancode),
                .down = false,
                .repeat = false,
                .timestampUs = core::nowUs(),
            });
        }
        break;

    default:
        break;
    }

    return !impl_->windowClosed;
}

bool GuestStreamViewport::pumpEvents() {
    if (!impl_->initialized || impl_->windowClosed) {
        return false;
    }

    SDL_Event ev{};
    while (SDL_PollEvent(&ev)) {
        if (!handleSdlEvent(&ev)) {
            return false;
        }
    }

    return !impl_->windowClosed;
}

void GuestStreamViewport::shutdown() noexcept {
    if (impl_) {
        impl_->teardown();
    }
}

void GuestStreamViewport::setScalingMode(media::VideoScalingMode mode) noexcept {
    if (impl_) {
        impl_->config.scalingMode = mode;
        if (impl_->renderer) {
            impl_->renderer->setScalingMode(mode);
        }
    }
}

void GuestStreamViewport::setFramePacingMode(media::FramePacingMode mode,
                                             double targetRefreshHz) noexcept {
    if (impl_) {
        impl_->config.framePacingMode = mode;
        if (impl_->renderer) {
            impl_->renderer->setFramePacingMode(mode, targetRefreshHz);
        }
    }
}

bool GuestStreamViewport::isInitialized() const noexcept {
    return impl_ && impl_->initialized;
}

std::uint32_t GuestStreamViewport::windowId() const noexcept {
    return (impl_ && impl_->window != nullptr)
               ? static_cast<std::uint32_t>(SDL_GetWindowID(impl_->window))
               : 0U;
}

ViewportDisplayMode GuestStreamViewport::displayMode() const noexcept {
    return impl_ ? impl_->currentMode : ViewportDisplayMode::Windowed;
}

bool GuestStreamViewport::isCursorLocked() const noexcept {
    return impl_ && impl_->cursorLocked;
}

bool GuestStreamViewport::isHudVisible() const noexcept {
    return impl_ && impl_->hudVisible;
}

bool GuestStreamViewport::isBlanked() const noexcept {
    return impl_ && impl_->blanked;
}

bool GuestStreamViewport::isZeroCopyFlipModel() const noexcept {
    return impl_ && impl_->initialized && impl_->renderer != nullptr;
}

input::GuestInputPipelineStats GuestStreamViewport::inputStats() const noexcept {
    return impl_ ? impl_->inputPipeline.stats() : input::GuestInputPipelineStats{};
}

media::RendererStats GuestStreamViewport::rendererStats() const noexcept {
    return (impl_ && impl_->renderer) ? impl_->renderer->stats() : media::RendererStats{};
}

core::NativeGpuDeviceHandle GuestStreamViewport::nativeGpuDevice() const noexcept {
    return (impl_ && impl_->gpuContext) ? impl_->gpuContext->nativeDevice()
                                        : core::NativeGpuDeviceHandle{};
}

media::DisplayOutputInfo GuestStreamViewport::activeDisplay() const noexcept {
    return (impl_ && impl_->gpuContext && impl_->gpuContext->isInitialized())
               ? impl_->gpuContext->activeDisplay()
               : media::DisplayOutputInfo{};
}

core::NativeWindowHandle GuestStreamViewport::nativeWindowHandle() const noexcept {
    return impl_ ? impl_->windowHandle : core::NativeWindowHandle{};
}

} // namespace remoteplay::ui
