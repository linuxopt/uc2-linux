// The game window and its Vulkan swapchain (M3).
//
// The window lives on the process's main thread (SDL's requirement): boot
// calls init() before starting the game and run_events() while the game runs.
// Guest threads hand finished frames to present_*(), which records and
// submits the Vulkan work themselves (Vulkan queue access is serialized).
// Without a display (no $DISPLAY / $WAYLAND_DISPLAY, or UC2_HEADLESS=1) the
// runtime runs headless: every call succeeds and nothing is shown.
#pragma once
#include <cstdint>
#include <string>

#include "log.h"

namespace uc2rt::display {

// Opens the window (title, initial client size). False means headless.
UC2RT_API bool init(const std::string &title, uint32_t width, uint32_t height);
UC2RT_API bool headless();

// Pumps window events until `done()` returns true. A close request ends the
// run (exit code 0), like quitting to the dashboard.
UC2RT_API void run_events(bool (*done)());

// The game's back buffer size (from D3D's present parameters).
UC2RT_API void set_game_size(uint32_t width, uint32_t height);
UC2RT_API void game_size(uint32_t *width, uint32_t *height);

// Shows a frame filled with one colour (D3DCOLOR, 0xAARRGGBB): the first
// renderer, until draws are translated.
UC2RT_API void present_clear(uint32_t argb);

// Frames shown so far.
UC2RT_API uint64_t frames();

}  // namespace uc2rt::display
