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

#include <vulkan/vulkan.h>

#include "log.h"

namespace uc2rt::display {

// Opens the window (title, initial client size). False means headless.
// `hidden`: a window that is never shown, with no input or audio (only the
// Vulkan device is wanted: uc2-run --precompile-shaders).
UC2RT_API bool init(const std::string &title, uint32_t width, uint32_t height, bool hidden = false);
UC2RT_API bool headless();

// Pumps window events until `done()` returns true. A close request ends the
// run (exit code 0), like quitting to the dashboard.
UC2RT_API void run_events(bool (*done)());

// The game's back buffer size (from D3D's present parameters).
UC2RT_API void set_game_size(uint32_t width, uint32_t height);
UC2RT_API void game_size(uint32_t *width, uint32_t *height);

// The shape the game's 3D view and canvas are widened to ([graphics] aspect:
// a fixed ratio, or the window's for "auto"), 4:3 when not widened: for a
// back buffer other than 4:3, and while a full-screen movie plays. The
// picture is shown at this shape.
UC2RT_API double view_aspect();
// The movie hooks: a movie file was opened (full screen: from \Movies, not
// \Textures\Movies), and a movie frame was decoded.
UC2RT_API void note_movie_opened(bool full_screen);
UC2RT_API void note_movie_decoded();

// Shows a frame filled with one colour (D3DCOLOR, 0xAARRGGBB): the first
// renderer, until draws are translated.
UC2RT_API void present_clear(uint32_t argb);

// The Vulkan objects the renderer shares (nullptr when headless).
struct VkContext {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t qfamily = 0;
  bool depth_clamp = false;
  bool bc = false;  // BC1-3 (DXT) textures
  bool occlusion_precise = false;  // occlusion queries count samples (not just any/none)
  bool anisotropy = false;         // samplerAnisotropy
};
UC2RT_API const VkContext *vulkan();

// Shows a finished frame: `image` (TRANSFER_SRC_OPTIMAL by the time `cmd`'s
// earlier commands ran, `w` x `h`) is scaled into the window keeping the
// game's aspect. `cmd` is still recording; this appends the blit, ends and
// submits it signalling `done`, and presents. False when nothing could be
// shown (the commands are submitted all the same).
// `view` (may be VK_NULL_HANDLE: blit only) samples `image`, whose full size
// is `iw` x `ih` (the frame is its top-left `w` x `h`).
UC2RT_API bool present(VkCommandBuffer cmd, VkImage image, VkImageView view, uint32_t w, uint32_t h, uint32_t iw,
                       uint32_t ih, VkFence done);

// The window's drawable size in pixels (the swapchain's extent).
UC2RT_API void window_size(uint32_t *width, uint32_t *height);

// Frames shown so far.
UC2RT_API uint64_t frames();
// Frames not shown because no window image was free.
UC2RT_API uint64_t dropped();
// The window's monitor refresh rate in Hz (0: unknown or headless).
UC2RT_API double refresh_hz();

}  // namespace uc2rt::display
