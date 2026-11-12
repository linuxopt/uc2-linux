// NV2A pixel pipeline (texture stages, register combiners, final combiner,
// alpha test) to a GLSL fragment shader.
//
// The shader reads D0, D1, T0-T3 and fog at locations 0-6, the combiner
// constants from the uniform block at set 0 binding 1 (PshUniforms) and the
// four textures at bindings 2-5. Stages whose texture is marked signed
// (Key::sign) take the upload bias off each such channel after the lookup.
#pragma once
#include <cstdint>
#include <string>

#include "gpu/kelvin.h"

namespace uc2rt::gpu::psh {

enum class TexKind : uint8_t { None, Tex2D, Rect, Cube, Tex3D };

// Everything the generated code depends on (constants are uniforms).
struct Key {
  uint32_t color_icw[8], color_ocw[8], alpha_icw[8], alpha_ocw[8];
  uint32_t control, final0, final1, stage_program, other_input;
  uint32_t alpha_test;  // 0 = off, else the GL compare function (0x200-0x207)
  uint32_t fog_mode;    // 0 = off, else NV097_SET_FOG_MODE
  uint32_t dot_mapping;      // SET_DOT_RGBMAPPING (dot-product stages)
  uint32_t clip_plane_mode;  // SET_SHADER_CLIP_PLANE_MODE (clip-plane stages)
  TexKind tex[4];
  uint8_t sign[4];  // per stage: channels uploaded signed and biased (texture::Desc::sign)
  bool operator==(const Key &o) const;
};
Key make_key(const KelvinState &s, const TexKind tex[4]);
uint64_t hash(const Key &k);

// std140 layout of the uniform block.
struct Uniforms {
  float c0[8][4], c1[8][4];  // per-stage combiner factors
  float fc0[4], fc1[4];      // final combiner factors
  float tex_size[4][4];      // rect textures: texel size (1/width, 1/height)
  float fog_color[4];
  float alpha_ref[4];
  float fog_params[4];  // SET_FOG_PARAMS
  float bump_mat[4][4];  // per stage: m00, m01, m10, m11
  float bump_lum[4][4];  // per stage: luminance scale, offset
  float eye[4];          // SET_EYE_VECTOR
  float depth[4];        // x: the depth buffer's largest value (set by the renderer)
};
void fill_uniforms(const KelvinState &s, const TexKind tex[4], const uint32_t tex_w[4], const uint32_t tex_h[4],
                   Uniforms *u);

std::string to_glsl(const Key &k);

}  // namespace uc2rt::gpu::psh
