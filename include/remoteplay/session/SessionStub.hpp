#pragma once

namespace remoteplay::session {

/// Operating mode of the unified RemotePlay session engine.
enum class AppMode { Idle, Host, Guest };

/// Returns the default initial operating mode.
[[nodiscard]] AppMode defaultMode() noexcept;

} // namespace remoteplay::session
