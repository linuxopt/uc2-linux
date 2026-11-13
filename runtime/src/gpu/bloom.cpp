#include "gpu/bloom.h"

// Vulkan create-info structs are started from their sType alone.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#include <shaderc/shaderc.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "gpu/gfx_settings.h"
#include "log.h"

namespace uc2rt::gpu::bloom {
namespace {

constexpr int kLevels = 6;  // half size down to 1/64 (1280x960: 640x480 ... 20x15)

// ---- Shaders -------------------------------------------------------------------
// Push constants: sz = (output width, height, input width, height); f =
// (threshold, knee, strength, flags) with flags 1 = split (left half
// without), 2 = show the glow alone. The blur chain is rgba16f, in linear
// light.

const char *kCommon =
    "layout(push_constant) uniform P { ivec4 sz; vec4 f; } pc;\n"
    "vec3 lin(vec3 c) { return pow(max(c, vec3(0.0)), vec3(2.2)); }\n";

const char *kComputeHead =
    "layout(local_size_x = 8, local_size_y = 8) in;\n"
    "layout(set = 0, binding = 0) uniform sampler2D src;\n"
    "layout(set = 0, binding = 1, rgba16f) uniform writeonly image2D dst;\n"
    "ivec2 pixel() { return ivec2(gl_GlobalInvocationID.xy); }\n"
    "bool outside(ivec2 p) { return p.x >= pc.sz.x || p.y >= pc.sz.y; }\n"
    "vec2 uv_of(ivec2 p) { return (vec2(p) + 0.5) / vec2(pc.sz.xy); }\n"
    "vec3 tap(vec2 uv) { return textureLod(src, uv, 0.0).rgb; }\n";

// The first step: the scene's bright parts at half size. Each of the five
// bilinear taps (a 4x4 texel footprint) is thresholded on its own, with a
// soft knee, and weighted down by its brightness (Karis' average), so a
// single bright texel doesn't flicker as it moves.
const char *kDownFirst =
    "vec3 bright(vec3 c, out float w) {\n"
    "  c = lin(c);\n"
    "  float b = max(c.r, max(c.g, c.b)), k = pc.f.y;\n"
    "  float soft = clamp(b - pc.f.x + k, 0.0, 2.0 * k);\n"
    "  soft = soft * soft / (4.0 * k + 1e-5);\n"
    "  c *= max(soft, b - pc.f.x) / max(b, 1e-5);\n"
    "  w = 1.0 / (1.0 + dot(c, vec3(0.2126, 0.7152, 0.0722)));\n"
    "  return c * w;\n"
    "}\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 uv = uv_of(p), t = 1.0 / vec2(pc.sz.zw);\n"
    "  float w0, w1, w2, w3, w4;\n"
    "  vec3 s = 4.0 * bright(tap(uv), w0) + bright(tap(uv + vec2(-t.x, -t.y)), w1) +\n"
    "           bright(tap(uv + vec2(t.x, -t.y)), w2) + bright(tap(uv + vec2(-t.x, t.y)), w3) +\n"
    "           bright(tap(uv + vec2(t.x, t.y)), w4);\n"
    "  imageStore(dst, p, vec4(s / (4.0 * w0 + w1 + w2 + w3 + w4), 1.0));\n"
    "}\n";

// Down a level: the centre and four diagonal bilinear taps a texel out.
const char *kDown =
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 uv = uv_of(p), t = 1.0 / vec2(pc.sz.zw);\n"
    "  vec3 s = 4.0 * tap(uv) + tap(uv + vec2(-t.x, -t.y)) + tap(uv + vec2(t.x, -t.y)) +\n"
    "           tap(uv + vec2(-t.x, t.y)) + tap(uv + vec2(t.x, t.y));\n"
    "  imageStore(dst, p, vec4(s / 8.0, 1.0));\n"
    "}\n";

// Up a level: the smaller level spread with an eight-tap tent, added to this
// level's own (binding 2).
const char *kUp =
    "layout(set = 0, binding = 2) uniform sampler2D here;\n"
    "void main() {\n"
    "  ivec2 p = pixel();\n"
    "  if (outside(p)) return;\n"
    "  vec2 uv = uv_of(p), h = 0.5 / vec2(pc.sz.zw);\n"
    "  vec3 s = tap(uv + vec2(-2.0 * h.x, 0.0)) + tap(uv + vec2(2.0 * h.x, 0.0)) +\n"
    "           tap(uv + vec2(0.0, -2.0 * h.y)) + tap(uv + vec2(0.0, 2.0 * h.y)) +\n"
    "           2.0 * (tap(uv + vec2(-h.x, -h.y)) + tap(uv + vec2(h.x, -h.y)) +\n"
    "                  tap(uv + vec2(-h.x, h.y)) + tap(uv + vec2(h.x, h.y)));\n"
    "  imageStore(dst, p, vec4(s / 12.0 + texelFetch(here, p, 0).rgb, 1.0));\n"
    "}\n";

const char *kCompositeVs =
    "#version 450\n"
    "void main() {\n"
    "  vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
    "  gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

// The glow (the sum of every level: averaged) screen-blended onto the scene.
const char *kCompositeFs =
    "layout(set = 0, binding = 0) uniform sampler2D scene;\n"
    "layout(set = 0, binding = 1) uniform sampler2D glow;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "  vec3 c = lin(texelFetch(scene, p, 0).rgb);\n"
    "  vec3 b = clamp(textureLod(glow, (vec2(p) + 0.5) / vec2(pc.sz.xy), 0.0).rgb * pc.f.z, 0.0, 1.0);\n"
    "  if ((pc.f.w == 1.0 || pc.f.w == 3.0) && p.x < pc.sz.x / 2) b = vec3(0.0);\n"
    "  vec3 r = (pc.f.w >= 2.0) ? b : c + b - c * b;\n"
    "  o = vec4(pow(r, vec3(1.0 / 2.2)), 1.0);\n"
    "}\n";

}  // namespace

std::string glsl(const std::string &pass) {
  if (pass == "composite_vs") return kCompositeVs;
  std::string s = std::string("#version 450\n") + kCommon;
  if (pass == "composite_fs") return s + kCompositeFs;
  s += kComputeHead;
  if (pass == "down_first") return s + kDownFirst;
  if (pass == "up") return s + kUp;
  return s + kDown;
}

namespace {

// ---- Vulkan objects --------------------------------------------------------------

struct Push {
  int32_t sz[4];
  float f[4];
};

struct Img {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
};

struct State {
  const display::VkContext *vk = nullptr;
  bool failed = false;
  PFN_vkCmdPushDescriptorSetKHR push = nullptr;
  VkSampler linear = VK_NULL_HANDLE;
  VkDescriptorSetLayout cdsl = VK_NULL_HANDLE, gdsl = VK_NULL_HANDLE;
  VkPipelineLayout clayout = VK_NULL_HANDLE, glayout = VK_NULL_HANDLE;
  VkPipeline down_first = VK_NULL_HANDLE, down = VK_NULL_HANDLE, up = VK_NULL_HANDLE, composite = VK_NULL_HANDLE;
  Img scene;                       // the scene's copy (B8G8R8A8)
  Img dn[kLevels], upi[kLevels];   // the chain down, and back up (rgba16f)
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
    log("gpu: bloom pass %s does not compile: %s", name, shaderc_result_get_error_message(r));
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

VkPipeline compute(const char *pass) {
  const VkShaderModule m = module(glsl(pass), shaderc_compute_shader, pass);
  if (!m) return VK_NULL_HANDLE;
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main",
              nullptr};
  ci.layout = g.clayout;
  VkPipeline p = VK_NULL_HANDLE;
  if (vkCreateComputePipelines(g.vk->device, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
  vkDestroyShaderModule(g.vk->device, m, nullptr);
  return p;
}

VkPipeline composite() {
  const VkShaderModule vs = module(glsl("composite_vs"), shaderc_vertex_shader, "composite_vs");
  const VkShaderModule fs = module(glsl("composite_fs"), shaderc_fragment_shader, "composite_fs");
  VkPipeline p = VK_NULL_HANDLE;
  if (vs && fs) {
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
    VkPipelineColorBlendAttachmentState ba{};  // colour replaced, alpha kept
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
    if (vkCreateGraphicsPipelines(g.vk->device, VK_NULL_HANDLE, 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
  }
  if (vs) vkDestroyShaderModule(g.vk->device, vs, nullptr);
  if (fs) vkDestroyShaderModule(g.vk->device, fs, nullptr);
  return p;
}

bool init(const display::VkContext &vk) {
  if (g.vk) return true;
  if (g.failed) return false;
  g.vk = &vk;
  const VkDevice dev = vk.device;
  g.push = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR"));
  VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
  sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VkDescriptorSetLayoutBinding cb[3]{}, gb[2]{};
  cb[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cb[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  cb[2] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  gb[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  gb[1] = {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
  VkPushConstantRange cpr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)}, gpr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pushConstantRangeCount = 1;
  bool ok = g.push && vkCreateSampler(dev, &sci, nullptr, &g.linear) == VK_SUCCESS;
  dci.bindingCount = 3;
  dci.pBindings = cb;
  ok = ok && vkCreateDescriptorSetLayout(dev, &dci, nullptr, &g.cdsl) == VK_SUCCESS;
  dci.bindingCount = 2;
  dci.pBindings = gb;
  ok = ok && vkCreateDescriptorSetLayout(dev, &dci, nullptr, &g.gdsl) == VK_SUCCESS;
  lci.pSetLayouts = &g.cdsl;
  lci.pPushConstantRanges = &cpr;
  ok = ok && vkCreatePipelineLayout(dev, &lci, nullptr, &g.clayout) == VK_SUCCESS;
  lci.pSetLayouts = &g.gdsl;
  lci.pPushConstantRanges = &gpr;
  ok = ok && vkCreatePipelineLayout(dev, &lci, nullptr, &g.glayout) == VK_SUCCESS;
  if (ok) {
    g.down_first = compute("down_first");
    g.down = compute("down");
    g.up = compute("up");
    g.composite = composite();
    ok = g.down_first && g.down && g.up && g.composite;
  }
  if (!ok) {
    log("gpu: bloom unavailable");
    g.failed = true;
    g.vk = nullptr;
    return false;
  }
  return true;
}

void destroy(Img &im) {
  const VkDevice dev = g.vk->device;
  if (im.view) vkDestroyImageView(dev, im.view, nullptr);
  if (im.img) vkDestroyImage(dev, im.img, nullptr);
  if (im.mem) vkFreeMemory(dev, im.mem, nullptr);
  im = Img{};
}

bool make(Img &im, VkFormat fmt, VkImageUsageFlags usage, uint32_t w, uint32_t h) {
  const VkDevice dev = g.vk->device;
  VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ii.imageType = VK_IMAGE_TYPE_2D;
  ii.format = fmt;
  ii.extent = {w, h, 1};
  ii.mipLevels = ii.arrayLayers = 1;
  ii.samples = VK_SAMPLE_COUNT_1_BIT;
  ii.tiling = VK_IMAGE_TILING_OPTIMAL;
  ii.usage = usage;
  if (vkCreateImage(dev, &ii, nullptr, &im.img) != VK_SUCCESS) {
    im.img = VK_NULL_HANDLE;
    return false;
  }
  VkMemoryRequirements mr;
  vkGetImageMemoryRequirements(dev, im.img, &mr);
  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(g.vk->phys, &mp);
  uint32_t type = UINT32_MAX;
  for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
    if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
      type = i;
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = mr.size;
  ai.memoryTypeIndex = type;
  if (type == UINT32_MAX || vkAllocateMemory(dev, &ai, nullptr, &im.mem) != VK_SUCCESS) {
    vkDestroyImage(dev, im.img, nullptr);
    im = Img{};
    return false;
  }
  vkBindImageMemory(dev, im.img, im.mem, 0);
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCreateImageView(dev, &vi, nullptr, &im.view);
  im.w = w;
  im.h = h;
  return true;
}

bool ensure(uint32_t w, uint32_t h) {
  if (g.scene.img && g.w == w && g.h == h) return true;
  if (g.scene.img) {
    vkDeviceWaitIdle(g.vk->device);  // a size change: rare
    destroy(g.scene);
    for (int i = 0; i < kLevels; i++) {
      destroy(g.dn[i]);
      destroy(g.upi[i]);
    }
  }
  bool ok = make(g.scene, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, w, h);
  const VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  uint32_t lw = w, lh = h;
  for (int i = 0; i < kLevels && ok; i++) {
    lw = std::max(1u, lw / 2);
    lh = std::max(1u, lh / 2);
    ok = make(g.dn[i], VK_FORMAT_R16G16B16A16_SFLOAT, u, lw, lh);
    // The smallest level is its own way back up.
    if (ok && i < kLevels - 1) ok = make(g.upi[i], VK_FORMAT_R16G16B16A16_SFLOAT, u, lw, lh);
  }
  g.w = w;
  g.h = h;
  g.fresh = true;
  return ok;
}

void image_barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags sa,
                   VkAccessFlags da, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = sa;
  b.dstAccessMask = da;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void memory_barrier(VkCommandBuffer cmd, VkAccessFlags sa, VkAccessFlags da, VkPipelineStageFlags ss,
                    VkPipelineStageFlags ds) {
  VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  b.srcAccessMask = sa;
  b.dstAccessMask = da;
  vkCmdPipelineBarrier(cmd, ss, ds, 0, 1, &b, 0, nullptr, 0, nullptr);
}

// One compute step: `in` (sampled) to `out`, with `in2` as binding 2 when
// given.
void step(VkCommandBuffer cmd, VkPipeline p, const Img &in, VkImageLayout in_layout, const Img &out, const Push &base,
          const Img *in2 = nullptr) {
  VkDescriptorImageInfo ii[3] = {{g.linear, in.view, in_layout},
                                 {VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL},
                                 {g.linear, in2 ? in2->view : VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL}};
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
  pc.sz[0] = int32_t(out.w);
  pc.sz[1] = int32_t(out.h);
  pc.sz[2] = int32_t(in.w);
  pc.sz[3] = int32_t(in.h);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
  g.push(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g.clayout, 0, n, wr);
  vkCmdPushConstants(cmd, g.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
  vkCmdDispatch(cmd, (out.w + 7) / 8, (out.h + 7) / 8, 1);
  memory_barrier(cmd, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
}

}  // namespace

bool wanted() { return gfx_settings().bloom && !g.failed; }

bool apply(const display::VkContext &vk, VkCommandBuffer cmd, VkImage color, VkImageView color_view, uint32_t w,
           uint32_t h) {
  if (!wanted() || w < 64 || h < 64 || !init(vk) || !ensure(w, h)) return false;
  const GfxSettings &s = gfx_settings();
  static const bool split = std::getenv("UC2_BLOOM_SPLIT") && *std::getenv("UC2_BLOOM_SPLIT") == '1';
  static const bool show = std::getenv("UC2_BLOOM_SHOW") && *std::getenv("UC2_BLOOM_SHOW") == '1';
  Push pc{};
  pc.f[0] = s.bloom_threshold;
  pc.f[1] = 0.5f * s.bloom_threshold;  // knee
  // 100% on the slider: the sum of the levels (each about as bright as the
  // bright parts) at 1.6 / kLevels, a clear glow on torches and lit
  // materials without hazing the scene.
  pc.f[2] = 1.6f * s.bloom_strength / float(kLevels);
  pc.f[3] = float((split ? 1 : 0) + (show ? 2 : 0));

  // The scene's copy (the composite reads it while writing the scene).
  image_barrier(cmd, color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  image_barrier(cmd, g.scene.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkImageCopy rc{};
  rc.srcSubresource = rc.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  rc.extent = {w, h, 1};
  vkCmdCopyImage(cmd, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.scene.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                 &rc);
  image_barrier(cmd, g.scene.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  image_barrier(cmd, color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

  // The chain's images: into GENERAL the first time, else after last
  // frame's reads.
  if (g.fresh) {
    for (int i = 0; i < kLevels; i++)
      for (Img *im : {&g.dn[i], &g.upi[i]})
        if (im->img)
          image_barrier(cmd, im->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_SHADER_WRITE_BIT,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    g.fresh = false;
  } else {
    memory_barrier(cmd, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  }

  // Down: the bright parts at half size, then smaller and smaller.
  step(cmd, g.down_first, g.scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, g.dn[0], pc);
  for (int i = 1; i < kLevels; i++) step(cmd, g.down, g.dn[i - 1], VK_IMAGE_LAYOUT_GENERAL, g.dn[i], pc);
  // Up: each level plus the one below it spread out.
  for (int i = kLevels - 2; i >= 0; i--) {
    const Img &below = i == kLevels - 2 ? g.dn[kLevels - 1] : g.upi[i + 1];
    step(cmd, g.up, below, VK_IMAGE_LAYOUT_GENERAL, g.upi[i], pc, &g.dn[i]);
  }

  // The glow onto the scene.
  VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  ca.imageView = color_view;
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
  VkDescriptorImageInfo gi[2] = {{g.linear, g.scene.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                 {g.linear, g.upi[0].view, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet wr[2]{};
  for (uint32_t i = 0; i < 2; i++) {
    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr[i].dstBinding = i;
    wr[i].descriptorCount = 1;
    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr[i].pImageInfo = &gi[i];
  }
  Push cp = pc;
  cp.sz[0] = int32_t(w);
  cp.sz[1] = int32_t(h);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.composite);
  g.push(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.glayout, 0, 2, wr);
  vkCmdPushConstants(cmd, g.glayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof cp, &cp);
  vkCmdDraw(cmd, 3, 1, 0, 0);
  vkCmdEndRendering(cmd);
  memory_barrier(cmd, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
  return true;
}

}  // namespace uc2rt::gpu::bloom
