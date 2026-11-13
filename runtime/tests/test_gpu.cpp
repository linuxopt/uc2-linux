// The renderer's translators: texture swizzling, vertex programs and the
// pixel pipeline to GLSL (checked by compiling with shaderc).
#include <shaderc/shaderc.h>

#include <catch2/catch_test_macros.hpp>
#include <cstring>
#include <string>
#include <vector>

#include "gpu/kelvin.h"
#include "gpu/psh.h"
#include "gpu/scaler.h"
#include "gpu/ssao.h"
#include "gpu/bloom.h"
#include "gpu/texture.h"
#include "gpu/vsh.h"

using namespace uc2rt::gpu;

namespace {

bool compiles(const std::string &src, shaderc_shader_kind kind, std::string *error) {
  shaderc_compiler_t c = shaderc_compiler_initialize();
  shaderc_compile_options_t o = shaderc_compile_options_initialize();
  shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
  shaderc_compilation_result_t r = shaderc_compile_into_spv(c, src.data(), src.size(), kind, "t", "main", o);
  const bool ok = shaderc_result_get_compilation_status(r) == shaderc_compilation_status_success;
  if (!ok) *error = shaderc_result_get_error_message(r);
  shaderc_result_release(r);
  shaderc_compile_options_release(o);
  shaderc_compiler_release(c);
  return ok;
}

// One instruction from its fields (dword, bit, width, value) list.
void put(uint32_t *in, uint32_t dword, uint32_t bit, uint32_t width, uint32_t v) {
  in[dword] = (in[dword] & ~(((1u << width) - 1) << bit)) | (v << bit);
}

}  // namespace

TEST_CASE("swizzle_index interleaves x and y, then the longer side") {
  // Square: x in even bits, y in odd bits.
  CHECK(texture::swizzle_index(1, 0, 4, 4) == 1);
  CHECK(texture::swizzle_index(0, 1, 4, 4) == 2);
  CHECK(texture::swizzle_index(3, 3, 4, 4) == 15);
  CHECK(texture::swizzle_index(2, 1, 4, 4) == 6);
  // 8 x 2: one y bit, then x continues.
  CHECK(texture::swizzle_index(0, 1, 8, 2) == 2);
  CHECK(texture::swizzle_index(2, 0, 8, 2) == 4);
  CHECK(texture::swizzle_index(4, 0, 8, 2) == 8);
  CHECK(texture::swizzle_index(7, 1, 8, 2) == 15);
}

TEST_CASE("a vertex program becomes compilable GLSL") {
  uint32_t prog[VSH_SLOTS * 4] = {};
  // dp4 oPos.x, v0, c2: MAC DP4, A = v0 (mux V), B = c2 (mux C), output o0.x.
  uint32_t *in = prog;
  put(in, 1, 21, 4, 7);           // MAC = DP4
  put(in, 1, 13, 8, 2);           // CONST = 2
  put(in, 1, 9, 4, 0);            // V = 0
  put(in, 1, 0, 8, 0x1B);         // A swizzle xyzw
  put(in, 2, 26, 2, 2);           // A mux = V
  put(in, 2, 17, 8, 0x1B);        // B swizzle xyzw
  put(in, 2, 11, 2, 3);           // B mux = C
  put(in, 3, 12, 4, 8);           // output mask x
  put(in, 3, 11, 1, 1);           // to an output register
  put(in, 3, 3, 8, 0);            // oPos
  // rcc r1.x, c[0].w (ILU) paired with mov r0, v3 (MAC), and final.
  in = prog + 4;
  put(in, 1, 25, 3, 3);           // ILU = RCC
  put(in, 1, 21, 4, 1);           // MAC = MOV
  put(in, 1, 9, 4, 3);            // V = 3
  put(in, 1, 0, 8, 0x1B);
  put(in, 2, 26, 2, 2);           // A = v3
  put(in, 2, 2, 8, 0xFF);         // C swizzle wwww
  put(in, 3, 28, 2, 3);           // C mux = C
  put(in, 3, 24, 4, 0xF);         // MAC mask xyzw
  put(in, 3, 16, 4, 8);           // ILU mask x
  put(in, 3, 0, 1, 1);            // final
  uint64_t h = 0;
  const std::string glsl = vsh::to_glsl(prog, 0, &h);
  REQUIRE(!glsl.empty());
  CHECK(glsl.find("R[1].x = ilu.x") != std::string::npos);  // paired ILU writes r1
  CHECK(glsl.find("R[0].xyzw = mac.xyzw") != std::string::npos);
  std::string err;
  CHECK(compiles(glsl, shaderc_vertex_shader, &err));
  INFO(err);
}

