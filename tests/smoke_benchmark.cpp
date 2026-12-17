#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/Version.hpp"

#include <benchmark/benchmark.h>

namespace {

void bmCoreVersion(benchmark::State& state) {
    for (auto _ : state) {
        auto v = remoteplay::core::versionString();
        benchmark::DoNotOptimize(v);
    }
}

void bmLogFilteredHotPath(benchmark::State& state) {
    remoteplay::core::LogConfig cfg{};
    cfg.level = remoteplay::core::LogLevel::Info;
    cfg.enableConsole = false;
    (void)remoteplay::core::initializeLogging(cfg);

    std::uint64_t frame = 0;
    for (auto _ : state) {
        RP_LOG_DEBUG(remoteplay::core::LogCategory::Capture, "frame={} latency_us={}", frame, 850);
        ++frame;
    }
    benchmark::DoNotOptimize(frame);
    remoteplay::core::shutdownLogging();
}

void bmLogAsyncHotPath(benchmark::State& state) {
    remoteplay::core::LogConfig cfg{};
    cfg.level = remoteplay::core::LogLevel::Info;
    cfg.enableConsole = false;
    cfg.asyncQueueSize = 8192;
    (void)remoteplay::core::initializeLogging(cfg);

    std::uint64_t frame = 0;
    for (auto _ : state) {
        RP_LOG_INFO(remoteplay::core::LogCategory::Capture, "frame={} latency_us={}", frame, 850);
        ++frame;
    }
    benchmark::DoNotOptimize(frame);
    remoteplay::core::shutdownLogging();
}

BENCHMARK(bmCoreVersion);
BENCHMARK(bmLogFilteredHotPath);
BENCHMARK(bmLogAsyncHotPath);

} // namespace
