#include "config.h"
#include "gpu/display.h"

#include "gpu/gfx_settings.h"
#include "gpu/scaler.h"

#include "hw/apu.h"
#include "input/input.h"

// Vulkan structs are initialised the idiomatic way, {VK_STRUCTURE_TYPE_...}:
// the remaining fields are zero by design.
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <chrono>
#include <thread>
#include <string>
#include <vector>

namespace uc2rt::display {
namespace {

struct Vk {
  VkInstance instance = VK_NULL_HANDLE;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  uint32_t qfamily = 0;
  VkQueue queue = VK_NULL_HANDLE;
  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
  VkExtent2D extent{};
  std::vector<VkImage> images;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkSemaphore acquired = VK_NULL_HANDLE;
  std::vector<VkSemaphore> rendered;  // one per swapchain image
  VkFence fence = VK_NULL_HANDLE;
};

std::mutex &g_mu = *new std::mutex;  // the Vulkan queue and swapchain
SDL_Window *g_window = nullptr;
Vk g_vk;
bool g_headless = true;
std::atomic<bool> g_resized{false};
std::atomic<uint64_t> g_frames{0};
std::atomic<uint64_t> g_dropped{0};
std::atomic<double> g_refresh_hz{0.0};

void read_refresh() {
  const SDL_DisplayMode *m = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(g_window));
  const double hz = m ? double(m->refresh_rate) : 0.0;
  if (hz != g_refresh_hz.exchange(hz)) log("display: monitor refresh %.3f Hz", hz);
}

// When frames reach the screen (VK_KHR_present_wait): a thread waits for each
// present in turn and logs, every 600, how many came a refresh or more late.
bool g_present_wait = false;
std::atomic<uint64_t> g_present_id{0};
std::mutex g_sc_mu;  // the swapchain, while the waiter uses it

void present_waiter() {
  auto wait = reinterpret_cast<PFN_vkWaitForPresentKHR>(vkGetDeviceProcAddr(g_vk.device, "vkWaitForPresentKHR"));
  if (!wait) return;
  using clock = std::chrono::steady_clock;
  uint64_t id = 1, n = 0, late = 0;
  clock::time_point last{};
  double longest = 0.0;
  int timeouts = 0;
  for (;;) {
    if (g_present_id.load(std::memory_order_acquire) < id) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    VkResult r;
    {
      std::lock_guard<std::mutex> lk(g_sc_mu);
      r = wait(g_vk.device, g_vk.swapchain, id, 20'000'000);
    }
    if (r == VK_TIMEOUT) {
      // A present to a swapchain that was since replaced never completes.
      if (++timeouts >= 10) id = g_present_id.load(std::memory_order_acquire) + 1, last = {};
      continue;
    }
    timeouts = 0;
    const auto now = clock::now();
    if (r == VK_SUCCESS && last != clock::time_point{}) {
      const double ms = std::chrono::duration<double, std::milli>(now - last).count();
      const double hz = g_refresh_hz.load();
      if (ms > 1.5 * 1000.0 / (hz > 1.0 ? hz : 60.0)) late++;
      longest = std::max(longest, ms);
      if (++n % 600 == 0) {
        log("display: on screen: %llu of 600 frames a refresh or more late, longest %.1f ms",
            (unsigned long long)late, longest);
        late = 0;
        longest = 0.0;
      }
    }
    last = now;
    id++;
  }
}

void apply_window_mode(const std::string &mode) {
  const bool full = mode == "borderless" || mode == "fullscreen";
  if (mode == "fullscreen") {  // the desktop's own mode: no mode switch on X11
    SDL_SetWindowFullscreenMode(g_window, SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(g_window)));
  } else {
    SDL_SetWindowFullscreenMode(g_window, nullptr);  // borderless desktop fullscreen
  }
  SDL_SetWindowFullscreen(g_window, full);
  log("display: window mode %s", full ? mode.c_str() : "windowed");
}
uint32_t g_game_w = 640, g_game_h = 480;
VkContext g_ctx;
// The window's size in pixels (for the "auto" aspect, read on game threads).
std::atomic<uint32_t> g_win_w{0}, g_win_h{0};
// Full-screen movies are shown 4:3: the last movie opened, and when one last
// decoded a frame.
std::atomic<bool> g_movie_full{false};
std::atomic<int64_t> g_movie_decoded_ns{0};
int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool fail(const char *what) {
  log("display: %s; running headless", what);
  return false;
}