TEST_CASE("a program without a final instruction is rejected") {
  uint32_t prog[VSH_SLOTS * 4] = {};
  uint64_t h = 0;
  CHECK(vsh::to_glsl(prog, VSH_SLOTS - 1, &h).empty());
}

TEST_CASE("register combiners become compilable GLSL") {
  KelvinState s;
  using namespace nv097;
  // One stage: r0.rgb = t0 * v0 ; r0.a = t0.a * v0.a ; final: r0, alpha test.
  s.reg[COMBINER_CONTROL >> 2] = 1;
  s.reg[COMBINER_COLOR_ICW >> 2] = (0x08u << 24) | (0x04u << 16);
  s.reg[COMBINER_COLOR_OCW >> 2] = 0x0Cu << 4;
  s.reg[COMBINER_ALPHA_ICW >> 2] = (0x18u << 24) | (0x14u << 16);
  s.reg[COMBINER_ALPHA_OCW >> 2] = 0x0Cu << 4;
  s.reg[COMBINER_SPEC_FOG_CW0 >> 2] = 0x0C;            // D = r0
  s.reg[COMBINER_SPEC_FOG_CW1 >> 2] = 0x1Cu << 8;      // G = r0.a
  s.reg[ALPHA_TEST_ENABLE >> 2] = 1;
  s.reg[ALPHA_FUNC >> 2] = 0x206;
  s.reg[SHADER_STAGE_PROGRAM >> 2] = 1;                // stage 0: 2D
  const psh::TexKind kinds[4] = {psh::TexKind::Tex2D, psh::TexKind::None, psh::TexKind::Cube, psh::TexKind::Rect};
  const psh::Key k = psh::make_key(s, kinds);
  const std::string glsl = psh::to_glsl(k);
  std::string err;
  CHECK(compiles(glsl, shaderc_fragment_shader, &err));
  INFO(err);
  CHECK(glsl.find("discard") != std::string::npos);
  CHECK(psh::hash(k) == psh::hash(psh::make_key(s, kinds)));
}

TEST_CASE("swizzle_index3 interleaves x, y and z") {
  CHECK(texture::swizzle_index3(1, 0, 0, 4, 4, 4) == 1);
  CHECK(texture::swizzle_index3(0, 1, 0, 4, 4, 4) == 2);
  CHECK(texture::swizzle_index3(0, 0, 1, 4, 4, 4) == 4);
  CHECK(texture::swizzle_index3(3, 3, 3, 4, 4, 4) == 63);
  // A depth of 1 is the 2D order.
  CHECK(texture::swizzle_index3(5, 2, 0, 8, 4, 1) == texture::swizzle_index(5, 2, 8, 4));
}

TEST_CASE("every fog mode compiles") {
  using namespace nv097;
  for (uint32_t mode : {0x2601u, 0x800u, 0x801u, 0x802u, 0x803u, 0x804u}) {
    KelvinState s;
    s.reg[COMBINER_CONTROL >> 2] = 0;
    s.reg[COMBINER_SPEC_FOG_CW0 >> 2] = (0x13u << 24) | (0x04u << 16) | (0x03u << 8);  // fog.a, v0, fog
    s.reg[FOG_ENABLE >> 2] = 1;
    s.reg[FOG_MODE >> 2] = mode;
    const psh::TexKind kinds[4] = {psh::TexKind::Tex3D, psh::TexKind::None, psh::TexKind::None, psh::TexKind::None};
    std::string err;
    CHECK(compiles(psh::to_glsl(psh::make_key(s, kinds)), shaderc_fragment_shader, &err));
    INFO(err);
  }
}

