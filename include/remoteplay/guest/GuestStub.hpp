#pragma once

namespace remoteplay::guest {

/// Verifies the Guest engine subsystem dependencies are linked and ready.
[[nodiscard]] bool isGuestEngineReady() noexcept;

} // namespace remoteplay::guest
