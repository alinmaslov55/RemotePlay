#pragma once

namespace remoteplay::host {

/// Verifies the Host engine subsystem dependencies are linked and ready.
[[nodiscard]] bool isHostEngineReady() noexcept;

} // namespace remoteplay::host
