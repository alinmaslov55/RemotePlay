#include "remoteplay/security/PermissionManager.hpp"

#include <algorithm>

namespace remoteplay::security {

std::uint32_t PermissionManager::setPermissions(core::PermissionFlags flags) {
    return updateMaskLocked(flags.raw());
}

std::uint32_t PermissionManager::grant(core::Permission perm) {
    std::vector<ChangeCallback> callbacks;
    core::PermissionFlags prev;
    core::PermissionFlags curr;
    std::uint32_t newEpoch = 0U;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint32_t prevRaw = mask_.load(std::memory_order_relaxed);
        const std::uint32_t nextMask = prevRaw | static_cast<std::uint32_t>(perm);
        if (prevRaw == nextMask) {
            return epoch_.load(std::memory_order_acquire);
        }
        prev = snapshot();
        mask_.store(nextMask, std::memory_order_release);
        newEpoch = epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        curr = snapshot();
        callbacks.reserve(listeners_.size());
        for (const auto& entry : listeners_) {
            if (entry.second) {
                callbacks.push_back(entry.second);
            }
        }
    }
    for (const auto& cb : callbacks) {
        cb(prev, curr, newEpoch);
    }
    return newEpoch;
}

std::uint32_t PermissionManager::revoke(core::Permission perm) {
    std::vector<ChangeCallback> callbacks;
    core::PermissionFlags prev;
    core::PermissionFlags curr;
    std::uint32_t newEpoch = 0U;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint32_t prevRaw = mask_.load(std::memory_order_relaxed);
        const std::uint32_t nextMask = prevRaw & ~static_cast<std::uint32_t>(perm);
        if (prevRaw == nextMask) {
            return epoch_.load(std::memory_order_acquire);
        }
        prev = snapshot();
        mask_.store(nextMask, std::memory_order_release);
        newEpoch = epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        curr = snapshot();
        callbacks.reserve(listeners_.size());
        for (const auto& entry : listeners_) {
            if (entry.second) {
                callbacks.push_back(entry.second);
            }
        }
    }
    for (const auto& cb : callbacks) {
        cb(prev, curr, newEpoch);
    }
    return newEpoch;
}

std::uint32_t PermissionManager::applyPreset(core::PermissionFlags preset) {
    return setPermissions(preset);
}

std::uint32_t PermissionManager::setEmergencyInputKill(bool killed) {
    std::vector<ChangeCallback> callbacks;
    core::PermissionFlags prev;
    core::PermissionFlags curr;
    std::uint32_t newEpoch = 0U;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool wasKilled = emergencyInputKill_.load(std::memory_order_relaxed);
        if (wasKilled == killed) {
            return epoch_.load(std::memory_order_acquire);
        }
        prev = snapshot();
        emergencyInputKill_.store(killed, std::memory_order_release);
        newEpoch = epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        curr = snapshot();
        callbacks.reserve(listeners_.size());
        for (const auto& entry : listeners_) {
            if (entry.second) {
                callbacks.push_back(entry.second);
            }
        }
    }

    for (const auto& cb : callbacks) {
        cb(prev, curr, newEpoch);
    }
    return newEpoch;
}

std::uint64_t PermissionManager::addChangeListener(ChangeCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::uint64_t id = nextListenerId_++;
    listeners_.emplace_back(id, std::move(cb));
    return id;
}

void PermissionManager::removeChangeListener(std::uint64_t listenerId) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::erase_if(listeners_,
                  [listenerId](const auto& entry) { return entry.first == listenerId; });
}

std::uint32_t PermissionManager::updateMaskLocked(std::uint32_t nextMask) {
    std::vector<ChangeCallback> callbacks;
    core::PermissionFlags prev;
    core::PermissionFlags curr;
    std::uint32_t newEpoch = 0U;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::uint32_t prevRaw = mask_.load(std::memory_order_relaxed);
        if (prevRaw == nextMask) {
            return epoch_.load(std::memory_order_acquire);
        }
        prev = snapshot();
        mask_.store(nextMask, std::memory_order_release);
        newEpoch = epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        curr = snapshot();
        callbacks.reserve(listeners_.size());
        for (const auto& entry : listeners_) {
            if (entry.second) {
                callbacks.push_back(entry.second);
            }
        }
    }

    for (const auto& cb : callbacks) {
        cb(prev, curr, newEpoch);
    }
    return newEpoch;
}

} // namespace remoteplay::security
