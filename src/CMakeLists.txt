set(RP_INCLUDE_DIR "${PROJECT_SOURCE_DIR}/include")

# 1. rp_core
add_library(
    rp_core
    STATIC
        core/CliOptions.cpp
        core/Clock.cpp
        core/Config.cpp
        core/Error.cpp
        core/Ids.cpp
        core/Logging.cpp
        core/SingleInstance.cpp
        core/ThreadUtils.cpp
        core/Version.cpp
)
add_library(RemotePlay::Core ALIAS rp_core)
target_include_directories(rp_core PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_core
    PUBLIC
        RemotePlay::Warnings
        RemotePlay::PerfFlags
    PRIVATE
        spdlog::spdlog
        nlohmann_json::nlohmann_json
)
if(WIN32)
    target_link_libraries(rp_core PRIVATE avrt)
endif()

# 2. rp_protocol (zero-dependency binary wire protocol shared by Host, Guest & Signaling)
add_library(
    rp_protocol
    STATIC
        protocol/LanDiscoveryProtocol.cpp
        protocol/ProtocolStub.cpp
        protocol/ReedSolomonFec.cpp
        protocol/SessionControlProtocol.cpp
)
add_library(RemotePlay::Protocol ALIAS rp_protocol)
target_include_directories(rp_protocol PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_protocol
    PUBLIC
        RemotePlay::Core
)

# 3. rp_security (depends on: rp_core)
add_library(
    rp_security
    STATIC
        security/CertificatePinning.cpp
        security/DeviceIdentity.cpp
        security/PairingCode.cpp
        security/PairingHandshake.cpp
        security/SavedHostStore.cpp
        security/SecurityStub.cpp
        security/TrustedDeviceStore.cpp
        security/WindowsDpapiKeystore.cpp
)
add_library(RemotePlay::Security ALIAS rp_security)
target_include_directories(rp_security PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_security
    PUBLIC
        RemotePlay::Core
    PRIVATE
        OpenSSL::SSL
        OpenSSL::Crypto
)
if(WIN32)
    target_link_libraries(rp_security PRIVATE crypt32)
endif()

