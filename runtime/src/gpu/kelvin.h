// The NV2A 3D engine's state (Kelvin, NV097), as the push buffer sets it.
//
// Every method's last value is kept (`reg`, indexed by method / 4); the
// methods with side effects are acted on: vertex-program and constant
// uploads, draws (collected between SET_BEGIN_END begin and end), clears
// and flips. Draws go to the renderer (gpu/render.h).
#pragma once
#include <cstdint>
#include <vector>

#include "log.h"

namespace uc2rt::gpu {

// Kelvin method numbers used by the renderer.
namespace nv097 {
constexpr uint32_t FLIP_INCREMENT_WRITE = 0x012c, FLIP_STALL = 0x0130;
constexpr uint32_t SURFACE_CLIP_H = 0x0200, SURFACE_CLIP_V = 0x0204, SURFACE_FORMAT = 0x0208,
                   SURFACE_PITCH = 0x020c, SURFACE_COLOR_OFFSET = 0x0210, SURFACE_ZETA_OFFSET = 0x0214;
constexpr uint32_t COMBINER_ALPHA_ICW = 0x0260, COMBINER_SPEC_FOG_CW0 = 0x0288, COMBINER_SPEC_FOG_CW1 = 0x028c;
constexpr uint32_t WINDOW_CLIP_H = 0x02c0, WINDOW_CLIP_V = 0x02e0;
constexpr uint32_t ALPHA_TEST_ENABLE = 0x0300, BLEND_ENABLE = 0x0304, CULL_FACE_ENABLE = 0x0308,
                   DEPTH_TEST_ENABLE = 0x030c, STENCIL_TEST_ENABLE = 0x032c, ALPHA_FUNC = 0x033c,
                   ALPHA_REF = 0x0340, BLEND_SFACTOR = 0x0344, BLEND_DFACTOR = 0x0348, BLEND_COLOR = 0x034c,
                   BLEND_EQUATION = 0x0350, DEPTH_FUNC = 0x0354, COLOR_MASK = 0x0358, DEPTH_MASK = 0x035c,
                   STENCIL_MASK = 0x0360, STENCIL_FUNC = 0x0364, STENCIL_REF = 0x0368, STENCIL_FUNC_MASK = 0x036c,
                   STENCIL_OP_FAIL = 0x0370, STENCIL_OP_ZFAIL = 0x0374, STENCIL_OP_ZPASS = 0x0378,
                   CULL_FACE = 0x039c, FRONT_FACE = 0x03a0, POLY_OFFSET_FILL_ENABLE = 0x0338,
                   POLYGON_OFFSET_SCALE = 0x0384, POLYGON_OFFSET_BIAS = 0x0388;
constexpr uint32_t FOG_MODE = 0x029c, FOG_GEN_MODE = 0x02a0, FOG_ENABLE = 0x02a4, FOG_COLOR = 0x02a8,
                   FOG_PARAMS = 0x09c0;
constexpr uint32_t COMBINER_FACTOR0 = 0x0a60, COMBINER_FACTOR1 = 0x0a80, COMBINER_ALPHA_OCW = 0x0aa0,
                   COMBINER_COLOR_ICW = 0x0ac0;
constexpr uint32_t VIEWPORT_OFFSET = 0x0a20, VIEWPORT_SCALE = 0x0af0;
constexpr uint32_t TRANSFORM_PROGRAM = 0x0b00, TRANSFORM_CONSTANT = 0x0b80;
constexpr uint32_t VERTEX_ARRAY_OFFSET = 0x1720, VERTEX_ARRAY_FORMAT = 0x1760;
constexpr uint32_t BEGIN_END = 0x17fc, ARRAY_ELEMENT16 = 0x1800, ARRAY_ELEMENT32 = 0x1808, DRAW_ARRAYS = 0x1810,
                   INLINE_ARRAY = 0x1818;
constexpr uint32_t CLEAR_REPORT_VALUE = 0x17c8, ZPASS_PIXEL_COUNT_ENABLE = 0x17cc, GET_REPORT = 0x17d0;
constexpr uint32_t VERTEX_DATA2F = 0x1880, VERTEX_DATA4UB = 0x1940, VERTEX_DATA4F = 0x1a00;
constexpr uint32_t TEXTURE = 0x1b00, TEXTURE_STRIDE = 0x40;
// Per texture stage (offsets in its 0x40 block): the bump-env matrix
// (m00, m01, m10, m11) and the luminance scale and offset.
constexpr uint32_t TEX_BUMP_MAT = 0x28, TEX_BUMP_SCALE = 0x38, TEX_BUMP_OFFSET = 0x3c;
constexpr uint32_t EYE_VECTOR = 0x181c;  // 3 floats: reflection with a constant eye
constexpr uint32_t ZSTENCIL_CLEAR_VALUE = 0x1d8c, COLOR_CLEAR_VALUE = 0x1d90, CLEAR_SURFACE = 0x1d94,
                   CLEAR_RECT_H = 0x1d98, CLEAR_RECT_V = 0x1d9c;
constexpr uint32_t SPECULAR_FOG_FACTOR = 0x1e20, COMBINER_COLOR_OCW = 0x1e40, COMBINER_CONTROL = 0x1e60,
                   SHADER_STAGE_PROGRAM = 0x1e70, DOT_RGBMAPPING = 0x1e74, SHADER_OTHER_STAGE_INPUT = 0x1e78,
                   SHADER_CLIP_PLANE_MODE = 0x17f8,
                   TRANSFORM_EXECUTION_MODE = 0x1e94, TRANSFORM_PROGRAM_LOAD = 0x1e9c,
                   TRANSFORM_PROGRAM_START = 0x1ea0, TRANSFORM_CONSTANT_LOAD = 0x1ea4;
}  // namespace nv097

constexpr uint32_t VSH_SLOTS = 136;  // vertex-program instructions (4 dwords each)
constexpr uint32_t VSH_CONSTANTS = 192;

struct KelvinState {
  uint32_t reg[0x2000 / 4] = {};
  uint32_t program[VSH_SLOTS * 4] = {};
  uint32_t constants[VSH_CONSTANTS * 4] = {};  // float bits
  float attr_default[16][4] = {};              // SET_VERTEX_DATA* values for arrays not enabled

  uint32_t r(uint32_t method) const { return reg[(method & 0x1FFC) >> 2]; }
  uint32_t tex(unsigned stage, uint32_t off) const { return r(nv097::TEXTURE + stage * nv097::TEXTURE_STRIDE + off); }

  // The draw being collected (between begin and end).
  uint32_t primitive = 0;  // NV097_SET_BEGIN_END_OP_*, 0 = none
  std::vector<uint32_t> indices;                       // ARRAY_ELEMENT16/32
  std::vector<std::pair<uint32_t, uint32_t>> ranges;   // DRAW_ARRAYS (first, count)
  std::vector<uint32_t> inline_data;                   // INLINE_ARRAY dwords
};

// One method on the Kelvin subchannel.
void kelvin_method(uint32_t method, uint32_t data);

// Read-only view for diagnostics.
const KelvinState &kelvin();

}  // namespace uc2rt::gpu
