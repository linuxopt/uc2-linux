#include "gpu/ssao.h"

// Vulkan create-info structs are started from their sType alone.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#include <shaderc/shaderc.h>

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "gpu/gfx_settings.h"
#include "log.h"

namespace uc2rt::gpu::ssao {
namespace {

// ---- Shaders -------------------------------------------------------------------
// Push constants (both passes): proj = (tan of half the field of view across,
// up, near plane, 1 - near / far); sz = (scene width, height, flags, 0) with
// flags 1 = split (left half without), 2 = show the occlusion alone, 4 =
// show view-space depth (bands every 256 units); prm =
// (radius in game units, strength, bias, 0).

const char *kCommon =
    "layout(push_constant) uniform P { vec4 proj; ivec4 sz; vec4 prm; } pc;\n"
    // Depth-buffer value to view-space depth: d = (1 - n / z) / (1 - n / f).
    "float lin(float d) { return min(pc.proj.z / max(1.0 - d * pc.proj.w, 1e-7), 1e7); }\n";

const char *kAo =
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D depth;\n"
    "layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;\n"
    "float D(ivec2 q) { return texelFetch(depth, clamp(q, ivec2(0), pc.sz.xy - 1), 0).r; }\n"
    "vec3 pos(ivec2 q, float d) {\n"
    "  vec2 ndc = (vec2(q) + 0.5) / vec2(pc.sz.xy) * 2.0 - 1.0;\n"
    "  float z = lin(d);\n"
    "  return vec3(ndc * pc.proj.xy * z, z);\n"
    "}\n"
    "vec3 at(ivec2 q) { return pos(q, D(q)); }\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_GlobalInvocationID.xy);\n"
    "  if (p.x >= pc.sz.x || p.y >= pc.sz.y) return;\n"
    "  float d = D(p);\n"
    "  if (d >= 0.99999) { imageStore(dst, p, vec4(1.0)); return; }\n"  // sky, nothing drawn
    "  vec3 c = pos(p, d);\n"
    // The surface's normal from its neighbours, each way from the side
    // nearer in depth (so the far side of a silhouette doesn't bend it).
    "  vec3 l = at(p - ivec2(1, 0)), r = at(p + ivec2(1, 0)), u = at(p - ivec2(0, 1)), b = at(p + ivec2(0, 1));\n"
    "  vec3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;\n"
    "  vec3 dy = abs(b.z - c.z) < abs(c.z - u.z) ? b - c : c - u;\n"
    "  vec3 n = normalize(cross(dx, dy));\n"
    "  if (dot(n, c) > 0.0) n = -n;\n"
    "  float R = pc.prm.x;\n"
    "  float rpx = min(R / c.z * (0.5 * float(pc.sz.x) / pc.proj.x), 0.12 * float(pc.sz.y));\n"
    "  if (rpx < 1.5) { imageStore(dst, p, vec4(1.0)); return; }\n"  // too far away to show
    // Samples on a golden-angle spiral over the disc the radius covers on
    // screen, turned per pixel (the blur evens the pattern out). Each counts
    // how far above the surface's plane it lies (the cosine of its angle to
    // the normal, less a bias that keeps flat and faceted surfaces clean).
    "  float turn = 6.2831853 * fract(52.9829189 * fract(dot(vec2(p), vec2(0.06711056, 0.00583715))));\n"
    "  const int N = 12;\n"
    "  float sum = 0.0;\n"
    "  for (int i = 0; i < N; i++) {\n"
    "    float t = (float(i) + 0.5) / float(N), a = float(i) * 2.3999632 + turn;\n"
    "    ivec2 q = p + ivec2(round(vec2(cos(a), sin(a)) * max(1.0, rpx * t)));\n"
    "    vec3 v = at(q) - c;\n"
    "    float vv = dot(v, v);\n"
    // Full weight within the radius, none beyond twice it (a wall far
    // behind or a character in front casts nothing).
    "    float fade = clamp(2.0 - sqrt(vv) / R, 0.0, 1.0);\n"
    "    sum += fade * max(0.0, dot(v, n) * inversesqrt(vv + 1e-6) - pc.prm.z);\n"
    "  }\n"
    "  float ao = clamp(1.0 - pc.prm.y * sum / (float(N) * (1.0 - pc.prm.z)), 0.0, 1.0);\n"
    "  imageStore(dst, p, vec4(ao, 0.0, 0.0, 1.0));\n"
    "}\n";

const char *kApplyVs =
    "#version 450\n"
    "void main() {\n"
    "  vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

const char *kApplyFs =
    "layout(set = 0, binding = 0) uniform sampler2D ao;\n"
    "layout(set = 0, binding = 1) uniform sampler2D depth;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "  float dc = texelFetch(depth, p, 0).r;\n"
    "  float a = 1.0;\n"
    "  if (dc < 0.99999) {\n"
    // A 5x5 blur over pixels at about the same depth, so the occlusion of
    // one surface doesn't bleed onto another in front of or behind it.
    "    float zc = lin(dc), s = 0.0, ws = 0.0;\n"
    "    for (int y = -2; y <= 2; y++)\n"
    "      for (int x = -2; x <= 2; x++) {\n"
    "        ivec2 q = clamp(p + ivec2(x, y), ivec2(0), pc.sz.xy - 1);\n"
    "        float w = max(0.0, 1.0 - abs(lin(texelFetch(depth, q, 0).r) - zc) / (0.02 * zc));\n"
    "        s += texelFetch(ao, q, 0).r * w;\n"
    "        ws += w;\n"
    "      }\n"
    "    a = s / ws;\n"
    "  }\n"
    "  if ((pc.sz.z & 1) != 0 && p.x < pc.sz.x / 2) a = 1.0;\n"
    "  o = vec4(vec3(a), 1.0);\n"
    "  if ((pc.sz.z & 4) != 0) o = vec4(fract(lin(dc) / 256.0), dc < 0.99999 ? 0.0 : 1.0, dc, 1.0);\n"
    "}\n";

}  // namespace

std::string glsl(const std::string &pass) {
  if (pass == "apply_vs") return kApplyVs;
  std::string s = "#version 450\n";
  s += kCommon;
  return s + (pass == "ao" ? kAo : kApplyFs);
}

namespace {

// ---- Projection ------------------------------------------------------------------

std::atomic<float> g_tan_x{0.0f}, g_tan_y{0.0f}, g_near{0.0f}, g_far{0.0f};

// ---- Vulkan objects --------------------------------------------------------------

struct Push {
  float proj[4];
  int32_t sz[4];
  float prm[4];
};

struct State {
  const display::VkContext *vk = nullptr;
  bool failed = false;
  PFN_vkCmdPushDescriptorSetKHR push = nullptr;
  VkSampler nearest = VK_NULL_HANDLE;
  VkDescriptorSetLayout cdsl = VK_NULL_HANDLE, gdsl = VK_NULL_HANDLE;
  VkPipelineLayout clayout = VK_NULL_HANDLE, glayout = VK_NULL_HANDLE;
  VkPipeline ao = VK_NULL_HANDLE, multiply = VK_NULL_HANDLE, show = VK_NULL_HANDLE;
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
  bool fresh = true;
};
State g;

VkShaderModule module(const std::string &src, shaderc_shader_kind kind, const char *name) {
  shaderc_compiler_t c = shaderc_compiler_initialize();
  shaderc_compile_options_t o = shaderc_compile_options_initialize();
  shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
  shaderc_compile_options_set_optimization_level(o, shaderc_optimization_level_performance);
  shaderc_compilation_result_t r = shaderc_compile_into_spv(c, src.data(), src.size(), kind, name, "main", o);
  VkShaderModule m = VK_NULL_HANDLE;
  if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
    log("gpu: ambient occlusion pass %s does not compile: %s", name, shaderc_result_get_error_message(r));
  } else {
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = shaderc_result_get_length(r);
    mi.pCode = reinterpret_cast<const uint32_t *>(shaderc_result_get_bytes(r));
    if (vkCreateShaderModule(g.vk->device, &mi, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
  }
  shaderc_result_release(r);
  shaderc_compile_options_release(o);
  shaderc_compiler_release(c);
  return m;
}

VkPipeline graphics(VkShaderModule vs, VkShaderModule fs, bool blend) {
  VkPipelineShaderStageCreateInfo st[2]{};
  st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main",
           nullptr};
  st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main",
           nullptr};
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.cullMode = VK_CULL_MODE_NONE;
  rs.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  // Multiplied into the scene (colour only; alpha kept): dst * src.
  VkPipelineColorBlendAttachmentState ba{};
  ba.blendEnable = blend;
  ba.srcColorBlendFactor = VK_BLEND_FACTOR_ZERO;
  ba.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_COLOR;
  ba.colorBlendOp = VK_BLEND_OP_ADD;
  ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
  ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  ba.alphaBlendOp = VK_BLEND_OP_ADD;
  ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
  VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cb.attachmentCount = 1;
  cb.pAttachments = &ba;
  const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  ds.dynamicStateCount = 2;
  ds.pDynamicStates = dyn;
  const VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM;
  VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  ri.colorAttachmentCount = 1;
  ri.pColorAttachmentFormats = &fmt;
  VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  ci.pNext = &ri;
  ci.stageCount = 2;
  ci.pStages = st;
  ci.pVertexInputState = &vi;
  ci.pInputAssemblyState = &ia;
  ci.pViewportState = &vp;
  ci.pRasterizationState = &rs;
  ci.pMultisampleState = &ms;
  ci.pColorBlendState = &cb;
  ci.pDynamicState = &ds;
  ci.layout = g.glayout;
  VkPipeline p = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(g.vk->device, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
  return p;
}

bool init(const display::VkContext &vk) {
  if (g.vk) return true;
  if (g.failed) return false;
  g.vk = &vk;
  g.failed = true;  // until everything is made
  const VkDevice dev = vk.device;
  g.push = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR"));
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
  sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VkDescriptorSetLayoutBinding cb[2]{}, gb[2]{};
  cb[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cb[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  gb[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  gb[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
  dci.bindingCount = 2;
  VkPushConstantRange cpr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)}, gpr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pushConstantRangeCount = 1;
  bool ok = g.push && vkCreateSampler(dev, &sci, nullptr, &g.nearest) == VK_SUCCESS;
  dci.pBindings = cb;
  ok = ok && vkCreateDescriptorSetLayout(dev, &dci, nullptr, &g.cdsl) == VK_SUCCESS;
  dci.pBindings = gb;
  ok = ok && vkCreateDescriptorSetLayout(dev, &dci, nullptr, &g.gdsl) == VK_SUCCESS;
  lci.pSetLayouts = &g.cdsl;
  lci.pPushConstantRanges = &cpr;
  ok = ok && vkCreatePipelineLayout(dev, &lci, nullptr, &g.clayout) == VK_SUCCESS;
  lci.pSetLayouts = &g.gdsl;
  lci.pPushConstantRanges = &gpr;
  ok = ok && vkCreatePipelineLayout(dev, &lci, nullptr, &g.glayout) == VK_SUCCESS;
  if (ok) {
    const VkShaderModule cs = module(glsl("ao"), shaderc_compute_shader, "ao");
    const VkShaderModule vs = module(glsl("apply_vs"), shaderc_vertex_shader, "apply_vs");
    const VkShaderModule fs = module(glsl("apply_fs"), shaderc_fragment_shader, "apply_fs");
    if (cs) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, cs,
                  "main", nullptr};
      ci.layout = g.clayout;
      if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &g.ao) != VK_SUCCESS) g.ao = VK_NULL_HANDLE;
    }
    if (vs && fs) {
      g.multiply = graphics(vs, fs, true);
      g.show = graphics(vs, fs, false);
    }
    for (VkShaderModule m : {cs, vs, fs})
      if (m) vkDestroyShaderModule(dev, m, nullptr);
    ok = g.ao && g.multiply && g.show;
  }
  if (!ok) {
    log("gpu: ambient occlusion unavailable");
    g.vk = nullptr;
    return false;
  }
  g.failed = false;
  return true;
}

