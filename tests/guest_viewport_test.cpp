#include "remoteplay/core/Clock.hpp"
#include "remoteplay/ui/GuestStreamViewport.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <iostream>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
// clang-format off
#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#endif
// clang-format on
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace remoteplay::ui {
namespace {

#ifdef _WIN32
[[nodiscard]] Microsoft::WRL::ComPtr<ID3D11Texture2D>
createTestBgraTexture(ID3D11Device* device, std::uint32_t width, std::uint32_t height,
                      std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4U);
    for (std::size_t i = 0U; i < pixels.size(); i += 4U) {
        pixels[i + 0U] = b;
        pixels[i + 1U] = g;
        pixels[i + 2U] = r;
        pixels[i + 3U] = 255U;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1U;
    desc.ArraySize = 1U;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1U;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA init{};
    init.pSysMem = pixels.data();
    init.SysMemPitch = width * 4U;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
    if (FAILED(device->CreateTexture2D(&desc, &init, &tex))) {
        return nullptr;
    }
    return tex;
}

[[nodiscard]] core::GpuVideoFrame makeFrameFromTexture(ID3D11Texture2D* tex, std::uint32_t w,
                                                       std::uint32_t h, std::uint64_t idx) {
    core::GpuVideoFrame f{};
    f.surface.texture = tex;
    f.surface.subresourceIndex = 0U;
    f.surface.backend = core::GpuBackend::D3D11;
    f.surface.pixelFormat = core::PixelFormat::Bgra8;
    f.surface.width = w;
    f.surface.height = h;
    f.colorSpace = core::ColorSpaceInfo::sdrBt709Full444();
    f.frameIndex = idx;
    f.captureTimestampUs = core::nowUs();
    return f;
}
#endif

// ---------------------------------------------------------------------------
// Test 1: Configurable Hotkey Chord Parsing & Exact Modifier Matching
// ---------------------------------------------------------------------------
TEST(GuestViewportTest, HotkeyChordParser_ParsesAndMatchesConfigurableChords) {
    const auto release = parseHotkeyChord("Ctrl+Alt+Shift+G");
    ASSERT_TRUE(release.has_value());
    const std::uint8_t cas = static_cast<std::uint8_t>(KeyModifier::Ctrl) |
                             static_cast<std::uint8_t>(KeyModifier::Alt) |
                             static_cast<std::uint8_t>(KeyModifier::Shift);
    EXPECT_EQ(release->modifiers, cas);
    EXPECT_EQ(release->keyName, "G");
    EXPECT_TRUE(release->matches(cas, "g"));
    EXPECT_TRUE(release->matches(cas, "G"));
    EXPECT_FALSE(release->matches(static_cast<std::uint8_t>(KeyModifier::Ctrl), "G"));
    EXPECT_FALSE(release->matches(cas, "H"));

    const auto fs = parseHotkeyChord("  alt + enter ");
    ASSERT_TRUE(fs.has_value());
    EXPECT_EQ(fs->modifiers, static_cast<std::uint8_t>(KeyModifier::Alt));
    EXPECT_EQ(fs->keyName, "ENTER");
    EXPECT_TRUE(fs->matches(static_cast<std::uint8_t>(KeyModifier::Alt), "Enter"));

    // Invalid chords rejected cleanly
    EXPECT_FALSE(parseHotkeyChord("").has_value());
    EXPECT_FALSE(parseHotkeyChord("Ctrl+Alt").has_value());
    EXPECT_FALSE(parseHotkeyChord("Ctrl+A+B").has_value());
}

// ---------------------------------------------------------------------------
// Test 2: Zero-Copy Native DXGI Flip-Model Present with Same-Pass ImGui HUD
// ---------------------------------------------------------------------------
TEST(GuestViewportTest, GuestViewport_NativeDxgiZeroCopyPresent_WithSamePassOverlayHud) {
    GuestStreamViewport viewport;
    GuestViewportConfig cfg{};
    cfg.windowTitle = "RemotePlay UIX-003 ZeroCopy Test";
    cfg.width = 960U;
    cfg.height = 540U;
    cfg.displayMode = ViewportDisplayMode::Windowed;
    cfg.showHudInitially = true;
    cfg.startHidden = false;

    ASSERT_TRUE(viewport.initialize(cfg).has_value());
    ASSERT_TRUE(viewport.isInitialized());
    EXPECT_TRUE(viewport.isZeroCopyFlipModel());
    EXPECT_TRUE(viewport.nativeWindowHandle().valid());
    EXPECT_TRUE(viewport.nativeGpuDevice().valid());

    GuestViewportHudInfo hud{};
    hud.hostName = "GamingRig-4K";
    hud.codecSummary = "HEVC 10-bit 4:4:4 (Bit-Exact Lossless)";
    hud.fps = 120.0;
    hud.rttMs = 0.85;
    hud.bitrateKbps = 240000U;
    viewport.setHudInfo(hud);

#ifdef _WIN32
    auto* d3dDev = static_cast<ID3D11Device*>(viewport.nativeGpuDevice().device);
    auto tex = createTestBgraTexture(d3dDev, 960U, 540U, 30U, 180U, 220U);
    ASSERT_NE(tex, nullptr);

    for (std::uint64_t i = 1U; i <= 5U; ++i) {
        EXPECT_TRUE(viewport.pumpEvents());
        auto st = viewport.presentFrame(makeFrameFromTexture(tex.Get(), 960U, 540U, i));
        ASSERT_TRUE(st.has_value()) << st.error().message;
    }

    const auto stats = viewport.rendererStats();
    EXPECT_EQ(stats.presentedFrames, 5U);
    EXPECT_FALSE(stats.blanked);
    std::cout << "[UIX-003 Zero-Copy Viewport] presented_frames=" << stats.presentedFrames
              << ", last_submit_ms=" << stats.lastPresentSubmitMs
              << ", tearing=" << (stats.tearingActive ? "on" : "off") << "\n";
#endif

    viewport.shutdown();
    EXPECT_FALSE(viewport.isInitialized());
}

// ---------------------------------------------------------------------------
// Test 3: Windowed -> Smooth Resizes -> Borderless Fullscreen (0-Copy) -> Windowed
// ---------------------------------------------------------------------------
TEST(GuestViewportTest, GuestViewport_Windowed_Borderless_And_SmoothResize_WithoutDrop) {
    GuestStreamViewport viewport;
    GuestViewportConfig cfg{};
    cfg.width = 800U;
    cfg.height = 600U;
    cfg.displayMode = ViewportDisplayMode::Windowed;
    cfg.showHudInitially = true;
    cfg.startHidden = false;

    ASSERT_TRUE(viewport.initialize(cfg).has_value());

#ifdef _WIN32
    auto* d3dDev = static_cast<ID3D11Device*>(viewport.nativeGpuDevice().device);
    auto tex = createTestBgraTexture(d3dDev, 1280U, 720U, 64U, 200U, 128U);
    ASSERT_NE(tex, nullptr);

    // 1. Present in Windowed mode
    ASSERT_TRUE(
        viewport.presentFrame(makeFrameFromTexture(tex.Get(), 1280U, 720U, 1U)).has_value());

    // 2. Smoothly resize swapchain multiple times while actively presenting frames
    ASSERT_TRUE(viewport.resize(1280U, 720U).has_value());
    ASSERT_TRUE(
        viewport.presentFrame(makeFrameFromTexture(tex.Get(), 1280U, 720U, 2U)).has_value());
    ASSERT_TRUE(viewport.resize(1600U, 900U).has_value());
    ASSERT_TRUE(
        viewport.presentFrame(makeFrameFromTexture(tex.Get(), 1280U, 720U, 3U)).has_value());

    // 3. Switch to Borderless Fullscreen (DirectFlip zero-copy) and present
    ASSERT_TRUE(viewport.setDisplayMode(ViewportDisplayMode::BorderlessFullscreen).has_value());
    EXPECT_EQ(viewport.displayMode(), ViewportDisplayMode::BorderlessFullscreen);
    ASSERT_TRUE(
        viewport.presentFrame(makeFrameFromTexture(tex.Get(), 1280U, 720U, 4U)).has_value());

    // 4. Switch cleanly back to Windowed and continue presenting
    ASSERT_TRUE(viewport.setDisplayMode(ViewportDisplayMode::Windowed).has_value());
    EXPECT_EQ(viewport.displayMode(), ViewportDisplayMode::Windowed);
    ASSERT_TRUE(
        viewport.presentFrame(makeFrameFromTexture(tex.Get(), 1280U, 720U, 5U)).has_value());

    const auto stats = viewport.rendererStats();
    EXPECT_EQ(stats.presentedFrames, 5U);
    EXPECT_GE(stats.resizeCount, 2U);
#endif

    viewport.shutdown();
}

// ---------------------------------------------------------------------------
// Test 4: Instant Black-Screen Clearing on ViewScreen Revocation & Disconnect
// ---------------------------------------------------------------------------
TEST(GuestViewportTest,
     GuestViewport_InstantBlackScreenClear_OnDisconnect_And_ViewScreenRevocation) {
    GuestStreamViewport viewport;
    GuestViewportConfig cfg{};
    cfg.width = 640U;
    cfg.height = 360U;
    cfg.startHidden = false;

    ASSERT_TRUE(viewport.initialize(cfg).has_value());

#ifdef _WIN32
    auto* d3dDev = static_cast<ID3D11Device*>(viewport.nativeGpuDevice().device);
    auto tex = createTestBgraTexture(d3dDev, 640U, 360U, 240U, 100U, 40U);
    ASSERT_NE(tex, nullptr);

    // 1. Live streaming + cursor locked
    ASSERT_TRUE(viewport.presentFrame(makeFrameFromTexture(tex.Get(), 640U, 360U, 1U)).has_value());
    viewport.setCursorLocked(true);
    EXPECT_TRUE(viewport.isCursorLocked());
    EXPECT_FALSE(viewport.isBlanked());

    // 2. Host revokes ViewScreen -> instant black clear + immediate cursor unlock + frames dropped
    ASSERT_TRUE(viewport.setViewScreenGranted(false).has_value());
    EXPECT_TRUE(viewport.isBlanked());
    EXPECT_TRUE(viewport.rendererStats().blanked);
    EXPECT_FALSE(viewport.isCursorLocked());

    const std::uint64_t beforeRevokedFrames = viewport.rendererStats().presentedFrames;
    ASSERT_TRUE(viewport.presentFrame(makeFrameFromTexture(tex.Get(), 640U, 360U, 2U)).has_value());
    EXPECT_EQ(viewport.rendererStats().presentedFrames, beforeRevokedFrames);

    // 3. Host re-grants ViewScreen -> video presentation resumes cleanly
    ASSERT_TRUE(viewport.setViewScreenGranted(true).has_value());
    EXPECT_FALSE(viewport.isBlanked());
    ASSERT_TRUE(viewport.presentFrame(makeFrameFromTexture(tex.Get(), 640U, 360U, 3U)).has_value());
    EXPECT_EQ(viewport.rendererStats().presentedFrames, beforeRevokedFrames + 1U);
    EXPECT_FALSE(viewport.rendererStats().blanked);

    // 4. Session disconnects -> instant black clear & cursor lock blocked
    viewport.setCursorLocked(true);
    ASSERT_TRUE(viewport.notifyDisconnected("Host ended session").has_value());
    EXPECT_TRUE(viewport.isBlanked());
    EXPECT_TRUE(viewport.rendererStats().blanked);
    EXPECT_FALSE(viewport.isCursorLocked());
    viewport.setCursorLocked(true);
    EXPECT_FALSE(viewport.isCursorLocked());
#endif

    viewport.shutdown();
}

// ---------------------------------------------------------------------------
// Test 5: Cursor Grab, Focus-Loss Auto-Unlock & Configurable Hotkey Actions
// ---------------------------------------------------------------------------
TEST(GuestViewportTest, GuestViewport_CursorGrab_FocusLossAutoUnlock_And_HotkeyActions) {
    GuestStreamViewport viewport;
    std::vector<ViewportAction> actions;
    viewport.setActionCallback([&](ViewportAction a) { actions.push_back(a); });

    GuestViewportConfig cfg{};
    cfg.width = 640U;
    cfg.height = 360U;
    cfg.showHudInitially = true;
    cfg.startHidden = true;
    ASSERT_TRUE(viewport.initialize(cfg).has_value());

    // 1. Lock cursor -> focus loss automatically releases grab
    viewport.setCursorLocked(true);
    EXPECT_TRUE(viewport.isCursorLocked());
    viewport.handleFocusChanged(false);
    EXPECT_FALSE(viewport.isCursorLocked());

    // 2. Re-lock cursor -> Release Mouse hotkey (Ctrl+Alt+Shift+G) releases grab
    const std::uint8_t cas = static_cast<std::uint8_t>(KeyModifier::Ctrl) |
                             static_cast<std::uint8_t>(KeyModifier::Alt) |
                             static_cast<std::uint8_t>(KeyModifier::Shift);
    viewport.setCursorLocked(true);
    EXPECT_TRUE(viewport.processKeyChord(cas, "G"));
    EXPECT_FALSE(viewport.isCursorLocked());

    // 3. Toggle HUD hotkey (Ctrl+Alt+Shift+H) toggles HUD visibility
    EXPECT_TRUE(viewport.isHudVisible());
    EXPECT_TRUE(viewport.processKeyChord(cas, "H"));
    EXPECT_FALSE(viewport.isHudVisible());
    EXPECT_TRUE(viewport.processKeyChord(cas, "H"));
    EXPECT_TRUE(viewport.isHudVisible());

    // 4. Disconnect hotkey (Ctrl+Alt+Shift+Q) fires DisconnectRequested action
    bool sawDisconnect = false;
    viewport.setActionCallback([&](ViewportAction a) {
        if (a == ViewportAction::DisconnectRequested) {
            sawDisconnect = true;
        }
    });
    EXPECT_TRUE(viewport.processKeyChord(cas, "Q"));
    EXPECT_TRUE(sawDisconnect);

    viewport.shutdown();
}

} // namespace
} // namespace remoteplay::ui
