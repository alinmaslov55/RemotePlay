#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/FunctionRef.hpp"
#include "remoteplay/core/MemoryPool.hpp"
#include "remoteplay/core/MpscQueue.hpp"
#include "remoteplay/core/SpscQueue.hpp"
#include "remoteplay/core/StoppableWorker.hpp"
#include "remoteplay/core/ThreadUtils.hpp"
#include "remoteplay/core/TripleBufferMailbox.hpp"
#include "remoteplay/core/WaitableSignal.hpp"

#include "test_alloc_tracker.hpp"

// Confirm zero OS headers leak through concurrency/clock/thread public headers.
#if defined(_WINDOWS_) || defined(WINAPI)
#error "OS headers leaked into FND-004 public headers!"
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

namespace {

using namespace remoteplay::core;

TEST(ConcurrencyTest, SpscQueueFifoBoundsMoveOnlyAndZeroAllocations) {
    SpscQueue<std::uint64_t, 8> q;
    EXPECT_TRUE(q.empty());

    {
        remoteplay::test::ScopedAllocationCounter allocs;
        for (std::uint64_t i = 0; i < 8; ++i) {
            EXPECT_TRUE(q.tryPush(i));
        }
        EXPECT_FALSE(q.tryPush(999)); // Full

        for (std::uint64_t i = 0; i < 8; ++i) {
            std::uint64_t val = 0;
            ASSERT_TRUE(q.tryPop(val));
            EXPECT_EQ(val, i);
        }
        EXPECT_FALSE(q.tryPop().has_value());
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    // Two-thread 500K-item stress test verifying exact FIFO order with zero lost items
    SpscQueue<std::uint64_t, 1024> stressQ;
    constexpr std::uint64_t kCount = 500000;

    std::jthread producer([&]() {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!stressQ.tryPush(i)) {
                std::this_thread::yield();
            }
        }
    });

    std::uint64_t expected = 0;
    while (expected < kCount) {
        std::uint64_t val = 0;
        if (stressQ.tryPop(val)) {
            ASSERT_EQ(val, expected);
            ++expected;
        }
    }
    producer.join();
    EXPECT_TRUE(stressQ.empty());
}

TEST(ConcurrencyTest, MpscQueueMultiProducerStressAndZeroAllocations) {
    MpscQueue<std::uint64_t, 1024> q;

    {
        remoteplay::test::ScopedAllocationCounter allocs;
        for (std::uint64_t i = 1; i <= 64; ++i) {
            ASSERT_TRUE(q.tryPush(i));
        }
        for (std::uint64_t i = 1; i <= 64; ++i) {
            std::uint64_t v = 0;
            ASSERT_TRUE(q.tryPop(v));
            EXPECT_EQ(v, i);
        }
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    constexpr std::uint64_t kProducers = 4;
    constexpr std::uint64_t kPerProducer = 50000;
    constexpr std::uint64_t kTotalItems = kProducers * kPerProducer;

    std::vector<std::jthread> producers;
    producers.reserve(kProducers);
    for (std::uint64_t p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p]() {
            const std::uint64_t base = p * kPerProducer;
            for (std::uint64_t i = 0; i < kPerProducer; ++i) {
                while (!q.tryPush(base + i + 1U)) {
                    std::this_thread::yield();
                }
            }
        });
    }

    std::uint64_t receivedCount = 0;
    std::uint64_t receivedSum = 0;
    while (receivedCount < kTotalItems) {
        std::uint64_t val = 0;
        if (q.tryPop(val)) {
            receivedSum += val;
            ++receivedCount;
        }
    }
    producers.clear();

    const std::uint64_t expectedSum = (kTotalItems * (kTotalItems + 1U)) / 2U;
    EXPECT_EQ(receivedCount, kTotalItems);
    EXPECT_EQ(receivedSum, expectedSum);
}

