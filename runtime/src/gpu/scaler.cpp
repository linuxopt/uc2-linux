#include "gpu/scaler.h"

// Vulkan create-info structs are started from their sType alone; the FSR
// headers are long string literals.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Woverlength-strings"

#include <shaderc/shaderc.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

#include "ffx_embed.h"  // generated: AMD FidelityFX FSR 1 headers
#include "gpu/gfx_settings.h"
#include "log.h"

namespace uc2rt::gpu::scaler {
namespace {

// ---- Shaders -------------------------------------------------------------------
// Every pass reads binding 0 (the source, sampled) and writes binding 1 (an
// rgba8 storage image), one invocation per output pixel. Push constants:
// c0-c3 the pass's constants, sz = (source width, height, output width,
// height) in pixels, inv = 1 / the source image's size.

const char *kHead =
    "#version 450\n"
    "layout(local_size_x = 8, local_size_y = 8) in;\n";

const char *kDecl =
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;\n"
    "layout(push_constant) uniform P { uvec4 c0, c1, c2, c3; ivec4 sz; vec4 inv; } pc;\n"
    "ivec2 pixel() { return ivec2(gl_GlobalInvocationID.xy); }\n"
    "bool outside(ivec2 p) { return p.x >= pc.sz.z || p.y >= pc.sz.w; }\n"
    "vec3 at(ivec2 p) { return texelFetch(src, clamp(p, ivec2(0), pc.sz.xy - 1), 0).rgb; }\n"
    // The source position (in source pixels, centre-based) an output pixel maps to.
    "vec2 source_pos(ivec2 p) { return (vec2(p) + 0.5) * vec2(pc.sz.xy) / vec2(pc.sz.zw) - 0.5; }\n";

// FXAA-style edge smoothing at the game's resolution: blend along the edge
// direction found from the luma of the four diagonal neighbours, keeping the
// wider blend only when it stays within the local luma range.
const char *kFxaa =
    "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
    "vec3 tap(vec2 uv) { return textureLod(src, uv, 0.0).rgb; }\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 t = pc.inv.xy, uv = (vec2(p) + 0.5) * t;\n"
    "  float nw = luma(tap(uv + vec2(-1, -1) * t)), ne = luma(tap(uv + vec2(1, -1) * t));\n"
    "  float sw = luma(tap(uv + vec2(-1, 1) * t)), se = luma(tap(uv + vec2(1, 1) * t));\n"
    "  vec3 cm = tap(uv);\n"
    "  float m = luma(cm);\n"
    "  float lo = min(m, min(min(nw, ne), min(sw, se))), hi = max(m, max(max(nw, ne), max(sw, se)));\n"
    "  if (hi - lo < max(0.0312, hi * 0.125)) { imageStore(dst, p, vec4(cm, 1.0)); return; }\n"
    "  vec2 dir = vec2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));\n"
    "  float reduce = max((nw + ne + sw + se) * 0.03125, 1.0 / 128.0);\n"
    "  dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), vec2(-8.0), vec2(8.0)) * t;\n"
    "  vec3 a = 0.5 * (tap(uv + dir * (1.0 / 3.0 - 0.5)) + tap(uv + dir * (2.0 / 3.0 - 0.5)));\n"
    "  vec3 b = a * 0.5 + 0.25 * (tap(uv - dir * 0.5) + tap(uv + dir * 0.5));\n"
    "  float lb = luma(b);\n"
    "  imageStore(dst, p, vec4((lb < lo || lb > hi) ? a : b, 1.0));\n"
    "}\n";

// SMAA 1x (Jimenez et al., "SMAA: Enhanced Subpixel Morphological
// Antialiasing"), in three passes at the game's resolution. The areas the
// reference implementation looks up in its precomputed AreaTex are worked out
// here directly, from the same MLAA reconstruction, and the line ends are
// searched texel by texel instead of through SearchTex.
//
// 1. Edges (rgba8, r = an edge on the pixel's left, g = on its top): luma
//    steps over the threshold that hold up against the neighbourhood's other
//    steps (local contrast adaptation).
const char *kSmaaEdges =
    "const float kThreshold = 0.08;\n"
    "float L(ivec2 q) { return dot(at(q), vec3(0.2126, 0.7152, 0.0722)); }\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  float c = L(p);\n"
    "  vec2 n = vec2(L(p + ivec2(-1, 0)), L(p + ivec2(0, -1)));\n"
    "  vec2 d = abs(c - n);\n"
    "  vec2 e = step(vec2(kThreshold), d);\n"
    "  if (p.x == 0) e.x = 0.0;\n"
    "  if (p.y == 0) e.y = 0.0;\n"
    "  if (e.x + e.y == 0.0) { imageStore(dst, p, vec4(0.0)); return; }\n"
    "  vec2 m = max(d, abs(c - vec2(L(p + ivec2(1, 0)), L(p + ivec2(0, 1)))));\n"
    "  m = max(m, abs(n - vec2(L(p + ivec2(-2, 0)), L(p + ivec2(0, -2)))));\n"
    // A step much weaker than its neighbourhood's strongest is the soft side
    // of a stronger edge: left out, so it doesn't blur.
    "  e *= step(vec2(max(m.x, m.y)), 2.0 * d);\n"
    "  imageStore(dst, p, vec4(e, 0.0, 0.0));\n"
    "}\n";

// 2. Blend weights (rgba8): for the edge on the pixel's top, x = how much the
//    pixel takes from the one above, y = how much the one above takes from
//    it; z and w the same for the edge on its left. The edge's line is
//    followed both ways to its ends; at each end a crossing edge on one side
//    makes a step, and the line through the steps' midpoints (MLAA's
//    reconstruction: L, Z and U shapes) cuts each pixel along the line; the
//    area it cuts off is the weight.
const char *kSmaaWeights =
    "const int kSearch = 32;\n"
    "vec2 E(ivec2 q) {\n"
    "  if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, pc.sz.xy))) return vec2(0.0);\n"
    "  return texelFetch(src, q, 0).rg;\n"
    "}\n"
    "bool on(ivec2 q, bool horiz) { vec2 e = E(q); return (horiz ? e.g : e.r) > 0.5; }\n"
    // The height of the line at an end: -0.5 when the crossing edge is on the
    // pixel's side, +0.5 on the neighbour's, 0 with none (or both).
    "float step_at(ivec2 q, ivec2 across, bool horiz) {\n"
    "  bool own = on(q, !horiz), other = on(q + across, !horiz);\n"
    "  return own == other ? 0.0 : own ? -0.5 : 0.5;\n"
    "}\n"
    // The areas a straight piece of the line, from height f0 to f1 over w,
    // cuts off on the pixel's side (x) and the neighbour's (y).
    "vec2 piece(float f0, float f1, float w) {\n"
    "  if (f0 * f1 >= 0.0) { float a = 0.5 * (f0 + f1) * w; return a < 0.0 ? vec2(-a, 0.0) : vec2(0.0, a); }\n"
    "  float t = f0 / (f0 - f1), a0 = 0.5 * f0 * t * w, a1 = 0.5 * f1 * (1.0 - t) * w;\n"
    "  return vec2(max(-a0, 0.0) + max(-a1, 0.0), max(a0, 0.0) + max(a1, 0.0));\n"
    "}\n"
    // The pixel is `before` pixels from the line's start, `after` from its
    // end; the line's height goes from `s0` at the start to 0 at the middle
    // and on to `s1` at the end.
    "vec2 area(float before, float after, float s0, float s1) {\n"
    "  float mid = 0.5 * (before + after + 1.0), u = before, v = before + 1.0;\n"
    "  vec2 a = vec2(0.0);\n"
    "  if (u < mid) { float b = min(v, mid); a += piece(s0 * (1.0 - u / mid), s0 * (1.0 - b / mid), b - u); }\n"
    "  if (v > mid) { float b = max(u, mid); a += piece(s1 * (b / mid - 1.0), s1 * (v / mid - 1.0), v - b); }\n"
    "  return a;\n"
    "}\n"
    // The edge on p's top (horiz: the line runs along x, the neighbour is
    // above) or on its left (the line runs along y, the neighbour is left).
    "vec2 weights(ivec2 p, bool horiz) {\n"
    "  ivec2 along = horiz ? ivec2(1, 0) : ivec2(0, 1), across = horiz ? ivec2(0, -1) : ivec2(-1, 0);\n"
    "  int before = 0, after = 0;\n"
    "  ivec2 c = p;\n"
    "  float s0 = 0.0, s1 = 0.0;\n"
    // Back to the start: up to a crossing edge or where the line stops.
    "  for (int i = 0; i <= kSearch; i++) {\n"
    "    s0 = i == kSearch ? 0.0 : step_at(c, across, horiz);\n"
    "    if (i == kSearch || on(c, !horiz) || on(c + across, !horiz) || !on(c - along, horiz)) break;\n"
    "    c -= along;\n"
    "    before++;\n"
    "  }\n"
    "  c = p;\n"
    "  for (int i = 0; i <= kSearch; i++) {\n"
    "    ivec2 n = c + along;\n"
    "    s1 = i == kSearch ? 0.0 : step_at(n, across, horiz);\n"
    "    if (i == kSearch || on(n, !horiz) || on(n + across, !horiz) || !on(n, horiz)) break;\n"
    "    c = n;\n"
    "    after++;\n"
    "  }\n"
    "  if (s0 == 0.0 && s1 == 0.0) return vec2(0.0);\n"
    "  return area(float(before), float(after), s0, s1);\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 e = E(p);\n"
    "  vec4 w = vec4(0.0);\n"
    "  if (e.g > 0.5) w.xy = weights(p, true);\n"
    "  if (e.r > 0.5) w.zw = weights(p, false);\n"
    "  imageStore(dst, p, w);\n"
    "}\n";

// 3. Neighbourhood blending: each pixel mixes with the neighbours across its
//    edges by the weights (the stronger direction only, as SMAA does), in
//    linear light.
const char *kSmaaBlend =
    "layout(set = 0, binding = 2) uniform sampler2D wts;\n"
    "vec4 W(ivec2 q) { return texelFetch(wts, clamp(q, ivec2(0), pc.sz.xy - 1), 0); }\n"
    "vec3 lin(vec3 c) { return pow(c, vec3(2.2)); }\n"
    "vec3 two(vec3 c, ivec2 p, ivec2 da, float a, ivec2 db, float b) {\n"
    "  float s = a + b;\n"
    "  return (a / s) * mix(c, lin(at(p + da)), a) + (b / s) * mix(c, lin(at(p + db)), b);\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    // c0.x: UC2_SMAA_SPLIT, the left half left as it is (for comparing).
    "  if (pc.c0.x != 0u && p.x < pc.sz.x / 2) { imageStore(dst, p, vec4(at(p), 1.0)); return; }\n"
    "  vec4 w = W(p);\n"
    "  float up = w.x, left = w.z;\n"
    "  float down = p.y + 1 < pc.sz.y ? W(p + ivec2(0, 1)).y : 0.0;\n"
    "  float right = p.x + 1 < pc.sz.x ? W(p + ivec2(1, 0)).w : 0.0;\n"
    "  vec3 c = at(p);\n"
    "  if (up + left + down + right < 1e-5) { imageStore(dst, p, vec4(c, 1.0)); return; }\n"
    "  c = lin(c);\n"
    "  vec3 o = max(left, right) > max(up, down) ? two(c, p, ivec2(-1, 0), left, ivec2(1, 0), right)\n"
    "                                           : two(c, p, ivec2(0, -1), up, ivec2(0, 1), down);\n"
    "  imageStore(dst, p, vec4(pow(o, vec3(1.0 / 2.2)), 1.0));\n"
    "}\n";

const char *kLanczos =
    "float lanczos(float x) {\n"
    "  x = abs(x);\n"
    "  if (x < 1e-5) return 1.0;\n"
    "  if (x >= 3.0) return 0.0;\n"
    "  float px = 3.14159265 * x;\n"
    "  return 3.0 * sin(px) * sin(px / 3.0) / (px * px);\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 s = source_pos(p), b = floor(s), f = s - b;\n"
    "  ivec2 base = ivec2(b);\n"
    "  vec3 sum = vec3(0.0);\n"
    "  float wsum = 0.0;\n"
    "  for (int j = -2; j <= 3; j++)\n"
    "    for (int i = -2; i <= 3; i++) {\n"
    "      float w = lanczos(float(i) - f.x) * lanczos(float(j) - f.y);\n"
    "      sum += w * at(base + ivec2(i, j));\n"
    "      wsum += w;\n"
    "    }\n"
    // No ringing beyond the nearest four source pixels' range.
    "  vec3 n0 = at(base), n1 = at(base + ivec2(1, 0)), n2 = at(base + ivec2(0, 1)), n3 = at(base + ivec2(1, 1));\n"
    "  vec3 c = clamp(sum / wsum, min(min(n0, n1), min(n2, n3)), max(max(n0, n1), max(n2, n3)));\n"
    "  imageStore(dst, p, vec4(c, 1.0));\n"
    "}\n";

const char *kBicubic =
    "float cr(float x) {\n"  // Catmull-Rom
    "  x = abs(x);\n"
    "  if (x < 1.0) return 1.5 * x * x * x - 2.5 * x * x + 1.0;\n"
    "  if (x < 2.0) return -0.5 * x * x * x + 2.5 * x * x - 4.0 * x + 2.0;\n"
    "  return 0.0;\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 s = source_pos(p), b = floor(s), f = s - b;\n"
    "  ivec2 base = ivec2(b);\n"
    "  vec3 sum = vec3(0.0);\n"
    "  float wsum = 0.0;\n"
    "  for (int j = -1; j <= 2; j++)\n"
    "    for (int i = -1; i <= 2; i++) {\n"
    "      float w = cr(float(i) - f.x) * cr(float(j) - f.y);\n"
    "      sum += w * at(base + ivec2(i, j));\n"
    "      wsum += w;\n"
    "    }\n"
    "  imageStore(dst, p, vec4(clamp(sum / wsum, 0.0, 1.0), 1.0));\n"
    "}\n";

const char *kBilinear =
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  imageStore(dst, p, vec4(textureLod(src, (source_pos(p) + 0.5) * pc.inv.xy, 0.0).rgb, 1.0));\n"
    "}\n";

// FSR 1: the official functions, fed through the callbacks the header asks
// for (gathers for EASU, loads for RCAS).
const char *kEasu =
    "#define FSR_EASU_F 1\n"
    "AF4 FsrEasuRF(AF2 p) { return textureGather(src, p, 0); }\n"
    "AF4 FsrEasuGF(AF2 p) { return textureGather(src, p, 1); }\n"
    "AF4 FsrEasuBF(AF2 p) { return textureGather(src, p, 2); }\n";
const char *kEasuMain =
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  AF3 c;\n"
    "  FsrEasuF(c, AU2(p), pc.c0, pc.c1, pc.c2, pc.c3);\n"
    "  imageStore(dst, p, vec4(c, 1.0));\n"
    "}\n";
const char *kRcas =
    "#define FSR_RCAS_F 1\n"
    "AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(src, clamp(p, ivec2(0), pc.sz.xy - 1), 0); }\n"
    "void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}\n";
const char *kRcasMain =
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  AF1 r, g, b;\n"
    "  FsrRcasF(r, g, b, AU2(p), pc.c0);\n"
    "  imageStore(dst, p, vec4(r, g, b, 1.0));\n"
    "}\n";

}  // namespace

std::string glsl(const std::string &pass) {
  std::string s = kHead;
  if (pass == "easu" || pass == "rcas") {
    s += "#define A_GPU 1\n#define A_GLSL 1\n";
    s += ffx::kA;
    s += "\n";
    s += kDecl;
    s += pass == "easu" ? kEasu : kRcas;
    s += ffx::kFsr1;
    s += "\n";
    s += pass == "easu" ? kEasuMain : kRcasMain;
    return s;
  }
  s += kDecl;
  if (pass == "fxaa") return s + kFxaa;
  if (pass == "smaa_edges") return s + kSmaaEdges;
  if (pass == "smaa_weights") return s + kSmaaWeights;
  if (pass == "smaa_blend") return s + kSmaaBlend;
  if (pass == "lanczos") return s + kLanczos;
  if (pass == "bicubic") return s + kBicubic;
  return s + kBilinear;
}

namespace {

// ---- Vulkan objects --------------------------------------------------------------

struct Target {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
  bool fresh = true;  // layout still UNDEFINED
};

struct Push {
  uint32_t c[4][4];
  int32_t sz[4];
  float inv[4];
};

struct State {
  const display::VkContext *vk = nullptr;
  bool failed = false;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkSampler linear = VK_NULL_HANDLE;
  PFN_vkCmdPushDescriptorSetKHR push = nullptr;
  std::map<std::string, VkPipeline> pipes;
  std::set<std::string> broken;
  Target tmp[3];   // anti-aliased, upscaled, sharpened
  Target smaa[2];  // SMAA's edges and blend weights
  VkPhysicalDeviceMemoryProperties memprops{};
};
State g;

bool init(const display::VkContext &vk) {
  if (g.vk) return true;
  if (g.failed) return false;
  g.vk = &vk;
  vkGetPhysicalDeviceMemoryProperties(vk.phys, &g.memprops);
  g.push = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(vk.device, "vkCmdPushDescriptorSetKHR"));
  // Binding 2: a second input, for the passes that read two images (SMAA's
  // blending).
  VkDescriptorSetLayoutBinding b[3]{};
  b[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  b[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  b[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
  dci.bindingCount = 3;
  dci.pBindings = b;
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pSetLayouts = &g.dsl;
  lci.pushConstantRangeCount = 1;
  lci.pPushConstantRanges = &pr;
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (!g.push || vkCreateDescriptorSetLayout(vk.device, &dci, nullptr, &g.dsl) != VK_SUCCESS ||
      vkCreatePipelineLayout(vk.device, &lci, nullptr, &g.layout) != VK_SUCCESS ||
      vkCreateSampler(vk.device, &sci, nullptr, &g.linear) != VK_SUCCESS) {
    log("gpu: post-processing unavailable; the frame is scaled with a plain blit");
    g.failed = true;
    g.vk = nullptr;
    return false;
  }
  return true;
}

VkPipeline pipeline(const std::string &pass) {
  auto it = g.pipes.find(pass);
  if (it != g.pipes.end()) return it->second;
  if (g.broken.count(pass)) return VK_NULL_HANDLE;
  const std::string src = glsl(pass);
  shaderc_compiler_t c = shaderc_compiler_initialize();
  shaderc_compile_options_t o = shaderc_compile_options_initialize();
  shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
  shaderc_compile_options_set_optimization_level(o, shaderc_optimization_level_performance);
  shaderc_compilation_result_t r =
      shaderc_compile_into_spv(c, src.data(), src.size(), shaderc_compute_shader, pass.c_str(), "main", o);
  VkPipeline p = VK_NULL_HANDLE;
  if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
    log("gpu: post-processing pass %s does not compile: %s", pass.c_str(), shaderc_result_get_error_message(r));
  } else {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = shaderc_result_get_length(r);
    mi.pCode = reinterpret_cast<const uint32_t *>(shaderc_result_get_bytes(r));
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(g.vk->device, &mi, nullptr, &m);
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main",
                nullptr};
    ci.layout = g.layout;
    if (vkCreateComputePipelines(g.vk->device, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(g.vk->device, m, nullptr);
  }
  shaderc_result_release(r);
  shaderc_compile_options_release(o);
  shaderc_compiler_release(c);
  if (!p) {
    g.broken.insert(pass);
    return VK_NULL_HANDLE;
  }
  g.pipes[pass] = p;
  return p;
}

bool ensure(Target &t, uint32_t w, uint32_t h) {
  if (t.img && t.w == w && t.h == h) return true;
  const VkDevice dev = g.vk->device;
  if (t.img) {
    vkDeviceWaitIdle(dev);  // a size change (window resized): rare
    vkDestroyImageView(dev, t.view, nullptr);
    vkDestroyImage(dev, t.img, nullptr);
    vkFreeMemory(dev, t.mem, nullptr);
    t = Target{};
  }
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = VK_FORMAT_R8G8B8A8_UNORM;
  ii.extent = {w, h, 1};
  ii.mipLevels = ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_OPTIMAL;
  ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if (vkCreateImage(dev, &ii, nullptr, &t.img) != VK_SUCCESS) return false;
  VkMemoryRequirements mr;
  vkGetImageMemoryRequirements(dev, t.img, &mr);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < g.memprops.memoryTypeCount; i++)
    if ((mr.memoryTypeBits & (1u << i)) &&
        (g.memprops.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &t.mem) != VK_SUCCESS) {
    vkDestroyImage(dev, t.img, nullptr);
    t = Target{};
    return false;
  }
  vkBindImageMemory(dev, t.img, t.mem, 0);
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = t.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = ii.format;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCreateImageView(dev, &vi, nullptr, &t.view);
  t.w = w;
  t.h = h;
  t.fresh = true;
  return true;
}

void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src_access,
             VkAccessFlags dst_access, VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = src_access;
  b.dstAccessMask = dst_access;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, nullptr, 0, nullptr, 1, &b);
}

uint32_t bits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}

