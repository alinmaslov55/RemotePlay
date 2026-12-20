#include "remoteplay/network/PacketPacer.hpp"

#include "remoteplay/core/Clock.hpp"
#include "remoteplay/core/Logging.hpp"
#include "remoteplay/core/MpscQueue.hpp"
#include "remoteplay/core/SpscQueue.hpp"
#include "remoteplay/core/ThreadUtils.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stop_token>
#include <thread>

#ifdef _WIN32
// clang-format off
#include <windows.h>
// clang-format on
#endif

namespace remoteplay::network {

namespace {

struct HighPrioItem {
    core::SharedPooledBuffer buffer{};
    TrafficClass trafficClass{TrafficClass::InputControlEf};
};

struct VideoItem {
    core::SharedPooledBuffer buffer{};
    std::int64_t releaseTimeUs{0};
};

} // namespace

struct PacketPacer::Impl {
    PacketPacerConfig config{};
    PacketDispatchCallback dispatchFn{};

    core::MpscQueue<HighPrioItem, 2048> highPrioQueue{};
    core::SpscQueue<VideoItem, 16384> videoQueue{};

    std::atomic<bool> running{false};
    std::atomic<std::uint64_t> highPrioritySent{0};
    std::atomic<std::uint64_t> videoPacketsSent{0};
    std::atomic<std::uint64_t> highPriorityPreemptions{0};
    std::atomic<std::uint64_t> droppedQueueFull{0};
    std::atomic<std::int64_t> totalAbsErrorUs{0};
    std::atomic<std::uint64_t> timedSamples{0};
    std::atomic<bool> highResTimerActive{false};
    std::atomic<std::uint32_t> queuedVideoCount{0};
    std::atomic<std::uint32_t> queuedHighCount{0};

    std::jthread worker{};

#ifdef _WIN32
    HANDLE highResTimer{nullptr};
    HANDLE wakeEvent{nullptr};
#endif

    void signalWake() noexcept {
#ifdef _WIN32
        if (wakeEvent != nullptr) {
            SetEvent(wakeEvent);
        }
#endif
    }

    bool drainHighPriority() noexcept {
        bool drainedAny = false;
        HighPrioItem item{};
        while (highPrioQueue.tryPop(item)) {
            queuedHighCount.fetch_sub(1U, std::memory_order_relaxed);
            if (queuedVideoCount.load(std::memory_order_relaxed) > 0U) {
                highPriorityPreemptions.fetch_add(1U, std::memory_order_relaxed);
            }
            if (dispatchFn && item.buffer.valid()) {
                dispatchFn(item.buffer.view(), item.trafficClass);
                highPrioritySent.fetch_add(1U, std::memory_order_relaxed);
            }
            drainedAny = true;
        }
        return drainedAny;
    }

    void waitUntilOrWake(std::int64_t targetTimeUs, const std::stop_token& st) noexcept {
        const std::int64_t now = core::nowUs();
        const std::int64_t remainingUs = targetTimeUs - now;
        if (remainingUs <= 0) {
            return;
        }

        const std::int64_t spinTail = static_cast<std::int64_t>(config.spinTailUs);
        if (remainingUs > spinTail) {
            const std::int64_t sleepUs = remainingUs - spinTail;
#ifdef _WIN32
            if (highResTimer != nullptr && wakeEvent != nullptr) {
                LARGE_INTEGER dueTime{};
                // Negative value = relative interval in 100-nanosecond ticks
                dueTime.QuadPart = -static_cast<LONGLONG>(sleepUs) * 10LL;
                if (SetWaitableTimerEx(highResTimer, &dueTime, 0, nullptr, nullptr, nullptr, 0U)) {
                    HANDLE waitHandles[2] = {wakeEvent, highResTimer};
                    const DWORD waitRes = WaitForMultipleObjects(2U, waitHandles, FALSE, 20U);
                    if (waitRes == WAIT_OBJECT_0) {
                        return; // Preempted by high-priority Input/Audio/Control packet or stop!
                    }
                }
            } else {
                std::this_thread::sleep_for(std::chrono::microseconds(sleepUs));
            }
#else
            std::this_thread::sleep_for(std::chrono::microseconds(sleepUs));
#endif
        }

        // Precision QPC spin tail for sub-100us release accuracy while still honoring preemption.
        while (!st.stop_requested() && queuedHighCount.load(std::memory_order_acquire) == 0U &&
               core::nowUs() < targetTimeUs) {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
            _mm_pause();
#else
            std::this_thread::yield();
#endif
        }
    }

