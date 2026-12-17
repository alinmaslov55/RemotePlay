#include "remoteplay/core/Logging.hpp"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

thread_local bool g_trackHeapAllocations = false;
thread_local std::size_t g_heapAllocationCount = 0;

} // namespace

void* operator new(std::size_t size) {
    if (g_trackHeapAllocations) {
        ++g_heapAllocationCount;
    }
    if (size == 0) {
        size = 1;
    }
    void* ptr = std::malloc(size);
    if (ptr == nullptr) {
        throw std::bad_alloc();
    }
    return ptr;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

using namespace remoteplay::core;

TEST(LoggingTest, ZeroAllocationsWhenFilteredOut) {
    LogConfig cfg{};
    cfg.level = LogLevel::Info;
    cfg.enableConsole = false;
    ASSERT_TRUE(initializeLogging(cfg).has_value());

    g_heapAllocationCount = 0;
    g_trackHeapAllocations = true;

    for (int i = 0; i < 1000; ++i) {
        RP_LOG_TRACE(LogCategory::Capture, "frame={} msg={}", i,
                     std::string("expensive_arg_must_not_allocate"));
        RP_LOG_DEBUG(LogCategory::Input, "dx={} dy={} note={}", i, -i,
                     std::string("another_heap_string_skipped"));
    }

    g_trackHeapAllocations = false;
    EXPECT_EQ(g_heapAllocationCount, 0U);

    shutdownLogging();
}

TEST(LoggingTest, AsyncNonBlockingMultiThreadBurstWritesToFile) {
    const auto tempDir = std::filesystem::temp_directory_path() / "remoteplay_fnd002_logging_test";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    const auto logFile = tempDir / "remoteplay.log";

    LogConfig cfg{};
    cfg.level = LogLevel::Info;
    cfg.filePath = logFile;
    cfg.enableConsole = false;
    cfg.asyncQueueSize = 4096;
    ASSERT_TRUE(initializeLogging(cfg).has_value());

    constexpr int kThreads = 4;
    constexpr int kMessagesPerThread = 500;
    std::vector<std::jthread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([t]() {
            for (int i = 0; i < kMessagesPerThread; ++i) {
                RP_LOG_INFO(LogCategory::Encode, "worker={} frame={}", t, i);
            }
        });
    }
    workers.clear();

    RP_LOG_WARN(LogCategory::Core, "sentinel_marker_ok");
    flushLogging();
    shutdownLogging();

    ASSERT_TRUE(std::filesystem::exists(logFile));
    std::ifstream ifs(logFile);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string contents = oss.str();

    EXPECT_NE(contents.find("[Core] sentinel_marker_ok"), std::string::npos);
    EXPECT_NE(contents.find("[Encode] worker="), std::string::npos);

    std::filesystem::remove_all(tempDir, ec);
}

} // namespace
