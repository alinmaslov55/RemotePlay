set(
    RP_TEST_SOURCES
    application_controller_test.cpp
    audio_codec_engine_test.cpp
    cli_options_test.cpp
    concurrency_test.cpp
    config_test.cpp
    core_types_test.cpp
    datachannel_mux_test.cpp
    device_identity_security_test.cpp
    encoder_capabilities_test.cpp
    fuzz_property_test.cpp
    interfaces_test.cpp
    lan_direct_test.cpp
    logging_test.cpp
    mock_pipeline_test.cpp
    pairing_and_trust_test.cpp
    peer_connection_test.cpp
    rtp_media_transport_test.cpp
    session_state_negotiation_test.cpp
    single_instance_test.cpp
    smoke_test.cpp
    test_alloc_tracker.cpp
)

if(WIN32)
    list(
        APPEND
        RP_TEST_SOURCES
        d3d11_renderer_test.cpp
        dec002_color_hdr_test.cpp
        dxgi_capture_test.cpp
        gpu_csc_test.cpp
        guest_viewport_test.cpp
        hw_decoder_test.cpp
        nvenc_encoder_test.cpp
        phase1_5_hardening_test.cpp
        ui_shell_test.cpp
        wasapi_audio_capture_test.cpp
        wasapi_audio_renderer_test.cpp
    )
endif()

add_executable(rp_tests ${RP_TEST_SOURCES})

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

include(GoogleTest)
gtest_discover_tests(rp_tests)

add_executable(
    rp_benchmarks
    protocol_benchmark.cpp
    smoke_benchmark.cpp
)

target_link_libraries(
    rp_benchmarks
    PRIVATE
        benchmark::benchmark_main
        RemotePlay::Core
        RemotePlay::Protocol
)
