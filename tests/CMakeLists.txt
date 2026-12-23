file(GLOB RP_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*_test.cpp")
file(GLOB RP_TEST_SUPPORT_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/test_*.cpp")
list(APPEND RP_TEST_SOURCES ${RP_TEST_SUPPORT_SOURCES})

if(WIN32)
    file(GLOB RP_WIN_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/windows/*_test.cpp")
    list(APPEND RP_TEST_SOURCES ${RP_WIN_TEST_SOURCES})
else()
    list(FILTER RP_TEST_SOURCES EXCLUDE REGEX "_win_test\\.cpp$")
    list(
        FILTER
        RP_TEST_SOURCES
        EXCLUDE
        REGEX
            "(amf_encoder|d3d11_renderer|dec002_color_hdr|dec004_scaling_pacing_cursor|dxgi_capture|gpu_csc|guest_viewport|hw_decoder|nvenc_encoder|phase1_5_hardening|qsv_encoder|ui_shell|wasapi_audio_capture|wasapi_audio_renderer|wgc_capture)_test\\.cpp$"
    )
endif()

list(REMOVE_DUPLICATES RP_TEST_SOURCES)
list(SORT RP_TEST_SOURCES)

add_executable(rp_tests ${RP_TEST_SOURCES})
target_include_directories(rp_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

if(WIN32)
    target_include_directories(rp_tests SYSTEM PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_directories(rp_tests PRIVATE ${FFMPEG_LIBRARY_DIRS})
    target_link_libraries(
        rp_tests
        PRIVATE d3d11 dxgi ws2_32 mmdevapi ole32 SDL3::SDL3 imgui::imgui ${FFMPEG_LIBRARIES}
    )
endif()

target_link_libraries(
    rp_tests
    PRIVATE
        GTest::gmock_main
        GTest::gmock
        GTest::gtest
        libSRTP::srtp2
        RemotePlay::AllModules
)

include(GoogleTest)
gtest_discover_tests(rp_tests)

file(GLOB RP_BENCHMARK_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*_benchmark.cpp")
if(WIN32)
    file(GLOB RP_WIN_BENCH_SOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/windows/*_benchmark.cpp"
    )
    list(APPEND RP_BENCHMARK_SOURCES ${RP_WIN_BENCH_SOURCES})
else()
    list(FILTER RP_BENCHMARK_SOURCES EXCLUDE REGEX "_win_benchmark\\.cpp$")
endif()
list(REMOVE_DUPLICATES RP_BENCHMARK_SOURCES)
list(SORT RP_BENCHMARK_SOURCES)

add_executable(rp_benchmarks ${RP_BENCHMARK_SOURCES})
target_include_directories(rp_benchmarks PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(
    rp_benchmarks
    PRIVATE
        benchmark::benchmark_main
        RemotePlay::AllModules
)
