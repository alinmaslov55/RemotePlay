add_executable(
    rp_tests
    application_controller_test.cpp
    cli_options_test.cpp
    concurrency_test.cpp
    config_test.cpp
    core_types_test.cpp
    interfaces_test.cpp
    logging_test.cpp
    single_instance_test.cpp
    smoke_test.cpp
    test_alloc_tracker.cpp
)

target_link_libraries(
    rp_tests
    PRIVATE
        GTest::gtest_main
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

add_executable(rp_benchmarks smoke_benchmark.cpp)

target_link_libraries(
    rp_benchmarks
    PRIVATE
        benchmark::benchmark_main
        RemotePlay::Core
)
