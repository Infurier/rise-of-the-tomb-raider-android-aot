// winfg_presenter.cpp - Win-FG x2 frame-generation presenter hook (winfg-v1).
//
// Win-FG (https://github.com/The412Banner/win-fg, MIT, v0.3.0 fbc69ed;
// gfx/winfg/, model 3 only) is a Vulkan compute frame-generation engine: it
// records optical flow + synthesis into a host command buffer and never
// submits or presents itself. This file is the host presenter, shared by
// BOTH game libraries: libmain (DXVK 3.2.1, GIPA trampoline in
// gfx/dxvk_modern/hp_platform.cpp) and libmain19 (DXVK-Native 1.9, loader
// hook in gfx/dxvk/prepare.py). Hook mechanics (multi-instance tracking,
// probe-device adoption, loud gates, non-blocking extra acquire, fail-open
// presents) are our own SOTTR sibling presenter's, reworked for Win-FG:
// no Vulkan version bump, no synchronization2, no device feature
// augmentation (Win-FG SPIR-V is Vulkan 1.1 and this hook uses classic
// barriers only), single-flight command buffer because the engine scratch
// is global, and an owned RGBA8 generated image blitted to a spare
// swapchain image (swapchain STORAGE is never requested).
//
// ROTTR_WINFG=2 enables (launcher Graphics -> "Win-FG x2", default Off).
// Off is a pure pass-through in rottr_winfg_gipa: no tracking, no extra
// work, identical behaviour to before. Every failure path fails open: the
// real frame is presented normally and the reason is logged once, loudly.
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <android/log.h>
#include "framegen.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

// Log to logcat AND stderr: the exported diagnostic log captures stderr.log
// but its logcat tail is evicted by input spam on the test device.
#define WLOG(...) do { \
    __android_log_print(ANDROID_LOG_INFO, "ROTTRWinFG", __VA_ARGS__); \
    std::fprintf(stderr, "[WinFG] " __VA_ARGS__); \
    std::fprintf(stderr, "\n"); \
    std::fflush(stderr); \
  } while (0)

// HUD counters. input = real presents that reached the hook, output =
// successful downstream vkQueuePresentKHR calls (real + generated), so the
// HUD shift is measured, never arithmetic. state: 0 off/failed,
// 1 requested, 2 active (first generated frame actually presented).
std::atomic<uint64_t> g_input_total{0}, g_output_total{0};
std::atomic<int> g_state{0};

int g_enabled = -1;
bool enabled() {
  if (g_enabled < 0) {
    const char* e = std::getenv("ROTTR_WINFG");
    g_enabled = (e && std::atoi(e) == 2) ? 1 : 0;
    if (g_enabled) g_state.store(1);
    WLOG("winfg-v1 Win-FG x2 %s (ROTTR_WINFG=%s) model=3 alpha=0.50 single-flight=1",
         g_enabled ? "requested" : "off", (e && *e) ? e : "<unset>");
  }
  return g_enabled != 0;
}

// pNext structs DXVK 3.2.1 can chain (checked in pinned dxvk_presenter.cpp
// 83247ae: present id/id2, EXT present timings, swapchain-maintenance1
// fence + mode, incremental regions). Spelled locally with numeric sTypes
// so this file does not depend on the NDK header vintage.
constexpr VkStructureType kSTPresentTimingsEXT =
    static_cast<VkStructureType>(1000208003);
constexpr VkStructureType kSTPresentModesCreateKHR =
    static_cast<VkStructureType>(1000275002);
constexpr VkStructureType kSTPresentModeKHR =
    static_cast<VkStructureType>(1000275003);
struct ModesCreateInfo {  // VkSwapchainPresentModesCreateInfoKHR
  VkStructureType sType; const void* pNext;
  uint32_t presentModeCount; const VkPresentModeKHR* pPresentModes;
};
struct PresentModeInfo {  // VkSwapchainPresentModeInfoKHR
  VkStructureType sType; const void* pNext;
  uint32_t swapchainCount; const VkPresentModeKHR* pPresentModes;
};

struct State {
  std::mutex mu;
  PFN_vkGetInstanceProcAddr real_gipa = nullptr;
  PFN_vkGetDeviceProcAddr real_gdpa = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  // DXVK keeps several VkInstances alive at once (DXGI factory, D3D11
  // probe, ...) and destroys probe instances while the factory instance
  // lives on. Track every live instance, which instance owns each
  // physical/logical device, and entry points captured while live.
  std::unordered_map<VkInstance, uint32_t> instance_api;
  std::unordered_map<VkPhysicalDevice, VkInstance> phys_instance;
  std::unordered_map<VkDevice, VkInstance> device_instance;
  std::unordered_map<VkDevice, VkPhysicalDevice> device_phys;
  std::unordered_map<VkDevice, std::vector<uint32_t>> device_queue_families;
  std::unordered_map<std::string, PFN_vkVoidFunction> captured;
  VkInstance device_owner = VK_NULL_HANDLE;
  bool disabled = false;
  const char* disabled_reason = nullptr;
  uint64_t presents = 0;
  uint32_t gate_logged_mask = 0;
  bool pnext_logged = false;
  struct SwapInfo {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{0, 0};
    std::vector<VkImage> images;
    bool augmented = false;
  };
  std::unordered_map<VkSwapchainKHR, SwapInfo> swapchains;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{0, 0};
  std::vector<VkImage> images;
  bool augmented = false;

  std::unique_ptr<winfg::FrameGen> fg;
  winfg::InstanceDispatch idisp;
  winfg::DeviceDispatch ddisp;
  bool fg_tried = false;
  VkExtent2D fg_extent{0, 0};

