#pragma once

#include "remoteplay/input/IInputInjector.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace remoteplay::input {

struct InputInjectorConfig {
    std::uint32_t monitorIndex{0U};
    bool tryElevationServicePipe{true};
    bool forceDirectSendInputOnly{false};
    /// Optional custom Named Pipe path override (used for isolated automated IPC tests).
    std::wstring customPipeName{};
};

[[nodiscard]] std::unique_ptr<IInputInjector>
createPlatformInputInjector(const InputInjectorConfig& config = {});

} // namespace remoteplay::input
