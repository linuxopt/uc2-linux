#include <shaderc/shaderc.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gpu/display.h"
#include "gpu/gfx_settings.h"
#include "gpu/psh.h"
#include "gpu/render.h"
#include "gpu/bloom.h"
#include "gpu/ssao.h"
#include "gpu/texpack.h"
#include "gpu/texture.h"
#include "gpu/vsh.h"
#include <uc2rt/guest.h>

#include "mem/guest_memory.h"

// Vulkan structs are initialised the idiomatic way, {VK_STRUCTURE_TYPE_...}.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

namespace uc2rt::gpu::render {
namespace {

using namespace nv097;

constexpr uint32_t VERTEX_BYTES = 16 * 16;  // 16 attributes x vec4
constexpr VkDeviceSize RING_BYTES = 128ull << 20, STAGING_BYTES = 128ull << 20;

struct Image {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint32_t w = 0, h = 0, levels = 1, layers = 1;
  bool depth = false;
};

struct Target {
  Image im;
  uint32_t offset = 0;
  uint32_t guest_w = 0, guest_h = 0;  // surface units
  // The pixels of the surface last bound here. The guest shares one surface
  // between passes of different sizes (one depth buffer for the scene and
  // small offscreen passes; a 254x254 pass inside a 256x256 texture), so the
  // image keeps the largest size seen and smaller passes use its top-left.
  uint32_t used_w = 0, used_h = 0;
};

struct Tex {
  Image im;
  uint64_t content = 0;
  uint64_t checked_frame = ~0ull;
  // Texture packs (gpu/texpack.h): the id of the contents uploaded, whether
  // the image is the pack's replacement or one is still loading, and how
  // often the contents changed (textures rewritten all the time, such as
  // movies, are not dumped).
  uint64_t id = 0;
  bool replaced = false, pending = false;
  uint32_t changes = 0;
};

struct Buffer {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint8_t *map = nullptr;
  VkDeviceSize size = 0, used = 0;
};

struct R {
  const display::VkContext *vk = nullptr;
  VkPhysicalDeviceMemoryProperties memprops{};
  VkDeviceSize ubo_align = 256;
  VkFormat depth_format = VK_FORMAT_D32_SFLOAT_S8_UINT;
  bool depth_sampled = false;  // depth buffers made sampled (ambient occlusion)
  PFN_vkCmdPushDescriptorSetKHR push_descriptors = nullptr;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  bool recording = false;
  Buffer ring, staging;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  shaderc_compiler_t compiler = nullptr;
  shaderc_compile_options_t options = nullptr;
  std::unordered_map<uint64_t, VkShaderModule> vs, fs;
  std::unordered_map<uint64_t, VkPipeline> pipelines;
  // The shader cache (Graphics tab, "Save compiled shaders"): SPIR-V per
  // vertex program / pixel shader key, the pipelines made (built again at
  // start-up), and the driver's pipeline cache. Empty dir: off.
  std::string cache;
  // What every shader was made from (vertex program words, pixel combiner
  // keys) and the pipelines made, in a folder that outlives runtime builds:
  // after an update the shaders are translated again from these instead of
  // being met one by one during play (precompile(), uc2-run
  // --precompile-shaders). Empty: off.
  std::string sources;
  void (*progress)(size_t done, size_t total) = nullptr;
  VkPipelineCache vkcache = VK_NULL_HANDLE;
  bool vkcache_dirty = false, preloading = false;
  std::unordered_map<uint32_t, VkSampler> samplers;
  std::unordered_map<uint32_t, Target> colors, depths;  // by surface offset
  std::unordered_map<uint64_t, Tex> textures;
  Image dummy2d, dummycube, dummy3d;
  std::unordered_map<uint32_t, Image> feedback;  // copies of a surface sampled while it is drawn to
  std::vector<Image> garbage[2];  // destroyed once the frame using them is done
  // The frame being recorded.
  bool rendering = false;
  bool rendering_target_dirty = false;  // a bound target was transitioned away
  Target *color = nullptr, *depth = nullptr;
  uint64_t frame = 0;
  uint32_t shown_offset = 0;
  float scale = 1.0f;
  bool failed = false;
  uint64_t draws = 0, skipped = 0, flushes = 0;
  // Ambient occlusion (gpu/ssao.h): the full-size colour surface the frame's
  // 3D scene is drawn to (draws that test and write depth), its depth
  // buffer, how many such draws there were since the depth buffer was last
  // cleared, and whether this frame has had its occlusion.
  uint32_t scene_color = ~0u, scene_depth = ~0u, scene_draws = 0, scene_w = 0, scene_h = 0;
  bool ao_done = false;
  uint64_t ao_frames = 0, bloom_frames = 0;
  float max_aniso = 1.0f;
  // Visibility tests: an occlusion query around every draw made while the
  // pixel counter is on; the queries since the last CLEAR_REPORT_VALUE make
  // up the next report.
  static constexpr uint32_t QUERIES = 8192;
  VkQueryPool queries = VK_NULL_HANDLE;
  uint32_t queries_used = 0;
  bool zpass = false;
  std::vector<uint32_t> counting;  // query indices since the last clear
  struct PendingReport {
    uint32_t va;
    std::vector<uint32_t> queries;
  };
  std::vector<PendingReport> reports;  // this frame's, resolved after its fence
  std::unordered_map<uint32_t, uint32_t> last_count;  // by report address
  uint64_t reports_total = 0, reports_hidden = 0, reports_resolved = 0;
  bool reports_due = false;          // a flipped frame's reports wait for collect_reports
  double collect_wait_ms = 0.0;      // time waiting for the GPU there, since the last stats line
  uint64_t collects = 0;
};

R &g = *new R;

void warn_once(const char *what) {
  static std::set<std::string> &seen = *new std::set<std::string>;
  if (seen.insert(what).second) log("gpu: %s", what);
}

// ---- Memory, buffers, images ----------------------------------------------------

uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < g.memprops.memoryTypeCount; i++)
    if ((bits & (1u << i)) && (g.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
  return ~0u;
}

bool make_buffer(Buffer *b, VkDeviceSize size, VkBufferUsageFlags usage) {
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  if (vkCreateBuffer(g.vk->device, &ci, nullptr, &b->buf) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(g.vk->device, b->buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (ai.memoryTypeIndex == ~0u || vkAllocateMemory(g.vk->device, &ai, nullptr, &b->mem) != VK_SUCCESS) return false;
  vkBindBufferMemory(g.vk->device, b->buf, b->mem, 0);
  vkMapMemory(g.vk->device, b->mem, 0, size, 0, reinterpret_cast<void **>(&b->map));
  b->size = size;
  return true;
}

// Space in a host buffer for this frame; nullptr when it is full.
uint8_t *alloc(Buffer &b, VkDeviceSize n, VkDeviceSize align, VkDeviceSize *off) {
  const VkDeviceSize o = (b.used + align - 1) & ~(align - 1);
  if (o + n > b.size) return nullptr;
  b.used = o + n;
  *off = o;
  return b.map + o;
}

bool make_image(Image *im, VkFormat fmt, uint32_t w, uint32_t h, uint32_t levels, bool cube, VkImageUsageFlags usage,
                bool depth, uint32_t volume = 1) {
  im->format = fmt;
  im->w = w;
  im->h = h;
  im->levels = levels;
  im->layers = cube ? 6 : 1;
  im->depth = depth;
  im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
  ci.imageType = volume > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, volume};
  ci.mipLevels = levels;
  ci.arrayLayers = im->layers;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  if (vkCreateImage(g.vk->device, &ci, nullptr, &im->img) != VK_SUCCESS) return false;
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(g.vk->device, im->img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (ai.memoryTypeIndex == ~0u || vkAllocateMemory(g.vk->device, &ai, nullptr, &im->mem) != VK_SUCCESS) return false;
  vkBindImageMemory(g.vk->device, im->img, im->mem, 0);
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im->img;
  vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : volume > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, levels,
                         0, im->layers};
  return vkCreateImageView(g.vk->device, &vi, nullptr, &im->view) == VK_SUCCESS;
}

void destroy(Image &im) {
  if (im.view) vkDestroyImageView(g.vk->device, im.view, nullptr);
  if (im.img) vkDestroyImage(g.vk->device, im.img, nullptr);
  if (im.mem) vkFreeMemory(g.vk->device, im.mem, nullptr);
  im = Image{};
}

// A full barrier into `to` (simple and safe; refined later if it shows up).
void transition(VkCommandBuffer cmd, Image &im, VkImageLayout to) {
  if (im.layout == to) return;
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  b.oldLayout = im.layout;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = im.img;
  b.subresourceRange = {VkImageAspectFlags(im.depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
                                                    : VK_IMAGE_ASPECT_COLOR_BIT),
                        0, im.levels, 0, im.layers};
  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &b);
  im.layout = to;
}

// ---- Setup ------------------------------------------------------------------

void open_shader_cache(const VkPhysicalDeviceProperties &props);
void preload_pipelines();

bool init_once() {
  if (g.vk || g.failed) return g.vk != nullptr;
  g.vk = display::vulkan();
  if (!g.vk) {
    g.failed = true;
    return false;
  }
  vkGetPhysicalDeviceMemoryProperties(g.vk->phys, &g.memprops);
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(g.vk->phys, &props);
  {
    const GfxSettings &gs = gfx_settings();
    g.scale = gs.internal_scale;
    if (g.scale == 0.0f) {  // match the window: the nearest whole multiple of 480 lines
      uint32_t ww = 0, wh = 0;
      display::window_size(&ww, &wh);
      g.scale = std::clamp(std::round(float(wh) / 480.0f), 1.0f, 8.0f);
    }
    g.max_aniso = g.vk->anisotropy ? std::min(gs.anisotropy, props.limits.maxSamplerAnisotropy) : 1.0f;
  }
  g.ubo_align = std::max<VkDeviceSize>(props.limits.minUniformBufferOffsetAlignment, 16);
  VkFormatProperties fp;
  vkGetPhysicalDeviceFormatProperties(g.vk->phys, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
  if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) g.depth_format = VK_FORMAT_D24_UNORM_S8_UINT;
  // Ambient occlusion reads the scene's depth buffer.
  vkGetPhysicalDeviceFormatProperties(g.vk->phys, g.depth_format, &fp);
  g.depth_sampled = gfx_settings().ssao && (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);
  if (gfx_settings().ssao && !g.depth_sampled) log("gpu: ambient occlusion unavailable: depth buffers can't be sampled");
  g.push_descriptors = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(
      vkGetDeviceProcAddr(g.vk->device, "vkCmdPushDescriptorSetKHR"));
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = g.vk->qfamily;
  vkCreateCommandPool(g.vk->device, &pci, nullptr, &g.pool);
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = g.pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  vkAllocateCommandBuffers(g.vk->device, &cai, &g.cmd);
  vkAllocateCommandBuffers(g.vk->device, &cai, &g.upload);
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
  vkCreateFence(g.vk->device, &fci, nullptr, &g.fence);
  if (!make_buffer(&g.ring, RING_BYTES,
                   VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) ||
      !make_buffer(&g.staging, STAGING_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT)) {
    log("gpu: cannot allocate the renderer's buffers; not rendering");
    g.failed = true;
    g.vk = nullptr;
    return false;
  }
  VkDescriptorSetLayoutBinding b[6]{};
  for (uint32_t i = 0; i < 6; i++) {
    b[i].binding = i;
    b[i].descriptorCount = 1;
    b[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b[i].stageFlags = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
  dci.bindingCount = 6;
  dci.pBindings = b;
  vkCreateDescriptorSetLayout(g.vk->device, &dci, nullptr, &g.dsl);
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pSetLayouts = &g.dsl;
  vkCreatePipelineLayout(g.vk->device, &lci, nullptr, &g.layout);
  g.compiler = shaderc_compiler_initialize();
  g.options = shaderc_compile_options_initialize();
  shaderc_compile_options_set_target_env(g.options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
  shaderc_compile_options_set_optimization_level(g.options, shaderc_optimization_level_performance);
  // Placeholders for unbound textures.
  make_image(&g.dummy2d, VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, false,
             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
  make_image(&g.dummycube, VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, true,
             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);
  make_image(&g.dummy3d, VK_FORMAT_B8G8R8A8_UNORM, 2, 2, 1, false,
             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false, 2);
  log("gpu: renderer ready (internal resolution x%.2g, depth %s)", double(g.scale),
      g.depth_format == VK_FORMAT_D32_SFLOAT_S8_UINT ? "D32S8" : "D24S8");
  {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = R::QUERIES;
    if (vkCreateQueryPool(g.vk->device, &qi, nullptr, &g.queries) != VK_SUCCESS) g.queries = VK_NULL_HANDLE;
  }
  open_shader_cache(props);
  preload_pipelines();
  return true;
}

// The reports of the frame whose fence just signalled: their pixel counts
// (at the Xbox's resolution) become the counts of their addresses.
void resolve_reports() {
  if (!g.queries) {
    g.reports.clear();
    return;
  }
  const float px = g.scale * g.scale;
  for (const R::PendingReport &r : g.reports) {
    uint64_t sum = 0;
    for (uint32_t q : r.queries) {
      uint64_t v = 0;
      if (vkGetQueryPoolResults(g.vk->device, g.queries, q, 1, sizeof v, &v, sizeof v, VK_QUERY_RESULT_64_BIT) ==
          VK_SUCCESS)
        sum += v;
    }
    // Without precise queries a passing draw reports some nonzero number:
    // count it as fully visible.
    uint32_t n = uint32_t(std::min<double>(double(sum) / px, 0xFFFFFFF));
    if (!g.vk->occlusion_precise && sum) n = 0x4000;
    g.last_count[r.va] = n;
    M32(r.va + 8) = n;
    g.reports_resolved++;
    if (!n) g.reports_hidden++;
  }
  g.reports.clear();
  g.counting.clear();
  g.queries_used = 0;
}

void begin_frame() {
  if (g.recording) return;
  vkWaitForFences(g.vk->device, 1, &g.fence, VK_TRUE, UINT64_MAX);
  vkResetFences(g.vk->device, 1, &g.fence);
  for (Image &im : g.garbage[g.frame & 1]) destroy(im);
  g.garbage[g.frame & 1].clear();
  g.ring.used = g.staging.used = 0;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(g.cmd, 0);
  vkResetCommandBuffer(g.upload, 0);
  vkBeginCommandBuffer(g.cmd, &bi);
  vkBeginCommandBuffer(g.upload, &bi);
  resolve_reports();
  g.reports_due = false;
  if (g.queries) vkCmdResetQueryPool(g.upload, g.queries, 0, R::QUERIES);
  if (g.dummy2d.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
    for (Image *im : {&g.dummy2d, &g.dummycube, &g.dummy3d}) {
      transition(g.upload, *im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      VkClearColorValue cv{};
      cv.float32[3] = 1.0f;
      VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, im->layers};
      vkCmdClearColorImage(g.upload, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
      transition(g.upload, *im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
  }
  g.recording = true;
}

// ---- Render targets ---------------------------------------------------------

void end_rendering() {
  if (!g.rendering) return;
  vkCmdEndRendering(g.cmd);
  g.rendering = false;
}

// The frame's vertex/uniform ring or texture staging is full: run what was
// recorded so far, wait for it and start over with empty buffers, instead of
// dropping the rest of the frame's draws. Rendering restarts at the next
// bind_targets (attachments are loaded, so nothing drawn is lost).
void flush_midframe() {
  if (!g.recording) return;
  end_rendering();
  vkEndCommandBuffer(g.upload);
  vkEndCommandBuffer(g.cmd);
  VkCommandBuffer cbs[2] = {g.upload, g.cmd};
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 2;
  si.pCommandBuffers = cbs;
  vkQueueSubmit(g.vk->queue, 1, &si, g.fence);
  vkWaitForFences(g.vk->device, 1, &g.fence, VK_TRUE, UINT64_MAX);
  vkResetFences(g.vk->device, 1, &g.fence);
  g.ring.used = g.staging.used = 0;
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(g.cmd, 0);
  vkResetCommandBuffer(g.upload, 0);
  vkBeginCommandBuffer(g.cmd, &bi);
  vkBeginCommandBuffer(g.upload, &bi);
  g.flushes++;
}

// alloc() from the ring or staging, flushing the frame once when full.
uint8_t *frame_alloc(Buffer &b, VkDeviceSize n, VkDeviceSize align, VkDeviceSize *off) {
  if (uint8_t *p = alloc(b, n, align, off)) return p;
  if (n + align > b.size) return nullptr;  // never fits
  flush_midframe();
  return alloc(b, n, align, off);
}

Target *target(std::unordered_map<uint32_t, Target> &map, uint32_t offset, uint32_t gw, uint32_t gh, bool depth) {
  const uint32_t w = std::max(1u, uint32_t(std::lround(gw * g.scale))), h = std::max(1u, uint32_t(std::lround(gh * g.scale)));
  Target &t = map[offset];
  if (t.im.img && t.im.w >= w && t.im.h >= h) {
    t.used_w = w;
    t.used_h = h;
    return &t;
  }
  // Grow (contents are lost, once per new largest size).
  const uint32_t iw = std::max(w, t.im.img ? t.im.w : 0u), ih = std::max(h, t.im.img ? t.im.h : 0u);
  const uint32_t ggw = std::max(gw, t.guest_w), ggh = std::max(gh, t.guest_h);
  if (t.im.img) g.garbage[g.frame & 1].push_back(t.im);
  t = Target{};
  t.offset = offset;
  t.guest_w = ggw;
  t.guest_h = ggh;
  t.used_w = w;
  t.used_h = h;
  const VkImageUsageFlags usage =
      depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | (g.depth_sampled ? VK_IMAGE_USAGE_SAMPLED_BIT : 0u)
            : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (!make_image(&t.im, depth ? g.depth_format : VK_FORMAT_B8G8R8A8_UNORM, iw, ih, 1, false, usage, depth)) {
    map.erase(offset);
    return nullptr;
  }
  log("gpu: %s surface at 0x%08x, %ux%u (%ux%u rendered)", depth ? "depth" : "colour", offset, ggw, ggh, iw, ih);
  return &t;
}

struct Surface {
  uint32_t guest_w, guest_h;  // surface units (anti-aliased surfaces are wider/taller)
  uint32_t aspect_w, aspect_h;
  float zmax;
};

Surface surface_of(const KelvinState &s) {
  const uint32_t ch = s.r(SURFACE_CLIP_H), cv = s.r(SURFACE_CLIP_V), fmt = s.r(SURFACE_FORMAT);
  const uint32_t w = (ch & 0xFFFF) + (ch >> 16), h = (cv & 0xFFFF) + (cv >> 16);
  const uint32_t aa = (fmt >> 12) & 0xF;
  const uint32_t ax = aa ? 2 : 1, ay = aa == 2 ? 2 : 1;
  const uint32_t zfmt = (fmt >> 4) & 0xF;
  return {w * ax, h * ay, w, h, zfmt == 1 ? 65535.0f : 16777215.0f};
}

// Makes the current surface the rendering target; false when there is none.
bool bind_targets(const KelvinState &s, const Surface &sf) {
  const uint32_t color_off = s.r(SURFACE_COLOR_OFFSET), zeta_off = s.r(SURFACE_ZETA_OFFSET);
  const uint32_t zfmt = (s.r(SURFACE_FORMAT) >> 4) & 0xF;
  if (!sf.guest_w || !sf.guest_h || sf.guest_w > 8192 || sf.guest_h > 8192) return false;
  Target *c = target(g.colors, color_off, sf.guest_w, sf.guest_h, false);
  Target *d = zeta_off && zfmt ? target(g.depths, zeta_off, sf.guest_w, sf.guest_h, true) : nullptr;
  if (!c) return false;
  if (g.rendering && c == g.color && d == g.depth && !g.rendering_target_dirty) return true;
  g.rendering_target_dirty = false;
  end_rendering();
  g.color = c;
  g.depth = d;
  transition(g.cmd, c->im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  if (d) transition(g.cmd, d->im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
  VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  ca.imageView = c->im.view;
  ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingAttachmentInfo da = ca;
  if (d) {
    da.imageView = d->im.view;
    da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  }
  VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
  ri.renderArea = {{0, 0}, {c->im.w, c->im.h}};
  ri.layerCount = 1;
  ri.colorAttachmentCount = 1;
  ri.pColorAttachments = &ca;
  ri.pDepthAttachment = d ? &da : nullptr;
  ri.pStencilAttachment = d ? &da : nullptr;
  vkCmdBeginRendering(g.cmd, &ri);
  g.rendering = true;
  return true;
}

// ---- Shaders and pipelines ---------------------------------------------------

// ---- Shader cache --------------------------------------------------------------

std::string cache_file(char kind, uint64_t key) {
  char name[32];
  std::snprintf(name, sizeof name, "/%c%016llx.spv", kind, (unsigned long long)key);
  return g.cache + name;
}

bool read_file(const std::string &path, std::vector<char> *out) {
  FILE *f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long n = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  out->resize(n > 0 ? size_t(n) : 0);
  const bool ok = n > 0 && std::fread(out->data(), 1, out->size(), f) == out->size();
  std::fclose(f);
  return ok;
}

// Written whole or not at all (a crash mid-write leaves no broken file).
void write_file(const std::string &path, const void *data, size_t n, bool append = false) {
  if (append) {
    if (FILE *f = std::fopen(path.c_str(), "ab")) {
      std::fwrite(data, 1, n, f);
      std::fclose(f);
    }
    return;
  }
  const std::string tmp = path + ".tmp";
  FILE *f = std::fopen(tmp.c_str(), "wb");
  if (!f) return;
  const bool ok = std::fwrite(data, 1, n, f) == n;
  std::fclose(f);
  if (ok) std::rename(tmp.c_str(), path.c_str());
  else std::remove(tmp.c_str());
}

VkShaderModule module_from(const void *code, size_t n) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = n;
  ci.pCode = reinterpret_cast<const uint32_t *>(code);
  VkShaderModule m = VK_NULL_HANDLE;
  vkCreateShaderModule(g.vk->device, &ci, nullptr, &m);
  return m;
}

// A saved shader (kind 'v' or 'p'), if the cache has it.
VkShaderModule cached_module(char kind, uint64_t key) {
  if (g.cache.empty()) return VK_NULL_HANDLE;
  std::vector<char> code;
  if (!read_file(cache_file(kind, key), &code) || code.size() % 4) return VK_NULL_HANDLE;
  return module_from(code.data(), code.size());
}

VkShaderModule compile(const std::string &src, shaderc_shader_kind kind, const char *name, char cache_kind = 0,
                       uint64_t key = 0) {
  shaderc_compilation_result_t r =
      shaderc_compile_into_spv(g.compiler, src.data(), src.size(), kind, name, "main", g.options);
  VkShaderModule m = VK_NULL_HANDLE;
  if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
    log("gpu: %s shader does not compile: %s\n%s", name, shaderc_result_get_error_message(r), src.c_str());
  } else {
    m = module_from(shaderc_result_get_bytes(r), shaderc_result_get_length(r));
    if (m && cache_kind && !g.cache.empty())
      write_file(cache_file(cache_kind, key), shaderc_result_get_bytes(r), shaderc_result_get_length(r));
  }
  shaderc_result_release(r);
  return m;
}

void save_pipeline_cache() {
  if (!g.vkcache || !g.vkcache_dirty) return;
  size_t n = 0;
  if (vkGetPipelineCacheData(g.vk->device, g.vkcache, &n, nullptr) != VK_SUCCESS || !n) return;
  std::vector<char> data(n);
  if (vkGetPipelineCacheData(g.vk->device, g.vkcache, &n, data.data()) != VK_SUCCESS) return;
  write_file(g.cache + "/pipelines.vkcache", data.data(), n);
  g.vkcache_dirty = false;
}

VkBlendFactor blend_factor(uint32_t v) {
  switch (v) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
  }
}

VkBlendOp blend_op(uint32_t v) {
  switch (v) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
  }
}

VkStencilOp stencil_op(uint32_t v) {
  switch (v) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
  }
}

struct PipeKey {
  uint64_t vs, fs;
  uint32_t topology;
  uint32_t blend_en, sfactor, dfactor, equation, color_mask;
  uint32_t depth_en, depth_func, depth_mask, has_depth;
  uint32_t stencil_en, stencil_func, stencil_fail, stencil_zfail, stencil_zpass;
  uint32_t cull_en, cull_face, front_face;
  uint32_t bias_en;
};

uint64_t hash_bytes(const void *p, size_t n) {
  uint64_t h = 0xCBF29CE484222325ull;
  const auto *b = static_cast<const uint8_t *>(p);
  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001B3ull;
  return h;
}

VkPipeline pipeline(const PipeKey &k, VkShaderModule vsm, VkShaderModule fsm) {
  const uint64_t h = hash_bytes(&k, sizeof k);
  auto it = g.pipelines.find(h);
  if (it != g.pipelines.end()) return it->second;
  VkPipelineShaderStageCreateInfo st[2]{};
  st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vsm, "main"};
  st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fsm, "main"};
  VkVertexInputBindingDescription bind{0, VERTEX_BYTES, VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription attrs[16];
  for (uint32_t i = 0; i < 16; i++) attrs[i] = {i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16};
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vi.vertexBindingDescriptionCount = 1;
  vi.pVertexBindingDescriptions = &bind;
  vi.vertexAttributeDescriptionCount = 16;
  vi.pVertexAttributeDescriptions = attrs;
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = VkPrimitiveTopology(k.topology);
  VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.depthClampEnable = g.vk->depth_clamp;
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.lineWidth = 1.0f;
  rs.depthBiasEnable = k.bias_en;
  rs.cullMode = VK_CULL_MODE_NONE;
  if (k.cull_en) {
    rs.cullMode = k.cull_face == 0x404 ? VK_CULL_MODE_FRONT_BIT
                  : k.cull_face == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK
                                         : VK_CULL_MODE_BACK_BIT;
  }
  // Screen space is y-down on both, so the winding carries over.
  rs.frontFace = k.front_face == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  if (k.has_depth) {
    ds.depthTestEnable = k.depth_en;
    ds.depthWriteEnable = k.depth_en && k.depth_mask;
    ds.depthCompareOp = VkCompareOp(k.depth_func & 7);
    ds.stencilTestEnable = k.stencil_en;
    VkStencilOpState so{};
    so.failOp = stencil_op(k.stencil_fail);
    so.depthFailOp = stencil_op(k.stencil_zfail);
    so.passOp = stencil_op(k.stencil_zpass);
    so.compareOp = VkCompareOp(k.stencil_func & 7);
    ds.front = ds.back = so;
  }
  VkPipelineColorBlendAttachmentState cb{};
  cb.blendEnable = k.blend_en;
  cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = blend_factor(k.sfactor);
  cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = blend_factor(k.dfactor);
  cb.colorBlendOp = cb.alphaBlendOp = blend_op(k.equation);
  // SET_COLOR_MASK: one byte each for A, R, G, B (from the top).
  cb.colorWriteMask = ((k.color_mask >> 16) & 0xFF ? VK_COLOR_COMPONENT_R_BIT : 0) |
                      ((k.color_mask >> 8) & 0xFF ? VK_COLOR_COMPONENT_G_BIT : 0) |
                      (k.color_mask & 0xFF ? VK_COLOR_COMPONENT_B_BIT : 0) |
                      ((k.color_mask >> 24) & 0xFF ? VK_COLOR_COMPONENT_A_BIT : 0);
  VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  cbs.attachmentCount = 1;
  cbs.pAttachments = &cb;
  const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_DEPTH_BIAS};
  VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dy.dynamicStateCount = 7;
  dy.pDynamicStates = dyn;
  const VkFormat cf = VK_FORMAT_B8G8R8A8_UNORM;
  VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  pr.colorAttachmentCount = 1;
  pr.pColorAttachmentFormats = &cf;
  pr.depthAttachmentFormat = k.has_depth ? g.depth_format : VK_FORMAT_UNDEFINED;
  pr.stencilAttachmentFormat = k.has_depth ? g.depth_format : VK_FORMAT_UNDEFINED;
  VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  ci.pNext = &pr;
  ci.stageCount = 2;
  ci.pStages = st;
  ci.pVertexInputState = &vi;
  ci.pInputAssemblyState = &ia;
  ci.pViewportState = &vp;
  ci.pRasterizationState = &rs;
  ci.pMultisampleState = &ms;
  ci.pDepthStencilState = &ds;
  ci.pColorBlendState = &cbs;
  ci.pDynamicState = &dy;
  ci.layout = g.layout;
  VkPipeline p = VK_NULL_HANDLE;
  if (vkCreateGraphicsPipelines(g.vk->device, g.vkcache, 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
  g.pipelines[h] = p;
  if (p && !g.cache.empty()) {
    g.vkcache_dirty = true;
    if (!g.preloading && !g.sources.empty()) write_file(g.sources + "/pipelines.list", &k, sizeof k, true);
  }
  return p;
}

// ---- Shader sources (survive runtime updates) ---------------------------------

std::string source_file(char kind, uint64_t key) {
  char name[32];
  std::snprintf(name, sizeof name, "/%c%016llx.src", kind, (unsigned long long)key);
  return g.sources + name;
}

// A vertex program's words, from `start` to its final instruction.
void save_vertex_source(uint64_t key, const uint32_t *program, uint32_t start) {
  if (g.sources.empty()) return;
  const std::string path = source_file('v', key);
  std::error_code ec;
  if (std::filesystem::exists(path, ec)) return;
  uint32_t end = start;
  while (end < VSH_SLOTS && !(program[end * 4 + 3] & 1)) end++;
  if (end >= VSH_SLOTS) return;
  write_file(path, program + start * 4, (end - start + 1) * 16);
}

void save_pixel_source(uint64_t key, const psh::Key &k) {
  if (g.sources.empty()) return;
  const std::string path = source_file('p', key);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) write_file(path, &k, sizeof k);
}

// A shader for `key`: this build's saved SPIR-V, else translated again from
// its saved source (and the SPIR-V saved for next time).
VkShaderModule module_for(char kind, uint64_t key) {
  if (VkShaderModule m = cached_module(kind, key)) return m;
  if (g.sources.empty()) return VK_NULL_HANDLE;
  std::vector<char> src;
  if (!read_file(source_file(kind, key), &src)) return VK_NULL_HANDLE;
  if (kind == 'v') {
    if (src.size() % 16 || src.size() / 16 > VSH_SLOTS) return VK_NULL_HANDLE;
    std::vector<uint32_t> program(VSH_SLOTS * 4, 0);
    std::memcpy(program.data(), src.data(), src.size());
    uint64_t h = 0;
    const std::string glsl = vsh::to_glsl(program.data(), 0, &h);
    return glsl.empty() ? VK_NULL_HANDLE : compile(glsl, shaderc_vertex_shader, "vertex", 'v', key);
  }
  if (src.size() != sizeof(psh::Key)) return VK_NULL_HANDLE;
  psh::Key k;
  std::memcpy(&k, src.data(), sizeof k);
  return compile(psh::to_glsl(k), shaderc_fragment_shader, "pixel", 'p', key);
}

// The cache folder belongs to this runtime build and GPU: shaders made by an
// older shader generator or for another driver are never loaded. Folders of
// other builds are removed.
void open_shader_cache(const VkPhysicalDeviceProperties &props) {
  if (!gfx_settings().shader_cache) return;
  char tag[256];
  std::snprintf(tag, sizeof tag, "%s %s|%s|%u|%u|%d", __DATE__, __TIME__, props.deviceName, props.driverVersion,
                props.vendorID, int(g.depth_format));
  char dir[64];
  std::snprintf(dir, sizeof dir, "shaders-%016llx", (unsigned long long)hash_bytes(tag, std::strlen(tag)));
  const std::string root = cache_dir();
  std::error_code ec;
  for (const auto &e : std::filesystem::directory_iterator(root, ec)) {
    const std::string n = e.path().filename().string();
    if (n.rfind("shaders-", 0) == 0 && n != dir) std::filesystem::remove_all(e.path(), ec);
  }
  g.cache = root + "/" + dir;
  std::filesystem::create_directories(g.cache, ec);
  // Sources are kept across builds; only a change in what they store (the
  // pipeline key, the pixel shader key, the program size) starts them anew.
  char stag[96];
  std::snprintf(stag, sizeof stag, "sources 1|%zu|%zu|%u", sizeof(PipeKey), sizeof(psh::Key), VSH_SLOTS);
  char sdir[64];
  std::snprintf(sdir, sizeof sdir, "shader-sources-%016llx", (unsigned long long)hash_bytes(stag, std::strlen(stag)));
  for (const auto &e : std::filesystem::directory_iterator(root, ec)) {
    const std::string n = e.path().filename().string();
    if (n.rfind("shader-sources-", 0) == 0 && n != sdir) std::filesystem::remove_all(e.path(), ec);
  }
  g.sources = root + "/" + sdir;
  std::filesystem::create_directories(g.sources, ec);
  std::vector<char> data;
  read_file(g.cache + "/pipelines.vkcache", &data);
  VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
  ci.initialDataSize = data.size();
  ci.pInitialData = data.empty() ? nullptr : data.data();
  if (vkCreatePipelineCache(g.vk->device, &ci, nullptr, &g.vkcache) != VK_SUCCESS) {
    ci.initialDataSize = 0;  // the driver didn't take the saved data
    ci.pInitialData = nullptr;
    vkCreatePipelineCache(g.vk->device, &ci, nullptr, &g.vkcache);
  }
}

// Every pipeline an earlier session made, built now (at start-up) instead of
// the first time a draw needs it.
void preload_pipelines() {
  if (g.cache.empty()) return;
  std::vector<char> list;
  if (g.sources.empty() || !read_file(g.sources + "/pipelines.list", &list)) {
    if (g.progress) g.progress(0, 0);
    return;
  }
  const auto t0 = std::chrono::steady_clock::now();
  g.preloading = true;
  size_t made = 0;
  const size_t total = list.size() / sizeof(PipeKey);
  for (size_t i = 0, off = 0; off + sizeof(PipeKey) <= list.size(); i++, off += sizeof(PipeKey)) {
    PipeKey k;
    std::memcpy(&k, list.data() + off, sizeof k);
    if (g.progress && (i % 16 == 0 || i + 1 == total)) g.progress(i, total);
    if (!g.vs.count(k.vs)) {
      if (VkShaderModule m = module_for('v', k.vs)) g.vs[k.vs] = m;
    }
    if (!g.fs.count(k.fs)) {
      if (VkShaderModule m = module_for('p', k.fs)) g.fs[k.fs] = m;
    }
    if (!g.vs.count(k.vs) || !g.fs.count(k.fs)) continue;
    if (g.pipelines.count(hash_bytes(&k, sizeof k))) continue;
    if (pipeline(k, g.vs[k.vs], g.fs[k.fs])) made++;
  }
  if (g.progress) g.progress(total, total);
  g.preloading = false;
  save_pipeline_cache();
  log("gpu: shader cache: %zu pipelines, %zu vertex and %zu pixel shaders ready in %.0f ms (%s)", made, g.vs.size(),
      g.fs.size(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(),
      g.cache.c_str());
}

// ---- Textures ----------------------------------------------------------------

// Content check for textures, every frame they are used: four independent
// lanes so the multiplies overlap.
uint64_t hash_memory(const uint8_t *p, size_t n) { return texpack::content_hash(p, n); }

VkFormat vk_format(texture::Out o) {
  switch (o) {
    case texture::Out::BC1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case texture::Out::BC2: return VK_FORMAT_BC2_UNORM_BLOCK;
    case texture::Out::BC3: return VK_FORMAT_BC3_UNORM_BLOCK;
    default: return VK_FORMAT_B8G8R8A8_UNORM;
  }
}

// A new image from decoded levels (faces of a cube one after the other, each
// with its levels), uploaded on the upload command buffer.
bool upload_image(Image *im, texture::Out out, uint32_t w, uint32_t h, uint32_t levels,
                  const std::vector<uint8_t> &data, const std::vector<size_t> &offs, bool cube, uint32_t depth) {
  if (out != texture::Out::BGRA8 && !g.vk->bc) return false;
  VkDeviceSize off;
  uint8_t *dst = frame_alloc(g.staging, data.size(), 16, &off);
  if (!dst) {
    warn_once("texture staging buffer full this frame");
    return false;
  }
  if (!make_image(im, vk_format(out), w, h, levels, cube,
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false, depth))
    return false;
  std::memcpy(dst, data.data(), data.size());
  transition(g.upload, *im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
  std::vector<VkBufferImageCopy> copies;
  const uint32_t faces = cube ? 6 : 1;
  for (uint32_t f = 0, i = 0; f < faces; f++)
    for (uint32_t l = 0; l < levels && i < offs.size(); l++, i++) {
      VkBufferImageCopy c{};
      c.bufferOffset = off + offs[i];
      c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, f, 1};
      c.imageExtent = {std::max(1u, w >> l), std::max(1u, h >> l), std::max(1u, depth >> l)};
      copies.push_back(c);
    }
  vkCmdCopyBufferToImage(g.upload, g.staging.buf, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         uint32_t(copies.size()), copies.data());
  transition(g.upload, *im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  return true;
}

// A texture's id for dumps and packs (texpack.h): its contents, format, size
// and levels, and an I8 texture's palette.
uint64_t texture_id(const texture::Desc &d, uint64_t content) {
  uint64_t pal = 0;
  if (d.palette_len) {
    const uint32_t a = d.palette & 0x0FFFFFFFu;
    if (a + uint64_t(d.palette_len) * 4 <= (128u << 20)) pal = hash_memory(uc2_mem + mem::KERNEL_WINDOW + a, d.palette_len * 4);
  }
  return texpack::texture_id(d, content, pal);
}

// The pack replacement each texture stage was given by the last texture_for
// (0: none), for UC2_TEXTURE_PACK_LOG.
uint64_t g_stage_rep[4];

// The image for texture stage `stage`, uploading it when its memory changed.
// `sign`: the signed channels uploaded biased (none for a rendered surface).
// `cover`: the part of the image the texture covers (a rendered surface's
// image can be larger than the texture: see Target::used_w).
const Image *texture_for(const KelvinState &s, unsigned stage, psh::TexKind *kind, uint32_t *w, uint32_t *h,
                         uint32_t *sign, float cover[2]) {
  texture::Desc d;
  *sign = 0;
  cover[0] = cover[1] = 1.0f;
  if (stage < 4) g_stage_rep[stage] = 0;
  if (!texture::describe(s, stage, &d)) return nullptr;
  *w = d.width;
  *h = d.height;
  *kind = d.cube ? psh::TexKind::Cube : d.depth > 1 ? psh::TexKind::Tex3D : d.linear ? psh::TexKind::Rect : psh::TexKind::Tex2D;
  // A surface the game rendered to.
  auto rt = g.colors.find(d.offset);
  if (rt != g.colors.end() && !d.cube) {
    Target &t = rt->second;
    cover[0] = std::min(1.0f, float(d.width) * g.scale / float(t.im.w));
    cover[1] = std::min(1.0f, float(d.height) * g.scale / float(t.im.h));
    end_rendering();
    if (&t != g.color) {
      transition(g.cmd, t.im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      return &t.im;
    }
    // The surface being drawn to: sample a copy of it as it is now.
    Image &fb = g.feedback[t.offset];
    if (!fb.img || fb.w != t.im.w || fb.h != t.im.h) {
      if (fb.img) g.garbage[g.frame & 1].push_back(fb);
      fb = Image{};
      if (!make_image(&fb, VK_FORMAT_B8G8R8A8_UNORM, t.im.w, t.im.h, 1, false,
                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false)) {
        g.feedback.erase(t.offset);
        return nullptr;
      }
    }
    transition(g.cmd, t.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    transition(g.cmd, fb, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageCopy c{};
    c.srcSubresource = c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.extent = {t.im.w, t.im.h, 1};
    vkCmdCopyImage(g.cmd, t.im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, fb.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &c);
    transition(g.cmd, fb, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    g.rendering_target_dirty = true;  // the target left the attachment layout
    return &fb;
  }
  if (d.out != texture::Out::BGRA8 && !g.vk->bc) {
    warn_once("DXT textures need BC texture support on the GPU");
    return nullptr;
  }
  *sign = d.sign;
  const uint64_t key = hash_bytes(&d, sizeof d);
  Tex &t = g.textures[key];
  if (t.checked_frame == g.frame && t.im.img) return &t.im;
  const uint32_t size = texture::source_size(d);
  const uint8_t *src = uc2_mem + mem::KERNEL_WINDOW + (d.offset & 0x0FFFFFFFu);
  if ((d.offset & 0x0FFFFFFFu) + uint64_t(size) > (128u << 20)) return nullptr;
  const uint64_t content = hash_memory(src, size);
  t.checked_frame = g.frame;
  if (t.im.img && t.content == content) {
    struct Note {
      Tex &t;
      unsigned stage;
      ~Note() {
        if (stage < 4 && t.replaced) g_stage_rep[stage] = t.id;
      }
    } note{t, stage};
    if (t.pending) {  // the pack's replacement may be ready now
      if (const texpack::Replacement *r = texpack::find(t.id)) {
        Image old = t.im;
        if (upload_image(&t.im, r->out, r->w, r->h, r->levels, r->data, r->level_off, false, 1)) {
          g.garbage[g.frame & 1].push_back(old);
          t.replaced = true;
          t.pending = false;
        } else {
          t.im = old;  // staging full this frame: again next frame
        }
      }
    }
    return &t.im;
  }
  if (t.im.img) t.changes++;
  std::vector<uint8_t> data;
  std::vector<size_t> offs;
  if (!texture::decode(d, &data, &offs)) return nullptr;
  if (t.im.img) g.garbage[g.frame & 1].push_back(t.im);
  t.im = Image{};
  t.replaced = t.pending = false;
  {  // UC2_GPU_TEX_STATS: how many texels the textures the game uses have
    static const bool stats = std::getenv("UC2_GPU_TEX_STATS") != nullptr;
    static uint64_t n = 0, texels = 0, big = 0;
    if (stats) {
      n++;
      texels += uint64_t(d.width) * d.height;
      big += d.width * d.height >= 512u * 512u;
      if (n % 500 == 0)
        log("gpu: textures made: %llu, %.1f Mtexels (top level), %llu of 512x512 or more", (unsigned long long)n,
            double(texels) / 1e6, (unsigned long long)big);
    }
  }
  t.content = content;
  if (texpack::eligible(d) && (texpack::packs_on() || texpack::dumping())) {
    t.id = texture_id(d, content);
    if (t.changes < 2) texpack::dump(t.id, d, data, offs);
    if (const texpack::Replacement *r = texpack::find(t.id)) {
      if (upload_image(&t.im, r->out, r->w, r->h, r->levels, r->data, r->level_off, false, 1)) {
        t.replaced = true;
        return &t.im;
      }
      t.im = Image{};
      t.pending = true;  // the original for now; the replacement next frame
    } else {
      t.pending = texpack::has(t.id);
    }
  }
  if (!upload_image(&t.im, d.out, d.width, d.height, d.levels, data, offs, d.cube, d.depth)) {
    t.im = Image{};
    return nullptr;
  }
  return &t.im;
}

VkSampler sampler_for(const KelvinState &s, unsigned stage, uint32_t levels) {
  const uint32_t addr = s.tex(stage, 0x08), filter = s.tex(stage, 0x14);
  const uint32_t key = (addr & 0x000F0F0F) | ((filter >> 16) & 0xFF) << 4 | ((filter >> 24) & 0xF) << 12 |
                       std::min(levels, 15u) << 28;
  auto it = g.samplers.find(key);
  if (it != g.samplers.end()) return it->second;
  auto wrap = [](uint32_t v) {
    switch (v) {
      case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
      case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
      case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
      default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
  };
  const uint32_t min = (filter >> 16) & 0xFF, mag = (filter >> 24) & 0xF;
  VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  ci.magFilter = mag == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
  ci.minFilter = (min == 1 || min == 3 || min == 5) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
  ci.mipmapMode = (min == 5 || min == 6) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  ci.addressModeU = wrap(addr & 0xF);
  ci.addressModeV = wrap((addr >> 8) & 0xF);
  ci.addressModeW = wrap((addr >> 16) & 0xF);
  ci.maxLod = (min <= 2) ? 0.0f : float(levels);
  ci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  // The Graphics tab's texture options, for mipmapped textures the game
  // filters (not nearest-neighbour ones, which are usually meant pixelated).
  const GfxSettings &gs = gfx_settings();
  const bool mipped = min > 2 && levels > 1, linear = ci.minFilter == VK_FILTER_LINEAR;
  if (mipped && linear) {
    if (gs.texture_filter == TexFilter::Trilinear) ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    if (gs.texture_filter == TexFilter::Bilinear) ci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    ci.mipLodBias = gs.lod_bias;
    if (g.max_aniso > 1.0f) {
      ci.anisotropyEnable = VK_TRUE;
      ci.maxAnisotropy = g.max_aniso;
    }
  }
  VkSampler smp = VK_NULL_HANDLE;
  vkCreateSampler(g.vk->device, &ci, nullptr, &smp);
  g.samplers[key] = smp;
  return smp;
}

// ---- Vertices ----------------------------------------------------------------

struct Attr {
  uint32_t type, size, stride, offset;  // offset: array address, or byte offset in an inline vertex
};

void fetch(const Attr &a, const uint8_t *p, float out[4]) {
  out[0] = out[1] = out[2] = 0.0f;
  out[3] = 1.0f;
  switch (a.type) {
    case 0:  // UB_D3D: a D3DCOLOR (bytes B, G, R, A)
      if (a.size == 4) {
        out[0] = p[2] / 255.0f;
        out[1] = p[1] / 255.0f;
        out[2] = p[0] / 255.0f;
        out[3] = p[3] / 255.0f;
      } else {
        for (uint32_t i = 0; i < a.size; i++) out[i] = p[i] / 255.0f;
      }
      break;
    case 4:  // UB_OGL
      for (uint32_t i = 0; i < a.size; i++) out[i] = p[i] / 255.0f;
      break;
    case 1:  // S1: normalized shorts
    case 5:  // S32K: shorts as they are
      for (uint32_t i = 0; i < a.size; i++) {
        int16_t v;
        std::memcpy(&v, p + 2 * i, 2);
        out[i] = a.type == 1 ? std::max(float(v) / 32767.0f, -1.0f) : float(v);
      }
      break;
    case 2:  // F
      std::memcpy(out, p, 4 * std::min(a.size, 4u));
      break;
    case 6: {  // CMP: 11-11-10 signed normalized
      uint32_t v;
      std::memcpy(&v, p, 4);
      const auto sx = [](uint32_t x, int bits) { return int32_t(x << (32 - bits)) >> (32 - bits); };
      out[0] = float(sx(v & 0x7FF, 11)) / 1023.0f;
      out[1] = float(sx((v >> 11) & 0x7FF, 11)) / 1023.0f;
      out[2] = float(sx(v >> 22, 10)) / 511.0f;
      break;
    }
    default:
      warn_once("vertex attribute type not supported");
      break;
  }
}

uint32_t attr_bytes(const Attr &a) {
  switch (a.type) {
    case 0: case 4: return (a.size + 3) & ~3u;
    case 1: case 5: return (2 * a.size + 3) & ~3u;
    case 6: return 4;
    default: return 4 * a.size;
  }
}

// Primitive -> list topology, and the vertex order that expands it.
VkPrimitiveTopology expand(uint32_t prim, uint32_t n, std::vector<uint32_t> *order) {
  order->clear();
  switch (prim) {
    case 1:
      for (uint32_t i = 0; i < n; i++) order->push_back(i);
      return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 2:
      for (uint32_t i = 0; i + 1 < n; i += 2) order->insert(order->end(), {i, i + 1});
      return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 3:
    case 4:
      for (uint32_t i = 0; i + 1 < n; i++) order->insert(order->end(), {i, i + 1});
      if (prim == 3 && n > 2) order->insert(order->end(), {n - 1, 0});
      return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 5:
      for (uint32_t i = 0; i + 2 < n; i += 3) order->insert(order->end(), {i, i + 1, i + 2});
      break;
    case 6:
      for (uint32_t i = 0; i + 2 < n; i++)
        if (i & 1) order->insert(order->end(), {i + 1, i, i + 2});
        else order->insert(order->end(), {i, i + 1, i + 2});
      break;
    case 7:
    case 10:
      for (uint32_t i = 1; i + 1 < n; i++) order->insert(order->end(), {0, i, i + 1});
      break;
    case 8:
      for (uint32_t i = 0; i + 3 < n; i += 4) order->insert(order->end(), {i, i + 1, i + 2, i, i + 2, i + 3});
      break;
    case 9:
      for (uint32_t i = 0; i + 3 < n; i += 2) order->insert(order->end(), {i, i + 1, i + 3, i, i + 3, i + 2});
      break;
    default:
      break;
  }
  return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// Writes the draw's vertices into the ring, each converted once, and the
// order that expands the primitive into a list as 32-bit indices after them.
// Indexed draws whose indices span a compact range convert that range;
// otherwise each source position gets its own vertex.
bool build_vertices(const KelvinState &s, VkPrimitiveTopology *topo, VkDeviceSize *off, VkDeviceSize *ioff,
                    uint32_t *count) {
  Attr attrs[16];
  bool enabled[16];
  uint32_t inline_stride = 0;
  for (uint32_t i = 0; i < 16; i++) {
    const uint32_t f = s.r(VERTEX_ARRAY_FORMAT + 4 * i);
    attrs[i] = {f & 0xF, (f >> 4) & 0xF, f >> 8, s.r(VERTEX_ARRAY_OFFSET + 4 * i) & 0x0FFFFFFFu};
    enabled[i] = attrs[i].size != 0;
    if (enabled[i] && !s.inline_data.empty()) {
      attrs[i].offset = inline_stride;
      inline_stride += attr_bytes(attrs[i]);
    }
  }
  // The source vertices, in order.
  static thread_local std::vector<uint32_t> src, order;
  src.clear();
  bool consecutive = true;  // src[j] == src[0] + j
  if (!s.inline_data.empty()) {
    if (!inline_stride) return false;
    const uint32_t n = uint32_t(s.inline_data.size() * 4 / inline_stride);
    src.resize(n);
    for (uint32_t i = 0; i < n; i++) src[i] = i;
  } else if (!s.indices.empty()) {
    src.assign(s.indices.begin(), s.indices.end());
    consecutive = false;
  } else {
    for (auto [first, n] : s.ranges) {
      if (!src.empty() && first != src.back() + 1) consecutive = false;
      for (uint32_t i = 0; i < n; i++) src.push_back(first + i);
    }
  }
  *topo = expand(s.primitive, uint32_t(src.size()), &order);
  if (order.empty()) return false;
  // Which vertices to convert: [base, base + nv) of the source numbering, or
  // (by_position) one per entry of src.
  uint32_t base = 0, nv = uint32_t(src.size());
  bool by_position = true;
  if (consecutive) {
    base = src[0];
  } else {
    const auto [lo, hi] = std::minmax_element(src.begin(), src.end());
    const uint64_t span = uint64_t(*hi) - *lo + 1;
    if (span <= std::max<uint64_t>(64, 2 * src.size())) {
      base = *lo;
      nv = uint32_t(span);
      by_position = false;
    }
  }
  if (consecutive) by_position = false;
  // Room for this draw's uniforms too, so they never flush the vertices away.
  const VkDeviceSize vbytes = VkDeviceSize(nv) * VERTEX_BYTES, ibytes = VkDeviceSize(order.size()) * 4;
  if (g.ring.used + vbytes + ibytes + 64 * 1024 > g.ring.size) flush_midframe();
  float *out = reinterpret_cast<float *>(alloc(g.ring, vbytes, 16, off));
  uint32_t *idx = out ? reinterpret_cast<uint32_t *>(alloc(g.ring, ibytes, 4, ioff)) : nullptr;
  if (!out || !idx) {
    warn_once("vertex ring full this frame");
    return false;
  }
  const uint8_t *inl = s.inline_data.empty() ? nullptr : reinterpret_cast<const uint8_t *>(s.inline_data.data());
  const size_t inl_bytes = s.inline_data.size() * 4;
  for (uint32_t k = 0; k < nv; k++) {
    const uint32_t v = by_position ? src[k] : base + k;
    float *o = out + size_t(k) * 64;
    for (uint32_t i = 0; i < 16; i++) {
      if (!enabled[i]) {
        std::memcpy(o + 4 * i, s.attr_default[i], 16);
        continue;
      }
      const Attr &a = attrs[i];
      const uint8_t *p;
      if (inl) {
        const size_t at = size_t(v) * inline_stride + a.offset;
        if (at + attr_bytes(a) > inl_bytes) return false;
        p = inl + at;
      } else {
        const uint64_t at = uint64_t(a.offset) + uint64_t(v) * a.stride;
        if (at + 16 > (128u << 20)) return false;
        p = uc2_mem + mem::KERNEL_WINDOW + at;
      }
      fetch(a, p, o + 4 * i);
    }
  }
  if (by_position) {
    std::memcpy(idx, order.data(), ibytes);
  } else {
    for (size_t k = 0; k < order.size(); k++) idx[k] = src[order[k]] - base;
  }
  *count = uint32_t(order.size());
  return true;
}

void set_viewport_scissor(const KelvinState &s) {
  const uint32_t uw = g.color->used_w, uh = g.color->used_h;
  VkViewport vp{0.0f, 0.0f, float(uw), float(uh), 0.0f, 1.0f};
  vkCmdSetViewport(g.cmd, 0, 1, &vp);
  // Window clip 0: the scissor (inclusive, surface units).
  const uint32_t wh = s.r(WINDOW_CLIP_H), wv = s.r(WINDOW_CLIP_V);
  int32_t x0 = int32_t(wh & 0xFFF), x1 = int32_t((wh >> 16) & 0xFFF) + 1;
  int32_t y0 = int32_t(wv & 0xFFF), y1 = int32_t((wv >> 16) & 0xFFF) + 1;
  if (x1 <= x0 || y1 <= y0) x0 = y0 = 0, x1 = y1 = 8192;
  x0 = int32_t(x0 * g.scale);
  y0 = int32_t(y0 * g.scale);
  x1 = std::min(int32_t(x1 * g.scale), int32_t(uw));
  y1 = std::min(int32_t(y1 * g.scale), int32_t(uh));
  VkRect2D sc{{x0, y0}, {uint32_t(std::max(1, x1 - x0)), uint32_t(std::max(1, y1 - y0))}};
  vkCmdSetScissor(g.cmd, 0, 1, &sc);
}

// UC2_DUMP_FRAMES=n,m,...: the shown surface of those frames to
// $UC2_DUMP_DIR (default .)/frame-N.ppm, for checking the renderer.
Buffer g_readback;

bool dump_this_frame() {
  static std::vector<uint64_t> &frames = *[] {
    auto *v = new std::vector<uint64_t>;
    if (const char *s = std::getenv("UC2_DUMP_FRAMES"))
      for (const char *p = s; *p;) {
        v->push_back(std::strtoull(p, const_cast<char **>(&p), 10));
        if (*p == ',') p++;
        else break;
      }
    return v;
  }();
  if (std::find(frames.begin(), frames.end(), g.frame) != frames.end()) return true;
  // UC2_DUMP_TIMES=s,...: the first frame after each of those seconds.
  static std::vector<double> &times = *[] {
    auto *v = new std::vector<double>;
    if (const char *s = std::getenv("UC2_DUMP_TIMES"))
      for (const char *p = s; *p;) {
        v->push_back(std::strtod(p, const_cast<char **>(&p)));
        if (*p == ',') p++;
        else break;
      }
    return v;
  }();
  static const auto start = std::chrono::steady_clock::now();
  const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  for (double &t : times)
    if (t >= 0 && now >= t) {
      t = -1;  // once
      return true;
    }
  return false;
}

// UC2_DUMP_RUN=s,n: n consecutive frames from the first after s seconds,
// copied on the GPU without waiting and written out once the run is over,
// so the capture doesn't slow the game down (frames show what a player sees).
struct RunCapture {
  double at = -1.0;
  long want = 0;
  std::vector<Buffer> bufs;
  std::vector<uint64_t> frame_of;
  uint32_t w = 0, h = 0;
  bool done = false;
};
RunCapture &run_capture() {
  static RunCapture &r = *[] {
    auto *c = new RunCapture;
    if (const char *s = std::getenv("UC2_DUMP_RUN")) {
      char *e = nullptr;
      c->at = std::strtod(s, &e);
      if (e && *e == ',') c->want = std::clamp(std::strtol(e + 1, nullptr, 10), 0l, 600l);
    }
    return c;
  }();
  return r;
}

// Records this frame's copy when a run is being captured; true when the run
// is complete (write_run then writes it).
bool record_run(const Image &im, uint32_t w, uint32_t h) {
  RunCapture &r = run_capture();
  if (r.done || r.want <= 0) return false;
  static const auto t0 = std::chrono::steady_clock::now();
  if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < r.at) return false;
  if (r.bufs.empty()) {
    r.w = w;
    r.h = h;
    r.bufs.resize(size_t(r.want));
    for (Buffer &b : r.bufs)
      if (!make_buffer(&b, VkDeviceSize(w) * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) {
        log("gpu: frame run capture: out of memory");
        r.done = true;
        return false;
      }
  }
  if (w != r.w || h != r.h) return false;
  const size_t i = r.frame_of.size();
  VkBufferImageCopy c{};
  c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  c.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(g.cmd, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.bufs[i].buf, 1, &c);
  r.frame_of.push_back(g.frame);
  return r.frame_of.size() == r.bufs.size();
}

void write_run() {
  RunCapture &r = run_capture();
  vkDeviceWaitIdle(g.vk->device);
  const char *dir = std::getenv("UC2_DUMP_DIR");
  for (size_t i = 0; i < r.bufs.size(); i++) {
    const std::string path = std::string(dir ? dir : ".") + "/frame-" + std::to_string(r.frame_of[i]) + ".ppm";
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) continue;
    std::fprintf(f, "P6\n%u %u\n255\n", r.w, r.h);
    std::vector<uint8_t> row(size_t(r.w) * 3);
    for (uint32_t y = 0; y < r.h; y++) {
      const uint8_t *p = r.bufs[i].map + size_t(y) * r.w * 4;
      for (uint32_t x = 0; x < r.w; x++) {
        row[3 * x] = p[4 * x + 2];
        row[3 * x + 1] = p[4 * x + 1];
        row[3 * x + 2] = p[4 * x];
      }
      std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
  }
  log("gpu: frame run of %zu frames (%llu-%llu) written", r.bufs.size(), (unsigned long long)r.frame_of.front(),
      (unsigned long long)r.frame_of.back());
  for (Buffer &b : r.bufs) {
    vkDestroyBuffer(g.vk->device, b.buf, nullptr);
    vkFreeMemory(g.vk->device, b.mem, nullptr);
  }
  r.bufs.clear();
  r.done = true;
}

void record_readback(const Image &im, uint32_t w, uint32_t h) {
  const VkDeviceSize need = VkDeviceSize(w) * h * 4;
  if (g_readback.size < need) {
    if (g_readback.buf) {
      vkDestroyBuffer(g.vk->device, g_readback.buf, nullptr);
      vkFreeMemory(g.vk->device, g_readback.mem, nullptr);
      g_readback = Buffer{};
    }
    if (!make_buffer(&g_readback, need, VK_BUFFER_USAGE_TRANSFER_DST_BIT)) return;
  }
  VkBufferImageCopy c{};
  c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  c.imageExtent = {w, h, 1};
  vkCmdCopyImageToBuffer(g.cmd, im.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_readback.buf, 1, &c);
}

void write_readback(uint32_t w, uint32_t h) {
  if (!g_readback.map) return;
  vkWaitForFences(g.vk->device, 1, &g.fence, VK_TRUE, UINT64_MAX);
  const char *dir = std::getenv("UC2_DUMP_DIR");
  const std::string path = std::string(dir ? dir : ".") + "/frame-" + std::to_string(g.frame) + ".ppm";
  FILE *f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  std::fprintf(f, "P6\n%u %u\n255\n", w, h);
  std::vector<uint8_t> row(size_t(w) * 3);
  for (uint32_t y = 0; y < h; y++) {
    const uint8_t *p = g_readback.map + size_t(y) * w * 4;
    for (uint32_t x = 0; x < w; x++) {
      row[3 * x] = p[4 * x + 2];
      row[3 * x + 1] = p[4 * x + 1];
      row[3 * x + 2] = p[4 * x];
    }
    std::fwrite(row.data(), 1, row.size(), f);
  }
  std::fclose(f);
  log("gpu: frame %llu written to %s", (unsigned long long)g.frame, path.c_str());
}

}  // namespace

float scale() { return g.scale; }

namespace {
void skip(const char *why) {
  g.skipped++;
  static std::unordered_map<std::string, uint64_t> &n = *new std::unordered_map<std::string, uint64_t>;
  const uint64_t c = ++n[why];
  if ((c & (c - 1)) == 0 && c >= 1 && c <= 4096) log("gpu: draw skipped (%s), %llu so far", why, (unsigned long long)c);
}
}  // namespace

// Ambient occlusion and bloom, once per frame, between the 3D scene and the
// HUD. A
// match frame (UC2_GPU_DRAWLOG) draws the scene to the full-size surface
// with a less-or-equal depth test, a few offscreen passes in between
// (reflections: no depth buffer), then its glow: the scene shrunk into small
// surfaces with the scene's depth buffer still bound and an always-passing
// depth test; then the HUD (always-passing as well, on the full-size
// surface). So the scene is over at the first draw to another surface that
// keeps the scene's depth buffer, tests always (or not at all), and comes
// after at least kSceneDraws draws that tested and wrote depth (since that
// buffer was last cleared, so a sky zone drawn first doesn't count). Menus
// have no such scene and get neither. True when it ran (rendering ended: the
// caller binds its targets again).
constexpr uint32_t kSceneDraws = 16;
constexpr uint32_t kDepthAlways = 0x207;

void note_scene_draw(const KelvinState &s, const Surface &sf) {
  if (!g.depth || !s.r(DEPTH_TEST_ENABLE) || !s.r(DEPTH_MASK)) return;
  if (sf.aspect_w < 640 || sf.aspect_h < 448) return;  // offscreen passes (reflections, shadows)
  if (g.scene_color != g.color->offset || g.scene_depth != g.depth->offset) {
    g.scene_color = g.color->offset;
    g.scene_depth = g.depth->offset;
    g.scene_draws = 0;
  }
  // The scene's size (the depth buffer is also bound to the glow's smaller
  // surfaces later, which changes its used size).
  g.scene_w = std::min(g.color->used_w, g.depth->used_w);
  g.scene_h = std::min(g.color->used_h, g.depth->used_h);
  g.scene_draws++;
}

// UC2_GPU_DRAWLOG=n: frame n's draws and clears, one line each (surfaces,
// size, depth test and write), for finding where its scene ends.
bool drawlog() {
  static const long n = std::getenv("UC2_GPU_DRAWLOG") ? std::atol(std::getenv("UC2_GPU_DRAWLOG")) : -1;
  return n >= 0 && g.frame == uint64_t(n);
}

bool scene_over(const KelvinState &s, const Surface &sf, uint64_t vs, uint32_t count) {
  note_scene_draw(s, sf);
  if (drawlog())
    log("gpu: drawlog: draw colour 0x%08x depth 0x%08x %ux%u ztest %u func 0x%x zwrite %u blend %u, program "
        "%016llx, %u vertices, scene draws %u",
        g.color ? g.color->offset : 0, g.depth ? g.depth->offset : 0, sf.aspect_w, sf.aspect_h,
        s.r(DEPTH_TEST_ENABLE), s.r(DEPTH_FUNC), s.r(DEPTH_MASK), s.r(BLEND_ENABLE), (unsigned long long)vs, count,
        g.scene_draws);
  const bool always = !s.r(DEPTH_TEST_ENABLE) || s.r(DEPTH_FUNC) == kDepthAlways;
  if (g.ao_done || g.scene_draws < kSceneDraws || !always || !g.color || !g.depth ||
      g.color->offset == g.scene_color || g.depth->offset != g.scene_depth)
    return false;
  const bool ao = g.depth_sampled && ssao::wanted(), glow = bloom::wanted();
  if (!ao && !glow) return false;
  g.ao_done = true;
  auto dt = g.depths.find(g.scene_depth);
  auto ct = g.colors.find(g.scene_color);
  if (dt == g.depths.end() || !dt->second.im.img || ct == g.colors.end() || !ct->second.im.img) return false;
  Target &d = dt->second, &c = ct->second;
  end_rendering();
  transition(g.cmd, c.im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  const uint32_t w = g.scene_w, h = g.scene_h;
  if (ao) {
    transition(g.cmd, d.im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    if (ssao::apply(*g.vk, g.cmd, d.im.view, c.im.view, w, h) && g.ao_frames++ == 0)
      log("gpu: ambient occlusion on the scene at 0x%08x (%ux%u), after %u scene draws", g.scene_color, w, h,
          g.scene_draws);
  }
  // Bloom after the occlusion (shaded corners don't glow), before the
  // game's own glow and the HUD.
  if (glow && bloom::apply(*g.vk, g.cmd, c.im.img, c.im.view, w, h) && g.bloom_frames++ == 0)
    log("gpu: bloom on the scene at 0x%08x (%ux%u)", g.scene_color, w, h);
  g.rendering_target_dirty = true;
  return true;
}

void draw(const KelvinState &s) {
  if (!init_once()) return;
  begin_frame();
  g.draws++;
  const Surface sf = surface_of(s);
  // Vertex program.
  const uint32_t mode = s.r(TRANSFORM_EXECUTION_MODE) & 3;
  if (mode != 2) {
    warn_once("fixed-function vertex processing is not supported yet");
    skip("fixed-function");
    return;
  }
  uint64_t vh = 0;
  const uint32_t start = s.r(TRANSFORM_PROGRAM_START);
  VkShaderModule vsm = VK_NULL_HANDLE;
  {
    // Programs are cached by their words; the GLSL is only built for new ones.
    uint64_t quick = 0xCBF29CE484222325ull;
    for (uint32_t slot = start; slot < VSH_SLOTS; slot++) {
      const uint32_t *in = s.program + slot * 4;
      quick = hash_bytes(in, 16) ^ (quick * 31);
      if (in[3] & 1) break;
    }
    auto it = g.vs.find(quick);
    if (it != g.vs.end()) {
      vsm = it->second;
    } else {
      vsm = cached_module('v', quick);
      if (!vsm) {
        const std::string src = vsh::to_glsl(s.program, start, &vh);
        vsm = src.empty() ? VK_NULL_HANDLE : compile(src, shaderc_vertex_shader, "vertex", 'v', quick);
      }
      if (vsm) save_vertex_source(quick, s.program, start);
      g.vs[quick] = vsm;
      if (std::getenv("UC2_GPU_DUMP_VSH")) log("gpu: vertex program at %u:\n%s", start, vsh::disassemble(s.program, start).c_str());
    }
    vh = quick;
  }
  if (!vsm) {
    skip("no vertex program");
    return;
  }
  VkPrimitiveTopology topo;
  VkDeviceSize voff = 0, ioff = 0;
  uint32_t count = 0;
  // Textures (uploads go to their own command buffer, so this comes before
  // rendering is (re)started).
  psh::TexKind kinds[4] = {};
  uint32_t tw[4] = {}, th[4] = {}, sign[4] = {};
  float cover[4][2];
  const Image *tex[4] = {};
  for (unsigned i = 0; i < 4; i++) tex[i] = texture_for(s, i, &kinds[i], &tw[i], &th[i], &sign[i], cover[i]);
  {  // UC2_TEXTURE_PACK_LOG=1: how the game draws with each replaced texture, once.
    static const bool pl = std::getenv("UC2_TEXTURE_PACK_LOG") != nullptr;
    static std::unordered_set<uint64_t> &seen = *new std::unordered_set<uint64_t>;
    if (pl)
      for (unsigned i = 0; i < 4; i++)
        if (g_stage_rep[i] &&
            seen.insert(g_stage_rep[i] ^ (uint64_t(s.r(ALPHA_TEST_ENABLE) ? 1 + (s.r(ALPHA_REF) & 0xFF) : 0) << 52) ^
                        (uint64_t(s.r(BLEND_ENABLE) ? s.r(BLEND_DFACTOR) & 0xFFFF : 0) << 36))
                .second)
          log("texpack: %s on stage %u: alpha test %u func 0x%x ref %u, blend %u (0x%x, 0x%x), combiners 0x%x, "
              "stage program 0x%x",
              texpack::id_name(g_stage_rep[i]).c_str(), i, s.r(ALPHA_TEST_ENABLE), s.r(ALPHA_FUNC),
              s.r(ALPHA_REF) & 0xFF, s.r(BLEND_ENABLE), s.r(BLEND_SFACTOR), s.r(BLEND_DFACTOR),
              s.r(0x1e60), s.r(0x1e70));
  }
  for (unsigned i = 0; i < 4; i++)
    if (!tex[i]) kinds[i] = psh::TexKind::None;
  if (!bind_targets(s, sf)) {
    skip("no surface");
    return;
  }
  const bool built = build_vertices(s, &topo, &voff, &ioff, &count);
  // A flush while building ended rendering: start it again.
  if (built && !g.rendering && !bind_targets(s, sf)) {
    skip("no surface");
    return;
  }
  if (!built) {
    static int detail = 0;
    if (detail++ < 6) {
      std::string a;
      char buf[64];
      for (uint32_t i = 0; i < 16; i++) {
        const uint32_t f = s.r(VERTEX_ARRAY_FORMAT + 4 * i);
        if ((f >> 4) & 0xF) {
          std::snprintf(buf, sizeof buf, " a%u=%x@%08x", i, f, s.r(VERTEX_ARRAY_OFFSET + 4 * i));
          a += buf;
        }
      }
      log("gpu: no vertices: prim %u, %zu indices, %zu ranges, %zu inline dwords;%s", s.primitive, s.indices.size(),
          s.ranges.size(), s.inline_data.size(), a.c_str());
    }
    skip("no vertices");
    return;
  }
  // Pixel shader.
  psh::Key pk = psh::make_key(s, kinds);
  for (unsigned i = 0; i < 4; i++) pk.sign[i] = uint8_t(tex[i] ? sign[i] : 0);
  const uint64_t ph = psh::hash(pk);
  VkShaderModule fsm;
  auto fit = g.fs.find(ph);
  if (fit != g.fs.end()) {
    fsm = fit->second;
  } else {
    fsm = cached_module('p', ph);
    if (!fsm) fsm = compile(psh::to_glsl(pk), shaderc_fragment_shader, "pixel", 'p', ph);
    if (fsm) save_pixel_source(ph, pk);
    g.fs[ph] = fsm;
    // UC2_GPU_PSH_LOG: the texture modes and combiner setup of each new pixel shader.
    static const bool psh_log = std::getenv("UC2_GPU_PSH_LOG") != nullptr;
    if (psh_log)
      log("gpu: pixel shader %016llx: modes %u %u %u %u, signed %x %x %x %x, other input 0x%08x, %u stages, "
          "final 0x%08x 0x%08x",
          (unsigned long long)ph, pk.stage_program & 0x1F, (pk.stage_program >> 5) & 0x1F,
          (pk.stage_program >> 10) & 0x1F, (pk.stage_program >> 15) & 0x1F, pk.sign[0], pk.sign[1], pk.sign[2],
          pk.sign[3], pk.other_input, pk.control & 0xFF,
          pk.final0, pk.final1);
  }
  if (!fsm) {
    skip("pixel shader");
    return;
  }
  PipeKey k{};
  k.vs = vh;
  k.fs = ph;
  k.topology = topo;
  k.blend_en = s.r(BLEND_ENABLE);
  k.sfactor = s.r(BLEND_SFACTOR);
  k.dfactor = s.r(BLEND_DFACTOR);
  k.equation = s.r(BLEND_EQUATION);
  k.color_mask = s.r(COLOR_MASK);
  k.has_depth = g.depth != nullptr;
  k.depth_en = s.r(DEPTH_TEST_ENABLE);
  k.depth_func = s.r(DEPTH_FUNC);
  k.depth_mask = s.r(DEPTH_MASK);
  k.stencil_en = s.r(STENCIL_TEST_ENABLE);
  k.stencil_func = s.r(STENCIL_FUNC);
  k.stencil_fail = s.r(STENCIL_OP_FAIL);
  k.stencil_zfail = s.r(STENCIL_OP_ZFAIL);
  k.stencil_zpass = s.r(STENCIL_OP_ZPASS);
  k.cull_en = s.r(CULL_FACE_ENABLE) && !std::getenv("UC2_NO_CULL");
  k.cull_face = s.r(CULL_FACE);
  k.front_face = s.r(FRONT_FACE);
  k.bias_en = s.r(POLY_OFFSET_FILL_ENABLE) && g.depth;
  if (std::getenv("UC2_CULL_FLIP")) k.front_face ^= 1;
  if (std::getenv("UC2_GPU_RAW")) {  // diagnostics: no tests, no blending, all channels
    k.blend_en = k.depth_en = k.stencil_en = k.cull_en = 0;
    k.color_mask = 0x01010101;
  }
  const VkPipeline pipe = pipeline(k, vsm, fsm);
  if (!pipe) {
    skip("pipeline");
    return;
  }
  // Uniforms.
  VkDeviceSize vs_off, ps_off;
  auto *vsu = reinterpret_cast<float *>(alloc(g.ring, 193 * 16, g.ubo_align, &vs_off));
  auto *psu = reinterpret_cast<psh::Uniforms *>(alloc(g.ring, sizeof(psh::Uniforms), g.ubo_align, &ps_off));
  if (!vsu || !psu) {
    skip("uniforms");
    return;
  }
  std::memcpy(vsu, s.constants, 192 * 16);
  if (std::getenv("UC2_GPU_DUMP_DRAW")) {
    static int n = 0;
    if (n++ < 12) {
      auto c4 = [&](int i) {
        char b[96];
        const float *f = reinterpret_cast<const float *>(s.constants) + 4 * i;
        std::snprintf(b, sizeof b, "c%d=(%g %g %g %g)", i, double(f[0]), double(f[1]), double(f[2]), double(f[3]));
        return std::string(b);
      };
      const float *v0 = reinterpret_cast<const float *>(g.ring.map + voff);
      log("gpu: draw %d prim %u n %u surf %ux%u z %g: %s %s %s %s %s %s v0=(%g %g %g %g)", n, s.primitive, count,
          sf.guest_w, sf.guest_h, double(sf.zmax), c4(2).c_str(), c4(3).c_str(), c4(4).c_str(), c4(5).c_str(),
          c4(58).c_str(), c4(59).c_str(), double(v0[0]), double(v0[1]), double(v0[2]), double(v0[3]));
    }
  }
  vsu[192 * 4 + 0] = float(sf.guest_w);
  vsu[192 * 4 + 1] = float(sf.guest_h);
  vsu[192 * 4 + 2] = sf.zmax;
  vsu[192 * 4 + 3] = 0.0f;
  psh::fill_uniforms(s, kinds, tw, th, psu);
  psu->depth[0] = sf.zmax;
  for (unsigned i = 0; i < 4; i++) {
    psu->tex_size[i][0] *= cover[i][0];
    psu->tex_size[i][1] *= cover[i][1];
  }
  // Descriptors.
  VkDescriptorBufferInfo bufs[2] = {{g.ring.buf, vs_off, 193 * 16}, {g.ring.buf, ps_off, sizeof(psh::Uniforms)}};
  VkDescriptorImageInfo imgs[4];
  VkWriteDescriptorSet w[6]{};
  for (uint32_t i = 0; i < 6; i++) {
    w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[i].dstBinding = i;
    w[i].descriptorCount = 1;
    if (i < 2) {
      w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
      w[i].pBufferInfo = &bufs[i];
    } else {
      const unsigned t = i - 2;
      const bool cube = kinds[t] == psh::TexKind::Cube, vol = kinds[t] == psh::TexKind::Tex3D;
      const Image *im = tex[t] ? tex[t] : cube ? &g.dummycube : vol ? &g.dummy3d : &g.dummy2d;
      imgs[t] = {sampler_for(s, t, im->levels), im->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      w[i].pImageInfo = &imgs[t];
    }
  }
  if (scene_over(s, sf, vh, count) && !bind_targets(s, sf)) {
    skip("no surface");
    return;
  }
  vkCmdBindPipeline(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
  g.push_descriptors(g.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g.layout, 0, 6, w);
  set_viewport_scissor(s);
  float bc[4];
  const uint32_t bcol = s.r(BLEND_COLOR);
  bc[0] = float((bcol >> 16) & 0xFF) / 255.0f;
  bc[1] = float((bcol >> 8) & 0xFF) / 255.0f;
  bc[2] = float(bcol & 0xFF) / 255.0f;
  bc[3] = float(bcol >> 24) / 255.0f;
  vkCmdSetBlendConstants(g.cmd, bc);
  vkCmdSetStencilReference(g.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.r(STENCIL_REF) & 0xFF);
  vkCmdSetStencilCompareMask(g.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.r(STENCIL_FUNC_MASK) & 0xFF);
  vkCmdSetStencilWriteMask(g.cmd, VK_STENCIL_FACE_FRONT_AND_BACK, s.r(STENCIL_MASK) & 0xFF);
  {
    float slope, units;
    const uint32_t a = s.r(POLYGON_OFFSET_SCALE), b = s.r(POLYGON_OFFSET_BIAS);
    std::memcpy(&slope, &a, 4);
    std::memcpy(&units, &b, 4);
    // The guest's units are steps of its depth buffer (1/zmax); the
    // renderer's are steps of a 24-bit mantissa near the far end, where most
    // of the scene's depth lies. A 16-bit guest buffer's step is 256 of those.
    units *= 16777216.0f / sf.zmax;
    vkCmdSetDepthBias(g.cmd, units, 0.0f, slope);
  }
  vkCmdBindVertexBuffers(g.cmd, 0, 1, &g.ring.buf, &voff);
  vkCmdBindIndexBuffer(g.cmd, g.ring.buf, ioff, VK_INDEX_TYPE_UINT32);
  const bool counted = g.zpass && g.queries && g.queries_used < R::QUERIES;
  const uint32_t q = g.queries_used;
  if (counted) {
    vkCmdBeginQuery(g.cmd, g.queries, q, g.vk->occlusion_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    g.queries_used++;
    g.counting.push_back(q);
  }
  vkCmdDrawIndexed(g.cmd, count, 1, 0, 0, 0);
  if (counted) vkCmdEndQuery(g.cmd, g.queries, q);
}

void zpass(bool on) { g.zpass = on; }

void clear_report() { g.counting.clear(); }

void collect_reports() {
  // Only while the flipped frame is the one in flight: once the next frame
  // has begun (same kick-off), begin_frame has resolved them and the fence
  // belongs to a frame not yet submitted.
  if (!g.vk || !g.reports_due || g.recording) return;
  g.reports_due = false;
  const auto t0 = std::chrono::steady_clock::now();
  vkWaitForFences(g.vk->device, 1, &g.fence, VK_TRUE, UINT64_MAX);
  g.collect_wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  g.collects++;
  resolve_reports();
}

bool report(uint32_t va) {
  // UC2_GPU_NO_VISIBILITY: every visibility test passes (diagnostics).
  static const bool off = std::getenv("UC2_GPU_NO_VISIBILITY") != nullptr;
  if (off || !init_once() || !g.queries) return false;
  // Visible until this test's own count is known (written when the frame
  // ends: flip). The game hands its test slots to different objects from
  // frame to frame, so an earlier count at this address is another object's;
  // answering with it made objects blink in and out.
  M32(va + 8) = 0x4000u;
  g.reports.push_back({va, g.counting});
  g.reports_total++;
  return true;
}

void clear(const KelvinState &s, uint32_t flags) {
  if (!init_once()) return;
  begin_frame();
  const Surface sf = surface_of(s);
  if (!bind_targets(s, sf)) return;
  VkClearAttachment att[2];
  uint32_t n = 0;
  if (flags & 0xF0) {
    const uint32_t c = s.r(COLOR_CLEAR_VALUE);
    VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}};
    a.clearValue.color.float32[0] = float((c >> 16) & 0xFF) / 255.0f;
    a.clearValue.color.float32[1] = float((c >> 8) & 0xFF) / 255.0f;
    a.clearValue.color.float32[2] = float(c & 0xFF) / 255.0f;
    a.clearValue.color.float32[3] = float(c >> 24) / 255.0f;
    att[n++] = a;
  }
  if (drawlog())
    log("gpu: drawlog: clear 0x%x colour 0x%08x depth 0x%08x", flags, g.color ? g.color->offset : 0,
        g.depth ? g.depth->offset : 0);
  if ((flags & 1) && g.depth && g.depth->offset == g.scene_depth) g.scene_draws = 0;
  if ((flags & 3) && g.depth) {
    const uint32_t z = s.r(ZSTENCIL_CLEAR_VALUE);
    const bool z16 = ((s.r(SURFACE_FORMAT) >> 4) & 0xF) == 1;
    VkClearAttachment a{};
    a.aspectMask = ((flags & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((flags & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    a.clearValue.depthStencil.depth = z16 ? float(z & 0xFFFF) / 65535.0f : float(z >> 8) / 16777215.0f;
    a.clearValue.depthStencil.stencil = z16 ? 0 : z & 0xFF;
    att[n++] = a;
  }
  if (!n) return;
  const uint32_t rh = s.r(CLEAR_RECT_H), rv = s.r(CLEAR_RECT_V);
  const uint32_t uw = g.color->used_w, uh = g.color->used_h;
  int32_t x0 = int32_t((rh & 0xFFFF) * g.scale), x1 = int32_t((((rh >> 16) & 0xFFFF) + 1) * g.scale);
  int32_t y0 = int32_t((rv & 0xFFFF) * g.scale), y1 = int32_t((((rv >> 16) & 0xFFFF) + 1) * g.scale);
  x1 = std::min(x1, int32_t(uw));
  y1 = std::min(y1, int32_t(uh));
  if (x1 <= x0 || y1 <= y0) return;
  // A clear of the whole (non-anti-aliased) size covers the whole surface.
  if (x0 == 0 && y0 == 0 && uint32_t(x1) >= uint32_t(sf.aspect_w * g.scale) && uint32_t(y1) >= uint32_t(sf.aspect_h * g.scale)) {
    x1 = int32_t(uw);
    y1 = int32_t(uh);
  }
  VkClearRect r{{{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}}, 0, 1};
  vkCmdClearAttachments(g.cmd, n, att, 1, &r);
}

void flip(const KelvinState &s) {
  if (!init_once()) return;
  begin_frame();
  if (g.frame % 600 == 300) save_pipeline_cache();  // new pipelines this session
  end_rendering();
  vkEndCommandBuffer(g.upload);
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &g.upload;
  vkQueueSubmit(g.vk->queue, 1, &si, VK_NULL_HANDLE);
  // UC2_GPU_FLIPLOG2=s: from s seconds, 40 flips in a row: which surface the
  // renderer would show, which is bound, and the CRTC scan-out address.
  if (const char *fl = std::getenv("UC2_GPU_FLIPLOG2")) {
    static const auto t0 = std::chrono::steady_clock::now();
    static int left = 40;
    if (left > 0 && std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() >= std::atof(fl)) {
      left--;
      log("gpu: flip %llu: last drawn 0x%08x, bound 0x%08x, CRTC start 0x%08x, shown %llu, dropped %llu, draws %llu",
          (unsigned long long)g.frame, g.color ? g.color->offset : 0, s.r(SURFACE_COLOR_OFFSET),
          M32(0xFD600800u), (unsigned long long)display::frames(), (unsigned long long)display::dropped(),
          (unsigned long long)g.draws);
    }
  }
  if (std::getenv("UC2_GPU_FLIPLOG") && g.frame < 2000 && g.frame % 100 == 0) {
    std::string t;
    for (auto &[off, tg] : g.colors) t += " " + std::to_string(off) + "(" + std::to_string(tg.im.w) + ")";
    log("gpu: flip %llu: bound colour 0x%08x, last drawn 0x%08x; surfaces:%s", (unsigned long long)g.frame,
        s.r(SURFACE_COLOR_OFFSET), g.color ? g.color->offset : 0, t.c_str());
  }
  // The surface just finished: the last one drawn to this frame (Direct3D
  // may already have bound the next back buffer), else the bound one, else
  // the one shown last time.
  Target *shown = g.color;
  if (!shown && g.colors.count(s.r(SURFACE_COLOR_OFFSET))) shown = &g.colors[s.r(SURFACE_COLOR_OFFSET)];
  if (!shown && g.colors.count(g.shown_offset)) shown = &g.colors[g.shown_offset];
  if (shown) g.shown_offset = shown->offset;
  if (shown && shown->im.img) {
    const Surface sf = surface_of(s);
    if (sf.aspect_w && sf.aspect_h) display::set_game_size(sf.aspect_w, sf.aspect_h);
    transition(g.cmd, shown->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    const bool dump = dump_this_frame();
    if (dump) record_readback(shown->im, shown->used_w, shown->used_h);
    const bool run_done = record_run(shown->im, shown->used_w, shown->used_h);
    display::present(g.cmd, shown->im.img, shown->im.view, shown->used_w, shown->used_h, shown->im.w,
                     shown->im.h, g.fence);
    if (dump) write_readback(shown->used_w, shown->used_h);
    if (run_done) write_run();
  } else {
    vkEndCommandBuffer(g.cmd);
    VkSubmitInfo s2{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    s2.commandBufferCount = 1;
    s2.pCommandBuffers = &g.cmd;
    vkQueueSubmit(g.vk->queue, 1, &s2, g.fence);
  }
  // The frame's visibility tests get their pixel counts before the game
  // starts its next frame (which is when it reads them): collect_reports,
  // after the flip's wait for the next frame slot, while the GPU draws.
  g.reports_due = !g.reports.empty();
  g.recording = false;
  g.color = g.depth = nullptr;
  g.ao_done = false;
  g.scene_draws = 0;
  g.frame++;
  if (g.frame % 600 == 1)
    log("gpu: frame %llu: %llu draws (%llu skipped, %llu mid-frame flushes), %zu programs, %zu pixel shaders, %zu pipelines, %zu textures",
        (unsigned long long)g.frame, (unsigned long long)g.draws, (unsigned long long)g.skipped, (unsigned long long)g.flushes, g.vs.size(),
        g.fs.size(), g.pipelines.size(), g.textures.size());
  if (g.frame % 600 == 1 && ssao::wanted()) {
    static uint64_t last = 0;
    log("gpu: ambient occlusion in %llu of the last 600 frames", (unsigned long long)(g.ao_frames - last));
    last = g.ao_frames;
  }
  if (g.frame % 600 == 1 && g.reports_total)
    log("gpu: visibility tests: %llu, %llu resolved, %llu of them hidden (%s counts)",
        (unsigned long long)g.reports_total, (unsigned long long)g.reports_resolved,
        (unsigned long long)g.reports_hidden, g.vk->occlusion_precise ? "pixel" : "any/none");
  if (g.frame % 600 == 1 && g.collects) {
    log("gpu: waited %.2f ms per frame for visibility results (%llu frames)", g.collect_wait_ms / double(g.collects),
        (unsigned long long)g.collects);
    g.collect_wait_ms = 0.0;
    g.collects = 0;
  }
}

// Brings the renderer up (device, shader cache) and with it builds every
// pipeline earlier sessions made, translating shaders again where this build
// has none saved; `progress` sees (done, total) as it goes.
bool precompile(void (*progress)(size_t done, size_t total), size_t *pipelines, size_t *vertex, size_t *pixel) {
  g.progress = progress;
  const bool ok = init_once();
  g.progress = nullptr;
  if (ok) save_pipeline_cache();
  if (pipelines) *pipelines = g.pipelines.size();
  if (vertex) *vertex = g.vs.size();
  if (pixel) *pixel = g.fs.size();
  return ok && !g.cache.empty();
}

}  // namespace uc2rt::gpu::render