    void workerLoop(std::stop_token st) {
        core::ScopedThreadPriority mmcss(core::ThreadRole::Network, "PacketPacer");

        VideoItem pendingVideo{};
        bool hasPendingVideo = false;

        while (!st.stop_requested()) {
            // 1. Always drain ALL high-priority Input / Control / Audio / Fast NACK packets first!
            if (drainHighPriority()) {
                continue;
            }

            // 2. Pull next paced video packet if we don't already hold one waiting for its slot
            if (!hasPendingVideo) {
                if (videoQueue.tryPop(pendingVideo)) {
                    queuedVideoCount.fetch_sub(1U, std::memory_order_relaxed);
                    hasPendingVideo = true;
                }
            }

            if (hasPendingVideo) {
                const std::int64_t now = core::nowUs();
                if (now >= pendingVideo.releaseTimeUs) {
                    const std::int64_t err = now - pendingVideo.releaseTimeUs;
                    totalAbsErrorUs.fetch_add(err >= 0 ? err : -err, std::memory_order_relaxed);
                    timedSamples.fetch_add(1U, std::memory_order_relaxed);

                    if (dispatchFn && pendingVideo.buffer.valid()) {
                        dispatchFn(pendingVideo.buffer.view(), TrafficClass::VideoAf41);
                        videoPacketsSent.fetch_add(1U, std::memory_order_relaxed);
                    }
                    pendingVideo = {};
                    hasPendingVideo = false;

                    // Opportunistically release any back-to-back overdue packets (bounded batch),
                    // checking high-priority preemption between every single packet.
                    for (std::uint32_t b = 1U; b < config.maxBatchPerWake; ++b) {
                        if (queuedHighCount.load(std::memory_order_acquire) > 0U) {
                            break;
                        }
                        VideoItem nextItem{};
                        if (!videoQueue.tryPop(nextItem)) {
                            break;
                        }
                        queuedVideoCount.fetch_sub(1U, std::memory_order_relaxed);
                        if (core::nowUs() >= nextItem.releaseTimeUs) {
                            if (dispatchFn && nextItem.buffer.valid()) {
                                dispatchFn(nextItem.buffer.view(), TrafficClass::VideoAf41);
                                videoPacketsSent.fetch_add(1U, std::memory_order_relaxed);
                            }
                        } else {
                            pendingVideo = std::move(nextItem);
                            hasPendingVideo = true;
                            break;
                        }
                    }
                } else {
                    waitUntilOrWake(pendingVideo.releaseTimeUs, st);
                }
                continue;
            }

            // 3. Idle: sleep with 0% CPU until a packet arrives or stop is requested
#ifdef _WIN32
            if (wakeEvent != nullptr) {
                WaitForSingleObject(wakeEvent, 10U);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
        }

        // Release any held buffer cleanly on stop
        pendingVideo = {};
        VideoItem leftover{};
        while (videoQueue.tryPop(leftover)) {
            queuedVideoCount.fetch_sub(1U, std::memory_order_relaxed);
        }
        HighPrioItem leftoverHi{};
        while (highPrioQueue.tryPop(leftoverHi)) {
            queuedHighCount.fetch_sub(1U, std::memory_order_relaxed);
        }
    }
};

PacketPacer::PacketPacer() : impl_(std::make_unique<Impl>()) {}

PacketPacer::~PacketPacer() {
    stop();
}

core::Status PacketPacer::start(const PacketPacerConfig& config,
                                PacketDispatchCallback dispatchFn) {
    stop();

    if (!dispatchFn) {
        return core::makeError(core::ErrorCode::InvalidArgument,
                               "PacketPacer requires a valid dispatch callback");
    }

    impl_->config = config;
    impl_->config.burstSpreadFraction = std::clamp(config.burstSpreadFraction, 0.50, 0.65);
    impl_->dispatchFn = std::move(dispatchFn);
    impl_->highPrioritySent.store(0U, std::memory_order_relaxed);
    impl_->videoPacketsSent.store(0U, std::memory_order_relaxed);
    impl_->highPriorityPreemptions.store(0U, std::memory_order_relaxed);
    impl_->droppedQueueFull.store(0U, std::memory_order_relaxed);
    impl_->totalAbsErrorUs.store(0, std::memory_order_relaxed);
    impl_->timedSamples.store(0U, std::memory_order_relaxed);
    impl_->queuedVideoCount.store(0U, std::memory_order_relaxed);
    impl_->queuedHighCount.store(0U, std::memory_order_relaxed);

    if (!impl_->config.enabled) {
        impl_->running.store(true, std::memory_order_release);
        return {};
    }

#ifdef _WIN32
    impl_->wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (impl_->wakeEvent == nullptr) {
        return core::makeError(core::ErrorCode::InternalError,
                               "Failed to create PacketPacer wakeup event");
    }

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
    impl_->highResTimer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (impl_->highResTimer != nullptr) {
        impl_->highResTimerActive.store(true, std::memory_order_release);
    } else {
        impl_->highResTimer = CreateWaitableTimerExW(nullptr, nullptr, 0U, TIMER_ALL_ACCESS);
        impl_->highResTimerActive.store(false, std::memory_order_release);
    }
#endif

    impl_->running.store(true, std::memory_order_release);
    impl_->worker = std::jthread([this](std::stop_token st) { impl_->workerLoop(std::move(st)); });

    RP_LOG_INFO(core::LogCategory::Network, "PacketPacer started (highResTimer={}, spread={:.0f}%)",
                impl_->highResTimerActive.load(std::memory_order_acquire),
                impl_->config.burstSpreadFraction * 100.0);
    return {};
}

void PacketPacer::stop() noexcept {
    if (!impl_) {
        return;
    }
    if (impl_->worker.joinable()) {
        impl_->worker.request_stop();
        impl_->signalWake();
        impl_->worker.join();
    }
    impl_->running.store(false, std::memory_order_release);

#ifdef _WIN32
    if (impl_->highResTimer != nullptr) {
        CloseHandle(impl_->highResTimer);
        impl_->highResTimer = nullptr;
    }
    if (impl_->wakeEvent != nullptr) {
        CloseHandle(impl_->wakeEvent);
        impl_->wakeEvent = nullptr;
    }
#endif
    impl_->dispatchFn = nullptr;
}

bool PacketPacer::enqueueHighPriority(core::SharedPooledBuffer packet,
                                      TrafficClass trafficClass) noexcept {
    if (!impl_ || !impl_->running.load(std::memory_order_acquire) || !packet.valid()) {
        return false;
    }
    if (!impl_->config.enabled) {
        if (impl_->dispatchFn) {
            impl_->dispatchFn(packet.view(), trafficClass);
            impl_->highPrioritySent.fetch_add(1U, std::memory_order_relaxed);
        }
        return true;
    }
    if (!impl_->highPrioQueue.tryEmplace(HighPrioItem{std::move(packet), trafficClass})) {
        impl_->droppedQueueFull.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    impl_->queuedHighCount.fetch_add(1U, std::memory_order_release);
    impl_->signalWake();
    return true;
}

bool PacketPacer::enqueueVideoPacket(core::SharedPooledBuffer packet,
                                     std::int64_t releaseTimeUs) noexcept {
    if (!impl_ || !impl_->running.load(std::memory_order_acquire) || !packet.valid()) {
        return false;
    }
    if (!impl_->config.enabled) {
        if (impl_->dispatchFn) {
            impl_->dispatchFn(packet.view(), TrafficClass::VideoAf41);
            impl_->videoPacketsSent.fetch_add(1U, std::memory_order_relaxed);
        }
        return true;
    }
    if (!impl_->videoQueue.tryEmplace(VideoItem{std::move(packet), releaseTimeUs})) {
        impl_->droppedQueueFull.fetch_add(1U, std::memory_order_relaxed);
        return false;
    }
    impl_->queuedVideoCount.fetch_add(1U, std::memory_order_release);
    impl_->signalWake();
    return true;
}

std::int64_t PacketPacer::computeReleaseTimeUs(std::int64_t frameStartUs, std::uint32_t packetIndex,
                                               std::uint32_t totalPacketsInFrame,
                                               std::uint32_t frameIntervalUs) const noexcept {
    if (totalPacketsInFrame <= 1U || frameIntervalUs == 0U || !impl_ || !impl_->config.enabled) {
        return frameStartUs;
    }
    const double spreadUs =
        static_cast<double>(frameIntervalUs) * impl_->config.burstSpreadFraction;
    const double stepUs = spreadUs / static_cast<double>(totalPacketsInFrame - 1U);
    return frameStartUs + static_cast<std::int64_t>(stepUs * static_cast<double>(packetIndex));
}

void PacketPacer::flush(std::uint32_t timeoutMs) noexcept {
    if (!impl_ || !impl_->config.enabled) {
        return;
    }
    const std::int64_t deadline = core::nowUs() + static_cast<std::int64_t>(timeoutMs) * 1000LL;
    while (core::nowUs() < deadline) {
        if (impl_->queuedHighCount.load(std::memory_order_acquire) == 0U &&
            impl_->queuedVideoCount.load(std::memory_order_acquire) == 0U) {
            // Brief yield so the worker finishes dispatching the last popped item
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (impl_->queuedHighCount.load(std::memory_order_acquire) == 0U &&
                impl_->queuedVideoCount.load(std::memory_order_acquire) == 0U) {
                return;
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
}

PacerStats PacketPacer::stats() const noexcept {
    PacerStats out{};
    if (!impl_) {
        return out;
    }
    out.highPrioritySent = impl_->highPrioritySent.load(std::memory_order_relaxed);
    out.videoPacketsSent = impl_->videoPacketsSent.load(std::memory_order_relaxed);
    out.highPriorityPreemptions = impl_->highPriorityPreemptions.load(std::memory_order_relaxed);
    out.droppedQueueFull = impl_->droppedQueueFull.load(std::memory_order_relaxed);
    out.highResTimerActive = impl_->highResTimerActive.load(std::memory_order_acquire);
    const std::uint64_t n = impl_->timedSamples.load(std::memory_order_relaxed);
    if (n > 0U) {
        out.avgPacingDelayErrorUs =
            static_cast<double>(impl_->totalAbsErrorUs.load(std::memory_order_relaxed)) /
            static_cast<double>(n);
    }
    return out;
}

bool PacketPacer::isRunning() const noexcept {
    return impl_ && impl_->running.load(std::memory_order_acquire);
}

} // namespace remoteplay::network
