cmake_minimum_required(VERSION 3.25)

project(
    RemotePlay
    VERSION 0.1.0
    DESCRIPTION "Low-latency, lossless-capable dual-mode (Host & Guest) remote gaming platform"
    LANGUAGES CXX
)

# Enforce C++23 across all targets without compiler-specific extensions
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile_commands.json for clang-tidy and IDE tooling
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(RP_BUILD_TESTS "Build unit tests and benchmarks" ON)
option(RP_ENABLE_PROFILING_SYMBOLS "Generate PDB debug symbols in Release builds" ON)
option(RP_ENABLE_ASAN "Enable AddressSanitizer on internal targets" OFF)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(CompilerWarnings)
include(CompilerOptions)

# Resolve external dependencies from vcpkg manifest
find_package(spdlog CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Opus CONFIG REQUIRED)
find_package(FFMPEG REQUIRED)
find_package(LibDataChannel CONFIG REQUIRED)
find_package(libSRTP CONFIG REQUIRED)
find_package(SDL3 CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
if(WIN32)
    find_package(VPL CONFIG REQUIRED)
endif()

add_subdirectory(src)
add_subdirectory(apps/remoteplay)
if(WIN32)
    add_subdirectory(apps/remoteplay_service)
endif()
add_subdirectory(server/signaling)

if(RP_BUILD_TESTS)
    enable_testing()
    find_package(GTest CONFIG REQUIRED)
    find_package(benchmark CONFIG REQUIRED)
    add_subdirectory(tests)
endif()
