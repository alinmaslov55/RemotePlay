#pragma once

#include <string_view>

namespace remoteplay::core {

/// Returns the semantic version string of the RemotePlay core library.
[[nodiscard]] std::string_view versionString() noexcept;

} // namespace remoteplay::core
