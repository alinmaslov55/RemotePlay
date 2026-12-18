#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/MemoryPool.hpp"
#include "remoteplay/core/MpscQueue.hpp"
#include "remoteplay/core/SpscQueue.hpp"
#include "remoteplay/core/TripleBufferMailbox.hpp"
#include "remoteplay/core/Version.hpp"

#include <atomic>
#include <benchmark/benchmark.h>
#include <cstdint>
#include <thread>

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

void bmSpscQueueContended(benchmark::State& state) {
    remoteplay::core::SpscQueue<std::uint64_t, 4096> queue;
    std::atomic<bool> stopConsumer{false};
    std::uint64_t consumedSink = 0;

    std::jthread consumer([&]() {
        std::uint64_t val = 0;
        while (!stopConsumer.load(std::memory_order_relaxed)) {
            if (queue.tryPop(val)) {
                consumedSink += val;
            }
        }
        while (queue.tryPop(val)) {
            consumedSink += val;
        }
    });

    std::uint64_t seq = 1;
    for (auto _ : state) {
        while (!queue.tryPush(seq)) {
        }
        ++seq;
    }

    stopConsumer.store(true, std::memory_order_relaxed);
    consumer.join();
    benchmark::DoNotOptimize(consumedSink);
}

void bmMpscQueuePushPop(benchmark::State& state) {
    remoteplay::core::MpscQueue<std::uint64_t, 1024> queue;
    std::uint64_t seq = 1;
    std::uint64_t out = 0;
    for (auto _ : state) {
        (void)queue.tryPush(seq);
        (void)queue.tryPop(out);
        ++seq;
    }
    benchmark::DoNotOptimize(out);
}

void bmTripleBufferPublishAcquire(benchmark::State& state) {
    remoteplay::core::TripleBufferMailbox<std::uint64_t> mailbox;
    std::uint64_t seq = 1;
    std::uint64_t sum = 0;
    for (auto _ : state) {
        (void)mailbox.publish(seq);
        if (mailbox.tryAcquireLatest()) {
            sum += mailbox.readSlot();
        }
        ++seq;
    }
    benchmark::DoNotOptimize(sum);
}

void bmMemoryPoolAcquireRelease(benchmark::State& state) {
    remoteplay::core::FixedBlockPool pool(4096, 64);
    for (auto _ : state) {
        auto buf = pool.acquire();
        benchmark::DoNotOptimize(buf.data());
    }
}

BENCHMARK(bmCoreVersion);
BENCHMARK(bmLogFilteredHotPath);
BENCHMARK(bmLogAsyncHotPath);
BENCHMARK(bmSpscQueueContended);
BENCHMARK(bmMpscQueuePushPop);
BENCHMARK(bmTripleBufferPublishAcquire);
BENCHMARK(bmMemoryPoolAcquireRelease);

} // namespace
