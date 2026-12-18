#pragma once

#include "remoteplay/core/Error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string_view>

// Compile-time minimum log level (0=Trace, 1=Debug, 2=Info, 3=Warn, 4=Error, 5=Critical, 6=Off).
// Levels below RP_COMPILE_MIN_LOG_LEVEL compile out to zero instructions.
#ifndef RP_COMPILE_MIN_LOG_LEVEL
#define RP_COMPILE_MIN_LOG_LEVEL 0
#endif

namespace remoteplay::core {

enum class LogLevel : std::uint8_t {
    Trace = 0,
    Debug = 1,
    Info = 2,
    Warn = 3,
    Error = 4,
    Critical = 5,
    Off = 6,
};

enum class LogCategory : std::uint8_t {
    Core = 0,
    Capture,
    Encode,
    Decode,
    Render,
    Audio,
    Network,
    Input,
    Security,
    Session,
    Ui,
    Telemetry,
};

struct LogConfig {
    LogLevel level{LogLevel::Info};
    std::filesystem::path filePath{};
    std::size_t maxFileSizeBytes{10U * 1024U * 1024U}; ///< 10 MiB per rotating log file
    std::size_t maxFiles{3};
    std::size_t asyncQueueSize{8192};
    bool enableConsole{true};
};

[[nodiscard]] std::string_view logLevelName(LogLevel level) noexcept;
[[nodiscard]] std::string_view logCategoryName(LogCategory category) noexcept;

/// Initializes the asynchronous non-blocking structured logger (overrun_oldest policy).
[[nodiscard]] Status initializeLogging(const LogConfig& config);

/// Updates the active runtime log filter level atomically.
void setLogLevel(LogLevel level) noexcept;

/// Returns the current runtime log filter level.
[[nodiscard]] LogLevel getLogLevel() noexcept;

/// Flushes pending async log records to sinks (call outside hot paths / on shutdown).
void flushLogging() noexcept;

/// Shuts down the async logging worker thread cleanly.
void shutdownLogging() noexcept;

namespace detail {

/// Cache-line-aligned atomic log level for ~1 ns zero-allocation fast-path filtering.
alignas(64) extern std::atomic<LogLevel> g_logFilterLevel;

/// Submits a single pre-formatted "[Category] message" view to the non-blocking async logger.
void submitLogMessage(LogLevel level, std::string_view formattedMessage) noexcept;

template <typename... Args>
inline void formatAndSubmitLog(LogLevel level, LogCategory category,
                               std::format_string<Args...> fmt, Args&&... args) noexcept {
    constexpr std::size_t kStackBufferSize = 576;
    char stackBuf[kStackBufferSize];

    // Write "[Category] " directly into stackBuf to avoid a second intermediate copy.
    const auto catName = logCategoryName(category);
    std::size_t prefixLen = 0;
    stackBuf[prefixLen++] = '[';
    for (const char c : catName) {
        if (prefixLen + 4 >= kStackBufferSize) {
            break;
        }
        stackBuf[prefixLen++] = c;
    }
    stackBuf[prefixLen++] = ']';
    stackBuf[prefixLen++] = ' ';

    try {
        const auto result = std::format_to_n(stackBuf + prefixLen, kStackBufferSize - prefixLen,
                                             fmt, std::forward<Args>(args)...);
        const auto totalLen = static_cast<std::size_t>(result.out - stackBuf);
        submitLogMessage(level, std::string_view(stackBuf, totalLen));
    } catch (...) {
        submitLogMessage(level, "[Core] <log format error>");
    }
}

} // namespace detail

/// Fast inline check evaluated before any argument evaluation or formatting.
[[nodiscard]] inline bool shouldLog(LogLevel level) noexcept {
    const auto active = detail::g_logFilterLevel.load(std::memory_order_relaxed);
    return active != LogLevel::Off &&
           static_cast<std::uint8_t>(level) >= static_cast<std::uint8_t>(active);
}

} // namespace remoteplay::core

#define RP_LOG_IMPL(level_enum, category_enum, ...)                                                \
    do {                                                                                           \
        if (::remoteplay::core::shouldLog(level_enum)) [[unlikely]] {                              \
            ::remoteplay::core::detail::formatAndSubmitLog(level_enum, category_enum,              \
                                                           __VA_ARGS__);                           \
        }                                                                                          \
    } while (false)

#if RP_COMPILE_MIN_LOG_LEVEL <= 0
#define RP_LOG_TRACE(category, ...)                                                                \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Trace, category, __VA_ARGS__)
#else
#define RP_LOG_TRACE(category, ...) ((void)0)
#endif

#if RP_COMPILE_MIN_LOG_LEVEL <= 1
#define RP_LOG_DEBUG(category, ...)                                                                \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Debug, category, __VA_ARGS__)
#else
#define RP_LOG_DEBUG(category, ...) ((void)0)
#endif

#if RP_COMPILE_MIN_LOG_LEVEL <= 2
#define RP_LOG_INFO(category, ...)                                                                 \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Info, category, __VA_ARGS__)
#else
#define RP_LOG_INFO(category, ...) ((void)0)
#endif

#if RP_COMPILE_MIN_LOG_LEVEL <= 3
#define RP_LOG_WARN(category, ...)                                                                 \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Warn, category, __VA_ARGS__)
#else
#define RP_LOG_WARN(category, ...) ((void)0)
#endif

#if RP_COMPILE_MIN_LOG_LEVEL <= 4
#define RP_LOG_ERROR(category, ...)                                                                \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Error, category, __VA_ARGS__)
#else
#define RP_LOG_ERROR(category, ...) ((void)0)
#endif

#if RP_COMPILE_MIN_LOG_LEVEL <= 5
#define RP_LOG_CRITICAL(category, ...)                                                             \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Critical, category, __VA_ARGS__)
#else
#define RP_LOG_CRITICAL(category, ...) ((void)0)
#endif
