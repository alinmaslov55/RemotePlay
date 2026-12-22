add_executable(remoteplay_service main.cpp)

target_link_libraries(
    remoteplay_service
    PRIVATE
        RemotePlay::Input
        RemotePlay::Protocol
        RemotePlay::Security
        RemotePlay::Core
        advapi32
        user32
        wtsapi32
        wintrust
)
