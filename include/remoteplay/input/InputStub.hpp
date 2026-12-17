#pragma once

namespace remoteplay::input {

/// Returns true if the SDL3 input subsystem library is linked and queryable.
[[nodiscard]] bool isInputSubsystemReady() noexcept;

/// Returns the compiled/linked SDL3 version number.
[[nodiscard]] int sdlVersion() noexcept;

} // namespace remoteplay::input
