#include "remoteplay/input/InputStub.hpp"

#include <SDL3/SDL_version.h>

namespace remoteplay::input {

bool isInputSubsystemReady() noexcept {
    return SDL_GetVersion() > 0;
}

int sdlVersion() noexcept {
    return SDL_GetVersion();
}

} // namespace remoteplay::input