bool pick_device() {
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(g_vk.instance, &n, nullptr);
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(g_vk.instance, &n, devs.data());
  int best_score = -1;
  for (VkPhysicalDevice d : devs) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(d, &p);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(d, &qn, qs.data());
    for (uint32_t i = 0; i < qn; i++) {
      VkBool32 present = VK_FALSE;
      vkGetPhysicalDeviceSurfaceSupportKHR(d, i, g_vk.surface, &present);
      if (!(qs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
      const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
      if (score > best_score) {
        best_score = score;
        g_vk.phys = d;
        g_vk.qfamily = i;
      }
      break;
    }
  }
  if (g_vk.phys) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(g_vk.phys, &p);
    log("display: Vulkan device %s", p.deviceName);
  }
  return g_vk.phys != VK_NULL_HANDLE;
}

bool create_swapchain() {
  VkSurfaceCapabilitiesKHR caps;
  vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
  uint32_t nf = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, nullptr);
  std::vector<VkSurfaceFormatKHR> fmts(nf);
  vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts.data());
  VkSurfaceFormatKHR fmt = fmts.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}
                                        : fmts[0];
  for (const auto &f : fmts)
    if (f.format == VK_FORMAT_B8G8R8A8_UNORM) fmt = f;
  g_vk.format = fmt.format;
  if (caps.currentExtent.width != 0xFFFFFFFFu) {
    g_vk.extent = caps.currentExtent;
  } else {
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(g_window, &w, &h);
    g_vk.extent = {uint32_t(std::max(w, 1)), uint32_t(std::max(h, 1))};
  }
  if (g_vk.extent.width == 0 || g_vk.extent.height == 0) return false;  // minimized
  g_win_w = g_vk.extent.width;
  g_win_h = g_vk.extent.height;
  VkSwapchainCreateInfoKHR ci{};
  ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
  ci.surface = g_vk.surface;
  ci.minImageCount = std::max(caps.minImageCount, 3u);
  if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
  ci.imageFormat = fmt.format;
  ci.imageColorSpace = fmt.colorSpace;
  ci.imageExtent = g_vk.extent;
  ci.imageArrayLayers = 1;
  ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.preTransform = caps.currentTransform;
  ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  // The Display tab's VSync: on = FIFO (every frame shown, evenly paced),
  // mailbox (vsynced, newest frame wins), off = immediate (may tear). FIFO
  // when the driver lacks the one chosen. Either way acquire never waits
  // (see acquire()); the game itself is paced by its frame-rate limit.
  ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
  {
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, modes.data());
    auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
    const std::string &v = gpu::gfx_settings().vsync;
    if (v == "mailbox" && has(VK_PRESENT_MODE_MAILBOX_KHR)) ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
    if (v == "off") {
      if (has(VK_PRESENT_MODE_IMMEDIATE_KHR)) ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
      else if (has(VK_PRESENT_MODE_MAILBOX_KHR)) ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
    }
  }
  ci.clipped = VK_TRUE;
  ci.oldSwapchain = g_vk.swapchain;
  VkSwapchainKHR sc;
  std::lock_guard<std::mutex> sc_lk(g_sc_mu);
  if (vkCreateSwapchainKHR(g_vk.device, &ci, nullptr, &sc) != VK_SUCCESS) return false;
  if (g_vk.swapchain) vkDestroySwapchainKHR(g_vk.device, g_vk.swapchain, nullptr);
  g_vk.swapchain = sc;
  uint32_t ni = 0;
  vkGetSwapchainImagesKHR(g_vk.device, sc, &ni, nullptr);
  g_vk.images.resize(ni);
  vkGetSwapchainImagesKHR(g_vk.device, sc, &ni, g_vk.images.data());
  for (VkSemaphore s : g_vk.rendered) vkDestroySemaphore(g_vk.device, s, nullptr);
  g_vk.rendered.assign(ni, VK_NULL_HANDLE);
  VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
  for (auto &s : g_vk.rendered) vkCreateSemaphore(g_vk.device, &si, nullptr, &s);
  log("display: swapchain %ux%u, %u images", g_vk.extent.width, g_vk.extent.height, ni);
  return true;
}

