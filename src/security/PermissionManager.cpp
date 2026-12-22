#include "remoteplay/security/PermissionManager.hpp"

#include <algorithm>

namespace remoteplay::security {

core::PermissionFlags*
PermissionManager::findGuestPolicyLocked(const core::DeviceId& guestId) noexcept {
    for (auto& entry : perGuestPolicies_) {
        if (entry.first == guestId) {
            return &entry.second;
        }
    }
    return nullptr;
}

const core::PermissionFlags*
PermissionManager::findGuestPolicyLocked(const core::DeviceId& guestId) const noexcept {
    for (const auto& entry : perGuestPolicies_) {
        if (entry.first == guestId) {
            return &entry.second;
        }
    }
    return nullptr;
}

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
        if (activeGuestId_.has_value()) {
            if (auto* p = findGuestPolicyLocked(*activeGuestId_)) {
                *p = core::PermissionFlags(nextMask);
            } else {
                perGuestPolicies_.emplace_back(*activeGuestId_, core::PermissionFlags(nextMask));
            }
        }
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
        if (activeGuestId_.has_value()) {
            if (auto* p = findGuestPolicyLocked(*activeGuestId_)) {
                *p = core::PermissionFlags(nextMask);
            } else {
                perGuestPolicies_.emplace_back(*activeGuestId_, core::PermissionFlags(nextMask));
            }
        }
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

std::uint32_t PermissionManager::applyPreset(PermissionPreset preset) {
    return setPermissions(flagsForPreset(preset));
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

core::PermissionFlags PermissionManager::bindActiveGuest(const core::DeviceId& guestId,
                                                         core::PermissionFlags fallbackFlags) {
    std::vector<ChangeCallback> callbacks;
    core::PermissionFlags prev;
    core::PermissionFlags curr;
    std::uint32_t newEpoch = 0U;
    bool notify = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        activeGuestId_ = guestId;
        core::PermissionFlags resolved = fallbackFlags;
        if (const auto* existing = findGuestPolicyLocked(guestId)) {
            resolved = *existing;
        } else {
            perGuestPolicies_.emplace_back(guestId, resolved);
        }

        const std::uint32_t prevRaw = mask_.load(std::memory_order_relaxed);
        if (prevRaw != resolved.raw()) {
            prev = snapshot();
            mask_.store(resolved.raw(), std::memory_order_release);
            newEpoch = epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
            curr = snapshot();
            notify = true;
            callbacks.reserve(listeners_.size());
            for (const auto& entry : listeners_) {
                if (entry.second) {
                    callbacks.push_back(entry.second);
                }
            }
        } else {
            curr = snapshot();
        }
    }

    if (notify) {
        for (const auto& cb : callbacks) {
            cb(prev, curr, newEpoch);
        }
    }
    return curr;
}

void PermissionManager::unbindActiveGuest() {
    std::lock_guard<std::mutex> lock(mutex_);
    activeGuestId_.reset();
}

std::uint32_t PermissionManager::setGuestPermissions(const core::DeviceId& guestId,
                                                     core::PermissionFlags flags) {
    std::vector<ChangeCallback> callbacks;
    core::PermissionFlags prev;
    core::PermissionFlags curr;
    std::uint32_t newEpoch = 0U;
    bool notify = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto* p = findGuestPolicyLocked(guestId)) {
            *p = flags;
        } else {
            perGuestPolicies_.emplace_back(guestId, flags);
        }

        const bool isActive = activeGuestId_.has_value() && (*activeGuestId_ == guestId);
        if (!isActive) {
            return epoch_.load(std::memory_order_acquire);
        }

        const std::uint32_t prevRaw = mask_.load(std::memory_order_relaxed);
        if (prevRaw == flags.raw()) {
            return epoch_.load(std::memory_order_acquire);
        }
        prev = snapshot();
        mask_.store(flags.raw(), std::memory_order_release);
        newEpoch = epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
        curr = snapshot();
        notify = true;
        callbacks.reserve(listeners_.size());
        for (const auto& entry : listeners_) {
            if (entry.second) {
                callbacks.push_back(entry.second);
            }
        }
    }

    if (notify) {
        for (const auto& cb : callbacks) {
            cb(prev, curr, newEpoch);
        }
    }
    return newEpoch;
}

std::uint32_t PermissionManager::grantForGuest(const core::DeviceId& guestId,
                                               core::Permission perm) {
    core::PermissionFlags flags{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto* existing = findGuestPolicyLocked(guestId)) {
            flags = *existing;
        } else if (activeGuestId_.has_value() && (*activeGuestId_ == guestId)) {
            flags = configuredFlags();
        }
    }
    flags.grant(perm);
    return setGuestPermissions(guestId, flags);
}

std::uint32_t PermissionManager::revokeForGuest(const core::DeviceId& guestId,
                                                core::Permission perm) {
    core::PermissionFlags flags{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto* existing = findGuestPolicyLocked(guestId)) {
            flags = *existing;
        } else if (activeGuestId_.has_value() && (*activeGuestId_ == guestId)) {
            flags = configuredFlags();
        }
    }
    flags.revoke(perm);
    return setGuestPermissions(guestId, flags);
}

std::uint32_t PermissionManager::applyPresetForGuest(const core::DeviceId& guestId,
                                                     PermissionPreset preset) {
    return setGuestPermissions(guestId, flagsForPreset(preset));
}

std::optional<core::PermissionFlags>
PermissionManager::guestPermissions(const core::DeviceId& guestId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto* existing = findGuestPolicyLocked(guestId)) {
        return *existing;
    }
    return std::nullopt;
}

std::optional<core::DeviceId> PermissionManager::activeGuestId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return activeGuestId_;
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
        if (activeGuestId_.has_value()) {
            if (auto* p = findGuestPolicyLocked(*activeGuestId_)) {
                *p = core::PermissionFlags(nextMask);
            } else {
                perGuestPolicies_.emplace_back(*activeGuestId_, core::PermissionFlags(nextMask));
            }
        }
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
