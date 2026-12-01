#pragma once

#include "bgiplayer/pixel_storage.hpp"
#include <SDL.h>

namespace bgiplayer {
#if defined(__APPLE__)
bool metal_frame_bridge_available(SDL_Renderer* renderer);
bool metal_frame_bridge_draw(SDL_Renderer* renderer,
                             const GpuPixelStorage& storage,
                             int width, int height,
                             int shake_x, int shake_y);
#else
inline bool metal_frame_bridge_available(SDL_Renderer*) { return false; }
inline bool metal_frame_bridge_draw(SDL_Renderer*, const GpuPixelStorage&,
                                    int, int, int, int) { return false; }
#endif
} // namespace bgiplayer