  // Owned images: 2-slot real-frame history in the swapchain format
  // (swapchain images get re-rendered by DXVK) + one RGBA8 generated
  // image (the synth storage format), blitted NEAREST to the spare.
  VkImage hist[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkDeviceMemory hist_mem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkImageView hist_view[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkImage gen = VK_NULL_HANDLE;
  VkDeviceMemory gen_mem = VK_NULL_HANDLE;
  VkImageView gen_view = VK_NULL_HANDLE;
  bool hist_valid = false;
  uint64_t seq = 0;

  // Single flight: the engine scratch (descriptor sets, UBOs, GM SSBO,
  // flow images) is global, so the previous FG fence must be complete
  // before record() runs again. One command buffer, one fence.
  VkCommandPool pool = VK_NULL_HANDLE;
  uint32_t pool_family = UINT32_MAX;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  bool fence_pending = false;
  VkQueryPool queries = VK_NULL_HANDLE;
  float timestamp_period = 0;
  bool queries_written = false;
  double gpu_ms_ema = -1;
  // Binary semaphore ring: a present-wait semaphore is consumed by the
  // compositor asynchronously, so reuse only after many frames.
  static constexpr int kSems = 64;
  VkSemaphore sems[kSems] = {};
  int sem_idx = 0;
  std::unordered_map<VkQueue, uint32_t> queue_family;
  double interval_ema_ms = 0;   // real work interval, our sleep excluded
  double last_sleep_ms = 0;
  std::chrono::steady_clock::time_point last_present{};
  uint64_t generated = 0, skipped = 0, fallback = 0;
};
State g;

void disable_fg(const char* reason) {
  if (!g.disabled) WLOG("winfg-v1 disabled, game continues without FG: %s", reason);
  g.disabled = true;
  g.disabled_reason = reason;
  g_state.store(0);
}

bool is_global_fn(const char* name) {
  return !std::strcmp(name, "vkCreateInstance") ||
         !std::strcmp(name, "vkEnumerateInstanceVersion") ||
         !std::strcmp(name, "vkEnumerateInstanceExtensionProperties") ||
         !std::strcmp(name, "vkEnumerateInstanceLayerProperties") ||
         !std::strcmp(name, "vkGetInstanceProcAddr");
}
bool instance_live(VkInstance inst) { return inst && g.instance_api.count(inst); }
VkInstance any_live_instance() {
  if (instance_live(g.device_owner)) return g.device_owner;
  if (instance_live(g.instance)) return g.instance;
  for (auto& kv : g.instance_api) return kv.first;
  return VK_NULL_HANDLE;
}

template <typename T> T real_fn(const char* name, VkInstance prefer = VK_NULL_HANDLE) {
  if (!g.real_gipa) return nullptr;
  // Global entry points with a NULL instance only (querying through a
  // destroyed probe instance crashes in the vendor driver); non-global
  // ones through a LIVE instance (NULL returns NULL by spec), then the
  // pointer captured while an instance was live.
  if (is_global_fn(name))
    return reinterpret_cast<T>(g.real_gipa(VK_NULL_HANDLE, name));
  VkInstance candidates[3] = {prefer, g.device_owner, g.instance};
  for (VkInstance inst : candidates) {
    if (!instance_live(inst)) continue;
    if (auto f = g.real_gipa(inst, name)) {
      g.captured[name] = f;
      return reinterpret_cast<T>(f);
    }
  }
  for (auto& kv : g.instance_api) {
    if (auto f = g.real_gipa(kv.first, name)) {
      g.captured[name] = f;
      return reinterpret_cast<T>(f);
    }
  }
  auto it = g.captured.find(name);
  return it != g.captured.end() ? reinterpret_cast<T>(it->second) : nullptr;
}
template <typename T> T dev_fn(const char* name) {
  if (g.real_gdpa && g.device)
    if (auto f = g.real_gdpa(g.device, name)) return reinterpret_cast<T>(f);
  return real_fn<T>(name);
}
template <typename T> T dev_fn_for(VkDevice dev, const char* name) {
  if (g.real_gdpa && dev)
    if (auto f = g.real_gdpa(dev, name)) return reinterpret_cast<T>(f);
  auto it = g.device_instance.find(dev);
  return real_fn<T>(name, it != g.device_instance.end() ? it->second
                                                         : VK_NULL_HANDLE);
}

VkSemaphore next_sem() {
  VkSemaphore& s = g.sems[g.sem_idx];
  g.sem_idx = (g.sem_idx + 1) % State::kSems;
  if (!s) {
    VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (dev_fn<PFN_vkCreateSemaphore>("vkCreateSemaphore")(g.device, &ci, nullptr, &s) != VK_SUCCESS)
      return VK_NULL_HANDLE;
  }
  return s;
}

void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to,
             VkAccessFlags src, VkAccessFlags dst,
             VkPipelineStageFlags ss, VkPipelineStageFlags ds) {
  VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.oldLayout = from; b.newLayout = to;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b.srcAccessMask = src; b.dstAccessMask = dst;
  dev_fn<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(
      cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
}

bool make_image(VkFormat fmt, VkImageUsageFlags usage, VkImage* img,
                VkDeviceMemory* mem, VkImageView* view, const char* what) {
  auto get_mem_props = real_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(
      "vkGetPhysicalDeviceMemoryProperties", g.device_owner);
  if (!get_mem_props) return false;
  VkPhysicalDeviceMemoryProperties mp{};
  get_mem_props(g.phys, &mp);
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {g.extent.width, g.extent.height, 1};
  ci.mipLevels = 1; ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VkResult r = dev_fn<PFN_vkCreateImage>("vkCreateImage")(g.device, &ci, nullptr, img);
  if (r != VK_SUCCESS) { WLOG("%s: vkCreateImage failed (%d) format %d", what, int(r), int(fmt)); return false; }
  VkMemoryRequirements req{};
  dev_fn<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements")(g.device, *img, &req);
  uint32_t type = UINT32_MAX;
  for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
    if ((req.memoryTypeBits & (1u << t)) &&
        (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = t; break; }
  if (type == UINT32_MAX) { WLOG("%s: no device-local memory type", what); return false; }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size; ai.memoryTypeIndex = type;
  r = dev_fn<PFN_vkAllocateMemory>("vkAllocateMemory")(g.device, &ai, nullptr, mem);
  if (r != VK_SUCCESS) { WLOG("%s: vkAllocateMemory failed (%d)", what, int(r)); return false; }
  r = dev_fn<PFN_vkBindImageMemory>("vkBindImageMemory")(g.device, *img, *mem, 0);
  if (r != VK_SUCCESS) { WLOG("%s: vkBindImageMemory failed (%d)", what, int(r)); return false; }
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = *img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  r = dev_fn<PFN_vkCreateImageView>("vkCreateImageView")(g.device, &vi, nullptr, view);
  if (r != VK_SUCCESS) { WLOG("%s: vkCreateImageView failed (%d)", what, int(r)); return false; }
  return true;
}

bool make_owned() {
  if (g.hist[0] && g.gen) return true;
  for (int i = 0; i < 2; i++)
    if (!g.hist[i] && !make_image(g.format,
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            &g.hist[i], &g.hist_mem[i], &g.hist_view[i], "history"))
      return false;
  if (!g.gen && !make_image(VK_FORMAT_R8G8B8A8_UNORM,
          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
          &g.gen, &g.gen_mem, &g.gen_view, "generated"))
    return false;
  WLOG("owned images ready %ux%u swapchain format %d, generated RGBA8",
       g.extent.width, g.extent.height, int(g.format));
  return true;
}

void destroy_owned() {
  if (!g.device) return;
  auto dv = dev_fn<PFN_vkDestroyImageView>("vkDestroyImageView");
  auto di = dev_fn<PFN_vkDestroyImage>("vkDestroyImage");
  auto df = dev_fn<PFN_vkFreeMemory>("vkFreeMemory");
  auto one = [&](VkImage& i, VkDeviceMemory& m, VkImageView& v) {
    if (v && dv) dv(g.device, v, nullptr);
    if (i && di) di(g.device, i, nullptr);
    if (m && df) df(g.device, m, nullptr);
    i = VK_NULL_HANDLE; m = VK_NULL_HANDLE; v = VK_NULL_HANDLE;
  };
  for (int i = 0; i < 2; i++) one(g.hist[i], g.hist_mem[i], g.hist_view[i]);
  one(g.gen, g.gen_mem, g.gen_view);
  g.hist_valid = false;
}

void forget_device_state() {
  // Handles die with the device/instance; just forget them.
  g.fg.reset(); g.fg_tried = false; g.fg_extent = {0, 0};
  g.hist[0] = g.hist[1] = g.gen = VK_NULL_HANDLE;
  g.hist_mem[0] = g.hist_mem[1] = g.gen_mem = VK_NULL_HANDLE;
  g.hist_view[0] = g.hist_view[1] = g.gen_view = VK_NULL_HANDLE;
  g.pool = VK_NULL_HANDLE; g.pool_family = UINT32_MAX;
  g.cmd = VK_NULL_HANDLE; g.fence = VK_NULL_HANDLE; g.fence_pending = false;
  g.queries = VK_NULL_HANDLE; g.queries_written = false;
  std::memset(g.sems, 0, sizeof g.sems);
  g.hist_valid = false;
}

bool format_ok(VkFormat fmt, VkFormatFeatureFlags need, const char* what) {
  auto get = real_fn<PFN_vkGetPhysicalDeviceFormatProperties>(
      "vkGetPhysicalDeviceFormatProperties", g.device_owner);
  if (!get) return false;
  VkFormatProperties p{};
  get(g.phys, fmt, &p);
  bool ok = (p.optimalTilingFeatures & need) == need;
  WLOG("format gate %s (%d): optimal 0x%x need 0x%x -> %s", what, int(fmt),
       unsigned(p.optimalTilingFeatures), unsigned(need), ok ? "ok" : "MISSING");
  return ok;
}

bool ensure_fg(VkQueue queue) {
  if (g.fg && g.fg_extent.width == g.extent.width &&
      g.fg_extent.height == g.extent.height)
    return true;
  if (!g.fg) {
    if (g.fg_tried) return false;
    g.fg_tried = true;
    // Engine gates, loud: the synth writes RGBA8 storage and blits it out;
    // flow/luma are R32F + RGBA16F sampled (linear) and storage.
    const VkFormatFeatureFlags kFlow = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (g.format != VK_FORMAT_R8G8B8A8_UNORM &&
        g.format != VK_FORMAT_B8G8R8A8_UNORM) {
      WLOG("swapchain format %d is not 8-bit UNORM; Win-FG off", int(g.format));
      disable_fg("swapchain format not 8-bit UNORM");
      return false;
    }
    if (!format_ok(VK_FORMAT_R32_SFLOAT, kFlow, "R32F") ||
        !format_ok(VK_FORMAT_R16G16B16A16_SFLOAT,
                   kFlow | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                       VK_FORMAT_FEATURE_TRANSFER_DST_BIT, "RGBA16F") ||
        !format_ok(VK_FORMAT_R8G8B8A8_UNORM,
                   VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
                       VK_FORMAT_FEATURE_BLIT_SRC_BIT, "RGBA8") ||
        !format_ok(g.format, VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                 VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,
                   "swapchain")) {
      disable_fg("Vulkan format features missing");
      return false;
    }
    // Dispatch tables from the real driver entry points (never our wraps).
    g.idisp = winfg::InstanceDispatch{};
    g.idisp.GetInstanceProcAddr = g.real_gipa;
    g.idisp.GetPhysicalDeviceMemoryProperties =
        real_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(
            "vkGetPhysicalDeviceMemoryProperties", g.device_owner);
    g.idisp.GetPhysicalDeviceProperties =
        real_fn<PFN_vkGetPhysicalDeviceProperties>(
            "vkGetPhysicalDeviceProperties", g.device_owner);
    g.ddisp = winfg::DeviceDispatch{};
    auto& d = g.ddisp;
#define LOAD(field) d.field = dev_fn<PFN_vk##field>("vk" #field)
    LOAD(GetDeviceProcAddr); LOAD(QueueSubmit); LOAD(DeviceWaitIdle);
    LOAD(CreateImage); LOAD(DestroyImage); LOAD(CreateImageView);
    LOAD(DestroyImageView); LOAD(AllocateMemory); LOAD(FreeMemory);
    LOAD(BindImageMemory); LOAD(GetImageMemoryRequirements);
    LOAD(CreateBuffer); LOAD(DestroyBuffer); LOAD(GetBufferMemoryRequirements);
    LOAD(BindBufferMemory); LOAD(MapMemory); LOAD(UnmapMemory);
    LOAD(CreateSampler); LOAD(DestroySampler);
    LOAD(CreateShaderModule); LOAD(DestroyShaderModule);
    LOAD(CreateDescriptorSetLayout); LOAD(DestroyDescriptorSetLayout);
    LOAD(CreatePipelineLayout); LOAD(DestroyPipelineLayout);
    LOAD(CreateComputePipelines); LOAD(DestroyPipeline);
    LOAD(CreateDescriptorPool); LOAD(DestroyDescriptorPool);
    LOAD(ResetDescriptorPool); LOAD(AllocateDescriptorSets);
    LOAD(UpdateDescriptorSets); LOAD(CmdBindPipeline);
    LOAD(CmdBindDescriptorSets); LOAD(CmdDispatch); LOAD(CmdPipelineBarrier);
    LOAD(CmdCopyImage); LOAD(CmdClearColorImage);
#undef LOAD
    if (!g.idisp.GetPhysicalDeviceMemoryProperties || !d.CreateImage ||
        !d.CreateComputePipelines || !d.CmdDispatch || !d.DeviceWaitIdle) {
      disable_fg("engine dispatch unresolved");
      return false;
    }
    auto fg = std::make_unique<winfg::FrameGen>();
    winfg::Config cfg;
    cfg.enabled = true;
    cfg.model = 3;
    cfg.multiplier = 2;
    cfg.perfPreset = 1;   // Balanced: flow at 1/4 res (upstream default)
    fg->configure(cfg);
    if (!fg->init(&g.ddisp, &g.idisp, g.phys, g.device, g.pool_family, queue)) {
      disable_fg("Win-FG engine init failed");
      return false;
    }
    g.fg = std::move(fg);
  }
  if (!g.fg->onResize(g.extent, g.format)) {
    WLOG("Win-FG onResize %ux%u failed", g.extent.width, g.extent.height);
    disable_fg("Win-FG onResize failed");
    g.fg.reset();
    return false;
  }
  g.fg_extent = g.extent;
  WLOG("winfg-v1 ready %ux%u format %d x2 model=3 perf=balanced",
       g.extent.width, g.extent.height, int(g.format));
  return true;
}

bool ensure_cmd(VkQueue queue) {
  auto it = g.queue_family.find(queue);
  if (it == g.queue_family.end()) {
    auto fit = g.device_queue_families.find(g.device);
    if (fit == g.device_queue_families.end() || fit->second.empty()) {
      WLOG("ensure_cmd: present queue %p not registered, no device families",
           (void*)queue);
      return false;
    }
    WLOG("ensure_cmd: present queue %p not registered; assuming family %u",
         (void*)queue, fit->second[0]);
    g.queue_family[queue] = fit->second[0];
    it = g.queue_family.find(queue);
  }
  if (g.pool) return g.pool_family == it->second;
  VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  ci.queueFamilyIndex = it->second;
  if (dev_fn<PFN_vkCreateCommandPool>("vkCreateCommandPool")(
          g.device, &ci, nullptr, &g.pool) != VK_SUCCESS)
    return false;
  g.pool_family = it->second;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = g.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = 1;
  if (dev_fn<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(
          g.device, &ai, &g.cmd) != VK_SUCCESS)
    return false;
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  if (dev_fn<PFN_vkCreateFence>("vkCreateFence")(g.device, &fi, nullptr,
                                                 &g.fence) != VK_SUCCESS)
    return false;
  // GPU timestamps around the FG submission, only when the queue family
  // supports them; read back after the single-flight fence, never polled.
  if (auto get_props = real_fn<PFN_vkGetPhysicalDeviceProperties>(
          "vkGetPhysicalDeviceProperties", g.device_owner)) {
    VkPhysicalDeviceProperties p{};
    get_props(g.phys, &p);
    g.timestamp_period = p.limits.timestampPeriod;
  }
  if (auto get_fams = real_fn<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
          "vkGetPhysicalDeviceQueueFamilyProperties", g.device_owner)) {
    uint32_t n = 0;
    get_fams(g.phys, &n, nullptr);
    std::vector<VkQueueFamilyProperties> fams(n);
    get_fams(g.phys, &n, fams.data());
    if (g.pool_family < n && fams[g.pool_family].timestampValidBits &&
        g.timestamp_period > 0) {
      VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = 2;
      dev_fn<PFN_vkCreateQueryPool>("vkCreateQueryPool")(g.device, &qi,
                                                         nullptr, &g.queries);
    }
  }
  WLOG("command pool ready family %u timestamps %d", g.pool_family,
       g.queries ? 1 : 0);
  return true;
}

VkResult present_generated(VkQueue queue, uint32_t image_index,
                           VkSemaphore wait) {
  // Generated frames carry NO pNext: no present id (DXVK's ids stay a
  // gapless real-frame sequence), no timing target, no fence, no mode.
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = wait ? 1 : 0;
  pi.pWaitSemaphores = wait ? &wait : nullptr;
  pi.swapchainCount = 1;
  pi.pSwapchains = &g.swapchain;
  pi.pImageIndices = &image_index;
  auto fn = dev_fn<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
  VkResult r = fn ? fn(queue, &pi) : VK_ERROR_INITIALIZATION_FAILED;
  if (r >= 0) g_output_total.fetch_add(1);
  return r;
}

// Real present: DXVK's own chain, with two conservative edits restored
// right after the call. (1) A swapchain-maintenance1 mode struct would
// switch the swapchain back to DXVK's picked mode (MAILBOX drops the
// generated frame), so it reads FIFO for this call. (2) An EXT present
// timings target would hold the real frame to DXVK's own schedule and
// fight the FG pacing, so that one struct is unlinked for this call.
// Present id/id2, the maintenance1 fence and incremental regions pass
// through untouched.
VkResult present_real(VkQueue queue, const VkPresentInfoKHR* pi) {
  auto fn = dev_fn<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
  if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
  VkPresentInfoKHR copy = *pi;
  static const VkPresentModeKHR kFifo = VK_PRESENT_MODE_FIFO_KHR;
  PresentModeInfo* mode = nullptr;
  const VkPresentModeKHR* mode_saved = nullptr;
  void** timing_link = nullptr;
  void* timing_saved = nullptr;
  std::string types;
  void** link = const_cast<void**>(reinterpret_cast<const void* const*>(&copy.pNext));
  for (auto* p = const_cast<VkBaseOutStructure*>(
           static_cast<const VkBaseOutStructure*>(copy.pNext));
       p; p = p->pNext) {
    if (!g.pnext_logged) {
      char buf[32];
      std::snprintf(buf, sizeof buf, "%s%d", types.empty() ? "" : ",",
                    int(p->sType));
      types += buf;
    }
    if (p->sType == kSTPresentModeKHR) {
      mode = reinterpret_cast<PresentModeInfo*>(p);
      mode_saved = mode->pPresentModes;
      mode->pPresentModes = &kFifo;
    } else if (p->sType == kSTPresentTimingsEXT) {
      timing_link = link;
      timing_saved = p;
      *link = p->pNext;
      continue;  // link still points at the slot before the next struct
    }
    link = reinterpret_cast<void**>(&p->pNext);
  }
  if (!g.pnext_logged) {
    g.pnext_logged = true;
    WLOG("present pNext sTypes [%s] mode-struct %d timings-dropped %d",
         types.c_str(), mode ? 1 : 0, timing_link ? 1 : 0);
  }
  VkResult r = fn(queue, &copy);
  if (mode) mode->pPresentModes = mode_saved;
  if (timing_link) *timing_link = timing_saved;
  if (r >= 0) g_output_total.fetch_add(1);
  return r;
}

// ---- interposed entry points ------------------------------------------
// No instance/device augmentation at all: Win-FG needs Vulkan 1.1 compute
// and classic barriers, which both DXVK backends already provide. These
// wrappers only track handles.

VkResult VKAPI_CALL wrap_CreateInstance(const VkInstanceCreateInfo* ci,
                                        const VkAllocationCallbacks* alloc,
                                        VkInstance* out) {
  auto create = real_fn<PFN_vkCreateInstance>("vkCreateInstance");
  if (!create) { disable_fg("vkCreateInstance unresolved"); return VK_ERROR_INITIALIZATION_FAILED; }
  VkResult r = create(ci, alloc, out);
  if (r == VK_SUCCESS && out && *out) {
    uint32_t api = (ci && ci->pApplicationInfo) ? ci->pApplicationInfo->apiVersion
                                                : VK_API_VERSION_1_0;
    g.instance_api[*out] = api;
    g.instance = *out;
    WLOG("instance created api %u.%u (%zu live)", VK_API_VERSION_MAJOR(api),
         VK_API_VERSION_MINOR(api), g.instance_api.size());
  }
  return r;
}

VkResult VKAPI_CALL wrap_CreateDevice(VkPhysicalDevice phys,
                                      const VkDeviceCreateInfo* ci,
                                      const VkAllocationCallbacks* alloc,
                                      VkDevice* out) {
  VkInstance owner = VK_NULL_HANDLE;
  if (auto it = g.phys_instance.find(phys); it != g.phys_instance.end())
    owner = it->second;
  if (!instance_live(owner)) owner = any_live_instance();
  auto create = real_fn<PFN_vkCreateDevice>("vkCreateDevice", owner);
  if (!create) { disable_fg("vkCreateDevice unresolved"); return VK_ERROR_INITIALIZATION_FAILED; }
  VkResult r = create(phys, ci, alloc, out);
  if (r == VK_SUCCESS && out && *out) {
    g.phys = phys; g.device = *out;
    g.device_instance[*out] = owner;
    g.device_phys[*out] = phys;
    g.device_queue_families[*out].clear();
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++)
      g.device_queue_families[*out].push_back(ci->pQueueCreateInfos[i].queueFamilyIndex);
    g.device_owner = owner;
    if (instance_live(owner)) g.instance = owner;
    WLOG("device captured (%zu live instances)", g.instance_api.size());
  }
  return r;
}

void VKAPI_CALL wrap_GetDeviceQueue(VkDevice dev, uint32_t family,
                                    uint32_t index, VkQueue* out) {
  auto fn = dev_fn_for<PFN_vkGetDeviceQueue>(dev, "vkGetDeviceQueue");
  if (!fn) { if (out) *out = VK_NULL_HANDLE; return; }
  fn(dev, family, index, out);
  if (out && *out) g.queue_family[*out] = family;
}
void VKAPI_CALL wrap_GetDeviceQueue2(VkDevice dev, const VkDeviceQueueInfo2* info,
                                     VkQueue* out) {
  auto fn = dev_fn_for<PFN_vkGetDeviceQueue2>(dev, "vkGetDeviceQueue2");
  if (!fn) { if (out) *out = VK_NULL_HANDLE; return; }
  fn(dev, info, out);
  if (out && *out && info) g.queue_family[*out] = info->queueFamilyIndex;
}

VkResult VKAPI_CALL wrap_CreateSwapchainKHR(VkDevice dev,
                                            const VkSwapchainCreateInfoKHR* ci,
                                            const VkAllocationCallbacks* alloc,
                                            VkSwapchainKHR* out) {
  auto create_sc = dev_fn_for<PFN_vkCreateSwapchainKHR>(dev, "vkCreateSwapchainKHR");
  if (!create_sc) { disable_fg("vkCreateSwapchainKHR unresolved"); return VK_ERROR_INITIALIZATION_FAILED; }
  VkSwapchainCreateInfoKHR copy = *ci;
  bool augment = !g.disabled;
  // Query the surface instead of guessing: usage bits and image count are
  // clamped to what the driver actually grants.
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  if (auto it = g.device_phys.find(dev); it != g.device_phys.end()) phys = it->second;
  VkInstance owner = VK_NULL_HANDLE;
  if (auto it = g.device_instance.find(dev); it != g.device_instance.end()) owner = it->second;
  VkSurfaceCapabilitiesKHR caps{};
  bool have_caps = false, fifo_ok = false;
  if (phys) {
    if (auto get = real_fn<PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR>(
            "vkGetPhysicalDeviceSurfaceCapabilitiesKHR", owner))
      have_caps = get(phys, ci->surface, &caps) == VK_SUCCESS;
    if (auto get = real_fn<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>(
            "vkGetPhysicalDeviceSurfacePresentModesKHR", owner)) {
      uint32_t n = 0;
      get(phys, ci->surface, &n, nullptr);
      std::vector<VkPresentModeKHR> modes(n);
      get(phys, ci->surface, &n, modes.data());
      fifo_ok = std::find(modes.begin(), modes.end(),
                          VK_PRESENT_MODE_FIFO_KHR) != modes.end();
    }
  }
  const VkImageUsageFlags kNeed = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  if (augment && have_caps && (caps.supportedUsageFlags & kNeed) != kNeed) {
    WLOG("surface usage 0x%x lacks TRANSFER_SRC|DST; Win-FG off",
         unsigned(caps.supportedUsageFlags));
    disable_fg("surface usage lacks transfer bits");
    augment = false;
  }
  if (augment) {
    // +3 images (spare + headroom so DXVK's next acquire never starves),
    // clamped to the surface maximum; at least +1 or FG stays off.
    uint32_t want = ci->minImageCount + 3;
    if (have_caps && caps.maxImageCount)
      want = std::min(want, caps.maxImageCount);
    if (want < ci->minImageCount + 1) {
      WLOG("surface maxImageCount %u leaves no spare over %u; Win-FG off",
           caps.maxImageCount, ci->minImageCount);
      disable_fg("no spare swapchain image");
      augment = false;
    } else {
      copy.minImageCount = want;
      copy.imageUsage |= kNeed;  // never STORAGE/SAMPLED on the swapchain
      if (fifo_ok) copy.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
  }
  // A maintenance1 modes list would let DXVK switch modes later; narrow
  // it to FIFO for this call only, then restore DXVK's struct.
  ModesCreateInfo* modes = nullptr;
  uint32_t modes_count = 0;
  const VkPresentModeKHR* modes_saved = nullptr;
  static const VkPresentModeKHR kFifo = VK_PRESENT_MODE_FIFO_KHR;
  if (augment && fifo_ok)
    for (auto* p = const_cast<VkBaseOutStructure*>(
             static_cast<const VkBaseOutStructure*>(copy.pNext));
         p; p = p->pNext)
      if (p->sType == kSTPresentModesCreateKHR) {
        modes = reinterpret_cast<ModesCreateInfo*>(p);
        modes_count = modes->presentModeCount;
        modes_saved = modes->pPresentModes;
        modes->presentModeCount = 1;
        modes->pPresentModes = &kFifo;
      }
  VkResult r = create_sc(dev, augment ? &copy : ci, alloc, out);
  if (modes) { modes->presentModeCount = modes_count; modes->pPresentModes = modes_saved; }
  if (r != VK_SUCCESS && augment) {
    WLOG("augmented swapchain failed (%d); retrying original, Win-FG off", int(r));
    disable_fg("augmented swapchain failed");
    augment = false;
    r = create_sc(dev, ci, alloc, out);
  }
  if (r != VK_SUCCESS || !out || !*out) return r;
  std::lock_guard<std::mutex> lk(g.mu);
  if (dev == g.device) {
    destroy_owned();  // extent/format may have changed
  } else {
    WLOG("swapchain on different device than captured; adopting it");
    forget_device_state();
    g.device = dev;
    if (phys) g.phys = phys;
    if (instance_live(owner)) { g.device_owner = owner; g.instance = owner; }
  }
  g.swapchain = *out;
  g.format = ci->imageFormat;
  g.extent = ci->imageExtent;
  g.augmented = augment;
  g.swapchains[*out] = State::SwapInfo{dev, ci->imageFormat, ci->imageExtent, {}, augment};
  g.images.clear();
  g.hist_valid = false;
  WLOG("swapchain %ux%u format %d images>=%u (dxvk %u, max %u) fifo %d augmented %d",
       g.extent.width, g.extent.height, int(g.format),
       augment ? copy.minImageCount : ci->minImageCount, ci->minImageCount,
       have_caps ? caps.maxImageCount : 0, int(fifo_ok), int(augment));
  return r;
}

void VKAPI_CALL wrap_DestroySwapchainKHR(VkDevice dev, VkSwapchainKHR sc,
                                         const VkAllocationCallbacks* alloc) {
  {
    std::lock_guard<std::mutex> lk(g.mu);
    if (sc == g.swapchain) {
      g.images.clear();
      g.swapchain = VK_NULL_HANDLE;
      g.hist_valid = false;  // history never crosses a recreate
    }
    g.swapchains.erase(sc);
  }
  if (auto fn = dev_fn_for<PFN_vkDestroySwapchainKHR>(dev, "vkDestroySwapchainKHR"))
    fn(dev, sc, alloc);
}

VkResult VKAPI_CALL wrap_GetSwapchainImagesKHR(VkDevice dev, VkSwapchainKHR sc,
                                               uint32_t* count, VkImage* images) {
  auto get_images = dev_fn_for<PFN_vkGetSwapchainImagesKHR>(dev, "vkGetSwapchainImagesKHR");
  if (!get_images) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = get_images(dev, sc, count, images);
  if (r == VK_SUCCESS && images && count) {
    std::lock_guard<std::mutex> lk(g.mu);
    if (auto sit = g.swapchains.find(sc); sit != g.swapchains.end())
      sit->second.images.assign(images, images + *count);
    if (sc == g.swapchain) {
      g.images.assign(images, images + *count);
      WLOG("swapchain images: %u", *count);
    }
  }
  return r;
}

VkResult VKAPI_CALL wrap_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
  std::lock_guard<std::mutex> lk(g.mu);
  g_input_total.fetch_add(1);
  g.presents++;
  auto now = std::chrono::steady_clock::now();
  double raw_ms = 0;
  if (g.last_present.time_since_epoch().count()) {
    raw_ms = std::chrono::duration<double, std::milli>(now - g.last_present).count();
    // Work interval with our own pacing sleep removed, so the EMA cannot
    // feed back into a longer and longer sleep.
    double work = raw_ms - g.last_sleep_ms;
    if (work > 2 && work < 200)
      g.interval_ema_ms = g.interval_ema_ms ? g.interval_ema_ms * 0.8 + work * 0.2 : work;
    if (raw_ms > 500) g.hist_valid = false;  // pause/resume/loading cut
  }
  g.last_present = now;
  g.last_sleep_ms = 0;

  if (g.presents == 1)
    WLOG("first present: swapchain %p tracked %p images %zu disabled %d (%s)",
         pi && pi->swapchainCount ? (void*)pi->pSwapchains[0] : nullptr,
         (void*)g.swapchain, g.images.size(), int(g.disabled),
         g.disabled_reason ? g.disabled_reason : "-");
  // DXVK can create a second device/swapchain mid-boot; adopt the known
  // swapchain presents actually arrive on instead of failing open forever.
  if (pi && pi->swapchainCount == 1 && pi->pSwapchains[0] != g.swapchain) {
    auto sit = g.swapchains.find(pi->pSwapchains[0]);
    if (sit != g.swapchains.end() && !sit->second.images.empty()) {
      WLOG("present on untracked swapchain; adopting (%zu images)",
           sit->second.images.size());
      if (sit->second.device != g.device) {
        forget_device_state();
        g.device = sit->second.device;
        if (auto pit = g.device_phys.find(g.device); pit != g.device_phys.end())
          g.phys = pit->second;
        if (auto oit = g.device_instance.find(g.device); oit != g.device_instance.end()) {
          g.device_owner = oit->second;
          if (instance_live(oit->second)) g.instance = oit->second;
        }
      } else {
        destroy_owned();
      }
      g.swapchain = pi->pSwapchains[0];
      g.format = sit->second.format;
      g.extent = sit->second.extent;
      g.images = sit->second.images;
      g.augmented = sit->second.augmented;
      g.hist_valid = false;
    }
  }
  const char* gate = nullptr;
  int gate_bit = 0;
  if (g.disabled) { gate = g.disabled_reason ? g.disabled_reason : "disabled"; gate_bit = 1; }
  else if (!pi || pi->swapchainCount != 1) { gate = "present swapchainCount != 1"; gate_bit = 2; }
  else if (pi->pSwapchains[0] != g.swapchain) { gate = "present swapchain != tracked"; gate_bit = 4; }
  else if (!g.augmented) { gate = "swapchain not augmented"; gate_bit = 8; }
  else if (g.images.empty()) { gate = "no swapchain images tracked"; gate_bit = 16; }
  else if (pi->pImageIndices[0] >= g.images.size()) { gate = "image index out of range"; gate_bit = 32; }
  else if (!ensure_cmd(queue)) { gate = "ensure_cmd failed"; gate_bit = 64; }
  else if (!make_owned()) { gate = "owned images failed"; gate_bit = 128; }
  else if (!ensure_fg(queue)) { gate = "engine not ready"; gate_bit = 256; }
  if (gate) {
    g.fallback++;
    if (!(g.gate_logged_mask & uint32_t(gate_bit))) {
      g.gate_logged_mask |= uint32_t(gate_bit);
      WLOG("present gate: %s (presents %llu generated %llu) - FG NOT running",
           gate, (unsigned long long)g.presents,
           (unsigned long long)g.generated);
    }
    if (g.presents % 600 == 0)
      WLOG("summary presents %llu generated %llu skipped %llu fallback %llu gate %s",
           (unsigned long long)g.presents, (unsigned long long)g.generated,
           (unsigned long long)g.skipped, (unsigned long long)g.fallback, gate);
    return present_real(queue, pi);
  }

  // Single flight: previous FG submission complete before the global
  // engine scratch is touched again. Bounded; a stuck GPU skips FG for
  // this frame instead of hanging the present.
  if (g.fence_pending) {
    VkResult wr = dev_fn<PFN_vkWaitForFences>("vkWaitForFences")(
        g.device, 1, &g.fence, VK_TRUE, 1000000000ull);
    if (wr != VK_SUCCESS) {
      g.skipped++;
      g.hist_valid = false;
      WLOG("FG fence wait %d; skipping this frame", int(wr));
      return present_real(queue, pi);
    }
    g.fence_pending = false;
    if (g.queries && g.queries_written) {
      uint64_t ts[2] = {};
      if (dev_fn<PFN_vkGetQueryPoolResults>("vkGetQueryPoolResults")(
              g.device, g.queries, 0, 2, sizeof ts, ts, sizeof(uint64_t),
              VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0]) {
        double ms = double(ts[1] - ts[0]) * g.timestamp_period / 1e6;
        if (ms < 200) g.gpu_ms_ema = g.gpu_ms_ema < 0 ? ms : g.gpu_ms_ema * 0.8 + ms * 0.2;
      }
      g.queries_written = false;
    }
  }

  const uint32_t real_idx = pi->pImageIndices[0];
  const int cur_slot = int(g.seq % 2);
  const int prev_slot = 1 - cur_slot;
  const bool have_prev = g.hist_valid;

  // Spare image for the generated frame, non-blocking. None free means
  // copy-only this frame (history stays fresh), never a stall.
  uint32_t extra_idx = 0;
  VkSemaphore extra_acquire = VK_NULL_HANDLE;
  bool have_extra = false;
  if (have_prev) {
    extra_acquire = next_sem();
    VkResult ar = dev_fn<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR")(
        g.device, g.swapchain, 0, extra_acquire, VK_NULL_HANDLE, &extra_idx);
    have_extra = (ar == VK_SUCCESS || ar == VK_SUBOPTIMAL_KHR);
    if (!have_extra) g.skipped++;
  }