TEST_CASE("every texture mode compiles, with each dot mapping, texture kind and stage input") {
  using namespace nv097;
  struct Variant { psh::TexKind kind; uint32_t first_map, last_map, sign; };
  const Variant variants[] = {
      {psh::TexKind::Tex2D, 0, 7, 0},   {psh::TexKind::Rect, 1, 1, 0}, {psh::TexKind::Cube, 0, 3, 0},
      {psh::TexKind::Tex3D, 0, 3, 0}, {psh::TexKind::Tex2D, 3, 3, 0xF}, {psh::TexKind::Cube, 1, 1, 0xF},
  };
  for (const Variant &v : variants) {
    // Stage 0 a plain 2D texture; stages 1-3 the kind under test.
    const psh::TexKind kinds[4] = {psh::TexKind::Tex2D, v.kind, v.kind, v.kind};
    for (uint32_t mode = 0; mode < 19; mode++) {
      for (uint32_t map = v.first_map; map <= v.last_map; map++) {
        KelvinState s;
        s.reg[COMBINER_CONTROL >> 2] = 1;
        // Stage 1 a dot product (or the mode, for bump env), stages 2 and 3 the mode under test.
        const uint32_t m1 = mode == 6 || mode == 7 ? mode : 17;
        s.reg[SHADER_STAGE_PROGRAM >> 2] = 1u | (m1 << 5) | (mode << 10) | (mode << 15);
        s.reg[DOT_RGBMAPPING >> 2] = map | (map << 4) | (map << 8);
        s.reg[SHADER_OTHER_STAGE_INPUT >> 2] = (1u << 16) | (2u << 20);
        s.reg[SHADER_CLIP_PLANE_MODE >> 2] = 0x5A5Au;
        for (unsigned i = 0; i < 4; i++) s.reg[(TEXTURE + i * TEXTURE_STRIDE + 0x14) >> 2] = v.sign << 28;
        std::string err;
        const bool ok = compiles(psh::to_glsl(psh::make_key(s, kinds)), shaderc_fragment_shader, &err);
        INFO("mode " << mode << " mapping " << map << " kind " << int(v.kind) << " sign " << v.sign << ": " << err);
        CHECK(ok);
      }
    }
  }
}

TEST_CASE("texture modes read what the hardware reads") {
  using namespace nv097;
  const psh::TexKind kinds[4] = {psh::TexKind::Tex2D, psh::TexKind::None, psh::TexKind::Tex2D, psh::TexKind::Tex2D};
  KelvinState s;
  s.reg[COMBINER_CONTROL >> 2] = 1;
  s.reg[SHADER_STAGE_PROGRAM >> 2] = 1u | (17u << 5) | (9u << 10) | (5u << 15);
  s.reg[SHADER_CLIP_PLANE_MODE >> 2] = 0x2u << 12;  // stage 3: t compares the other way
  const std::string g = psh::to_glsl(psh::make_key(s, kinds));
  CHECK(g.find("dot1 = dot(iT1.xyz, T0.rgb)") != std::string::npos);
  CHECK(g.find("T2 = texture(tex2, vec2(dot1, dot2))") != std::string::npos);
  CHECK(g.find("if (iT3.x < 0.0) discard;") != std::string::npos);
  CHECK(g.find("if (iT3.y >= 0.0) discard;") != std::string::npos);
}

