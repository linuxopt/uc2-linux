#include "gpu/kelvin.h"

#include <uc2rt/guest.h>

#include <cstring>

#include "gpu/pfifo.h"
#include "gpu/render.h"

namespace uc2rt::gpu {
namespace {

KelvinState &make_state() {
  auto *s = new KelvinState;
  for (auto &a : s->attr_default) a[3] = 1.0f;  // (0, 0, 0, 1) until set
  return *s;
}
KelvinState &g_s = make_state();
bool g_zpass_enabled = false;  // SET_ZPASS_PIXEL_COUNT_ENABLE
uint32_t g_prog_load = 0;   // next program dword
uint32_t g_const_load = 0;  // next constant dword

float as_float(uint32_t v) {
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}

}  // namespace

const KelvinState &kelvin() { return g_s; }

void kelvin_method(uint32_t m, uint32_t data) {
  using namespace nv097;
  m &= 0x1FFC;
  g_s.reg[m >> 2] = data;
  if (m >= TRANSFORM_PROGRAM && m < TRANSFORM_PROGRAM + 0x80) {
    g_s.program[g_prog_load % (VSH_SLOTS * 4)] = data;
    g_prog_load++;
    return;
  }
  if (m >= TRANSFORM_CONSTANT && m < TRANSFORM_CONSTANT + 0x80) {
    g_s.constants[g_const_load % (VSH_CONSTANTS * 4)] = data;
    g_const_load++;
    return;
  }
  // The viewport transform lives in the transform constants: SET_VIEWPORT_SCALE
  // is slot 58, SET_VIEWPORT_OFFSET slot 59 (where Direct3D's screen-space
  // epilogue reads them as c[-38] and c[-37]).
  if (m >= VIEWPORT_SCALE && m < VIEWPORT_SCALE + 0x10) {
    g_s.constants[58 * 4 + (m - VIEWPORT_SCALE) / 4] = data;
    return;
  }
  if (m >= VIEWPORT_OFFSET && m < VIEWPORT_OFFSET + 0x10) {
    g_s.constants[59 * 4 + (m - VIEWPORT_OFFSET) / 4] = data;
    return;
  }
  switch (m) {
    case TRANSFORM_PROGRAM_LOAD:
      g_prog_load = data * 4;
      return;
    case TRANSFORM_CONSTANT_LOAD:
      g_const_load = data * 4;
      return;
    case BEGIN_END:
      if (data) {
        g_s.primitive = data;
        g_s.indices.clear();
        g_s.ranges.clear();
        g_s.inline_data.clear();
      } else if (g_s.primitive) {
        render::draw(g_s);
        g_s.primitive = 0;
      }
      return;
    case ARRAY_ELEMENT16:
      g_s.indices.push_back(data & 0xFFFF);
      g_s.indices.push_back(data >> 16);
      return;
    case ARRAY_ELEMENT32:
      g_s.indices.push_back(data);
      return;
    case DRAW_ARRAYS:
      g_s.ranges.emplace_back(data & 0xFFFFFF, (data >> 24) + 1);
      return;
    case INLINE_ARRAY:
      g_s.inline_data.push_back(data);
      return;
    case CLEAR_SURFACE:
      render::clear(g_s, data);
      return;
    case GET_REPORT: {
      // A visibility-test report: Direct3D's report DMA starts at physical
      // 0, so the offset (bits 0-23) is the report's physical address; the
      // type (bits 24-31) is 1, the passed-pixel count. The report: 64-bit
      // timestamp, the count, and a status word the GPU sets to 0 (done;
      // Direct3D keeps 0xFFFFFFFF there while the test is pending). Pixels
      // are counted by the renderer's occlusion queries.
      const uint32_t phys = data & 0x00FFFFFFu;
      if (phys + 16 <= (128u << 20)) {
        const uint32_t va = 0x80000000u + phys;
        static uint64_t stamp = 0;
        stamp++;
        M32(va + 0) = uint32_t(stamp);
        M32(va + 4) = uint32_t(stamp >> 32);
        // The renderer counts pixels (render::report); without one, every
        // tested object is visible.
        if (!render::report(va)) M32(va + 8) = g_zpass_enabled ? 0x4000u : 0u;
        M32(va + 12) = 0;
      }
      return;
    }
    case ZPASS_PIXEL_COUNT_ENABLE:
      g_zpass_enabled = data != 0;
      render::zpass(g_zpass_enabled);
      return;
    case CLEAR_REPORT_VALUE:
      if ((data & 0xFF) == 1) render::clear_report();  // the pixel-count report
      return;
    case FLIP_STALL:
      render::flip(g_s);
      note_flip();
      return;
    default:
      break;
  }
  // Values for vertex attributes without an array.
  if (m >= VERTEX_DATA4F && m < VERTEX_DATA4F + 0x100) {
    const uint32_t a = (m - VERTEX_DATA4F) / 16, c = ((m - VERTEX_DATA4F) / 4) % 4;
    g_s.attr_default[a][c] = as_float(data);
  } else if (m >= VERTEX_DATA2F && m < VERTEX_DATA2F + 0x80) {
    const uint32_t a = (m - VERTEX_DATA2F) / 8, c = ((m - VERTEX_DATA2F) / 4) % 2;
    g_s.attr_default[a][c] = as_float(data);
    g_s.attr_default[a][2] = 0.0f;
    g_s.attr_default[a][3] = 1.0f;
  } else if (m >= VERTEX_DATA4UB && m < VERTEX_DATA4UB + 0x40) {
    const uint32_t a = (m - VERTEX_DATA4UB) / 4;
    for (int c = 0; c < 4; c++) g_s.attr_default[a][c] = float((data >> (8 * c)) & 0xFF) / 255.0f;
  }
}

}  // namespace uc2rt::gpu