bool init_vulkan() {
  Uint32 next = 0;
  const char *const *exts = SDL_Vulkan_GetInstanceExtensions(&next);
  if (!exts) return fail("no Vulkan instance extensions for this window system");
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "Unreal Championship 2 (uc2-native)";
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  ici.enabledExtensionCount = next;
  ici.ppEnabledExtensionNames = exts;
  if (vkCreateInstance(&ici, nullptr, &g_vk.instance) != VK_SUCCESS) return fail("vkCreateInstance failed");
  if (!SDL_Vulkan_CreateSurface(g_window, g_vk.instance, nullptr, &g_vk.surface))
    return fail("cannot create a Vulkan surface");
  if (!pick_device()) return fail("no Vulkan GPU can present to the window");
  const float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = g_vk.qfamily;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  // The renderer's needs: dynamic rendering (1.3), push descriptors, BC
  // (DXT) textures, depth clamp (the Xbox does not clip at the near plane).
  const char *dext[4] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
  uint32_t ndext = 2;
  {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> props(n);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, nullptr, &n, props.data());
    auto has = [&](const char *name) {
      for (const auto &p : props)
        if (!std::strcmp(p.extensionName, name)) return true;
      return false;
    };
    g_present_wait = has(VK_KHR_PRESENT_ID_EXTENSION_NAME) && has(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
    if (g_present_wait) {
      dext[ndext++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
      dext[ndext++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
    }
  }
  VkPhysicalDeviceFeatures have{};
  vkGetPhysicalDeviceFeatures(g_vk.phys, &have);
  VkPhysicalDeviceFeatures want{};
  want.textureCompressionBC = have.textureCompressionBC;
  want.depthClamp = have.depthClamp;
  want.fillModeNonSolid = have.fillModeNonSolid;
  want.samplerAnisotropy = have.samplerAnisotropy;
  want.occlusionQueryPrecise = have.occlusionQueryPrecise;
  g_ctx.occlusion_precise = have.occlusionQueryPrecise;
  g_ctx.anisotropy = have.samplerAnisotropy;
  g_ctx.depth_clamp = have.depthClamp;
  g_ctx.bc = have.textureCompressionBC;
  VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  f13.dynamicRendering = VK_TRUE;
  VkPhysicalDevicePresentWaitFeaturesKHR fpw{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
  VkPhysicalDevicePresentIdFeaturesKHR fpi{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, &fpw};
  if (g_present_wait) {
    VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fpi};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &q);
    g_present_wait = fpi.presentId && fpw.presentWait;
    if (g_present_wait) f13.pNext = &fpi;
  }
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
  f2.features = want;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.pNext = &f2;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  dci.enabledExtensionCount = g_present_wait ? ndext : 2;
  dci.ppEnabledExtensionNames = dext;
  if (vkCreateDevice(g_vk.phys, &dci, nullptr, &g_vk.device) != VK_SUCCESS) return fail("vkCreateDevice failed");
  vkGetDeviceQueue(g_vk.device, g_vk.qfamily, 0, &g_vk.queue);
  g_ctx.instance = g_vk.instance;
  g_ctx.phys = g_vk.phys;
  g_ctx.device = g_vk.device;
  g_ctx.queue = g_vk.queue;
  g_ctx.qfamily = g_vk.qfamily;
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = g_vk.qfamily;
  vkCreateCommandPool(g_vk.device, &pci, nullptr, &g_vk.pool);
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = g_vk.pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  vkAllocateCommandBuffers(g_vk.device, &cai, &g_vk.cmd);
  VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  vkCreateSemaphore(g_vk.device, &si, nullptr, &g_vk.acquired);
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
  vkCreateFence(g_vk.device, &fci, nullptr, &g_vk.fence);
  if (!create_swapchain()) return fail("cannot create the swapchain");
  if (g_present_wait) std::thread(present_waiter).detach();
  return true;
}

void barrier_on(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                VkAccessFlags dst, VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = src;
  b.dstAccessMask = dst;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

void barrier(VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
             VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = src;
  b.dstAccessMask = dst;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdPipelineBarrier(g_vk.cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

}  // namespace

bool init(const std::string &title, uint32_t width, uint32_t height, bool hidden) {
  const char *hl = std::getenv("UC2_HEADLESS");
  if (hl && *hl && *hl != '0') return fail("UC2_HEADLESS is set");
  if (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY")) return fail("no display");
  // The app is "uc2-native", as the launcher and the desktop entry
  // (scripts/install-art.sh): X11 WM_CLASS and the Wayland app id, so the
  // taskbar groups the game with the launcher under the menu's icon.
  SDL_SetAppMetadata("Unreal Championship 2", nullptr, "uc2-native");
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) return fail(SDL_GetError());
  g_window = SDL_CreateWindow(title.c_str(), int(width), int(height),
                              SDL_WINDOW_VULKAN | (hidden ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE));
  if (!g_window) return fail(SDL_GetError());
  // The title-bar icon: <data>/art/icon.bmp, made from the art the player
  // installs (never shipped); none, and the window keeps the default.
  {
    const std::string icon = config().data_dir + "/art/icon.bmp";
    if (SDL_Surface *s = SDL_LoadBMP(icon.c_str())) {
      SDL_SetWindowIcon(g_window, s);
      SDL_DestroySurface(s);
    }
  }
  if (!init_vulkan()) {
    SDL_DestroyWindow(g_window);
    g_window = nullptr;
    return false;
  }
  g_headless = false;
  if (hidden) return true;
  read_refresh();
  apply_window_mode(gpu::gfx_settings().mode);
  input::init();
  hw::apu::open_output();
  return true;
}

bool headless() { return g_headless; }

void run_events(bool (*done)()) {
  while (!done()) {
    if (g_headless) {
      ::usleep(20000);
      continue;
    }
    SDL_Event e;
    // Short waits: controllers are sampled here between events.
    while (SDL_WaitEventTimeout(&e, 4)) {
      input::pump(e);
      // The mouse aims while the window has focus; a click takes it back
      // after the focus moved away.
      if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
        SDL_SetWindowRelativeMouseMode(g_window, true);
      if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) SDL_SetWindowRelativeMouseMode(g_window, false);
      if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
        log("display: window closed: ending the run");
        log_close();
        std::fflush(nullptr);
        ::_exit(0);
      }
      if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) g_resized = true;
      if (e.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED) read_refresh();
      // Alt+Enter or F11: between fullscreen and a window.
      if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat &&
          (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)))) {
        const bool full = SDL_GetWindowFlags(g_window) & SDL_WINDOW_FULLSCREEN;
        apply_window_mode(full ? "windowed" : "borderless");
      }
    }
    input::refresh();
  }
}

