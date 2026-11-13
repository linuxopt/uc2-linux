// Screen-space ambient occlusion (Graphics tab: "Ambient occlusion").
//
// Corners, creases and contact points get the soft shadow the original's
// per-vertex lighting leaves out. It is worked out from the scene's depth
// buffer once the 3D scene of a frame is drawn and before the HUD is, so the
// HUD and menus are never darkened:
// 1. a compute pass rebuilds view-space positions from depth (the game's own
//    near and far planes and field of view, from its projection: see
//    hle/widescreen.cpp) and measures how much of each pixel's hemisphere
//    nearby geometry covers;
// 2. a full-screen pass blurs that, keeping depth edges, and multiplies it
//    into the scene.
#pragma once
#include <string>

#include <vulkan/vulkan.h>

#include "gpu/display.h"

namespace uc2rt::gpu::ssao {

// The scene's projection as the game made it: tan of half the field of view
// across and up, and the near and far planes (game units).
void set_projection(float tan_x, float tan_y, float znear, float zfar);

// The setting is on and the game's projection is known.
bool wanted();

// Records the passes: `depth` (a depth-only view, in
// DEPTH_STENCIL_READ_ONLY_OPTIMAL) and `color` (B8G8R8A8, in
// COLOR_ATTACHMENT_OPTIMAL), whose top-left w x h is the scene. Called
// outside rendering; leaves the layouts as they are. False when the passes
// can't run (nothing was recorded).
bool apply(const display::VkContext &vk, VkCommandBuffer cmd, VkImageView depth, VkImageView color, uint32_t w,
           uint32_t h);

// The GLSL of each pass, for the tests: "ao", "apply_vs", "apply_fs".
std::string glsl(const std::string &pass);

}  // namespace uc2rt::gpu::ssao