bool ensure_image(uint32_t w, uint32_t h) {
  if (g.img && g.w == w && g.h == h) return true;
  const VkDevice dev = g.vk->device;
  if (g.img) {
    vkDeviceWaitIdle(dev);  // a size change: rare
    vkDestroyImageView(dev, g.view, nullptr);
    vkDestroyImage(dev, g.img, nullptr);
    vkFreeMemory(dev, g.mem, nullptr);
    g.img = VK_NULL_HANDLE;
  }
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = VK_FORMAT_R8G8B8A8_UNORM;
  ii.extent = {w, h, 1};
  ii.mipLevels = ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_OPTIMAL;
  ii.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  if (vkCreateImage(dev, &ii, nullptr, &g.img) != VK_SUCCESS) {
    g.img = VK_NULL_HANDLE;
    return false;
  }
  VkMemoryRequirements mr;
  vkGetImageMemoryRequirements(dev, g.img, &mr);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(g.vk->phys, &mp);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
    if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      type = i;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &g.mem) != VK_SUCCESS) {
    vkDestroyImage(dev, g.img, nullptr);
    g.img = VK_NULL_HANDLE;
    return false;
  }
  vkBindImageMemory(dev, g.img, g.mem, 0);
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = g.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = ii.format;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCreateImageView(dev, &vi, nullptr, &g.view);
  g.w = w;
  g.h = h;
  g.fresh = true;
  return true;
}

