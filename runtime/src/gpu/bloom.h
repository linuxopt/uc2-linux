// Bloom (Graphics tab: "Bloom").
//
// Bright parts of the scene spill a soft glow onto their surroundings, as
// light does in a camera. Like ambient occlusion (gpu/ssao.h) it runs once
// a frame between the 3D scene and the HUD, so the HUD and menus don't glow:
// 1. the scene is copied, and its bright parts (a soft threshold on
//    brightness, in linear light) are taken down to half size;
// 2. they are blurred down a chain of ever smaller images and back up again
//    (each step a few bilinear taps), which spreads them widely and smoothly;
// 3. the glow is screen-blended onto the scene (a + b - ab): highlights
//    roll off towards white instead of clipping. The game's own colours are
//    8-bit with no light above white, so this blend is all the tone mapping
//    there is to do.
#pragma once
#include <string>

#include <vulkan/vulkan.h>

#include "gpu/display.h"

namespace uc2rt::gpu::bloom {

// The setting is on.
bool wanted();

// Records the passes on `color` (B8G8R8A8, made with TRANSFER_SRC usage, in
// COLOR_ATTACHMENT_OPTIMAL, left so), whose top-left w x h is the scene.
// Called outside rendering. False when the passes can't run.
bool apply(const display::VkContext &vk, VkCommandBuffer cmd, VkImage color, VkImageView color_view, uint32_t w,
           uint32_t h);

// The GLSL of each pass, for the tests: "down_first", "down", "up",
// "composite_vs", "composite_fs".
std::string glsl(const std::string &pass);

}  // namespace uc2rt::gpu::bloom
