#include "remoteplay/ui/UiStateBridge.hpp"

#include <utility>

namespace remoteplay::ui {

bool UiStateBridge::publishSnapshot(UiStateSnapshot snapshot) noexcept {
    return mailbox_.publish(std::move(snapshot));
}

bool UiStateBridge::acquireLatestSnapshot(UiStateSnapshot& out) noexcept {
    if (!mailbox_.tryAcquireLatest()) {
        return false;
    }
    out = mailbox_.readSlot();
    return true;
}

bool UiStateBridge::pushCommand(UiCommand command) noexcept {
    return commands_.tryPush(std::move(command));
}

bool UiStateBridge::popCommand(UiCommand& out) noexcept {
    return commands_.tryPop(out);
}

} // namespace remoteplay::ui