  VkCommandBuffer cmd = g.cmd;
  dev_fn<PFN_vkResetFences>("vkResetFences")(g.device, 1, &g.fence);
  dev_fn<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  dev_fn<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(cmd, &bi);
  if (g.queries) {
    dev_fn<PFN_vkCmdResetQueryPool>("vkCmdResetQueryPool")(cmd, g.queries, 0, 2);
    dev_fn<PFN_vkCmdWriteTimestamp>("vkCmdWriteTimestamp")(
        cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g.queries, 0);
  }

  // Real frame into history; swapchain image back to PRESENT_SRC.
  VkImage real_img = g.images[real_idx];
  barrier(cmd, real_img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT,
          VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT);
  barrier(cmd, g.hist[cur_slot], VK_IMAGE_LAYOUT_UNDEFINED,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {g.extent.width, g.extent.height, 1};
  dev_fn<PFN_vkCmdCopyImage>("vkCmdCopyImage")(
      cmd, real_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      g.hist[cur_slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  barrier(cmd, real_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT,
          VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  barrier(cmd, g.hist[cur_slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
          VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

  bool gen_ok = false;
  if (have_prev && have_extra) {
    barrier(cmd, g.gen, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
            VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    // alpha 0.5: the generated frame is presented one half interval
    // before the real one, so it should depict the temporal midpoint.
    gen_ok = g.fg->record(cmd, g.hist_view[prev_slot], g.hist_view[cur_slot],
                          g.gen_view, 0.5f, 0);
    if (!gen_ok) disable_fg("Win-FG record failed");
    barrier(cmd, g.gen, VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    barrier(cmd, g.images[extra_idx], VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (gen_ok) {
      VkImageBlit blit{};
      blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      blit.srcOffsets[1] = {int32_t(g.extent.width), int32_t(g.extent.height), 1};
      blit.dstOffsets[1] = {int32_t(g.extent.width), int32_t(g.extent.height), 1};
      dev_fn<PFN_vkCmdBlitImage>("vkCmdBlitImage")(
          cmd, g.gen, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          g.images[extra_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
          VK_FILTER_NEAREST);
    } else {
      // Acquired spare must go back with real content, never garbage.
      dev_fn<PFN_vkCmdCopyImage>("vkCmdCopyImage")(
          cmd, g.hist[cur_slot], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          g.images[extra_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }
    barrier(cmd, g.images[extra_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  }
  if (g.queries) {
    dev_fn<PFN_vkCmdWriteTimestamp>("vkCmdWriteTimestamp")(
        cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g.queries, 1);
    g.queries_written = true;
  }
  dev_fn<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd);

  std::vector<VkSemaphore> waits(pi->pWaitSemaphores,
                                 pi->pWaitSemaphores + pi->waitSemaphoreCount);
  if (have_extra) waits.push_back(extra_acquire);
  std::vector<VkPipelineStageFlags> wait_stages(
      waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  VkSemaphore sig_gen = have_extra ? next_sem() : VK_NULL_HANDLE;
  VkSemaphore sig_real = next_sem();
  VkSemaphore signals[2] = {sig_gen, sig_real};
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = uint32_t(waits.size());
  si.pWaitSemaphores = waits.empty() ? nullptr : waits.data();
  si.pWaitDstStageMask = wait_stages.empty() ? nullptr : wait_stages.data();
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  si.signalSemaphoreCount = have_extra ? 2 : 1;
  si.pSignalSemaphores = have_extra ? signals : &sig_real;
  VkResult sr = dev_fn<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &si, g.fence);
  g.seq++;
  g.hist_valid = true;
  if (sr != VK_SUCCESS) {
    WLOG("FG submit failed (%d); disabling", int(sr));
    disable_fg("FG submit failed");
    g.fence_pending = false;
    if (have_extra) present_generated(queue, extra_idx, extra_acquire);
    VkPresentInfoKHR rp = *pi;
    rp.waitSemaphoreCount = 0; rp.pWaitSemaphores = nullptr;
    return present_real(queue, &rp);
  }
  g.fence_pending = true;

  if (have_extra) {
    VkResult gr = present_generated(queue, extra_idx, sig_gen);
    if (gen_ok && gr >= 0) {
      g.generated++;
      if (g_state.load() != 2) {
        g_state.store(2);
        WLOG("winfg-v1 ACTIVE first generated frame presented %ux%u",
             g.extent.width, g.extent.height);
      }
      // Cadence pacing: hold the real present about half a work interval
      // after the generated one so the pair lands evenly instead of
      // back-to-back. Bounded, and skipped when this frame already ran
      // long (raw interval well over the EMA: a hitch must not be made
      // longer). FIFO + the raised refresh rate do the rest.
      double pace = g.interval_ema_ms > 0
          ? std::min(g.interval_ema_ms * 0.5, 20.0) : 0;
      if (raw_ms > 0 && g.interval_ema_ms > 0 &&
          raw_ms > g.interval_ema_ms * 1.6 + 10)
        pace = 0;
      if (pace > 0.5) {
        auto t0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(
            std::chrono::duration<double, std::milli>(pace));
        g.last_sleep_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
      }
    }
  }
  VkPresentInfoKHR rp = *pi;
  rp.waitSemaphoreCount = 1;
  rp.pWaitSemaphores = &sig_real;
  VkResult r = present_real(queue, &rp);
  if (g.presents % 600 == 0)
    WLOG("winfg-v1 summary presents %llu generated %llu skipped %llu fallback %llu "
         "input %llu output %llu work %.1fms sleep %.1fms gpu %.2fms",
         (unsigned long long)g.presents, (unsigned long long)g.generated,
         (unsigned long long)g.skipped, (unsigned long long)g.fallback,
         (unsigned long long)g_input_total.load(),
         (unsigned long long)g_output_total.load(), g.interval_ema_ms,
         g.last_sleep_ms, g.gpu_ms_ema);
  return r;
}

void VKAPI_CALL wrap_DestroyDevice(VkDevice dev, const VkAllocationCallbacks* alloc) {
  auto fn = dev_fn_for<PFN_vkDestroyDevice>(dev, "vkDestroyDevice");
  {
    std::lock_guard<std::mutex> lk(g.mu);
    if (dev == g.device) {
      if (g.fg) g.fg->destroy();
      destroy_owned();
      forget_device_state();
      g.device = VK_NULL_HANDLE;
      g.device_owner = VK_NULL_HANDLE;
      g.swapchain = VK_NULL_HANDLE;
      g.images.clear();
      g.queue_family.clear();
    }
    g.device_instance.erase(dev);
    g.device_phys.erase(dev);
    g.device_queue_families.erase(dev);
  }
  if (fn) fn(dev, alloc);
}

void VKAPI_CALL wrap_DestroyInstance(VkInstance inst, const VkAllocationCallbacks* alloc) {
  auto fn = real_fn<PFN_vkDestroyInstance>("vkDestroyInstance", inst);
  if (inst) {
    std::lock_guard<std::mutex> lk(g.mu);
    bool owns_device = (inst == g.device_owner);
    g.instance_api.erase(inst);
    for (auto it = g.phys_instance.begin(); it != g.phys_instance.end();) {
      if (it->second == inst) it = g.phys_instance.erase(it);
      else ++it;
    }
    if (owns_device) {
      forget_device_state();
      g.device = VK_NULL_HANDLE;
      g.device_owner = VK_NULL_HANDLE;
      g.phys = VK_NULL_HANDLE;
      g.swapchain = VK_NULL_HANDLE;
      g.images.clear();
      g.queue_family.clear();
    }
    if (g.instance == inst) g.instance = any_live_instance();
  }
  if (fn) fn(inst, alloc);
}

VkResult VKAPI_CALL wrap_EnumeratePhysicalDevices(VkInstance inst, uint32_t* count,
                                                  VkPhysicalDevice* devices) {
  auto fn = real_fn<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices", inst);
  if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = fn(inst, count, devices);
  if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && devices && count)
    for (uint32_t i = 0; i < *count; i++) g.phys_instance[devices[i]] = inst;
  return r;
}

VkResult VKAPI_CALL wrap_EnumeratePhysicalDeviceGroups(
    VkInstance inst, uint32_t* count, VkPhysicalDeviceGroupProperties* groups) {
  auto fn = real_fn<PFN_vkEnumeratePhysicalDeviceGroups>(
      "vkEnumeratePhysicalDeviceGroups", inst);
  if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = fn(inst, count, groups);
  if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && groups && count)
    for (uint32_t i = 0; i < *count; i++)
      for (uint32_t j = 0; j < groups[i].physicalDeviceCount; j++)
        g.phys_instance[groups[i].physicalDevices[j]] = inst;
  return r;
}

PFN_vkVoidFunction lookup(const char* name) {
  if (!name) return nullptr;
  if (!std::strcmp(name, "vkCreateInstance")) return PFN_vkVoidFunction(wrap_CreateInstance);
  if (!std::strcmp(name, "vkDestroyInstance")) return PFN_vkVoidFunction(wrap_DestroyInstance);
  if (!std::strcmp(name, "vkCreateDevice")) return PFN_vkVoidFunction(wrap_CreateDevice);
  if (!std::strcmp(name, "vkEnumeratePhysicalDevices")) return PFN_vkVoidFunction(wrap_EnumeratePhysicalDevices);
  if (!std::strcmp(name, "vkEnumeratePhysicalDeviceGroups")) return PFN_vkVoidFunction(wrap_EnumeratePhysicalDeviceGroups);
  if (!std::strcmp(name, "vkEnumeratePhysicalDeviceGroupsKHR")) return PFN_vkVoidFunction(wrap_EnumeratePhysicalDeviceGroups);
  if (!std::strcmp(name, "vkDestroyDevice")) return PFN_vkVoidFunction(wrap_DestroyDevice);
  if (!std::strcmp(name, "vkGetDeviceQueue")) return PFN_vkVoidFunction(wrap_GetDeviceQueue);
  if (!std::strcmp(name, "vkGetDeviceQueue2")) return PFN_vkVoidFunction(wrap_GetDeviceQueue2);
  if (!std::strcmp(name, "vkCreateSwapchainKHR")) return PFN_vkVoidFunction(wrap_CreateSwapchainKHR);
  if (!std::strcmp(name, "vkDestroySwapchainKHR")) return PFN_vkVoidFunction(wrap_DestroySwapchainKHR);
  if (!std::strcmp(name, "vkGetSwapchainImagesKHR")) return PFN_vkVoidFunction(wrap_GetSwapchainImagesKHR);
  if (!std::strcmp(name, "vkQueuePresentKHR")) return PFN_vkVoidFunction(wrap_QueuePresentKHR);
  return nullptr;
}

PFN_vkVoidFunction VKAPI_CALL wrap_GetDeviceProcAddr(VkDevice dev, const char* name) {
  if (auto f = lookup(name)) return f;
  if (!std::strcmp(name, "vkGetDeviceProcAddr"))
    return PFN_vkVoidFunction(wrap_GetDeviceProcAddr);
  return g.real_gdpa ? g.real_gdpa(dev, name) : nullptr;
}

}  // namespace

extern "C" PFN_vkVoidFunction rottr_winfg_gipa(void* real_gipa, VkInstance inst,
                                               const char* name) {
  auto real = reinterpret_cast<PFN_vkGetInstanceProcAddr>(real_gipa);
  if (!enabled() || !name || !real) return real ? real(inst, name) : nullptr;
  if (!g.real_gipa) g.real_gipa = real;
  if (inst) {
    if (!g.instance_api.count(inst)) g.instance_api[inst] = 0;
    if (!instance_live(g.instance)) g.instance = inst;
    if (auto rp = real(inst, name)) g.captured[name] = rp;
  }
  if (!std::strcmp(name, "vkGetDeviceProcAddr")) {
    if (!g.real_gdpa && inst)
      g.real_gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
          real(inst, "vkGetDeviceProcAddr"));
    return PFN_vkVoidFunction(wrap_GetDeviceProcAddr);
  }
  if (!std::strcmp(name, "vkGetInstanceProcAddr"))
    return PFN_vkVoidFunction(+[](VkInstance i, const char* n) -> PFN_vkVoidFunction {
      return rottr_winfg_gipa(reinterpret_cast<void*>(g.real_gipa), i, n);
    });
  if (auto f = lookup(name)) return f;
  return real(inst, name);
}

extern "C" void rottr_winfg_stats(uint64_t* input, uint64_t* output, int* state) {
  if (input) *input = g_input_total.load(std::memory_order_relaxed);
  if (output) *output = g_output_total.load(std::memory_order_relaxed);
  if (state) *state = g_state.load(std::memory_order_relaxed);
}
#else
extern "C" void* rottr_winfg_gipa(void* real_gipa, void* inst, const char* name) {
  using Gipa = void* (*)(void*, const char*);
  return reinterpret_cast<Gipa>(real_gipa)(inst, name);
}
extern "C" void rottr_winfg_stats(unsigned long long* i, unsigned long long* o, int* s) {
  if (i) *i = 0; if (o) *o = 0; if (s) *s = 0;
}
#endif
