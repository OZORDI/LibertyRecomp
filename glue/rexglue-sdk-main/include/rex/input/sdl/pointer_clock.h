#pragma once

#include <SDL3/SDL_timer.h>
#include <rex/input/pointer_clock.h>

namespace rex::input::sdl {

inline uint64_t PointerEventTimestamp(uint64_t sdl_timestamp) noexcept {
  const uint64_t source_now = SDL_GetTicksNS();
  return RebasePointerTimestamp(sdl_timestamp, source_now, PointerMonotonicNanoseconds());
}

}  // namespace rex::input::sdl