uint32_t half_bits(float f) {  // IEEE half, for RCAS's packed constant
  const uint32_t x = bits(f), sign = (x >> 16) & 0x8000;
  const int32_t e = int32_t((x >> 23) & 0xFF) - 127 + 15;
  if (e <= 0) return sign;
  if (e >= 31) return sign | 0x7C00;
  return sign | (uint32_t(e) << 10) | ((x >> 13) & 0x3FF);
}

// One pass: `in` (its top-left w x h, of an image iw x ih, in GENERAL or
// SHADER_READ_ONLY as `in_layout`) to `out` (dw x dh); `in2`, when given, is
// binding 2 (in GENERAL).
bool run(VkCommandBuffer cmd, const std::string &pass, VkImageView in, VkImageLayout in_layout, uint32_t w, uint32_t h,
         uint32_t iw, uint32_t ih, Target &out, const Push &base, VkImageView in2 = VK_NULL_HANDLE) {
  const VkPipeline p = pipeline(pass);
  if (!p) return false;
  if (out.fresh) {
    barrier(cmd, out.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    out.fresh = false;
  } else {  // last frame's blit or next pass read it
    barrier(cmd, out.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }
  VkDescriptorImageInfo ii[3] = {{g.linear, in, in_layout},
                                 {VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL},
                                 {g.linear, in2, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet wr[3]{};
  const uint32_t n = in2 ? 3 : 2;
  for (uint32_t i = 0; i < n; i++) {
    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr[i].dstBinding = i;
    wr[i].descriptorCount = 1;
    wr[i].descriptorType = i == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr[i].pImageInfo = &ii[i];
  }
  Push pc = base;
  pc.sz[0] = int32_t(w);
  pc.sz[1] = int32_t(h);
  pc.sz[2] = int32_t(out.w);
  pc.sz[3] = int32_t(out.h);
  pc.inv[0] = 1.0f / float(iw);
  pc.inv[1] = 1.0f / float(ih);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
  g.push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.layout, 0, n, wr);
  vkCmdPushConstants(cmd, g.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
  vkCmdDispatch(cmd, (out.w + 7) / 8, (out.h + 7) / 8, 1);
  // Written: next read by a pass or by the blit.
  barrier(cmd, out.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT,
          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
  return true;
}

}  // namespace

bool wanted(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
  const GfxSettings &s = gfx_settings();
  if (g.failed) return false;
  const bool resize = sw != dw || sh != dh;
  const bool filter = resize && (s.upscaler == Upscaler::Fsr1 || s.upscaler == Upscaler::Lanczos ||
                                 s.upscaler == Upscaler::Bicubic);
  return s.aa != PostAA::Off || s.sharpening > 0.0f || filter;
}

VkImage process(const display::VkContext &vk, VkCommandBuffer cmd, VkImage src, VkImageView view, uint32_t w,
                uint32_t h, uint32_t iw, uint32_t ih, uint32_t dw, uint32_t dh) {
  if (!init(vk) || !w || !h || !dw || !dh) return VK_NULL_HANDLE;
  const GfxSettings &s = gfx_settings();
  barrier(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  // The current image: what the next pass reads.
  VkImageView cur = view;
  VkImageLayout cur_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkImage cur_img = VK_NULL_HANDLE;
  uint32_t cw = w, ch = h, ciw = iw, cih = ih;
  bool ok = true;
  std::string chain;
  const Push zero{};
  auto step = [&](const std::string &pass, Target &t, uint32_t ow, uint32_t oh, const Push &pc) {
    if (!ok || !ensure(t, ow, oh) || !run(cmd, pass, cur, cur_layout, cw, ch, ciw, cih, t, pc)) {
      ok = false;
      return;
    }
    chain += " " + pass;
    cur = t.view;
    cur_layout = VK_IMAGE_LAYOUT_GENERAL;
    cur_img = t.img;
    cw = ciw = ow;
    ch = cih = oh;
  };
  if (s.aa == PostAA::Fxaa) step("fxaa", g.tmp[0], w, h, zero);
  if (s.aa == PostAA::Smaa) {
    // Edges and weights from the frame, then the frame blended by them.
    const VkImageView frame = cur;
    static const bool split = std::getenv("UC2_SMAA_SPLIT") && *std::getenv("UC2_SMAA_SPLIT") == '1';
    Push blend{};
    blend.c[0][0] = split ? 1 : 0;
    const VkImageLayout frame_layout = cur_layout;
    ok = ensure(g.smaa[0], w, h) && ensure(g.smaa[1], w, h) && ensure(g.tmp[0], w, h) &&
         run(cmd, "smaa_edges", frame, frame_layout, w, h, iw, ih, g.smaa[0], zero) &&
         run(cmd, "smaa_weights", g.smaa[0].view, VK_IMAGE_LAYOUT_GENERAL, w, h, w, h, g.smaa[1], zero) &&
         run(cmd, "smaa_blend", frame, frame_layout, w, h, iw, ih, g.tmp[0], blend, g.smaa[1].view);
    if (ok) {
      chain += " smaa";
      cur = g.tmp[0].view;
      cur_layout = VK_IMAGE_LAYOUT_GENERAL;
      cur_img = g.tmp[0].img;
      ciw = w;
      cih = h;
    }
  }
  if (ok && (cw != dw || ch != dh)) {
    Push pc{};
    std::string pass = "bilinear";
    const bool down = dw < cw || dh < ch;  // EASU and the kernels are for enlarging
    if (!down && s.upscaler == Upscaler::Fsr1) {
      pass = "easu";
      // FsrEasuCon: the scale from output to input pixels and the source's
      // texel steps for the 12-tap pattern.
      const float vx = float(cw), vy = float(ch), ox = float(dw), oy = float(dh);
      const float rx = 1.0f / float(ciw), ry = 1.0f / float(cih);
      const float c[4][4] = {{vx / ox, vy / oy, 0.5f * vx / ox - 0.5f, 0.5f * vy / oy - 0.5f},
                             {rx, ry, rx, -ry},
                             {-rx, 2.0f * ry, rx, 2.0f * ry},
                             {0.0f, 4.0f * ry, 0.0f, 0.0f}};
      for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) pc.c[i][j] = bits(c[i][j]);
    } else if (!down && s.upscaler == Upscaler::Lanczos) {
      pass = "lanczos";
    } else if (!down && s.upscaler == Upscaler::Bicubic) {
      pass = "bicubic";
    }
    step(pass, g.tmp[1], dw, dh, pc);
  }
  if (ok && s.sharpening > 0.0f) {
    // FsrRcasCon: sharpness in stops (0 = strongest); the slider's 100% is 0
    // stops, 1% is 2 stops.
    Push pc{};
    const float stops = (1.0f - s.sharpening) * 2.0f, k = std::exp2(-stops);
    pc.c[0][0] = bits(k);
    pc.c[0][1] = half_bits(k) | (half_bits(k) << 16);
    step("rcas", g.tmp[2], cw, ch, pc);
  }
  barrier(cmd, src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT);
  if (!ok || !cur_img || cw != dw || ch != dh) {
    static bool said = false;
    if (!ok && !said) {
      said = true;
      log("gpu: a post-processing pass failed; the frame is scaled with a plain blit");
    }
    return VK_NULL_HANDLE;
  }
  static std::string last;
  if (chain != last) {  // once per change (start-up, window resized)
    last = chain;
    log("gpu: post-processing %ux%u -> %ux%u:%s", w, h, dw, dh, chain.c_str());
  }
  return cur_img;  // in GENERAL
}

}  // namespace uc2rt::gpu::scaler
