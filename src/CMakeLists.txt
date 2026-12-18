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
add_library(rp_protocol STATIC protocol/ProtocolStub.cpp)
add_library(RemotePlay::Protocol ALIAS rp_protocol)
target_include_directories(rp_protocol PUBLIC "${RP_INCLUDE_DIR}")
target_link_libraries(
    rp_protocol
    PUBLIC
        RemotePlay::Core
)

# 3. rp_security (depends on: rp_core)
add_library(rp_security STATIC security/SecurityStub.cpp)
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

# 4. rp_media (depends on: rp_core)
set(RP_MEDIA_SOURCES media/MediaStub.cpp)
if(WIN32)
    list(
        APPEND
        RP_MEDIA_SOURCES
        platform/windows/DxgiDesktopDuplication.cpp
        platform/windows/DxgiGpuContext.cpp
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
    PRIVATE
        Opus::opus
        ${FFMPEG_LIBRARIES}
)
if(WIN32)
    target_link_libraries(rp_media PRIVATE d3d11 dxgi)
endif()

# 5. rp_network (depends on: rp_core, rp_protocol, rp_security)
add_library(rp_network STATIC network/NetworkStub.cpp)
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
)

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
add_library(rp_host STATIC host/HostEngine.cpp host/HostStub.cpp)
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
add_library(rp_guest STATIC guest/GuestEngine.cpp guest/GuestStub.cpp)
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
add_library(rp_ui STATIC ui/UiStub.cpp)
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
    target_link_libraries(rp_ui PRIVATE d3d11 dxgi)
endif()
