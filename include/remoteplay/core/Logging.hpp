#pragma once

#include "remoteplay/core/Error.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <string_view>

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

/// Submits a pre-formatted message to the non-blocking async logger.
void submitLogMessage(LogLevel level, LogCategory category, std::string_view message) noexcept;

template <typename... Args>
inline void formatAndSubmitLog(LogLevel level, LogCategory category,
                               std::format_string<Args...> fmt, Args&&... args) noexcept {
    constexpr std::size_t kStackBufferSize = 512;
    char stackBuf[kStackBufferSize];
    try {
        const auto result =
            std::format_to_n(stackBuf, kStackBufferSize, fmt, std::forward<Args>(args)...);
        const auto len = static_cast<std::size_t>(result.out - stackBuf);
        submitLogMessage(level, category, std::string_view(stackBuf, len));
    } catch (...) {
        submitLogMessage(level, category, "<log format error>");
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

#define RP_LOG_TRACE(category, ...)                                                                \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Trace, category, __VA_ARGS__)
#define RP_LOG_DEBUG(category, ...)                                                                \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Debug, category, __VA_ARGS__)
#define RP_LOG_INFO(category, ...)                                                                 \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Info, category, __VA_ARGS__)
#define RP_LOG_WARN(category, ...)                                                                 \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Warn, category, __VA_ARGS__)
#define RP_LOG_ERROR(category, ...)                                                                \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Error, category, __VA_ARGS__)
#define RP_LOG_CRITICAL(category, ...)                                                             \
    RP_LOG_IMPL(::remoteplay::core::LogLevel::Critical, category, __VA_ARGS__)