double view_aspect() {
  constexpr double kNarrow = 4.0 / 3.0;
  if (g_game_w * 3 != g_game_h * 4) return kNarrow;  // only a 4:3 back buffer is widened
  if (g_movie_full && now_ns() - g_movie_decoded_ns < 250'000'000) return kNarrow;
  const std::string &a = gpu::gfx_settings().aspect;
  double r = kNarrow;
  if (a == "16:9") r = 16.0 / 9.0;
  else if (a == "16:10") r = 16.0 / 10.0;
  else if (a == "21:9") r = 21.0 / 9.0;
  else if (a == "32:9") r = 32.0 / 9.0;
  else if (a == "auto" && g_win_w && g_win_h) r = double(g_win_w) / double(g_win_h);
  return std::clamp(r, kNarrow, 32.0 / 9.0);
}

void note_movie_opened(bool full_screen) { g_movie_full = full_screen; }
void note_movie_decoded() { g_movie_decoded_ns = now_ns(); }

void set_game_size(uint32_t width, uint32_t height) {
  if (width == g_game_w && height == g_game_h) return;
  g_game_w = width;
  g_game_h = height;
  log("display: the game renders at %ux%u", width, height);
}

// The next swapchain image, without waiting: the emulated GPU's flip must
// never block on the host's display (a hidden or occluded window can hold
// FIFO images for good). false: no image now; the frame is dropped.
bool acquire(uint32_t *idx) {
  const VkResult r = vkAcquireNextImageKHR(g_vk.device, g_vk.swapchain, 0, g_vk.acquired, VK_NULL_HANDLE, idx);
  if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) return true;
  if (r == VK_ERROR_OUT_OF_DATE_KHR || r < 0) g_resized = true;
  return false;
}

