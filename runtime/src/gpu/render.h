// The Vulkan renderer for the Kelvin state (M3).
//
// Called on the thread that runs the push buffer (holding the CPU token):
// draws and clears are recorded into the frame's command buffer, and a flip
// submits it and shows the surface that was rendered. Without a display
// (headless) every call does nothing.
#pragma once
#include <cstdint>

#include "gpu/kelvin.h"

namespace uc2rt::gpu::render {

void draw(const KelvinState &s);
void clear(const KelvinState &s, uint32_t flags);  // NV097_CLEAR_SURFACE
void flip(const KelvinState &s);

// Internal resolution multiplier (1 = the Xbox's own), from UC2_RES_SCALE.
float scale();

}  // namespace uc2rt::gpu::render
