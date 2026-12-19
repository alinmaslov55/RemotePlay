add_executable(remoteplay main.cpp)

target_link_libraries(
    remoteplay
    PRIVATE
        RemotePlay::UI
        RemotePlay::Session
        RemotePlay::Security
        RemotePlay::Core
)