void present_clear(uint32_t argb) {
  g_frames.fetch_add(1, std::memory_order_relaxed);
  if (g_headless) return;
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_resized.exchange(false)) {
    vkDeviceWaitIdle(g_vk.device);
    if (!create_swapchain()) return;
  }
  vkWaitForFences(g_vk.device, 1, &g_vk.fence, VK_TRUE, UINT64_MAX);
  uint32_t idx = 0;
  if (!acquire(&idx)) return;
  VkResult r;
  vkResetFences(g_vk.device, 1, &g_vk.fence);
  vkResetCommandBuffer(g_vk.cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkBeginCommandBuffer(g_vk.cmd, &bi);
  VkImage img = g_vk.images[idx];
  barrier(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkClearColorValue cv{};
  cv.float32[0] = float((argb >> 16) & 0xFF) / 255.0f;
  cv.float32[1] = float((argb >> 8) & 0xFF) / 255.0f;
  cv.float32[2] = float(argb & 0xFF) / 255.0f;
  cv.float32[3] = 1.0f;
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(g_vk.cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
  barrier(img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  vkEndCommandBuffer(g_vk.cmd);
  const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = 1;
  si.pWaitSemaphores = &g_vk.acquired;
  si.pWaitDstStageMask = &wait;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &g_vk.cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &g_vk.rendered[idx];
  vkQueueSubmit(g_vk.queue, 1, &si, g_vk.fence);
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &g_vk.rendered[idx];
  pi.swapchainCount = 1;
  pi.pSwapchains = &g_vk.swapchain;
  pi.pImageIndices = &idx;
  r = vkQueuePresentKHR(g_vk.queue, &pi);
  if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) g_resized = true;
}

const VkContext *vulkan() { return g_headless ? nullptr : &g_ctx; }

bool present(VkCommandBuffer cmd, VkImage image, VkImageView view, uint32_t w, uint32_t h, uint32_t iw, uint32_t ih,
             VkFence done) {
  g_frames.fetch_add(1, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lk(g_mu);
  auto submit_only = [&] {
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(g_vk.queue, 1, &si, done);
    return false;
  };
  if (g_resized.exchange(false)) {
    vkDeviceWaitIdle(g_vk.device);
    if (!create_swapchain()) return submit_only();
  }
  uint32_t idx = 0;
  if (!acquire(&idx)) {
    g_dropped.fetch_add(1, std::memory_order_relaxed);
    return submit_only();
  }
  VkResult r;
  VkImage dst = g_vk.images[idx];
  barrier_on(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
             VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkClearColorValue black{};
  VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
  barrier_on(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
             VK_PIPELINE_STAGE_TRANSFER_BIT);
  // Letterboxed to the window at the picture's shape: the game's own (4:3),
  // the widened view's (the game draws its 640x480 picture squeezed for it),
  // or the window's (stretch).
  const uint32_t ww = g_vk.extent.width, wh = g_vk.extent.height;
  const double aspect = gpu::gfx_settings().aspect == "stretch" ? double(ww) / double(wh)
                        : view_aspect() > 4.0 / 3.0 + 0.01 ? view_aspect()
                                                           : double(g_game_w) / double(g_game_h);
  uint32_t bw = ww, bh = uint32_t(ww / aspect);
  if (bh > wh) {
    bh = wh;
    bw = uint32_t(wh * aspect);
  }
  // The Graphics tab's scaling: integer scaling keeps whole multiples of the
  // rendered size (pixel-perfect, with a border); nearest and bilinear are a
  // blit; the other filters, anti-aliasing and sharpening run as compute
  // passes into an image of the final size (gpu/scaler.cpp).
  const gpu::GfxSettings &gs = gpu::gfx_settings();
  VkFilter filter = VK_FILTER_LINEAR;
  if (gs.upscaler == gpu::Upscaler::Integer) {
    const uint32_t k = std::min(ww / std::max(w, 1u), wh / std::max(h, 1u));
    if (k >= 1) {
      bw = w * k;
      bh = h * k;
    }
    filter = VK_FILTER_NEAREST;
  } else if (gs.upscaler == gpu::Upscaler::Nearest) {
    filter = VK_FILTER_NEAREST;
  }
  const int32_t bx = int32_t((ww - bw) / 2), by = int32_t((wh - bh) / 2);
  VkImage from = image;
  VkImageLayout from_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  uint32_t fw = w, fh = h;
  if (view && gs.upscaler != gpu::Upscaler::Integer && gpu::scaler::wanted(w, h, bw, bh)) {
    if (VkImage out = gpu::scaler::process(g_ctx, cmd, image, view, w, h, iw, ih, bw, bh)) {
      from = out;
      from_layout = VK_IMAGE_LAYOUT_GENERAL;
      fw = bw;
      fh = bh;
    }
  }
  VkImageBlit blit{};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.srcOffsets[1] = {int32_t(fw), int32_t(fh), 1};
  blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.dstOffsets[0] = {bx, by, 0};
  blit.dstOffsets[1] = {bx + int32_t(bw), by + int32_t(bh), 1};
  vkCmdBlitImage(cmd, from, from_layout, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                 fw == bw && fh == bh ? VK_FILTER_NEAREST : filter);
  barrier_on(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
             VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  vkEndCommandBuffer(cmd);
  const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = 1;
  si.pWaitSemaphores = &g_vk.acquired;
  si.pWaitDstStageMask = &wait;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &g_vk.rendered[idx];
  vkQueueSubmit(g_vk.queue, 1, &si, done);
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &g_vk.rendered[idx];
  pi.swapchainCount = 1;
  pi.pSwapchains = &g_vk.swapchain;
  pi.pImageIndices = &idx;
  const uint64_t pid = g_present_id.load(std::memory_order_relaxed) + 1;
  VkPresentIdKHR pidi{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &pid};
  if (g_present_wait) pi.pNext = &pidi;
  r = vkQueuePresentKHR(g_vk.queue, &pi);
  if (g_present_wait && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR)) g_present_id.store(pid, std::memory_order_release);
  if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) g_resized = true;
  return true;
}

uint64_t frames() { return g_frames.load(std::memory_order_relaxed); }

uint64_t dropped() { return g_dropped.load(std::memory_order_relaxed); }
double refresh_hz() { return g_refresh_hz.load(std::memory_order_relaxed); }

void window_size(uint32_t *width, uint32_t *height) {
  std::lock_guard<std::mutex> lk(g_mu);
  *width = g_vk.extent.width;
  *height = g_vk.extent.height;
}

void game_size(uint32_t *width, uint32_t *height) {
  *width = g_game_w;
  *height = g_game_h;
}

}  // namespace uc2rt::display
