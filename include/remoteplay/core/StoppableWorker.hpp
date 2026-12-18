#pragma once

#include "remoteplay/core/ThreadUtils.hpp"

#include <functional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

namespace remoteplay::core {

/// Cooperative-cancellation pipeline worker wrapping std::jthread, std::stop_token,
/// thread naming, and automatic MMCSS priority elevation.
class StoppableWorker {
public:
    using WorkFn = std::function<void(std::stop_token)>;

    StoppableWorker() = default;

    ~StoppableWorker() {
        stopAndJoin();
    }

    StoppableWorker(const StoppableWorker&) = delete;
    StoppableWorker& operator=(const StoppableWorker&) = delete;
    StoppableWorker(StoppableWorker&&) noexcept = default;
    StoppableWorker& operator=(StoppableWorker&&) noexcept = default;

    void start(std::string name, ThreadRole role, WorkFn work) {
        stopAndJoin();
        thread_ = std::jthread(
            [threadName = std::move(name), role, fn = std::move(work)](std::stop_token stopToken) {
                ScopedThreadPriority priority(role, threadName);
                if (fn) {
                    fn(std::move(stopToken));
                }
            });
    }

    void requestStop() noexcept {
        if (thread_.joinable()) {
            thread_.request_stop();
        }
    }

    void stopAndJoin() noexcept {
        if (thread_.joinable()) {
            thread_.request_stop();
            thread_.join();
        }
    }

    [[nodiscard]] bool isRunning() const noexcept {
        return thread_.joinable();
    }

private:
    std::jthread thread_{};
};

} // namespace remoteplay::core
