add_executable(remoteplay_signaling main.cpp)

target_link_libraries(
    remoteplay_signaling
    PRIVATE
        RemotePlay::Core
        RemotePlay::Protocol
        nlohmann_json::nlohmann_json
)