void image_barrier(VkCommandBuffer cmd, VkImageLayout from, VkAccessFlags sa, VkAccessFlags da,
                   VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = sa;
  b.dstAccessMask = da;
  b.oldLayout = from;
  b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = g.img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void memory_barrier(VkCommandBuffer cmd) {  // the scene's drawing <-> the multiply
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       0, 1, &b, 0, nullptr, 0, nullptr);
}

}  // namespace

void set_projection(float tan_x, float tan_y, float znear, float zfar) {
  if (!(tan_x > 0.0f) || !(tan_y > 0.0f) || !(znear > 0.0f) || !(zfar > znear)) return;
  if (g_near.load(std::memory_order_relaxed) == 0.0f)
    log("gpu: ambient occlusion: the game's projection: %.1f x %.1f degrees, near %g, far %g",
        2.0 * std::atan(double(tan_x)) * 57.29578, 2.0 * std::atan(double(tan_y)) * 57.29578, double(znear),
        double(zfar));
  g_tan_x.store(tan_x, std::memory_order_relaxed);
  g_tan_y.store(tan_y, std::memory_order_relaxed);
  g_far.store(zfar, std::memory_order_relaxed);
  g_near.store(znear, std::memory_order_relaxed);
}

bool wanted() { return gfx_settings().ssao && !g.failed && g_near.load(std::memory_order_relaxed) > 0.0f; }

