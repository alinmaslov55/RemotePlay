#include "remoteplay/core/Logging.hpp"

#include <array>
#include <memory>
#include <mutex>
#include <spdlog/async.h>
#include <spdlog/async_logger.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <vector>

namespace remoteplay::core {

namespace detail {

alignas(64) std::atomic<LogLevel> g_logFilterLevel{LogLevel::Info};

namespace {

std::mutex g_loggerInitMutex;
std::shared_ptr<spdlog::details::thread_pool> g_threadPool;
std::shared_ptr<spdlog::async_logger> g_asyncLogger;
std::atomic<spdlog::async_logger*> g_fastLoggerPtr{nullptr};

[[nodiscard]] spdlog::level::level_enum toSpdlogLevel(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace:
        return spdlog::level::trace;
    case LogLevel::Debug:
        return spdlog::level::debug;
    case LogLevel::Info:
        return spdlog::level::info;
    case LogLevel::Warn:
        return spdlog::level::warn;
    case LogLevel::Error:
        return spdlog::level::err;
    case LogLevel::Critical:
        return spdlog::level::critical;
    case LogLevel::Off:
        return spdlog::level::off;
    }
    return spdlog::level::info;
}

} // namespace

void submitLogMessage(LogLevel level, LogCategory category, std::string_view message) noexcept {
    auto* logger = g_fastLoggerPtr.load(std::memory_order_acquire);
    if (logger == nullptr) {
        return;
    }

    // Format compact structured prefix "[Category] message" on stack to avoid extra allocations
    constexpr std::size_t kCombinedBufSize = 576;
    char combined[kCombinedBufSize];
    const auto catName = logCategoryName(category);

    std::size_t pos = 0;
    combined[pos++] = '[';
    for (const char c : catName) {
        if (pos + 3 >= kCombinedBufSize) {
            break;
        }
        combined[pos++] = c;
    }
    combined[pos++] = ']';
    combined[pos++] = ' ';

    const std::size_t remaining = kCombinedBufSize - pos;
    const std::size_t copyLen = message.size() < remaining ? message.size() : remaining;
    std::char_traits<char>::copy(combined + pos, message.data(), copyLen);
    pos += copyLen;

    try {
        logger->log(toSpdlogLevel(level), std::string_view(combined, pos));
    } catch (...) {
        // Logging must never throw on hot media/input paths.
    }
}

} // namespace detail

std::string_view logLevelName(LogLevel level) noexcept {
    switch (level) {
    case LogLevel::Trace:
        return "trace";
    case LogLevel::Debug:
        return "debug";
    case LogLevel::Info:
        return "info";
    case LogLevel::Warn:
        return "warn";
    case LogLevel::Error:
        return "error";
    case LogLevel::Critical:
        return "critical";
    case LogLevel::Off:
        return "off";
    }
    return "info";
}

std::string_view logCategoryName(LogCategory category) noexcept {
    switch (category) {
    case LogCategory::Core:
        return "Core";
    case LogCategory::Capture:
        return "Capture";
    case LogCategory::Encode:
        return "Encode";
    case LogCategory::Decode:
        return "Decode";
    case LogCategory::Render:
        return "Render";
    case LogCategory::Audio:
        return "Audio";
    case LogCategory::Network:
        return "Network";
    case LogCategory::Input:
        return "Input";
    case LogCategory::Security:
        return "Security";
    case LogCategory::Session:
        return "Session";
    case LogCategory::Ui:
        return "Ui";
    case LogCategory::Telemetry:
        return "Telemetry";
    }
    return "Core";
}

Status initializeLogging(const LogConfig& config) {
    std::scoped_lock lock(detail::g_loggerInitMutex);

    try {
        detail::g_fastLoggerPtr.store(nullptr, std::memory_order_release);
        if (detail::g_asyncLogger) {
            detail::g_asyncLogger->flush();
            detail::g_asyncLogger.reset();
        }
        detail::g_threadPool.reset();

        std::vector<spdlog::sink_ptr> sinks;
        if (config.enableConsole) {
            auto consoleSink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
            consoleSink->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [t:%t] %v");
            sinks.push_back(std::move(consoleSink));
        }

        if (!config.filePath.empty()) {
            const auto parent = config.filePath.parent_path();
            if (!parent.empty()) {
                std::error_code ec;
                std::filesystem::create_directories(parent, ec);
                if (ec) {
                    return makeError(ErrorCode::IoError,
                                     "Failed to create log directory: " + ec.message());
                }
            }
            const auto maxSize =
                config.maxFileSizeBytes > 0 ? config.maxFileSizeBytes : (10U * 1024U * 1024U);
            const auto maxFiles = config.maxFiles > 0 ? config.maxFiles : 1U;
            auto fileSink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                config.filePath.string(), maxSize, maxFiles);
            fileSink->set_pattern("[%Y-%m-%dT%H:%M:%S.%e] [%l] [t:%t] %v");
            sinks.push_back(std::move(fileSink));
        }

        const auto queueSize = config.asyncQueueSize >= 64 ? config.asyncQueueSize : 8192U;
        detail::g_threadPool = std::make_shared<spdlog::details::thread_pool>(queueSize, 1U);

        // overrun_oldest guarantees capture/encode/input threads NEVER block on I/O stalls.
        detail::g_asyncLogger = std::make_shared<spdlog::async_logger>(
            "remoteplay", sinks.begin(), sinks.end(), detail::g_threadPool,
            spdlog::async_overflow_policy::overrun_oldest);

        // Allow all messages through spdlog itself; fast atomic g_logFilter performs level gating.
        detail::g_asyncLogger->set_level(spdlog::level::trace);
        detail::g_asyncLogger->flush_on(spdlog::level::err);

        detail::g_logFilterLevel.store(config.level, std::memory_order_relaxed);
        detail::g_fastLoggerPtr.store(detail::g_asyncLogger.get(), std::memory_order_release);
        return {};
    } catch (const std::exception& ex) {
        return makeError(ErrorCode::IoError,
                         std::string("Failed to initialize logger: ") + ex.what());
    }
}

void setLogLevel(LogLevel level) noexcept {
    detail::g_logFilterLevel.store(level, std::memory_order_relaxed);
}

LogLevel getLogLevel() noexcept {
    return detail::g_logFilterLevel.load(std::memory_order_relaxed);
}

void flushLogging() noexcept {
    std::scoped_lock lock(detail::g_loggerInitMutex);
    if (detail::g_asyncLogger) {
        detail::g_asyncLogger->flush();
    }
}

void shutdownLogging() noexcept {
    std::scoped_lock lock(detail::g_loggerInitMutex);
    detail::g_fastLoggerPtr.store(nullptr, std::memory_order_release);
    if (detail::g_asyncLogger) {
        detail::g_asyncLogger->flush();
        detail::g_asyncLogger.reset();
    }
    detail::g_threadPool.reset();
}

} // namespace remoteplay::core