namespace {
std::string glsl_for(uint32_t program, const psh::TexKind kinds[4], uint32_t sign0 = 0) {
  using namespace nv097;
  KelvinState s;
  s.reg[COMBINER_CONTROL >> 2] = 1;
  s.reg[SHADER_STAGE_PROGRAM >> 2] = program;
  s.reg[SHADER_OTHER_STAGE_INPUT >> 2] = 0;  // every stage reads stage 0
  s.reg[(TEXTURE + 0x14) >> 2] = sign0 << 28;
  return psh::to_glsl(psh::make_key(s, kinds));
}
bool has(const std::string &g, const char *what) { return g.find(what) != std::string::npos; }
}  // namespace

TEST_CASE("bump env offsets the lookup by the matrix times an earlier texel") {
  const psh::TexKind kinds[4] = {psh::TexKind::Tex2D, psh::TexKind::Tex2D, psh::TexKind::None, psh::TexKind::None};
  // Unsigned texture: the (du, dv) bytes are two's complement.
  std::string g = glsl_for(1u | (6u << 5), kinds);
  CHECK(has(g, "vec2 duv = vec2(s8(T0.b), s8(T0.g));"));
  CHECK(has(g, "duv = mat2(bumpMat[1].xy, bumpMat[1].zw) * duv;"));
  CHECK(has(g, "T1 = texture(tex1, (iT1.xy + duv) * texSize[1].xy);"));
  CHECK(!has(g, "T1.rgb *= "));
  // Signed texture: the lookup already gives -1..1.
  g = glsl_for(1u | (7u << 5), kinds, 0xF);
  CHECK(has(g, "T0.b = sgn8(T0.b);"));
  CHECK(has(g, "vec2 duv = T0.bg;"));
  CHECK(has(g, "T1.rgb *= clamp(T0.r * bumpLum[1].x + bumpLum[1].y, 0.0, 1.0);"));
}

TEST_CASE("DOT_ZW replaces the depth with the two dots' ratio") {
  const psh::TexKind kinds[4] = {psh::TexKind::Tex2D, psh::TexKind::None, psh::TexKind::None, psh::TexKind::None};
  const std::string g = glsl_for(1u | (17u << 5) | (10u << 10), kinds);
  CHECK(has(g, "dot1 = dot(iT1.xyz, T0.rgb);"));
  CHECK(has(g, "dot2 = dot(iT2.xyz, T0.rgb);"));
  CHECK(has(g, "float zw2 = dot2 != 0.0 ? dot1 / dot2 : depthParams.x;"));
  CHECK(has(g, "gl_FragDepth = clamp(zw2 / depthParams.x, 0.0, 1.0);"));
}

TEST_CASE("reflection modes look up the normal and the reflected eye vector") {
  const psh::TexKind kinds[4] = {psh::TexKind::Tex2D, psh::TexKind::None, psh::TexKind::Cube, psh::TexKind::Cube};
  std::string g = glsl_for(1u | (17u << 5) | (11u << 10) | (12u << 15), kinds);
  // The diffuse lookup needs stage 3's dot, before stage 3 runs.
  CHECK(g.find("dot3 = dot(iT3.xyz") < g.find("T2 = texture(tex2, vec3(dot1, dot2, dot3));"));
  CHECK(has(g, "e = vec3(iT1.w, iT2.w, iT3.w);"));
  CHECK(has(g, "vec3 r = 2.0 * n * dot(n, e) / max(dot(n, n), 1e-20) - e;"));
  CHECK(has(g, "T3 = texture(tex3, r);"));
  g = glsl_for(1u | (17u << 5) | (17u << 10) | (18u << 15), kinds);
  CHECK(has(g, "e = eyeVec.xyz;"));
  g = glsl_for(1u | (17u << 5) | (17u << 10) | (14u << 15), kinds);
  CHECK(has(g, "T3 = texture(tex3, vec3(dot1, dot2, dot3));"));
}

