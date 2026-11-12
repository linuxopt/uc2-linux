#include "gpu/psh.h"

#include <cstdlib>
#include <cstring>

namespace uc2rt::gpu::psh {
namespace {

using namespace nv097;

void unpack_argb(uint32_t v, float out[4]) {
  out[0] = float((v >> 16) & 0xFF) / 255.0f;
  out[1] = float((v >> 8) & 0xFF) / 255.0f;
  out[2] = float(v & 0xFF) / 255.0f;
  out[3] = float(v >> 24) / 255.0f;
}

// Combiner registers by number.
const char *reg_name(uint32_t r) {
  switch (r) {
    case 1: return "C0";
    case 2: return "C1";
    case 3: return "FOG";
    case 4: return "V0";
    case 5: return "V1";
    case 8: return "T0";
    case 9: return "T1";
    case 10: return "T2";
    case 11: return "T3";
    case 12: return "R0";
    case 13: return "R1";
    case 14: return "SUM";  // final combiner: V1 + R0
    case 15: return "EF";   // final combiner: E * F
    default: return nullptr;  // zero
  }
}

// A general-combiner input (8 bits: register, alpha select, mapping).
// `rgb`: the colour portion (vec3), else the alpha portion (float).
std::string input(uint32_t v, bool rgb) {
  const char *r = reg_name(v & 0xF);
  const bool alpha = (v >> 4) & 1;
  std::string x;
  if (!r) x = rgb ? "vec3(0.0)" : "0.0";
  else if (rgb) x = alpha ? std::string("vec3(") + r + ".a)" : std::string(r) + ".rgb";
  else x = std::string(r) + (alpha ? ".a" : ".b");
  switch ((v >> 5) & 7) {
    case 0: return "max(" + x + ", 0.0)";                // unsigned identity
    case 1: return "(1.0 - clamp(" + x + ", 0.0, 1.0))";  // unsigned invert
    case 2: return "(2.0 * max(" + x + ", 0.0) - 1.0)";   // expand normal
    case 3: return "(-2.0 * max(" + x + ", 0.0) + 1.0)";  // expand negate
    case 4: return "(max(" + x + ", 0.0) - 0.5)";         // half-bias normal
    case 5: return "(-max(" + x + ", 0.0) + 0.5)";        // half-bias negate
    case 6: return "(" + x + ")";                          // signed identity
    default: return "(-" + x + ")";                        // signed negate
  }
}

// A final-combiner input (unsigned, optional inversion).
std::string final_input(uint32_t v, bool rgb) {
  const char *r = reg_name(v & 0xF);
  const bool alpha = (v >> 4) & 1;
  std::string x;
  if (!r) x = rgb ? "vec3(0.0)" : "0.0";
  else if (rgb) x = alpha ? std::string("vec3(") + r + ".a)" : std::string(r) + ".rgb";
  else x = std::string(r) + (alpha ? ".a" : ".b");
  x = "clamp(" + x + ", 0.0, 1.0)";
  return ((v >> 5) & 1) ? "(1.0 - " + x + ")" : x;
}

std::string scale_bias(uint32_t op, const std::string &x) {
  switch (op) {
    case 1: return "(" + x + " - 0.5)";
    case 2: return "(" + x + " * 2.0)";
    case 3: return "((" + x + " - 0.5) * 2.0)";
    case 4: return "(" + x + " * 4.0)";
    case 6: return "(" + x + " * 0.5)";
    default: return x;
  }
}

const char *dest(uint32_t r) {
  const char *n = reg_name(r);
  return (r >= 4 && r <= 13 && r != 6 && r != 7) ? n : nullptr;
}

// One stage's colour or alpha half.
std::string stage_half(uint32_t icw, uint32_t ocw, bool rgb, int stage) {
  const std::string t = rgb ? "vec3" : "float";
  const std::string a = input(icw >> 24, rgb), b = input(icw >> 16, rgb), c = input(icw >> 8, rgb),
                    d = input(icw, rgb);
  const uint32_t op = (ocw >> 15) & 7;
  const bool ab_dot = rgb && ((ocw >> 13) & 1), cd_dot = rgb && ((ocw >> 12) & 1), mux = (ocw >> 14) & 1;
  const std::string pre = std::string(rgb ? "c" : "a") + std::to_string(stage);
  std::string s;
  s += "    " + t + " " + pre + "ab = " + (ab_dot ? "vec3(dot(" + a + ", " + b + "))" : a + " * " + b) + ";\n";
  s += "    " + t + " " + pre + "cd = " + (cd_dot ? "vec3(dot(" + c + ", " + d + "))" : c + " * " + d) + ";\n";
  s += "    " + t + " " + pre + "sum = " + (mux ? "(R0.a >= 0.5 ? " + pre + "cd : " + pre + "ab)" : pre + "ab + " + pre + "cd") + ";\n";
  s += "    " + pre + "ab = clamp(" + scale_bias(op, pre + "ab") + ", -1.0, 1.0);\n";
  s += "    " + pre + "cd = clamp(" + scale_bias(op, pre + "cd") + ", -1.0, 1.0);\n";
  s += "    " + pre + "sum = clamp(" + scale_bias(op, pre + "sum") + ", -1.0, 1.0);\n";
  return s;
}

std::string stage_writes(uint32_t ocw, bool rgb, int stage) {
  const std::string pre = std::string(rgb ? "c" : "a") + std::to_string(stage);
  const std::string sw = rgb ? ".rgb" : ".a";
  std::string s;
  if (const char *dd = dest((ocw >> 4) & 0xF)) s += std::string("    ") + dd + sw + " = " + pre + "ab;\n";
  if (const char *dd = dest(ocw & 0xF)) s += std::string("    ") + dd + sw + " = " + pre + "cd;\n";
  if (const char *dd = dest((ocw >> 8) & 0xF)) s += std::string("    ") + dd + sw + " = " + pre + "sum;\n";
  if (rgb) {  // blue to alpha
    if ((ocw >> 19) & 1)
      if (const char *dd = dest((ocw >> 4) & 0xF)) s += std::string("    ") + dd + ".a = " + pre + "ab.b;\n";
    if ((ocw >> 18) & 1)
      if (const char *dd = dest(ocw & 0xF)) s += std::string("    ") + dd + ".a = " + pre + "cd.b;\n";
  }
  return s;
}

uint64_t fnv(uint64_t h, const void *p, size_t n) {
  const auto *b = static_cast<const uint8_t *>(p);
  for (size_t i = 0; i < n; i++) {
    h ^= b[i];
    h *= 0x100000001B3ull;
  }
  return h;
}

}  // namespace

bool Key::operator==(const Key &o) const { return std::memcmp(this, &o, sizeof *this) == 0; }

Key make_key(const KelvinState &s, const TexKind tex[4]) {
  Key k;
  std::memset(&k, 0, sizeof k);
  const uint32_t stages = s.r(COMBINER_CONTROL) & 0xFF;
  for (uint32_t i = 0; i < 8; i++) {
    if (i >= stages) continue;
    k.color_icw[i] = s.r(COMBINER_COLOR_ICW + 4 * i);
    k.color_ocw[i] = s.r(COMBINER_COLOR_OCW + 4 * i);
    k.alpha_icw[i] = s.r(COMBINER_ALPHA_ICW + 4 * i);
    k.alpha_ocw[i] = s.r(COMBINER_ALPHA_OCW + 4 * i);
  }
  k.control = s.r(COMBINER_CONTROL);
  k.final0 = s.r(COMBINER_SPEC_FOG_CW0);
  k.final1 = s.r(COMBINER_SPEC_FOG_CW1);
  k.stage_program = s.r(SHADER_STAGE_PROGRAM);
  k.other_input = s.r(SHADER_OTHER_STAGE_INPUT);
  k.alpha_test = s.r(ALPHA_TEST_ENABLE) ? s.r(ALPHA_FUNC) : 0;
  k.fog_mode = s.r(FOG_ENABLE) ? s.r(FOG_MODE) : 0;
  k.dot_mapping = s.r(DOT_RGBMAPPING);
  k.clip_plane_mode = s.r(SHADER_CLIP_PLANE_MODE);
  for (int i = 0; i < 4; i++) {
    k.tex[i] = tex[i];
    // SET_TEXTURE_FILTER bits 28-31; the renderer clears them for surfaces
    // it rendered (those are not uploaded biased).
    k.sign[i] = tex[i] == TexKind::None ? 0 : uint8_t(s.tex(i, 0x14) >> 28);
  }
  return k;
}

uint64_t hash(const Key &k) { return fnv(0xCBF29CE484222325ull, &k, sizeof k); }

void fill_uniforms(const KelvinState &s, const TexKind tex[4], const uint32_t tex_w[4], const uint32_t tex_h[4],
                   Uniforms *u) {
  std::memset(u, 0, sizeof *u);
  const uint32_t control = s.r(COMBINER_CONTROL);
  for (uint32_t i = 0; i < 8; i++) {
    // One factor for every stage unless the control word says otherwise.
    unpack_argb(s.r(COMBINER_FACTOR0 + 4 * ((control >> 8) & 1 ? i : 0)), u->c0[i]);
    unpack_argb(s.r(COMBINER_FACTOR1 + 4 * ((control >> 12) & 1 ? i : 0)), u->c1[i]);
  }
  unpack_argb(s.r(SPECULAR_FOG_FACTOR), u->fc0);
  unpack_argb(s.r(SPECULAR_FOG_FACTOR + 4), u->fc1);
  for (int i = 0; i < 4; i++) {
    u->tex_size[i][0] = tex[i] == TexKind::Rect && tex_w[i] ? 1.0f / float(tex_w[i]) : 1.0f;
    u->tex_size[i][1] = tex[i] == TexKind::Rect && tex_h[i] ? 1.0f / float(tex_h[i]) : 1.0f;
  }
  // SET_FOG_COLOR is stored A, B, G, R (from the top), unlike the combiner
  // factors.
  const uint32_t fc = s.r(FOG_COLOR);
  u->fog_color[0] = float(fc & 0xFF) / 255.0f;
  u->fog_color[1] = float((fc >> 8) & 0xFF) / 255.0f;
  u->fog_color[2] = float((fc >> 16) & 0xFF) / 255.0f;
  u->fog_color[3] = float(fc >> 24) / 255.0f;
  for (int i = 0; i < 3; i++) {
    const uint32_t v = s.r(FOG_PARAMS + 4 * i);
    std::memcpy(&u->fog_params[i], &v, 4);
  }
  u->alpha_ref[0] = float(s.r(ALPHA_REF) & 0xFF) / 255.0f;
  auto f32 = [](uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
  };
  for (unsigned i = 0; i < 4; i++) {
    for (unsigned j = 0; j < 4; j++) u->bump_mat[i][j] = f32(s.tex(i, TEX_BUMP_MAT + 4 * j));
    u->bump_lum[i][0] = f32(s.tex(i, TEX_BUMP_SCALE));
    u->bump_lum[i][1] = f32(s.tex(i, TEX_BUMP_OFFSET));
  }
  for (unsigned j = 0; j < 3; j++) u->eye[j] = f32(s.r(EYE_VECTOR + 4 * j));
  u->depth[0] = 1.0f;
}

std::string to_glsl(const Key &k) {
  std::string s =
      "#version 450\n"
      "layout(location = 0) in vec4 iD0;\nlayout(location = 1) in vec4 iD1;\n"
      "layout(location = 2) in vec4 iT0;\nlayout(location = 3) in vec4 iT1;\n"
      "layout(location = 4) in vec4 iT2;\nlayout(location = 5) in vec4 iT3;\n"
      "layout(location = 6) in vec4 iFog;\n"
      "layout(set = 0, binding = 1, std140) uniform PS {\n"
      "  vec4 c0[8]; vec4 c1[8]; vec4 fc0; vec4 fc1; vec4 texSize[4]; vec4 fogColor; vec4 alphaRef;\n"
      "  vec4 fogParams; vec4 bumpMat[4]; vec4 bumpLum[4]; vec4 eyeVec; vec4 depthParams;\n"
      "};\n"
      // A signed channel: the upload bias (+0x80) off, to -1..1.
      "float sgn8(float u) { return max((u * 255.0 - 128.0) / 127.0, -1.0); }\n"
      // A two's complement byte stored unsigned, to -1..1.
      "float s8(float u) { float v = floor(u * 255.0 + 0.5); return max((v < 128.0 ? v : v - 256.0) / 127.0, -1.0); }\n";
  for (int i = 0; i < 4; i++) {
    const char *type = k.tex[i] == TexKind::Cube ? "samplerCube" : k.tex[i] == TexKind::Tex3D ? "sampler3D" : "sampler2D";
    s += "layout(set = 0, binding = " + std::to_string(2 + i) + ") uniform " + type + " tex" + std::to_string(i) + ";\n";
  }
  s += "layout(location = 0) out vec4 oColor;\n"
       "void main() {\n"
       "  vec4 V0 = iD0, V1 = iD1;\n"
       "  vec4 FOG = vec4(fogColor.rgb, 1.0);\n"
       "  vec4 T0 = vec4(0.0), T1 = vec4(0.0), T2 = vec4(0.0), T3 = vec4(0.0);\n";
  // Fog: the factor (1 = no fog) from the vertex program's fog coordinate,
  // into the fog register's alpha.
  if (k.fog_mode) {
    const bool abs_mode = k.fog_mode == 0x802 || k.fog_mode == 0x803 || k.fog_mode == 0x804;
    s += std::string("  { float d = ") + (abs_mode ? "abs(iFog.x)" : "iFog.x") + ";\n";
    if (k.fog_mode == 0x800 || k.fog_mode == 0x802)
      s += "    float f = fogParams.x + exp2(d * fogParams.y * 16.0) - 1.5;\n";
    else if (k.fog_mode == 0x801 || k.fog_mode == 0x803)
      s += "    float f = fogParams.x + exp2(-d * d * fogParams.y * fogParams.y * 32.0) - 1.5;\n";
    else
      s += "    float f = fogParams.x + d * fogParams.y - 1.0;\n";
    s += "    FOG.a = clamp(f, 0.0, 1.0); }\n";
  }
  // Texture stages. The dot-product modes take the dot of the stage's
  // texture coordinate with an earlier stage's texel (mapped to a signed
  // range by SET_DOT_RGBMAPPING); dependent reads use an earlier texel as
  // the coordinate. The earlier stage: 0 for stage 1, SET_OTHER_STAGE_INPUT
  // bit 16 for stage 2, bits 20-21 for stage 3.
  s += "  float dot0 = 0.0, dot1 = 0.0, dot2 = 0.0, dot3 = 0.0;\n";
  auto src_of = [&](int i) {
    return i == 2 ? int((k.other_input >> 16) & 1) : i == 3 ? int((k.other_input >> 20) & 3) : 0;
  };
  // Stage i's source texel as a signed vector for its dot product.
  auto mapped = [&](int i) -> std::string {
    const int src = src_of(i);
    const std::string x = "T" + std::to_string(src);
    if ((k.sign[src] & 0xE) == 0xE) return x + ".rgb";  // already signed
    switch ((k.dot_mapping >> (4 * (i - 1))) & 0xF) {
      case 0: return x + ".rgb";                                  // 0 to 1
      case 1: return "((" + x + ".rgb * 255.0 - 128.0) / 127.0)";  // -1 to 1, D3D
      case 2: return "(" + x + ".rgb * 2.0 - 1.0)";                // -1 to 1, GL
      case 3: return "vec3(s8(" + x + ".r), s8(" + x + ".g), s8(" + x + ".b))";  // signed bytes
      default: return "(" + x + ".rgb * 2.0 - 1.0)";              // HILO forms: approximated
    }
  };
  auto dotv = [&](int i) {
    const std::string n = std::to_string(i);
    return "  dot" + n + " = dot(iT" + n + ".xyz, " + mapped(i) + ");\n";
  };
  // A lookup into stage i's texture, then its signed channels.
  auto fetch = [&](int i, const std::string &coord) {
    const std::string n = std::to_string(i), T = "T" + n;
    std::string r = "  " + T + " = texture(tex" + n + ", " + coord + ");\n";
    static const char ch[4] = {'a', 'r', 'g', 'b'};
    for (int c = 0; c < 4; c++)
      if ((k.sign[i] >> c) & 1) r += "  " + T + "." + ch[c] + " = sgn8(" + T + "." + ch[c] + ");\n";
    return r;
  };
  for (int i = 0; i < 4; i++) {
    const uint32_t mode = (k.stage_program >> (5 * i)) & 0x1F;
    const std::string n = std::to_string(i), T = "T" + n, tc = "iT" + n;
    const std::string S = "T" + std::to_string(src_of(i));
    const bool has2d = k.tex[i] == TexKind::Tex2D || k.tex[i] == TexKind::Rect;
    const bool cube = k.tex[i] == TexKind::Cube, vol = k.tex[i] == TexKind::Tex3D;
    const std::string plain = tc + ".xy / " + tc + ".w * texSize[" + n + "].xy";
    // The normal from the three dot-product stages, and the reflection of
    // the eye vector about it.
    const std::string nrm = "vec3(dot1, dot2, dot3)";
    auto reflect_lookup = [&](const std::string &eye) {
      return "  { vec3 n = " + nrm + ", e = " + eye + ";\n" + "    vec3 r = 2.0 * n * dot(n, e) / max(dot(n, n), 1e-20) - e;\n" +
             fetch(i, "r") + "  }\n";
    };
    switch (mode) {
      case 0:  // none
        break;
      case 1:  // 2D projective
        if (has2d) s += fetch(i, plain);
        break;
      case 2:  // 3D projective
        if (vol) s += fetch(i, tc + ".xyz / " + tc + ".w");
        break;
      case 3:  // cube map
        if (cube) s += fetch(i, tc + ".xyz");
        break;
      case 4:  // pass-through
        s += "  " + T + " = clamp(" + tc + ", 0.0, 1.0);\n";
        break;
      case 5:  // clip plane: per coordinate, discard when < 0 (or >= 0 with its compare bit)
        for (int j = 0; j < 4; j++)
          s += std::string("  if (") + tc + "." + "xyzw"[j] + ((k.clip_plane_mode >> (4 * i + j)) & 1 ? " >= " : " < ") +
               "0.0) discard;\n";
        break;
      case 6:  // bump env: an earlier texel's (du, dv), through the stage's matrix, offsets the lookup
      case 7: {  // the same, and its luminance scales the result
        if (i == 0) break;
        const bool signed_uv = (k.sign[src_of(i)] & 0xC) == 0xC;
        s += "  { vec2 duv = " + (signed_uv ? S + ".bg" : "vec2(s8(" + S + ".b), s8(" + S + ".g))") + ";\n";
        s += "    duv = mat2(bumpMat[" + n + "].xy, bumpMat[" + n + "].zw) * duv;\n";
        if (has2d) s += fetch(i, "(" + tc + ".xy + duv) * texSize[" + n + "].xy");
        if (mode == 7)
          s += "    " + T + ".rgb *= clamp(" + S + ".r * bumpLum[" + n + "].x + bumpLum[" + n + "].y, 0.0, 1.0);\n";
        s += "  }\n";
        break;
      }
      case 9:  // dot product into (s, t): the previous stage's dot and this one
        if (i == 0) break;
        s += dotv(i);
        if (has2d) s += fetch(i, "vec2(dot" + std::to_string(i - 1) + ", dot" + n + ")");
        break;
      case 10:  // dot product depth: the previous stage's dot over this one replaces the depth
        if (i == 0) break;
        s += dotv(i);
        s += "  float zw" + n + " = dot" + n + " != 0.0 ? dot" + std::to_string(i - 1) + " / dot" + n + " : depthParams.x;\n";
        s += "  gl_FragDepth = clamp(zw" + n + " / depthParams.x, 0.0, 1.0);\n";
        break;
      case 11:  // reflection, diffuse (stage 2): the normal itself into a cube map; needs stage 3's dot
        if (i != 2) break;
        s += dotv(2) + dotv(3);
        if (cube) s += fetch(i, nrm);
        break;
      case 12:  // reflection, specular (stage 3): the eye vector from the stages' w
        if (i != 3) break;
        s += dotv(3);
        if (cube) s += reflect_lookup("vec3(iT1.w, iT2.w, iT3.w)");
        break;
      case 13:  // the three dots as a 3D coordinate (stage 3)
        if (i != 3) break;
        s += dotv(3);
        if (vol) s += fetch(i, nrm);
        break;
      case 14:  // the three dots as a cube-map direction (stage 3)
        if (i != 3) break;
        s += dotv(3);
        if (cube) s += fetch(i, nrm);
        break;
      case 15:  // dependent read: alpha, red
        if (has2d) s += fetch(i, S + ".ar");
        break;
      case 16:  // dependent read: green, blue
        if (has2d) s += fetch(i, S + ".gb");
        break;
      case 17:  // dot product only: feeds a later stage, no texel
        if (i == 0) break;
        s += dotv(i);
        break;
      case 18:  // reflection, specular, with the constant eye vector (stage 3)
        if (i != 3) break;
        s += dotv(3);
        if (cube) s += reflect_lookup("eyeVec.xyz");
        break;
      default:  // BRDF (8) and undefined modes: a plain 2D lookup
        if (has2d) s += fetch(i, plain);
        break;
    }
  }
  s += "  vec4 R0 = vec4(0.0, 0.0, 0.0, T0.a), R1 = vec4(0.0);\n";
  const uint32_t stages = std::min<uint32_t>(k.control & 0xFF, 8);
  for (uint32_t i = 0; i < stages; i++) {
    const std::string n = std::to_string(i);
    s += "  {\n    vec4 C0 = c0[" + n + "], C1 = c1[" + n + "];\n";
    s += stage_half(k.color_icw[i], k.color_ocw[i], true, int(i));
    s += stage_half(k.alpha_icw[i], k.alpha_ocw[i], false, int(i));
    s += stage_writes(k.color_ocw[i], true, int(i));
    s += stage_writes(k.alpha_ocw[i], false, int(i));
    s += "  }\n";
  }
  // Final combiner: rgb = A*B + (1-A)*C + D, alpha = G.
  s += "  {\n    vec4 C0 = fc0, C1 = fc1;\n";
  const uint32_t f1 = k.final1;
  s += std::string("    vec3 v1x = ") + ((f1 >> 6) & 1 ? "1.0 - clamp(V1.rgb, 0.0, 1.0)" : "clamp(V1.rgb, 0.0, 1.0)") + ";\n";
  s += std::string("    vec3 r0x = ") + ((f1 >> 5) & 1 ? "1.0 - clamp(R0.rgb, 0.0, 1.0)" : "clamp(R0.rgb, 0.0, 1.0)") + ";\n";
  s += std::string("    vec4 SUM = vec4(") + ((f1 >> 7) & 1 ? "clamp(v1x + r0x, 0.0, 1.0)" : "v1x + r0x") + ", 0.0);\n";
  s += "    vec4 EF = vec4(" + final_input(f1 >> 24, true) + " * " + final_input(f1 >> 16, true) + ", 0.0);\n";
  s += "    vec3 fa = " + final_input(k.final0 >> 24, true) + ";\n";
  s += "    oColor.rgb = clamp(fa * " + final_input(k.final0 >> 16, true) + " + (1.0 - fa) * " +
       final_input(k.final0 >> 8, true) + " + " + final_input(k.final0, true) + ", 0.0, 1.0);\n";
  s += "    oColor.a = " + final_input(f1 >> 8, false) + ";\n";
  s += "  }\n";
  if (k.alpha_test) {
    static const char *cmp[] = {"false", "a < r", "a == r", "a <= r", "a > r", "a != r", "a >= r", "true"};
    const uint32_t f = k.alpha_test & 7;
    s += "  { float a = floor(oColor.a * 255.0 + 0.5), r = floor(alphaRef.x * 255.0 + 0.5);\n";
    s += std::string("    if (!(") + cmp[f] + ")) discard; }\n";
  }
  if (std::getenv("UC2_GPU_FLAT")) s += "  oColor = vec4(1.0, 0.0, 1.0, 1.0);\n";
  // UC2_GPU_MARK_MODES=9,16,...: draws using any of those texture modes are
  // tinted magenta (finding what a mode is used for).
  if (const char *m = std::getenv("UC2_GPU_MARK_MODES")) {
    bool hit = false;
    for (const char *p = m; *p;) {
      const uint32_t want = uint32_t(std::strtoul(p, const_cast<char **>(&p), 10));
      for (int i = 0; i < 4; i++) hit |= ((k.stage_program >> (5 * i)) & 0x1F) == want;
      while (*p == ',') p++;
      if (*p && (*p < '0' || *p > '9')) break;
    }
    if (hit) s += "  oColor.rgb = mix(oColor.rgb, vec3(1.0, 0.0, 1.0), 0.6);\n";
  }
  s += "}\n";
  return s;
}

}  // namespace uc2rt::gpu::psh