# 4. rp_media (depends on: rp_core)
set(
    RP_MEDIA_SOURCES
    media/AudioCodecFactory.cpp
    media/AudioJitterSyncBuffer.cpp
    media/AudioSampleConverter.cpp
    media/BitstreamMetadata.cpp
    media/FidelityProfiles.cpp
    media/MediaStub.cpp
    media/OpusAudioCodec.cpp
    media/RawPcmAudioCodec.cpp
    media/SessionFidelityNegotiator.cpp
)
set(RP_GENERATED_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated_shaders")
if(WIN32)
    find_program(
        RP_FXC_EXECUTABLE
        NAMES fxc fxc.exe
        HINTS "$ENV{WindowsSdkDir}bin/$ENV{WindowsSDKVersion}x64"
        REQUIRED
    )
    file(MAKE_DIRECTORY "${RP_GENERATED_SHADER_DIR}")

    set(RP_SHADER_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/platform/windows/shaders")
    set(RP_SHADER_COMMON "${RP_SHADER_SRC_DIR}/CscCommon.hlsli")

    function(rp_compile_hlsl_cs hlsl_name entry_point var_name out_header_var scale_flag)
        set(src_path "${RP_SHADER_SRC_DIR}/${hlsl_name}")
        set(out_path "${RP_GENERATED_SHADER_DIR}/${out_header_var}")
        add_custom_command(
            OUTPUT "${out_path}"
            COMMAND
                "${RP_FXC_EXECUTABLE}" /nologo /T cs_5_0 /O3
                "/DRP_CSC_ENABLE_SCALING=${scale_flag}"
                /E "${entry_point}" /Vn "${var_name}"
                /Fh "${out_path}" "${src_path}"
            DEPENDS "${src_path}" "${RP_SHADER_COMMON}"
            COMMENT "Compiling HLSL compute shader ${hlsl_name} (${entry_point}, scale=${scale_flag})"
            VERBATIM
        )
    endfunction()

    rp_compile_hlsl_cs("CscToPacked444.hlsl" "CS_RgbToPacked444" "g_csRgbToPacked444_1to1" "CscToPacked444_1to1_cs.h" 0)
    rp_compile_hlsl_cs("CscToPacked444.hlsl" "CS_RgbToPacked444" "g_csRgbToPacked444_Scaled" "CscToPacked444_Scaled_cs.h" 1)
    rp_compile_hlsl_cs("CscToPlanar444.hlsl" "CS_RgbToPlanar444" "g_csRgbToPlanar444_1to1" "CscToPlanar444_1to1_cs.h" 0)
    rp_compile_hlsl_cs("CscToPlanar444.hlsl" "CS_RgbToPlanar444" "g_csRgbToPlanar444_Scaled" "CscToPlanar444_Scaled_cs.h" 1)
    rp_compile_hlsl_cs("CscTo420.hlsl" "CS_RgbToSemiPlanar420" "g_csRgbToSemiPlanar420_1to1" "CscTo420_1to1_cs.h" 0)
    rp_compile_hlsl_cs("CscTo420.hlsl" "CS_RgbToSemiPlanar420" "g_csRgbToSemiPlanar420_Scaled" "CscTo420_Scaled_cs.h" 1)

    function(rp_compile_hlsl_shader hlsl_name profile entry_point var_name out_header_var)
        set(src_path "${RP_SHADER_SRC_DIR}/${hlsl_name}")
        set(out_path "${RP_GENERATED_SHADER_DIR}/${out_header_var}")
        add_custom_command(
            OUTPUT "${out_path}"
            COMMAND
                "${RP_FXC_EXECUTABLE}" /nologo /T "${profile}" /O3
                /E "${entry_point}" /Vn "${var_name}"
                /Fh "${out_path}" "${src_path}"
            DEPENDS "${src_path}"
            COMMENT "Compiling HLSL shader ${hlsl_name} (${profile}:${entry_point})"
            VERBATIM
        )
    endfunction()

    rp_compile_hlsl_shader("PresentFullscreenVS.hlsl" "vs_5_0" "VS_Fullscreen" "g_vsPresentFullscreen" "PresentFullscreen_vs.h")
    rp_compile_hlsl_shader("PresentYuvToRgbPS.hlsl" "ps_5_0" "PS_YuvToRgb" "g_psPresentYuvToRgb" "PresentYuvToRgb_ps.h")

    list(
        APPEND
        RP_MEDIA_SOURCES
        platform/windows/D3D11GpuColorProcessor.cpp
        platform/windows/D3D11VideoRenderer.cpp
        platform/windows/DxgiDesktopDuplication.cpp
        platform/windows/DxgiGpuContext.cpp
        platform/windows/DxgiHdrSwapchainHelper.cpp
        platform/windows/FfmpegHardwareVideoDecoder.cpp
        platform/windows/NvencVideoEncoder.cpp
        platform/windows/WasapiAudioCapture.cpp
        platform/windows/WasapiAudioRenderer.cpp
        platform/windows/WindowsEncoderProbe.cpp
        "${RP_GENERATED_SHADER_DIR}/CscToPacked444_1to1_cs.h"
        "${RP_GENERATED_SHADER_DIR}/CscToPacked444_Scaled_cs.h"
        "${RP_GENERATED_SHADER_DIR}/CscToPlanar444_1to1_cs.h"
        "${RP_GENERATED_SHADER_DIR}/CscToPlanar444_Scaled_cs.h"
        "${RP_GENERATED_SHADER_DIR}/CscTo420_1to1_cs.h"
        "${RP_GENERATED_SHADER_DIR}/CscTo420_Scaled_cs.h"
        "${RP_GENERATED_SHADER_DIR}/PresentFullscreen_vs.h"
        "${RP_GENERATED_SHADER_DIR}/PresentYuvToRgb_ps.h"
    )
endif()

add_library(rp_media STATIC ${RP_MEDIA_SOURCES})
add_library(RemotePlay::Media ALIAS rp_media)
target_include_directories(rp_media PUBLIC "${RP_INCLUDE_DIR}")
target_include_directories(rp_media SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
target_link_directories(rp_media PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(
    rp_media
    PUBLIC
        RemotePlay::Core
        RemotePlay::Protocol
    PRIVATE
        Opus::opus
        ${FFMPEG_LIBRARIES}
)
if(WIN32)
    target_include_directories(rp_media PRIVATE "${RP_GENERATED_SHADER_DIR}")
    target_link_libraries(rp_media PRIVATE d3d11 dxgi mmdevapi ole32)
endif()

# 5. rp_network (depends on: rp_core, rp_protocol, rp_security)
add_library(
    rp_network
    STATIC
        network/DataChannelMultiplexer.cpp
        network/DelayGradientBwe.cpp
        network/LanDirectSignaling.cpp
        network/LanDiscovery.cpp
        network/NetworkRuntime.cpp
        network/NetworkStub.cpp
        network/PacketPacer.cpp
        network/PeerConnection.cpp
        network/QosDscp.cpp
        network/RtpMediaTransport.cpp
        network/SocketTuning.cpp
)
add_library(RemotePlay::Network ALIAS rp_network)
target_include_directories(rp_network PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_network
    PUBLIC
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Security
    PRIVATE
        LibDataChannel::LibDataChannel
        OpenSSL::SSL
        OpenSSL::Crypto
        nlohmann_json::nlohmann_json
)
if(WIN32)
    target_link_libraries(rp_network PRIVATE ws2_32 iphlpapi)
    if(MSVC)
        # Upstream libdatachannel exports `struct RTC_CPP_EXPORT Message : std::vector<std::byte>`
        # when built as a DLL with RTC_ENABLE_MEDIA=1, causing LNK2005 on non-LTCG MSVC builds
        # (Debug/RelWithDebInfo/ASan) whenever another TU instantiates std::vector<std::byte>.
        target_link_options(rp_network INTERFACE $<$<NOT:$<CONFIG:Release>>:/FORCE:MULTIPLE>)
    endif()
endif()

# 6. rp_input (depends on: rp_core, rp_protocol, rp_security)
add_library(rp_input STATIC input/InputStub.cpp)
add_library(RemotePlay::Input ALIAS rp_input)
target_include_directories(rp_input PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_input
    PUBLIC
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Security
    PRIVATE
        SDL3::SDL3
)

# 7. rp_host (isolated Host engine)
add_library(
    rp_host
    STATIC
        host/HostEngine.cpp
        host/HostSession.cpp
        host/HostStub.cpp
        host/LiveHostEngine.cpp
)
add_library(RemotePlay::Host ALIAS rp_host)
target_include_directories(rp_host PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_host
    PUBLIC
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Media
        RemotePlay::Network
        RemotePlay::Input
        RemotePlay::Security
)

# 8. rp_guest (isolated Guest engine)
add_library(rp_guest STATIC guest/GuestEngine.cpp guest/GuestSession.cpp guest/GuestStub.cpp)
add_library(RemotePlay::Guest ALIAS rp_guest)
target_include_directories(rp_guest PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_guest
    PUBLIC
        RemotePlay::Core
        RemotePlay::Protocol
        RemotePlay::Media
        RemotePlay::Network
        RemotePlay::Input
        RemotePlay::Security
)

# 9. rp_session (unified dual-mode coordinator switching between rp_host and rp_guest)
add_library(rp_session STATIC session/ApplicationController.cpp session/SessionStub.cpp)
add_library(RemotePlay::Session ALIAS rp_session)
target_include_directories(rp_session PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_session
    PUBLIC
        RemotePlay::Core
        RemotePlay::Host
        RemotePlay::Guest
)

# 10. rp_ui (depends on: rp_core, rp_session)
set(
    RP_UI_SOURCES
    ui/GuestStreamViewport.cpp
    ui/UiStateBridge.cpp
    ui/UiStub.cpp
    ui/UiTheme.cpp
    ui/UnifiedAppShell.cpp
)
if(WIN32)
    list(APPEND RP_UI_SOURCES ui/SdlDxgiOverlayHost.cpp ui/WindowsSystemTray.cpp)
endif()
add_library(rp_ui STATIC ${RP_UI_SOURCES})
add_library(RemotePlay::UI ALIAS rp_ui)
target_include_directories(rp_ui PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_ui
    PUBLIC
        RemotePlay::Core
        RemotePlay::Session
    PRIVATE
        SDL3::SDL3
        imgui::imgui
)

if(WIN32)
    target_link_libraries(rp_ui PRIVATE d3d11 dxgi shell32 user32 psapi)
endif()