TEST_CASE("signed texture channels are uploaded biased, and the bump formats decode") {
  using namespace nv097;
  std::vector<uint8_t> px = {0x01, 0x81, 0x7F, 0xFF};
  texture::bias_signed(0x8 | 0x4, &px);  // B and G
  CHECK(px == std::vector<uint8_t>{0x81, 0x01, 0x7F, 0xFF});
  KelvinState s;
  const uint32_t t = TEXTURE;
  s.reg[(t + 0x0c) >> 2] = 1u << 30;                                // enabled
  s.reg[(t + 0x04) >> 2] = (0x28u << 8) | (2u << 4) | (1u << 16) | (2u << 20) | (2u << 24);  // V8U8, 4x4
  s.reg[(t + 0x14) >> 2] = 0xCu << 28;                              // G, B signed
  texture::Desc d;
  REQUIRE(texture::describe(s, 0, &d));
  CHECK(d.sign == 0xC);
  // The same texture without the signed bits is a different upload.
  s.reg[(t + 0x14) >> 2] = 0;
  texture::Desc d2;
  REQUIRE(texture::describe(s, 0, &d2));
  CHECK(d2.sign == 0);
}

TEST_CASE("bump matrices, luminance and the eye vector reach the uniforms") {
  using namespace nv097;
  KelvinState s;
  auto put = [&](uint32_t m, float f) { std::memcpy(&s.reg[m >> 2], &f, 4); };
  put(TEXTURE + 2 * TEXTURE_STRIDE + TEX_BUMP_MAT + 4, 0.25f);  // stage 2, m01
  put(TEXTURE + 2 * TEXTURE_STRIDE + TEX_BUMP_SCALE, 2.0f);
  put(TEXTURE + 2 * TEXTURE_STRIDE + TEX_BUMP_OFFSET, -0.5f);
  put(EYE_VECTOR + 8, 1.0f);
  const psh::TexKind kinds[4] = {};
  const uint32_t wh[4] = {};
  psh::Uniforms u;
  psh::fill_uniforms(s, kinds, wh, wh, &u);
  CHECK(u.bump_mat[2][1] == 0.25f);
  CHECK(u.bump_lum[2][0] == 2.0f);
  CHECK(u.bump_lum[2][1] == -0.5f);
  CHECK(u.eye[2] == 1.0f);
  CHECK(u.depth[0] == 1.0f);
}

TEST_CASE("the bloom passes compile") {
  const std::pair<const char *, shaderc_shader_kind> passes[] = {{"down_first", shaderc_compute_shader},
                                                                 {"down", shaderc_compute_shader},
                                                                 {"up", shaderc_compute_shader},
                                                                 {"composite_vs", shaderc_vertex_shader},
                                                                 {"composite_fs", shaderc_fragment_shader}};
  for (const auto &[pass, kind] : passes) {
    std::string err;
    const bool ok = compiles(bloom::glsl(pass), kind, &err);
    INFO(pass << ": " << err);
    CHECK(ok);
  }
}

TEST_CASE("the ambient occlusion passes compile") {
  const std::pair<const char *, shaderc_shader_kind> passes[] = {
      {"ao", shaderc_compute_shader}, {"apply_vs", shaderc_vertex_shader}, {"apply_fs", shaderc_fragment_shader}};
  for (const auto &[pass, kind] : passes) {
    std::string err;
    const bool ok = compiles(ssao::glsl(pass), kind, &err);
    INFO(pass << ": " << err);
    CHECK(ok);
  }
}

TEST_CASE("every post-processing pass compiles, FSR 1 included") {
  for (const char *pass :
       {"fxaa", "smaa_edges", "smaa_weights", "smaa_blend", "easu", "rcas", "lanczos", "bicubic", "bilinear"}) {
    std::string err;
    const bool ok = compiles(scaler::glsl(pass), shaderc_compute_shader, &err);
    INFO(pass << ": " << err);
    CHECK(ok);
  }
  // The FSR passes call AMD's functions, not stand-ins.
  CHECK(scaler::glsl("easu").find("FsrEasuF(c, AU2(p), pc.c0, pc.c1, pc.c2, pc.c3)") != std::string::npos);
  CHECK(scaler::glsl("rcas").find("FsrRcasF(r, g, b, AU2(p), pc.c0)") != std::string::npos);
}
