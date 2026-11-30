// The Vulkan renderer for the Kelvin state (M3).
//
// Called on the thread that runs the push buffer (holding the CPU token):
// draws and clears are recorded into the frame's command buffer, and a flip
// submits it and shows the surface that was rendered. Without a display
// (headless) every call does nothing.
#pragma once
#include <cstddef>
#include <cstdint>

#include "gpu/kelvin.h"
#include "log.h"

namespace uc2rt::gpu::render {

void draw(const KelvinState &s);
void clear(const KelvinState &s, uint32_t flags);  // NV097_CLEAR_SURFACE
void flip(const KelvinState &s);

// Visibility tests (pixel counts). zpass: SET_ZPASS_PIXEL_COUNT_ENABLE.
// clear_report: CLEAR_REPORT_VALUE (the count restarts). report: GET_REPORT
// of the pixel count to guest address `va` (the 16-byte report: timestamp,
// count, status). The report is written at once with the last count known
// for `va` (the object counts as visible until one is), and again with this
// test's count once the GPU has finished the frame: a test never waits for
// the GPU. False without a renderer (the caller writes the report).
void zpass(bool on);
void clear_report();
bool report(uint32_t va);

// uc2-run --precompile-shaders: brings the renderer up without the game and
// builds every shader and pipeline earlier sessions used, translating them
// again from the saved sources where this runtime build has none (after an
// update), so play does not stall on them. `progress` gets (done, total).
// False without a Vulkan device or with the shader cache off.
UC2RT_API bool precompile(void (*progress)(size_t done, size_t total), size_t *pipelines, size_t *vertex,
                          size_t *pixel);

// Internal resolution multiplier (1 = the Xbox's own), from UC2_RES_SCALE.
float scale();

// After a flip: the flipped frame's visibility-test counts, written once its
// GPU work is done (waits for it). Called with the command lock held.
void collect_reports();

}  // namespace uc2rt::gpu::render
