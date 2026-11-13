// Post-processing between the finished frame and the window: optional
// anti-aliasing at the game's resolution (SMAA or FXAA), the upscaling
// filter (AMD FidelityFX FSR 1 EASU, Lanczos-3, Catmull-Rom bicubic, or
// bilinear) and sharpening (FSR 1 RCAS), as the Graphics tab chooses
// (gfx_settings.h).
// Nearest, integer and plain bilinear scaling without other passes are a
// blit and don't come here.
#pragma once
#include <string>

#include <vulkan/vulkan.h>

#include "gpu/display.h"

namespace uc2rt::gpu::scaler {

// Whether the settings need the compute passes at all.
bool wanted(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h);

// Records the passes: `src` (its top-left w x h of iw x ih, in
// TRANSFER_SRC_OPTIMAL, left so) to a dw x dh image, returned in
// TRANSFER_SRC_OPTIMAL for the blit to the window. VK_NULL_HANDLE when the
// passes can't run (the caller blits `src` instead).
VkImage process(const display::VkContext &vk, VkCommandBuffer cmd, VkImage src, VkImageView view, uint32_t w,
                uint32_t h, uint32_t iw, uint32_t ih, uint32_t dw, uint32_t dh);

// The GLSL of each pass, for the tests: "fxaa", "smaa_edges", "smaa_weights",
// "smaa_blend", "easu", "rcas", "lanczos", "bicubic", "bilinear".
std::string glsl(const std::string &pass);

}  // namespace uc2rt::gpu::scaler
