include(RemotePlayTargets)

# 1. rp_core
rp_add_module(
    NAME rp_core
    ALIAS Core
    PRIVATE_LIBS
        spdlog::spdlog
        nlohmann_json::nlohmann_json
    WIN32_LIBS
        avrt
)

# 2. rp_protocol (zero-dependency binary wire protocol shared by Host, Guest & Signaling)
rp_add_module(
    NAME rp_protocol
    ALIAS Protocol
    PUBLIC_LIBS
        RemotePlay::Core
)

# 3. rp_security (depends on: rp_core)
rp_add_module(
    NAME rp_security
    ALIAS Security
    PUBLIC_LIBS
        RemotePlay::Core
    PRIVATE_LIBS
        OpenSSL::SSL
        OpenSSL::Crypto
    WIN32_LIBS
        crypt32
)

# 4. rp_media (depends on: rp_core, rp_protocol; compiles HLSL shaders on Windows)
set(RP_MEDIA_GENERATED_SHADERS "")
set(RP_MEDIA_EXTRA_INCLUDE_DIRS "")
if(WIN32)
    include(HlslShaders)
    set(RP_GENERATED_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
    rp_add_hlsl_shaders(
        OUT_VAR RP_MEDIA_GENERATED_SHADERS
        SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/shaders"
        OUT_DIR "${RP_GENERATED_SHADER_DIR}"
        SPECS
            "CscToPacked444.hlsl|cs_5_0|CS_RgbToPacked444|g_csRgbToPacked444_1to1|CscToPacked444_1to1_cs.h|RP_CSC_ENABLE_SCALING=0"
            "CscToPacked444.hlsl|cs_5_0|CS_RgbToPacked444|g_csRgbToPacked444_Scaled|CscToPacked444_Scaled_cs.h|RP_CSC_ENABLE_SCALING=1"
            "CscToPlanar444.hlsl|cs_5_0|CS_RgbToPlanar444|g_csRgbToPlanar444_1to1|CscToPlanar444_1to1_cs.h|RP_CSC_ENABLE_SCALING=0"
            "CscToPlanar444.hlsl|cs_5_0|CS_RgbToPlanar444|g_csRgbToPlanar444_Scaled|CscToPlanar444_Scaled_cs.h|RP_CSC_ENABLE_SCALING=1"
            "CscTo420.hlsl|cs_5_0|CS_RgbToSemiPlanar420|g_csRgbToSemiPlanar420_1to1|CscTo420_1to1_cs.h|RP_CSC_ENABLE_SCALING=0"
            "CscTo420.hlsl|cs_5_0|CS_RgbToSemiPlanar420|g_csRgbToSemiPlanar420_Scaled|CscTo420_Scaled_cs.h|RP_CSC_ENABLE_SCALING=1"
            "PresentFullscreenVS.hlsl|vs_5_0|VS_Fullscreen|g_vsPresentFullscreen|PresentFullscreen_vs.h"
            "PresentYuvToRgbPS.hlsl|ps_5_0|PS_YuvToRgb|g_psPresentYuvToRgb|PresentYuvToRgb_ps.h"
            "PresentYuvToRgbPS.hlsl|ps_5_0|PS_YuvToRgb|g_psPresentYuvToRgbLanczos|PresentYuvToRgb_Lanczos_ps.h|RP_PRESENT_LANCZOS=1"
            "PresentCursor.hlsl|vs_5_0|VS_CursorSprite|g_vsPresentCursor|PresentCursor_vs.h"
            "PresentCursor.hlsl|ps_5_0|PS_CursorSprite|g_psPresentCursor|PresentCursor_ps.h"
    )
    set(RP_MEDIA_EXTRA_INCLUDE_DIRS "${RP_GENERATED_SHADER_DIR}")
endif()

rp_add_module(
    NAME rp_media
    ALIAS Media
    EXTRA_WIN32_DIRS
        platform/windows
    EXTRA_SOURCES
        ${RP_MEDIA_GENERATED_SHADERS}
    INCLUDE_DIRS
        ${RP_MEDIA_EXTRA_INCLUDE_DIRS}
    SYSTEM_INCLUDE_DIRS
        ${FFMPEG_INCLUDE_DIRS}
    LINK_DIRS
        ${FFMPEG_LIBRARY_DIRS}
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Protocol
    PRIVATE_LIBS
        Opus::opus
        ${FFMPEG_LIBRARIES}
    WIN32_LIBS
        VPL::dispatcher
        d3d11
        dxgi
        dwmapi
        mmdevapi
        ole32
        runtimeobject
)

# 5. rp_network (depends on: rp_core, rp_protocol, rp_security)
rp_add_module(
    NAME rp_network
    ALIAS Network
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Security
    PRIVATE_LIBS
        LibDataChannel::LibDataChannel
        OpenSSL::SSL
        OpenSSL::Crypto
        nlohmann_json::nlohmann_json
    WIN32_LIBS
        ws2_32
        iphlpapi
)
if(WIN32 AND MSVC)
    # Upstream libdatachannel exports `struct RTC_CPP_EXPORT Message : std::vector<std::byte>`
    # when built as a DLL with RTC_ENABLE_MEDIA=1, causing LNK2005 on non-LTCG MSVC builds
    # (Debug/RelWithDebInfo/ASan) whenever another TU instantiates std::vector<std::byte>.
    target_link_options(rp_network INTERFACE $<$<NOT:$<CONFIG:Release>>:/FORCE:MULTIPLE>)
endif()

# 6. rp_input (depends on: rp_core, rp_protocol, rp_security)
rp_add_module(
    NAME rp_input
    ALIAS Input
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Security
    PRIVATE_LIBS
        SDL3::SDL3
    WIN32_LIBS
        user32
        advapi32
        wtsapi32
        wintrust
)

# 7. rp_host (isolated Host engine)
rp_add_module(
    NAME rp_host
    ALIAS Host
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Media
        RemotePlay::Network
        RemotePlay::Input
        RemotePlay::Security
)

# 8. rp_guest (isolated Guest engine)
rp_add_module(
    NAME rp_guest
    ALIAS Guest
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Media
        RemotePlay::Network
        RemotePlay::Input
        RemotePlay::Security
)

# 9. rp_session (unified dual-mode coordinator switching between rp_host and rp_guest)
rp_add_module(
    NAME rp_session
    ALIAS Session
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Host
        RemotePlay::Guest
)

# 10. rp_ui (depends on: rp_core, rp_session)
rp_add_module(
    NAME rp_ui
    ALIAS UI
    EXCLUDE_NON_WIN32_REGEX
        "(SdlDxgiOverlayHost|WindowsSystemTray)\\.cpp$"
    PUBLIC_LIBS
        RemotePlay::Core
        RemotePlay::Session
    PRIVATE_LIBS
        SDL3::SDL3
        imgui::imgui
    WIN32_LIBS
        d3d11
        dxgi
        shell32
        user32
        psapi
)

# Aggregate interface target for tests, benchmarks, and multi-module tools
add_library(rp_all_modules INTERFACE)
add_library(RemotePlay::AllModules ALIAS rp_all_modules)
target_link_libraries(
    rp_all_modules
    INTERFACE
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Security
        RemotePlay::Media
        RemotePlay::Network
        RemotePlay::Input
        RemotePlay::Host
        RemotePlay::Guest
        RemotePlay::Session
        RemotePlay::UI
)