TEST(ConcurrencyTest, TripleBufferMailboxLatestFrameWinsAndZeroAllocations) {
    struct Frame {
        std::uint64_t id{0};
        std::int64_t tsUs{0};
    };

    TripleBufferMailbox<Frame> mailbox;
    EXPECT_FALSE(mailbox.tryAcquireLatest());

    {
        remoteplay::test::ScopedAllocationCounter allocs;
        EXPECT_FALSE(mailbox.publish(Frame{1, 100}));
        EXPECT_TRUE(mailbox.publish(Frame{2, 200})); // overwrites unread frame 1
        EXPECT_TRUE(mailbox.publish(Frame{3, 300})); // overwrites unread frame 2
        EXPECT_EQ(mailbox.droppedFrameCount(), 2U);

        ASSERT_TRUE(mailbox.tryAcquireLatest());
        EXPECT_EQ(mailbox.readSlot().id, 3U);
        EXPECT_FALSE(mailbox.tryAcquireLatest()); // no newer frame yet
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    // Two-thread stress: consumer must always observe strictly monotonically increasing frame IDs
    TripleBufferMailbox<Frame> liveBox;
    std::atomic<bool> done{false};

    std::jthread producer([&]() {
        for (std::uint64_t id = 1; id <= 200000; ++id) {
            liveBox.publish(Frame{id, static_cast<std::int64_t>(id * 10)});
        }
        done.store(true, std::memory_order_release);
    });

    std::uint64_t lastSeen = 0;
    auto consumeLatest = [&]() {
        if (liveBox.tryAcquireLatest()) {
            const auto current = liveBox.readSlot();
            ASSERT_GT(current.id, lastSeen);
            ASSERT_EQ(current.tsUs, static_cast<std::int64_t>(current.id * 10));
            lastSeen = current.id;
        }
    };
    while (!done.load(std::memory_order_acquire)) {
        consumeLatest();
    }
    producer.join();
    consumeLatest();
    EXPECT_EQ(lastSeen, 200000U);
}

TEST(ConcurrencyTest, FixedBlockPoolZeroAllocFanOutAndMultiThreadAbaStress) {
    FixedBlockPool pool(2048, 32);
    EXPECT_EQ(pool.capacityBlocks(), 32U);
    EXPECT_EQ(pool.availableBlocks(), 32U);

    // Steady-state acquire, SPSC handoff, shared fan-out, and release must perform 0 allocations.
    SpscQueue<PooledBuffer, 16> pipeQ;
    {
        remoteplay::test::ScopedAllocationCounter allocs;

        auto buf = pool.acquire();
        ASSERT_TRUE(buf.valid());
        EXPECT_EQ(pool.availableBlocks(), 31U);
        buf.writableSpan()[0] = std::byte{0xAB};
        buf.setSize(64);

        ASSERT_TRUE(pipeQ.tryPush(std::move(buf)));
        auto popped = pipeQ.tryPop();
        ASSERT_TRUE(popped.has_value());
        EXPECT_EQ(popped->view()[0], std::byte{0xAB});

        // Zero-copy 3-guest fan-out via SharedPooledBuffer
        auto shared1 = popped->intoShared();
        auto shared2 = shared1;
        auto shared3 = shared2;
        EXPECT_EQ(shared1.useCount(), 3U);
        EXPECT_EQ(shared3.view()[0], std::byte{0xAB});
        EXPECT_EQ(pool.availableBlocks(), 31U);

        shared1.reset();
        EXPECT_EQ(shared2.useCount(), 2U);
        shared2.reset();
        EXPECT_EQ(shared3.useCount(), 1U);
        shared3.reset();

        EXPECT_EQ(pool.availableBlocks(), 32U);
        EXPECT_EQ(allocs.allocations(), 0U);
    }

    // 4-thread concurrent acquire/release ABA stress test
    constexpr int kThreads = 4;
    constexpr int kIterations = 50000;
    std::vector<std::jthread> threads;
    threads.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < kIterations; ++i) {
                auto b = pool.acquire();
                if (b.valid()) {
                    b.writableSpan()[0] = static_cast<std::byte>(t);
                    b.setSize(16);
                }
            }
        });
    }
    threads.clear();
    EXPECT_EQ(pool.availableBlocks(), 32U);
}

TEST(ConcurrencyTest, ClockMmcssPriorityAndStoppableWorker) {
    const auto t0 = nowUs();
    const auto n0 = nowNs();

    HighResTimer timer;
    timer.sleepForUs(1000); // ~1 ms

    const auto t1 = nowUs();
    const auto n1 = nowNs();
    EXPECT_GE(t1, t0);
    EXPECT_GE(n1, n0);

    EXPECT_EQ(mmcssProfileName(ThreadRole::Capture), "Games");
    EXPECT_EQ(mmcssProfileName(ThreadRole::Audio), "Pro Audio");
    EXPECT_EQ(mmcssProfileName(ThreadRole::Render), "DisplayPostProcessing");

    std::atomic<int> ticks{0};
    StoppableWorker worker;
    worker.start("rp_test_audio_worker", ThreadRole::Audio, [&](std::stop_token st) {
        while (!st.stop_requested()) {
            ticks.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    while (ticks.load(std::memory_order_relaxed) < 3) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const auto stopStart = std::chrono::steady_clock::now();
    worker.stopAndJoin();
    const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - stopStart)
                            .count();

    EXPECT_FALSE(worker.isRunning());
    EXPECT_LT(stopMs, 200);
}

TEST(ConcurrencyTest, FunctionRefZeroAllocLargeCaptureAndWaitableSignalWakeup) {
    struct LargeCapture {
        std::array<std::uint64_t, 16> payload{};
    } big{};
    big.payload[0] = 42;
    std::uint64_t accum = 0;

    auto invokeRef = [](FunctionRef<void(std::uint64_t)> cb, std::uint64_t v) { cb(v); };

    {
        remoteplay::test::ScopedAllocationCounter allocs;
        auto largeLambda = [big, &accum](std::uint64_t x) noexcept { accum += big.payload[0] + x; };
        for (std::uint64_t i = 0; i < 1000; ++i) {
            invokeRef(largeLambda, i);
        }
        EXPECT_EQ(allocs.allocations(), 0U);
    }
    EXPECT_EQ(accum, 42000U + (999U * 1000U) / 2U);

    WaitableSignal signal;
    SpscQueue<int, 32> queue;
    std::atomic<int> sum{0};

    StoppableWorker consumer;
    consumer.start("rp_test_signal_consumer", ThreadRole::Default, [&](std::stop_token st) {
        while (!st.stop_requested()) {
            const auto epoch = signal.currentEpoch();
            int val = 0;
            bool drainedAny = false;
            while (queue.tryPop(val)) {
                sum.fetch_add(val, std::memory_order_relaxed);
                drainedAny = true;
            }
            if (!drainedAny) {
                signal.waitAfter(epoch, st);
            }
        }
        int val = 0;
        while (queue.tryPop(val)) {
            sum.fetch_add(val, std::memory_order_relaxed);
        }
    });

    for (int i = 1; i <= 20; ++i) {
        ASSERT_TRUE(queue.tryPush(i));
        signal.notifyOne();
        if (i == 10) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    while (sum.load(std::memory_order_relaxed) < 210) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const auto stopT0 = std::chrono::steady_clock::now();
    consumer.stopAndJoin();
    const auto stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - stopT0)
                            .count();
    EXPECT_EQ(sum.load(), 210);
    EXPECT_LT(stopMs, 100);
}

} // namespace