bool apply(const display::VkContext &vk, VkCommandBuffer cmd, VkImageView depth, VkImageView color, uint32_t w,
           uint32_t h) {
  if (!wanted() || !w || !h || !init(vk) || !ensure_image(w, h)) return false;
  const GfxSettings &s = gfx_settings();
  static const bool split = std::getenv("UC2_SSAO_SPLIT") && *std::getenv("UC2_SSAO_SPLIT") == '1';
  // UC2_SSAO_SHOW=1: the occlusion alone; 2: view-space depth.
  static const int show = std::getenv("UC2_SSAO_SHOW") ? std::atoi(std::getenv("UC2_SSAO_SHOW")) : 0;
  Push pc{};
  const float n = g_near.load(std::memory_order_relaxed), f = g_far.load(std::memory_order_relaxed);
  pc.proj[0] = g_tan_x.load(std::memory_order_relaxed);
  pc.proj[1] = g_tan_y.load(std::memory_order_relaxed);
  pc.proj[2] = n;
  pc.proj[3] = 1.0f - n / f;
  pc.sz[0] = int32_t(w);
  pc.sz[1] = int32_t(h);
  pc.sz[2] = (split ? 1 : 0) | (show == 1 ? 2 : 0) | (show == 2 ? 4 : 0);
  pc.prm[0] = s.ssao_radius;
  pc.prm[1] = s.ssao_strength;
  pc.prm[2] = 0.1f;

  // 1. The occlusion, at the scene's resolution.
  if (g.fresh)
    image_barrier(cmd, VK_IMAGE_LAYOUT_UNDEFINED, 0, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                  VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  else  // the last frame's blur read it
    image_barrier(cmd, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                  VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  g.fresh = false;
  VkDescriptorImageInfo ci[2] = {{g.nearest, depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL},
                                 {VK_NULL_HANDLE, g.view, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet wr[2]{};
  for (uint32_t i = 0; i < 2; i++) {
    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr[i].dstBinding = i;
    wr[i].descriptorCount = 1;
    wr[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr[i].pImageInfo = &ci[i];
  }
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.ao);
  g.push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.clayout, 0, 2, wr);
  vkCmdPushConstants(cmd, g.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
  vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
  image_barrier(cmd, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

  // 2. Blurred and multiplied into the scene.
  memory_barrier(cmd);
  VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  ca.imageView = color;
  ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
  ri.renderArea = {{0, 0}, {w, h}};
  ri.layerCount = 1;
  ri.colorAttachmentCount = 1;
  ri.pColorAttachments = &ca;
  vkCmdBeginRendering(cmd, &ri);
  const VkViewport vp{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
  const VkRect2D sc{{0, 0}, {w, h}};
  vkCmdSetViewport(cmd, 0, 1, &vp);
  vkCmdSetScissor(cmd, 0, 1, &sc);
  VkDescriptorImageInfo gi[2] = {{g.nearest, g.view, VK_IMAGE_LAYOUT_GENERAL},
                                 {g.nearest, depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}};
  for (uint32_t i = 0; i < 2; i++) {
    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr[i].pImageInfo = &gi[i];
  }
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, show ? g.show : g.multiply);
  g.push(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.glayout, 0, 2, wr);
  vkCmdPushConstants(cmd, g.glayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
  vkCmdDraw(cmd, 3, 1, 0, 0);
  vkCmdEndRendering(cmd);
  memory_barrier(cmd);
  return true;
}

}  // namespace uc2rt::gpu::ssao
