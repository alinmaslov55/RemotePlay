#include "remoteplay/core/Version.hpp"

#include <benchmark/benchmark.h>

namespace {

void bmCoreVersion(benchmark::State& state) {
    for (auto _ : state) {
        auto v = remoteplay::core::versionString();
        benchmark::DoNotOptimize(v);
    }
}

BENCHMARK(bmCoreVersion);

} // namespace
