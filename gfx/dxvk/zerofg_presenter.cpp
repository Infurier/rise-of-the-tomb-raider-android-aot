// zerofg_presenter.cpp - ZeroFG frame generation presenter hook for the DXVK swapchain.
//
// ZeroFG (https://github.com/hy300leosquizz-ctrl/ZeroFG, Apache-2.0 OR
// GPL-2.0-or-later; used here under Apache-2.0) is a Vulkan frame-generation
// engine: it records interpolation work into a host command buffer and never
// submits or presents itself. This file is the host presenter: DXVK's Vulkan
// loader entry point (gfx/dxvk/prepare.py) routes vkGetInstanceProcAddr
// through rottr_zerofg_gipa(), which interposes the swapchain/present calls.
//
// ROTTR_ZEROFG=2|3|4 enables x2/x3/x4 (launcher: Graphics & Controls ->
// "ZeroFG Frame Generation", default Off). Off (or unset) is a pure
// pass-through: no tracking, no extra work, identical behaviour to before.
//
// When on, each real present: copies the real frame into a 2-slot history
// (the previous swapchain image may be re-rendered by DXVK, so it cannot be
// read next frame), acquires multiplier-1 extra swapchain images, records
// ZeroFG Interpolate(previous, current, phase) into each, presents the
// generated frames first (FIFO + pacing sleep, so MAILBOX cannot drop them),
// then presents the real frame. Every failure path fails open: the real frame
// is presented normally and frame generation disables itself for the session.
#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <vulkan/vulkan.h>
#include <android/log.h>
#include "zerofg/zerofg.h"

#include <algorithm>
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
// but its logcat tail is evicted by MIUI input spam, which hid every
// ROTTRZeroFG line in the 2026-12-13 device log.
extern "C" __attribute__((weak)) void w64_log_error(const char* fmt, ...);
#define ZLOG(...) do { \
    __android_log_print(ANDROID_LOG_INFO, "ROTTRZeroFG", __VA_ARGS__); \
    std::fprintf(stderr, "[ROTTRZeroFG] " __VA_ARGS__); \
    std::fprintf(stderr, "\n"); \
    std::fflush(stderr); \
    if (w64_log_error) w64_log_error("[ROTTRZeroFG] " __VA_ARGS__); \
  } while (0)

int g_multiplier = -1;
int multiplier() {
  int& m = g_multiplier;
  if (m < 0) {
    const char* e = std::getenv("ROTTR_ZEROFG");
    m = (e && *e) ? std::atoi(e) : 0;
    if (m != 2 && m != 3 && m != 4) m = 0;
    // Always log once, on or off: the 2026-12-13 crash log had no
    // ROTTRZeroFG line at all, so it could not prove the hook even ran.
    ZLOG("ZeroFG %s (ROTTR_ZEROFG=%s)", m ? "requested" : "off",
         (e && *e) ? e : "<unset>");
    if (m) ZLOG("ZeroFG x%d requested", m);
  }
  return m;
}

struct State {
  std::mutex mu;
  PFN_vkGetInstanceProcAddr real_gipa = nullptr;
  PFN_vkGetDeviceProcAddr real_gdpa = nullptr;
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  // DXVK keeps several VkInstances alive at once (DXGI factory instance,
  // D3D11 probe instance, ...): the 2026-12-13 092416 log shows it destroy
  // the probe instance and then create the real device on the still-live
  // factory instance. A single cached instance is therefore not enough:
  // track every live instance, which instance owns each physical/logical
  // device, and the real entry points captured while an instance was live.
  std::unordered_map<VkInstance, uint32_t> instance_api;  // live -> apiVersion (0=unknown)
  std::unordered_map<VkPhysicalDevice, VkInstance> phys_instance;
  std::unordered_map<VkDevice, VkInstance> device_instance;
  std::unordered_map<std::string, PFN_vkVoidFunction> captured;
  VkInstance device_owner = VK_NULL_HANDLE;  // instance that owns `device`
  uint32_t api_version = VK_API_VERSION_1_0;
  bool sync2_enabled = false;
  bool storage_ext_enabled = false;
  bool float16_enabled = false;
  bool disabled = false;
  const char* disabled_reason = nullptr;
  uint64_t presents = 0;
  uint32_t gate_logged_mask = 0;
  std::unordered_map<VkDevice, VkPhysicalDevice> device_phys;
  std::unordered_map<VkDevice, std::vector<uint32_t>> device_queue_families;
  struct SwapInfo {
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{0, 0};
    std::vector<VkImage> images;
  };
  std::unordered_map<VkSwapchainKHR, SwapInfo> swapchains;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  VkFormat format = VK_FORMAT_UNDEFINED;
  VkExtent2D extent{0, 0};
  std::vector<VkImage> images;
  std::vector<VkImageView> views;

  std::unique_ptr<zerofg::Interpolator> fg;
  bool fg_tried = false;
  VkExtent2D fg_extent{0, 0};
  VkFormat fg_format = VK_FORMAT_UNDEFINED;

  // 2-slot real-frame history (own images; swapchain images get reused).
  VkImage hist[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkDeviceMemory hist_mem[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  VkImageView hist_view[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
  bool hist_valid = false;   // previous slot holds a real frame
  uint64_t seq = 0;

  VkCommandPool pool = VK_NULL_HANDLE;
  uint32_t pool_family = UINT32_MAX;
  static constexpr int kCmds = 8;
  VkCommandBuffer cmds[kCmds] = {};
  VkFence fences[kCmds] = {};
  int cmd_idx = 0;
  // Ring of binary semaphores: a present-wait semaphore is consumed by the
  // compositor asynchronously, so reuse only after many frames.
  static constexpr int kSems = 64;
  VkSemaphore sems[kSems] = {};
  int sem_idx = 0;
  std::unordered_map<VkQueue, uint32_t> queue_family;
  double interval_ema_ms = 0;
  std::chrono::steady_clock::time_point last_present{};
  uint64_t generated = 0, skipped = 0;
  int fg_ctx = 0;  // rotating ZeroFG frame context (never reuse in flight)
};
State g;

void disable_fg(const char* reason) {
  if (!g.disabled) ZLOG("ZeroFG disabled: %s", reason);
  g.disabled = true;
  g.disabled_reason = reason;
}

bool is_global_fn(const char* name) {
  return !std::strcmp(name, "vkCreateInstance") ||
         !std::strcmp(name, "vkEnumerateInstanceVersion") ||
         !std::strcmp(name, "vkEnumerateInstanceExtensionProperties") ||
         !std::strcmp(name, "vkEnumerateInstanceLayerProperties") ||
         !std::strcmp(name, "vkGetInstanceProcAddr");
}

bool instance_live(VkInstance inst) {
  return inst && g.instance_api.count(inst);
}
VkInstance any_live_instance() {
  if (instance_live(g.device_owner)) return g.device_owner;
  if (instance_live(g.instance)) return g.instance;
  for (auto& kv : g.instance_api) return kv.first;
  return VK_NULL_HANDLE;
}

template <typename T> T real_fn(const char* name, VkInstance prefer = VK_NULL_HANDLE) {
  if (!g.real_gipa) return nullptr;
  // Global entry points must be queried with a NULL instance, never through
  // a cached one: DXVK creates/destroys instances while probing adapters,
  // and querying through a destroyed instance is not a NULL return — the
  // vendor driver dereferences it and crashes (2026-12-13 log: signal 11
  // addr=0x14c8 in /vendor/lib64/hw/vulkan.adreno.so inside
  // D3D11CreateDevice, ZeroFG x2, DD-Turnip v1.4.2).
  if (is_global_fn(name))
    return reinterpret_cast<T>(g.real_gipa(VK_NULL_HANDLE, name));
  // Non-global entry points must be queried through a LIVE instance:
  // vkGetInstanceProcAddr(NULL, "vkCreateDevice") returns NULL by spec.
  // That is exactly what broke the real device creation in the
  // 2026-12-13 092416 log: DXVK destroyed its probe instance (our single
  // cached instance, cleared on destroy), then created the real device on
  // the still-live DXGI factory instance — we resolved vkCreateDevice
  // through NULL, got NULL, and returned INITIALIZATION_FAILED instead of
  // failing open. Try the owning instance first, then any live instance,
  // then the pointer captured when DXVK itself queried it on a live
  // instance (loader trampolines dispatch on the handle argument).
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
  // Resolve against the device the caller actually passed, not whichever
  // probe/final device happens to be cached in g.device.
  if (g.real_gdpa && dev)
    if (auto f = g.real_gdpa(dev, name)) return reinterpret_cast<T>(f);
  auto it = g.device_instance.find(dev);
  return real_fn<T>(name, it != g.device_instance.end() ? it->second
                                                         : VK_NULL_HANDLE);
}

VkSemaphore next_sem() {
  auto create = dev_fn<PFN_vkCreateSemaphore>("vkCreateSemaphore");
  VkSemaphore& s = g.sems[g.sem_idx];
  g.sem_idx = (g.sem_idx + 1) % State::kSems;
  if (!s) {
    VkSemaphoreCreateInfo ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (create(g.device, &ci, nullptr, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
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

bool make_history() {
  if (g.hist[0]) return true;
  auto create_img = dev_fn<PFN_vkCreateImage>("vkCreateImage");
  auto get_req = dev_fn<PFN_vkGetImageMemoryRequirements>("vkGetImageMemoryRequirements");
  auto alloc = dev_fn<PFN_vkAllocateMemory>("vkAllocateMemory");
  auto bind = dev_fn<PFN_vkBindImageMemory>("vkBindImageMemory");
  auto create_view = dev_fn<PFN_vkCreateImageView>("vkCreateImageView");
  auto get_mem_props = real_fn<PFN_vkGetPhysicalDeviceMemoryProperties>(
      "vkGetPhysicalDeviceMemoryProperties", g.device_owner);
  if (!get_mem_props) { ZLOG("make_history: vkGetPhysicalDeviceMemoryProperties unresolved"); return false; }
  VkPhysicalDeviceMemoryProperties mp{};
  get_mem_props(g.phys, &mp);
  for (int i = 0; i < 2; i++) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = g.format;
    ci.extent = {g.extent.width, g.extent.height, 1};
    ci.mipLevels = 1; ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult hr = create_img(g.device, &ci, nullptr, &g.hist[i]);
    if (hr != VK_SUCCESS) { ZLOG("make_history: vkCreateImage[%d] failed (%d) format %d %ux%u", i, int(hr), int(g.format), g.extent.width, g.extent.height); return false; }
    VkMemoryRequirements req{};
    get_req(g.device, g.hist[i], &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
      if ((req.memoryTypeBits & (1u << t)) &&
          (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = t; break; }
    if (type == UINT32_MAX) { ZLOG("make_history: no device-local memory type (bits 0x%x, %u types)", req.memoryTypeBits, mp.memoryTypeCount); return false; }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size; ai.memoryTypeIndex = type;
    hr = alloc(g.device, &ai, nullptr, &g.hist_mem[i]);
    if (hr != VK_SUCCESS) { ZLOG("make_history: vkAllocateMemory[%d] failed (%d)", i, int(hr)); return false; }
    hr = bind(g.device, g.hist[i], g.hist_mem[i], 0);
    if (hr != VK_SUCCESS) { ZLOG("make_history: vkBindImageMemory[%d] failed (%d)", i, int(hr)); return false; }
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = g.hist[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = g.format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    hr = create_view(g.device, &vi, nullptr, &g.hist_view[i]);
    if (hr != VK_SUCCESS) { ZLOG("make_history: vkCreateImageView[%d] failed (%d)", i, int(hr)); return false; }
  }
  ZLOG("history images ready %ux%u format %d", g.extent.width, g.extent.height, int(g.format));
  return true;
}

void destroy_history() {
  if (!g.device) return;
  auto dv = dev_fn<PFN_vkDestroyImageView>("vkDestroyImageView");
  auto di = dev_fn<PFN_vkDestroyImage>("vkDestroyImage");
  auto df = dev_fn<PFN_vkFreeMemory>("vkFreeMemory");
  for (int i = 0; i < 2; i++) {
    if (g.hist_view[i]) dv(g.device, g.hist_view[i], nullptr);
    if (g.hist[i]) di(g.device, g.hist[i], nullptr);
    if (g.hist_mem[i]) df(g.device, g.hist_mem[i], nullptr);
    g.hist_view[i] = VK_NULL_HANDLE; g.hist[i] = VK_NULL_HANDLE; g.hist_mem[i] = VK_NULL_HANDLE;
  }
  g.hist_valid = false;
}

bool ensure_fg() {
  if (g.fg && g.fg_extent.width == g.extent.width &&
      g.fg_extent.height == g.extent.height && g.fg_format == g.format)
    return true;
  if (!g.fg) {
    if (g.fg_tried && !g.fg) { ZLOG("ensure_fg: create already failed this session"); return false; }
    g.fg_tried = true;
    for (auto backend : {zerofg::Backend::kAuto, zerofg::Backend::kCompat}) {
      VkInstance owner = instance_live(g.device_owner) ? g.device_owner
                                                        : any_live_instance();
      if (!owner) {
        ZLOG("ZeroFG create: no live instance owns the device; failing open");
        return false;
      }
      zerofg::CreateInfo info;
      info.vulkan.instance = owner;
      info.vulkan.physical_device = g.phys;
      info.vulkan.device = g.device;
      info.vulkan.get_instance_proc_addr = g.real_gipa;
      info.mode = zerofg::Mode::kReallyZero;  // economy engine: heat matters here
      info.backend = backend;
      info.frame_context_count = 8;  // rotate: a context must not be reused
      // until its last submission completed (ZeroFG INTEGRATION.md sec. 4)
      // Effective version = min(instance apiVersion, device apiVersion).
      VkPhysicalDeviceProperties props{};
      if (auto get_props = real_fn<PFN_vkGetPhysicalDeviceProperties>(
              "vkGetPhysicalDeviceProperties", owner))
        get_props(g.phys, &props);
      uint32_t owner_api = g.instance_api.count(owner) && g.instance_api[owner]
                               ? g.instance_api[owner] : g.api_version;
      info.capabilities.effective_api_version =
          std::min(owner_api, props.apiVersion);
      ZLOG("ZeroFG create: owner api %u.%u device api %u.%u sync2 %d storageExt %d f16 %d",
           VK_API_VERSION_MAJOR(owner_api), VK_API_VERSION_MINOR(owner_api),
           VK_API_VERSION_MAJOR(props.apiVersion),
           VK_API_VERSION_MINOR(props.apiVersion),
           int(g.sync2_enabled), int(g.storage_ext_enabled),
           int(g.float16_enabled));
      info.capabilities.synchronization2_enabled = g.sync2_enabled;
      info.capabilities.shader_storage_image_extended_formats_enabled = g.storage_ext_enabled;
      info.capabilities.shader_float16_enabled = g.float16_enabled;
      zerofg::Status st;
      g.fg = zerofg::Interpolator::Create(info, &st);
      if (g.fg) { ZLOG("ZeroFG interpolator created (backend %d)", int(backend)); break; }
      ZLOG("ZeroFG create failed backend %d status %d", int(backend), int(st));
    }
    if (!g.fg) return false;
  }
  if (g.fg->Resize(g.extent.width, g.extent.height, g.format, g.format) != zerofg::Status::kSuccess) {
    ZLOG("ZeroFG Resize %ux%u failed; disabling", g.extent.width, g.extent.height);
    g.fg.reset();
    return false;
  }
  g.fg_extent = g.extent; g.fg_format = g.format;
  ZLOG("ZeroFG ready %ux%u format %d x%d", g.extent.width, g.extent.height,
       int(g.format), multiplier());
  return true;
}

bool ensure_cmds(VkQueue queue) {
  auto it = g.queue_family.find(queue);
  if (it == g.queue_family.end()) {
    // DXVK may obtain the present queue through a path we did not interpose
    // (2026-12-13 141238 log: device+swapchain captured, then silence — the
    // present gate failed before ensure_fg, and this was a silent return).
    // Fall back to the first queue family DXVK created the device with
    // (graphics/present family; family 0 on Adreno) instead of never
    // generating a frame, and say so loudly.
    auto fit = g.device_queue_families.find(g.device);
    if (fit == g.device_queue_families.end() || fit->second.empty()) {
      ZLOG("ensure_cmds: present queue %p not registered and no device queue families recorded",
           (void*)queue);
      return false;
    }
    uint32_t fam = fit->second[0];
    ZLOG("ensure_cmds: present queue %p not registered; assuming device queue family %u",
         (void*)queue, fam);
    g.queue_family[queue] = fam;
    it = g.queue_family.find(queue);
  }
  if (g.pool && g.pool_family == it->second) return true;
  if (g.pool) {
    ZLOG("ensure_cmds: queue family %u != pool family %u; failing open",
         it->second, g.pool_family);
    return false;
  }
  VkCommandPoolCreateInfo ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  ci.queueFamilyIndex = it->second;
  VkResult r = dev_fn<PFN_vkCreateCommandPool>("vkCreateCommandPool")(
      g.device, &ci, nullptr, &g.pool);
  if (r != VK_SUCCESS) { ZLOG("ensure_cmds: vkCreateCommandPool failed (%d)", int(r)); return false; }
  g.pool_family = it->second;
  VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  ai.commandPool = g.pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  ai.commandBufferCount = State::kCmds;
  r = dev_fn<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(
      g.device, &ai, g.cmds);
  if (r != VK_SUCCESS) { ZLOG("ensure_cmds: vkAllocateCommandBuffers failed (%d)", int(r)); return false; }
  VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
  for (int i = 0; i < State::kCmds; i++) {
    r = dev_fn<PFN_vkCreateFence>("vkCreateFence")(g.device, &fi, nullptr, &g.fences[i]);
    if (r != VK_SUCCESS) { ZLOG("ensure_cmds: vkCreateFence[%d] failed (%d)", i, int(r)); return false; }
  }
  ZLOG("command pool ready family %u", g.pool_family);
  return true;
}

VkResult present_one(VkQueue queue, uint32_t image_index, VkSemaphore wait) {
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = wait ? 1 : 0;
  pi.pWaitSemaphores = wait ? &wait : nullptr;
  pi.swapchainCount = 1;
  pi.pSwapchains = &g.swapchain;
  pi.pImageIndices = &image_index;
  auto fn = dev_fn<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
  return fn ? fn(queue, &pi) : VK_ERROR_INITIALIZATION_FAILED;
}

// ---- interposed entry points -------------------------------------------------

VkResult VKAPI_CALL wrap_CreateInstance(const VkInstanceCreateInfo* ci,
                                        const VkAllocationCallbacks* alloc, VkInstance* out) {
  // DXVK-Native 1.9.2b requests Vulkan 1.1 (dxvk_instance.cpp apiVersion =
  // VK_MAKE_VERSION(1,1,0)); ZeroFG requires effective >= 1.3 +
  // synchronization2, so on the stock instance its Create always fails and
  // frame generation silently never runs. This wrapper is only installed
  // when ZeroFG is on: bump the requested version to 1.3 (the device still
  // decides support; Adreno 825/Turnip is 1.3+), fail open to DXVK's
  // original create info if the driver refuses.
  auto create = real_fn<PFN_vkCreateInstance>("vkCreateInstance");
  if (!create) {
    ZLOG("vkCreateInstance unresolved; ZeroFG off");
    disable_fg("vkCreateInstance unresolved");
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkInstanceCreateInfo copy = *ci;
  VkApplicationInfo app{};
  bool bumped = false;
  uint32_t inst_ver = VK_API_VERSION_1_0;
  if (auto enum_ver = real_fn<PFN_vkEnumerateInstanceVersion>("vkEnumerateInstanceVersion"))
    enum_ver(&inst_ver);
  ZLOG("vkCreateInstance: loader instance version %u.%u",
       VK_API_VERSION_MAJOR(inst_ver), VK_API_VERSION_MINOR(inst_ver));
  if (inst_ver < VK_API_VERSION_1_3) {
    ZLOG("loader < Vulkan 1.3; ZeroFG off, DXVK original instance");
    disable_fg("loader < Vulkan 1.3");
  } else if (ci->pApplicationInfo &&
      ci->pApplicationInfo->apiVersion < VK_API_VERSION_1_3) {
    app = *ci->pApplicationInfo;
    app.apiVersion = VK_API_VERSION_1_3;
    copy.pApplicationInfo = &app;
    bumped = true;
  }
  // Log BEFORE the driver call: if the driver crashes inside create, the
  // last ROTTRZeroFG line names the exact call (2026-12-13 crash log had
  // no line at all, so the crashing call could not be identified).
  ZLOG("vkCreateInstance: requested api %u.%u%s, %u extensions",
       ci->pApplicationInfo ? VK_API_VERSION_MAJOR(ci->pApplicationInfo->apiVersion) : 0,
       ci->pApplicationInfo ? VK_API_VERSION_MINOR(ci->pApplicationInfo->apiVersion) : 0,
       bumped ? " -> bumped to 1.3" : "", ci->enabledExtensionCount);
  VkResult r = create(bumped ? &copy : ci, alloc, out);
  if (r != VK_SUCCESS && bumped) {
    ZLOG("Vulkan 1.3 instance refused (%d); retrying DXVK original, ZeroFG off",
         int(r));
    disable_fg("Vulkan 1.3 instance refused");
    r = create(ci, alloc, out);
    bumped = false;
  }
  if (r == VK_SUCCESS && out && *out) {
    uint32_t api = (ci && ci->pApplicationInfo)
        ? (bumped ? VK_API_VERSION_1_3 : ci->pApplicationInfo->apiVersion)
        : VK_API_VERSION_1_0;
    g.instance_api[*out] = api;
    g.instance = *out;
    g.api_version = api;
    ZLOG("instance created api %u.%u%s (%zu live instances)",
         VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api),
         bumped ? " (bumped)" : "", g.instance_api.size());
  } else {
    ZLOG("vkCreateInstance failed (%d)", int(r));
  }
  return r;
}

bool device_extension_available(VkPhysicalDevice phys, const char* want,
                                VkInstance owner = VK_NULL_HANDLE) {
  auto enumerate = real_fn<PFN_vkEnumerateDeviceExtensionProperties>(
      "vkEnumerateDeviceExtensionProperties", owner);
  if (!enumerate) return false;
  uint32_t count = 0;
  if (enumerate(phys, nullptr, &count, nullptr) != VK_SUCCESS || !count)
    return false;
  std::vector<VkExtensionProperties> props(count);
  if (enumerate(phys, nullptr, &count, props.data()) != VK_SUCCESS)
    return false;
  for (uint32_t i = 0; i < count; i++)
    if (!std::strcmp(props[i].extensionName, want)) return true;
  return false;
}

VkResult VKAPI_CALL wrap_CreateDevice(VkPhysicalDevice phys, const VkDeviceCreateInfo* ci,
                                      const VkAllocationCallbacks* alloc, VkDevice* out) {
  // ZeroFG needs synchronization2 + shaderStorageImageExtendedFormats enabled
  // on DXVK's device. Enable them (only when supported) without breaking
  // DXVK's own feature chain.
  //
  // Do NOT append VkPhysicalDeviceVulkan12/13Features core structs here:
  // DXVK 1.9 enables the same functionality through the extension structs
  // (timeline semaphore, synchronization2 KHR, float16/int8, ...), and the
  // Vulkan spec forbids a core feature struct and its extension equivalents
  // in the same VkDeviceCreateInfo pNext chain. The 2026-12-13 device log
  // crashed inside D3D11CreateDevice (host pc=0) with that chain on the
  // custom DD-Turnip driver; fail-open retry cannot help if the driver
  // crashes instead of returning an error. Use the extension form instead:
  // set the field in DXVK's existing struct when present, otherwise append
  // VkPhysicalDeviceSynchronization2FeaturesKHR + enable its extension.
  // Resolve through the instance that owns this physical device (DXVK
  // may have destroyed a different probe instance since; see real_fn).
  VkInstance owner = VK_NULL_HANDLE;
  if (auto it = g.phys_instance.find(phys); it != g.phys_instance.end())
    owner = it->second;
  if (!instance_live(owner)) owner = any_live_instance();
  auto create = real_fn<PFN_vkCreateDevice>("vkCreateDevice", owner);
  if (!create) {
    ZLOG("vkCreateDevice unresolved (owner_live %d, %zu live instances, captured %d); ZeroFG off",
         int(instance_live(owner)), g.instance_api.size(),
         int(g.captured.count("vkCreateDevice")));
    disable_fg("vkCreateDevice unresolved");
    return VK_ERROR_INITIALIZATION_FAILED;
  }
  VkDeviceCreateInfo copy = *ci;

  // Query support before claiming anything enabled.
  VkPhysicalDeviceFeatures supported{};
  if (auto get_feats = real_fn<PFN_vkGetPhysicalDeviceFeatures>(
          "vkGetPhysicalDeviceFeatures", owner))
    get_feats(phys, &supported);
  // Query support in the form the device actually advertises: core 1.2/1.3
  // feature structs only when the physical device reports >= 1.3, otherwise
  // the extension structs (and only when the extension is advertised —
  // chaining a struct for an unsupported extension is undefined behaviour
  // some drivers crash on instead of ignoring).
  VkPhysicalDeviceProperties dev_props{};
  if (auto get_props = real_fn<PFN_vkGetPhysicalDeviceProperties>(
          "vkGetPhysicalDeviceProperties", owner))
    get_props(phys, &dev_props);
  VkPhysicalDeviceVulkan12Features sup12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  VkPhysicalDeviceVulkan13Features sup13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceSynchronization2FeaturesKHR sup_sync2{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
  VkPhysicalDeviceShaderFloat16Int8Features sup_f16{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES};
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  if (dev_props.apiVersion >= VK_API_VERSION_1_3) {
    sup12.pNext = &sup13; f2.pNext = &sup12;
  } else {
    void** tail = &f2.pNext;
    if (device_extension_available(phys, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, owner)) {
      *tail = &sup_sync2; tail = &sup_sync2.pNext;
    }
    if (device_extension_available(phys, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME, owner)) {
      *tail = &sup_f16; tail = &sup_f16.pNext;
    }
  }
  if (auto get2 = real_fn<PFN_vkGetPhysicalDeviceFeatures2>("vkGetPhysicalDeviceFeatures2", owner))
    get2(phys, &f2);
  if (dev_props.apiVersion < VK_API_VERSION_1_3) {
    sup13.synchronization2 = sup_sync2.synchronization2;
    sup12.shaderFloat16 = sup_f16.shaderFloat16;
  }
  ZLOG("vkCreateDevice: device api %u.%u sync2_supported %d f16_supported %d, %u extensions",
       VK_API_VERSION_MAJOR(dev_props.apiVersion),
       VK_API_VERSION_MINOR(dev_props.apiVersion),
       int(sup13.synchronization2), int(sup12.shaderFloat16),
       ci->enabledExtensionCount);

  g.sync2_enabled = g.storage_ext_enabled = g.float16_enabled = false;
  // Walk DXVK's chain (call-scoped, DXVK-owned): set fields in place in
  // whichever form DXVK already uses.
  bool have_sync2_struct = false, have_f16_struct = false;
  bool have_features2 = false;
  for (auto* p = const_cast<VkBaseOutStructure*>(
           static_cast<const VkBaseOutStructure*>(ci->pNext)); p; p = p->pNext) {
    switch (p->sType) {
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: {
        have_features2 = true;
        if (supported.shaderStorageImageExtendedFormats) {
          reinterpret_cast<VkPhysicalDeviceFeatures2*>(p)
              ->features.shaderStorageImageExtendedFormats = VK_TRUE;
          g.storage_ext_enabled = true;
        }
        break;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
        have_sync2_struct = true;
        if (sup13.synchronization2) {
          reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(p)->synchronization2 = VK_TRUE;
          g.sync2_enabled = true;
        }
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR:
        have_sync2_struct = true;
        if (sup13.synchronization2) {
          reinterpret_cast<VkPhysicalDeviceSynchronization2FeaturesKHR*>(p)
              ->synchronization2 = VK_TRUE;
          g.sync2_enabled = true;
        }
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
        have_f16_struct = true;
        if (sup12.shaderFloat16) {
          reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(p)->shaderFloat16 = VK_TRUE;
          g.float16_enabled = true;
        }
        break;
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES:
        have_f16_struct = true;
        if (sup12.shaderFloat16) {
          reinterpret_cast<VkPhysicalDeviceShaderFloat16Int8Features*>(p)
              ->shaderFloat16 = VK_TRUE;
          g.float16_enabled = true;
        }
        break;
      default:
        break;
    }
  }
  // shaderStorageImageExtendedFormats via pEnabledFeatures only when DXVK
  // is not using a Features2 struct (the two are mutually exclusive).
  VkPhysicalDeviceFeatures feats{};
  if (!have_features2 && ci->pEnabledFeatures) {
    feats = *ci->pEnabledFeatures;
    if (supported.shaderStorageImageExtendedFormats) {
      feats.shaderStorageImageExtendedFormats = VK_TRUE;
      g.storage_ext_enabled = true;
    }
    copy.pEnabledFeatures = &feats;
  }

  // No synchronization2 struct in DXVK's chain: append the KHR extension
  // struct and enable the extension, if the driver advertises both the
  // feature and the extension. Otherwise leave sync2 off: ZeroFG Create
  // fails open and the game runs normally.
  VkPhysicalDeviceSynchronization2FeaturesKHR sync2_khr{
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
  std::vector<const char*> extensions;
  bool appended_sync2 = false;
  if (!have_sync2_struct && sup13.synchronization2 &&
      device_extension_available(phys, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, owner)) {
    bool already_enabled = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
      extensions.push_back(ci->ppEnabledExtensionNames[i]);
      if (!std::strcmp(ci->ppEnabledExtensionNames[i],
                       VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME))
        already_enabled = true;
    }
    if (!already_enabled)
      extensions.push_back(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
    copy.enabledExtensionCount = uint32_t(extensions.size());
    copy.ppEnabledExtensionNames = extensions.data();
    sync2_khr.synchronization2 = VK_TRUE;
    sync2_khr.pNext = const_cast<void*>(ci->pNext);
    copy.pNext = &sync2_khr;
    appended_sync2 = true;
    g.sync2_enabled = true;
  }
  if (!g.sync2_enabled)
    ZLOG("synchronization2 not enabled (supported %d, struct %d); ZeroFG will fail open",
         int(sup13.synchronization2), int(have_sync2_struct));
  // shaderFloat16 is optional for ZeroFG: only enable it in a struct DXVK
  // already carries (handled above), never append a conflicting one.
  (void)have_f16_struct;

  ZLOG("vkCreateDevice: calling driver (appended_sync2 %d sync2 %d storageExt %d f16 %d)",
       int(appended_sync2), int(g.sync2_enabled), int(g.storage_ext_enabled),
       int(g.float16_enabled));
  VkResult r = create(phys, &copy, alloc, out);
  bool augmented_ok = (r == VK_SUCCESS);
  if (r != VK_SUCCESS) {  // fail open: DXVK's original create info
    ZLOG("augmented vkCreateDevice failed (%d, appended_sync2 %d); retrying original, ZeroFG off",
         int(r), int(appended_sync2));
    g.sync2_enabled = g.storage_ext_enabled = g.float16_enabled = false;
    disable_fg("augmented vkCreateDevice failed");
    r = create(phys, ci, alloc, out);
  }
  if (r == VK_SUCCESS && out && *out) {
    g.phys = phys; g.device = *out;
    g.device_instance[*out] = owner;
    g.device_phys[*out] = phys;
    g.device_queue_families[*out].clear();
    for (uint32_t i = 0; i < ci->queueCreateInfoCount; i++)
      g.device_queue_families[*out].push_back(ci->pQueueCreateInfos[i].queueFamilyIndex);
    g.device_owner = owner;
    if (instance_live(owner)) {
      g.instance = owner;
      if (g.instance_api[owner]) g.api_version = g.instance_api[owner];
    }
    // A probe device failing augmented creation must not disable ZeroFG
    // for the real device created afterwards (and vice versa the retry
    // path above already set disabled for a non-augmented device).
    if (augmented_ok && g.api_version >= VK_API_VERSION_1_3) { g.disabled = false; g.disabled_reason = nullptr; }
    ZLOG("device captured api %u.%u sync2 %d storageExt %d f16 %d owner_live %d (%zu live instances)",
         VK_API_VERSION_MAJOR(g.api_version), VK_API_VERSION_MINOR(g.api_version),
         g.sync2_enabled, g.storage_ext_enabled, g.float16_enabled,
         int(instance_live(owner)), g.instance_api.size());
  } else {
    ZLOG("vkCreateDevice failed (%d)", int(r));
  }
  return r;
}

void VKAPI_CALL wrap_GetDeviceQueue(VkDevice dev, uint32_t family, uint32_t index, VkQueue* out) {
  auto fn = dev_fn_for<PFN_vkGetDeviceQueue>(dev, "vkGetDeviceQueue");
  if (!fn) { if (out) *out = VK_NULL_HANDLE; return; }
  fn(dev, family, index, out);
  if (out && *out) {
    if (!g.queue_family.count(*out))
      ZLOG("vkGetDeviceQueue: queue %p family %u index %u", (void*)*out, family, index);
    g.queue_family[*out] = family;
  }
}
void VKAPI_CALL wrap_GetDeviceQueue2(VkDevice dev, const VkDeviceQueueInfo2* info, VkQueue* out) {
  auto fn = dev_fn_for<PFN_vkGetDeviceQueue2>(dev, "vkGetDeviceQueue2");
  if (!fn) { if (out) *out = VK_NULL_HANDLE; return; }
  fn(dev, info, out);
  if (out && *out && info) {
    if (!g.queue_family.count(*out))
      ZLOG("vkGetDeviceQueue2: queue %p family %u", (void*)*out, info->queueFamilyIndex);
    g.queue_family[*out] = info->queueFamilyIndex;
  }
}

VkResult VKAPI_CALL wrap_CreateSwapchainKHR(VkDevice dev, const VkSwapchainCreateInfoKHR* ci,
                                            const VkAllocationCallbacks* alloc,
                                            VkSwapchainKHR* out) {
  VkSwapchainCreateInfoKHR copy = *ci;
  copy.imageUsage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  copy.presentMode = VK_PRESENT_MODE_FIFO_KHR;  // MAILBOX would drop generated frames
  uint32_t want = uint32_t(multiplier()) + 3;
  if (copy.minImageCount < want) copy.minImageCount = want;
  auto create_sc = dev_fn_for<PFN_vkCreateSwapchainKHR>(dev, "vkCreateSwapchainKHR");
  if (!create_sc) { disable_fg("vkCreateSwapchainKHR unresolved"); return VK_ERROR_INITIALIZATION_FAILED; }
  VkResult r = create_sc(dev, &copy, alloc, out);
  if (r != VK_SUCCESS) {
    ZLOG("augmented swapchain failed (%d); retrying original, ZeroFG off", int(r));
    disable_fg("augmented swapchain failed");
    return create_sc(dev, ci, alloc, out);
  }
  std::lock_guard<std::mutex> lk(g.mu);
  if (dev == g.device) destroy_history();  // extent/format may have changed
  else {  // swapchain device is authoritative for the present path
    ZLOG("swapchain on different device than captured; adopting it");
    g.hist[0] = g.hist[1] = VK_NULL_HANDLE;
    g.hist_mem[0] = g.hist_mem[1] = VK_NULL_HANDLE;
    g.hist_view[0] = g.hist_view[1] = VK_NULL_HANDLE;
    g.device = dev;
    if (auto pit = g.device_phys.find(dev); pit != g.device_phys.end()) g.phys = pit->second;
    if (auto it = g.device_instance.find(dev); it != g.device_instance.end()) {
      g.device_owner = it->second;
      if (instance_live(it->second)) g.instance = it->second;
    }
    g.fg.reset(); g.fg_tried = false;
    g.pool = VK_NULL_HANDLE; g.pool_family = UINT32_MAX;
  }
  g.swapchain = *out;
  g.format = ci->imageFormat;
  g.extent = ci->imageExtent;
  g.swapchains[*out] = State::SwapInfo{dev, ci->imageFormat, ci->imageExtent, {}};
  g.images.clear(); g.views.clear();
  g.hist_valid = false;
  ZLOG("swapchain %ux%u format %d images>=%u FIFO", g.extent.width, g.extent.height,
       int(g.format), copy.minImageCount);
  return r;
}

void VKAPI_CALL wrap_DestroySwapchainKHR(VkDevice dev, VkSwapchainKHR sc,
                                         const VkAllocationCallbacks* alloc) {
  {
    std::lock_guard<std::mutex> lk(g.mu);
    if (sc == g.swapchain) {
      auto dv = dev_fn_for<PFN_vkDestroyImageView>(dev, "vkDestroyImageView");
      for (auto v : g.views) if (v && dv) dv(dev, v, nullptr);
      g.views.clear(); g.images.clear();
      g.swapchain = VK_NULL_HANDLE;
      g.hist_valid = false;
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
  if (r == VK_SUCCESS && images && count && sc == g.swapchain) {
    std::lock_guard<std::mutex> lk(g.mu);
    g.images.assign(images, images + *count);
    auto dv = dev_fn_for<PFN_vkDestroyImageView>(dev, "vkDestroyImageView");
    for (auto v : g.views) if (v && dv) dv(dev, v, nullptr);
    g.views.assign(*count, VK_NULL_HANDLE);
    auto cv = dev_fn_for<PFN_vkCreateImageView>(dev, "vkCreateImageView");
    if (!cv) return r;
    for (uint32_t i = 0; i < *count; i++) {
      VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = g.images[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = g.format;
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      cv(dev, &vi, nullptr, &g.views[i]);
    }
    if (auto sit = g.swapchains.find(sc); sit != g.swapchains.end()) sit->second.images = g.images;
    ZLOG("swapchain images: %u", *count);
  }
  return r;
}

VkResult VKAPI_CALL wrap_QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pi) {
  auto real_present = dev_fn<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
  if (!real_present) return VK_ERROR_INITIALIZATION_FAILED;
  std::lock_guard<std::mutex> lk(g.mu);
  auto now = std::chrono::steady_clock::now();
  if (g.last_present.time_since_epoch().count()) {
    double ms = std::chrono::duration<double, std::milli>(now - g.last_present).count();
    if (ms > 1 && ms < 200)
      g.interval_ema_ms = g.interval_ema_ms ? g.interval_ema_ms * 0.8 + ms * 0.2 : ms;
  }
  g.last_present = now;

  g.presents++;
  if (g.presents == 1)
    ZLOG("first present: queue %p swapchain %p tracked %p images %zu disabled %d (%s)",
         (void*)queue, pi && pi->swapchainCount ? (void*)pi->pSwapchains[0] : nullptr,
         (void*)g.swapchain, g.images.size(), int(g.disabled),
         g.disabled_reason ? g.disabled_reason : "-");
  // DXVK creates a second device/swapchain mid-boot (2026-12-13 logs show
  // two swapchains, second "on different device; adopting"). If presents
  // arrive on a known swapchain that is not the tracked one, adopt it
  // instead of silently failing open forever.
  if (pi && pi->swapchainCount == 1 && pi->pSwapchains[0] != g.swapchain) {
    auto sit = g.swapchains.find(pi->pSwapchains[0]);
    if (sit != g.swapchains.end() && !sit->second.images.empty()) {
      ZLOG("present on untracked swapchain %p; adopting (device %p, %zu images)",
           (void*)pi->pSwapchains[0], (void*)sit->second.device,
           sit->second.images.size());
      bool dev_changed = sit->second.device != g.device;
      auto dv = dev_fn<PFN_vkDestroyImageView>("vkDestroyImageView");
      for (auto v : g.views) if (v && dv && !dev_changed) dv(g.device, v, nullptr);
      g.views.clear();
      if (dev_changed) {
        g.hist[0] = g.hist[1] = VK_NULL_HANDLE;
        g.hist_mem[0] = g.hist_mem[1] = VK_NULL_HANDLE;
        g.hist_view[0] = g.hist_view[1] = VK_NULL_HANDLE;
        g.fg.reset(); g.fg_tried = false;
        g.pool = VK_NULL_HANDLE; g.pool_family = UINT32_MAX;
        std::memset(g.cmds, 0, sizeof g.cmds);
        std::memset(g.fences, 0, sizeof g.fences);
        g.device = sit->second.device;
        if (auto pit = g.device_phys.find(g.device); pit != g.device_phys.end())
          g.phys = pit->second;
        if (auto oit = g.device_instance.find(g.device);
            oit != g.device_instance.end()) {
          g.device_owner = oit->second;
          if (instance_live(oit->second)) g.instance = oit->second;
        }
      } else {
        destroy_history();
      }
      g.swapchain = pi->pSwapchains[0];
      g.format = sit->second.format;
      g.extent = sit->second.extent;
      g.images = sit->second.images;
      g.views.assign(g.images.size(), VK_NULL_HANDLE);
      auto cv = dev_fn<PFN_vkCreateImageView>("vkCreateImageView");
      for (size_t i = 0; cv && i < g.images.size(); i++) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = g.images[i]; vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = g.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        cv(g.device, &vi, nullptr, &g.views[i]);
      }
      g.hist_valid = false;
    }
  }
  // Loud gate: every reason logs once, plus a summary every 300 presents.
  // The 2026-12-13 141238 log (x3, FIFO swapchain, no ready/generated)
  // proved this gate failed silently before ensure_fg; never again.
  const char* gate = nullptr;
  int gate_bit = 0;
  if (g.disabled) { gate = g.disabled_reason ? g.disabled_reason : "disabled"; gate_bit = 1; }
  else if (!pi || pi->swapchainCount != 1) { gate = "present swapchainCount != 1"; gate_bit = 2; }
  else if (pi->pSwapchains[0] != g.swapchain) { gate = "present swapchain != tracked swapchain"; gate_bit = 4; }
  else if (g.images.empty()) { gate = "no swapchain images tracked"; gate_bit = 8; }
  else if (pi->pImageIndices[0] >= g.images.size()) { gate = "present image index out of range"; gate_bit = 16; }
  else if (!ensure_cmds(queue)) { gate = "ensure_cmds failed"; gate_bit = 32; }
  else if (!make_history()) { gate = "make_history failed"; gate_bit = 64; }
  else if (!ensure_fg()) { gate = "ensure_fg failed"; gate_bit = 128; }
  if (gate) {
    if (!g.disabled) g.skipped++;
    if (!(g.gate_logged_mask & uint32_t(gate_bit))) {
      g.gate_logged_mask |= uint32_t(gate_bit);
      ZLOG("present gate: %s (presents %llu generated %llu skipped %llu) — frame generation NOT running",
           gate, (unsigned long long)g.presents,
           (unsigned long long)g.generated, (unsigned long long)g.skipped);
    }
    if (g.presents % 300 == 0)
      ZLOG("present summary: presents %llu generated %llu skipped %llu gate %s",
           (unsigned long long)g.presents, (unsigned long long)g.generated,
           (unsigned long long)g.skipped, gate);
    return real_present(queue, pi);
  }
  const int mult = multiplier();
  const uint32_t real_idx = pi->pImageIndices[0];
  const int cur_slot = int(g.seq % 2);
  const int prev_slot = 1 - cur_slot;
  const bool have_prev = g.hist_valid;

  // Acquire extra images for the generated frames (non-blocking; skip FG if
  // the swapchain has none free right now).
  std::vector<uint32_t> extra_idx;
  std::vector<VkSemaphore> extra_acquire_sems;
  if (have_prev) {
    auto acquire = dev_fn<PFN_vkAcquireNextImageKHR>("vkAcquireNextImageKHR");
    for (int i = 0; i < mult - 1; i++) {
      VkSemaphore s = next_sem();
      uint32_t idx = 0;
      VkResult ar = acquire(g.device, g.swapchain, 0, s, VK_NULL_HANDLE, &idx);
      if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) break;
      extra_idx.push_back(idx);
      extra_acquire_sems.push_back(s);
    }
  }

  // Pick a free command buffer.
  int ci = -1;
  auto get_fence = dev_fn<PFN_vkGetFenceStatus>("vkGetFenceStatus");
  for (int i = 0; i < State::kCmds; i++) {
    int cand = (g.cmd_idx + i) % State::kCmds;
    if (get_fence(g.device, g.fences[cand]) == VK_SUCCESS) { ci = cand; break; }
  }
  if (ci < 0) {  // GPU behind: present extras as duplicates is worse; fail open
    g.skipped++;
    // Acquired images must be presented to return them to the swapchain.
    for (size_t i = 0; i < extra_idx.size(); i++)
      present_one(queue, extra_idx[i], extra_acquire_sems[i]);
    return real_present(queue, pi);
  }
  g.cmd_idx = (ci + 1) % State::kCmds;
  VkCommandBuffer cmd = g.cmds[ci];
  dev_fn<PFN_vkResetFences>("vkResetFences")(g.device, 1, &g.fences[ci]);
  dev_fn<PFN_vkResetCommandBuffer>("vkResetCommandBuffer")(cmd, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  dev_fn<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(cmd, &bi);

  // Copy the real frame into history (layout PRESENT_SRC -> TRANSFER_SRC -> back).
  VkImage real_img = g.images[real_idx];
  barrier(cmd, real_img, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
          VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_READ_BIT,
          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  barrier(cmd, g.hist[cur_slot], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          0, VK_ACCESS_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {g.extent.width, g.extent.height, 1};
  dev_fn<PFN_vkCmdCopyImage>("vkCmdCopyImage")(
      cmd, real_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      g.hist[cur_slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  barrier(cmd, real_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
          VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
  barrier(cmd, g.hist[cur_slot], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
  if (have_prev)
    barrier(cmd, g.hist[prev_slot], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

  bool gen_ok = have_prev && !extra_idx.empty();
  if (gen_ok) {
    zerofg::Image prev{}, cur{};
    prev.image = g.hist[prev_slot]; prev.view = g.hist_view[prev_slot];
    prev.layout = VK_IMAGE_LAYOUT_GENERAL; prev.format = g.format;
    prev.width = g.extent.width; prev.height = g.extent.height;
    prev.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    prev.sequence = g.seq;      // previous real frame id
    cur = prev;
    cur.image = g.hist[cur_slot]; cur.view = g.hist_view[cur_slot];
    cur.sequence = g.seq + 1;   // current real frame id
    for (size_t i = 0; i < extra_idx.size(); i++) {
      zerofg::Image out{};
      out.image = g.images[extra_idx[i]];
      out.view = g.views[extra_idx[i]];
      out.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
      out.format = g.format;
      out.width = g.extent.width; out.height = g.extent.height;
      out.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT;
      float phase = float(i + 1) / float(mult);
      // Rotate contexts: reusing index 0 every frame overwrites working
      // resources still in flight on a saturated GPU.
      auto st = g.fg->Interpolate(cmd, uint32_t(g.fg_ctx), prev, cur, phase, out);
      g.fg_ctx = (g.fg_ctx + 1) % 8;
      if (st != zerofg::Status::kSuccess) {
        ZLOG("ZeroFG Interpolate failed (%d); disabling for session", int(st));
        gen_ok = false;
        disable_fg("ZeroFG Interpolate failed");
        break;
      }
    }
  }
  if (!gen_ok && !extra_idx.empty()) {
    // Return acquired images with a copy of the real frame (no garbage).
    for (uint32_t idx : extra_idx) {
      barrier(cmd, g.images[idx], VK_IMAGE_LAYOUT_UNDEFINED,
              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
      dev_fn<PFN_vkCmdCopyImage>("vkCmdCopyImage")(
          cmd, g.hist[cur_slot], VK_IMAGE_LAYOUT_GENERAL,
          g.images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      barrier(cmd, g.images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    }
  }
  dev_fn<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd);

  // Submit: wait DXVK's present semaphores + our acquire semaphores; signal
  // one binary semaphore per present that follows (generated + real).
  std::vector<VkSemaphore> waits(pi->pWaitSemaphores,
                                 pi->pWaitSemaphores + pi->waitSemaphoreCount);
  waits.insert(waits.end(), extra_acquire_sems.begin(), extra_acquire_sems.end());
  std::vector<VkPipelineStageFlags> wait_stages(waits.size(),
                                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
  std::vector<VkSemaphore> signals;
  for (size_t i = 0; i < extra_idx.size() + 1; i++) signals.push_back(next_sem());
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.waitSemaphoreCount = uint32_t(waits.size());
  si.pWaitSemaphores = waits.empty() ? nullptr : waits.data();
  si.pWaitDstStageMask = wait_stages.empty() ? nullptr : wait_stages.data();
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  si.signalSemaphoreCount = uint32_t(signals.size());
  si.pSignalSemaphores = signals.data();
  VkResult sr = dev_fn<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, 1, &si, g.fences[ci]);
  g.seq++;
  g.hist_valid = true;
  if (sr != VK_SUCCESS) {
    ZLOG("ZeroFG submit failed (%d); disabling", int(sr));
    disable_fg("ZeroFG submit failed");
    for (size_t i = 0; i < extra_idx.size(); i++)
      present_one(queue, extra_idx[i], extra_acquire_sems[i]);
    VkPresentInfoKHR rp = *pi;
    rp.waitSemaphoreCount = 0; rp.pWaitSemaphores = nullptr;
    return real_present(queue, &rp);
  }

  // Present generated frames first, paced, then the real frame.
  // Generated frame sits at the midpoint: at 25 FPS real (40 ms) x2 needs
  // ~20 ms spacing. The old 8 ms cap bunched S+R together (8/32 ms judder).
  double pace_ms = g.interval_ema_ms > 0
      ? std::min(g.interval_ema_ms / mult, 25.0) : 0;
  for (size_t i = 0; i < extra_idx.size(); i++) {
    present_one(queue, extra_idx[i], signals[i]);
    g.generated++;
    if (pace_ms > 0.5)
      std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(pace_ms));
  }
  VkPresentInfoKHR rp = *pi;
  rp.waitSemaphoreCount = 1;
  rp.pWaitSemaphores = &signals.back();
  VkResult r = real_present(queue, &rp);
  if (g.presents % 300 == 0 || (g.generated && (g.generated % 300) < uint64_t(mult)))
    ZLOG("ZeroFG x%d presents %llu generated %llu skipped %llu interval %.1fms", mult,
         (unsigned long long)g.presents, (unsigned long long)g.generated,
         (unsigned long long)g.skipped, g.interval_ema_ms);
  return r;
}

void VKAPI_CALL wrap_DestroyDevice(VkDevice dev, const VkAllocationCallbacks* alloc) {
  // Resolve the real entry point BEFORE clearing state: afterwards
  // dev_fn() has no device/instance left to resolve through and the
  // device would silently never be destroyed.
  auto fn = dev_fn_for<PFN_vkDestroyDevice>(dev, "vkDestroyDevice");
  {
    std::lock_guard<std::mutex> lk(g.mu);
    if (dev == g.device) {
      g.fg.reset();
      destroy_history();
      g.device = VK_NULL_HANDLE;
      g.device_owner = VK_NULL_HANDLE;
      g.swapchain = VK_NULL_HANDLE;
      g.images.clear(); g.views.clear();
      g.pool = VK_NULL_HANDLE; g.pool_family = UINT32_MAX;
      std::memset(g.cmds, 0, sizeof g.cmds);
      std::memset(g.fences, 0, sizeof g.fences);
      std::memset(g.sems, 0, sizeof g.sems);
      g.queue_family.clear();
      g.hist_valid = false; g.fg_tried = false;
    }
    g.device_instance.erase(dev);
    g.device_phys.erase(dev);
    g.device_queue_families.erase(dev);
  }
  if (fn) fn(dev, alloc);
  else ZLOG("vkDestroyDevice unresolved; device leaked");
}

void VKAPI_CALL wrap_DestroyInstance(VkInstance inst, const VkAllocationCallbacks* alloc) {
  // DXVK destroys probe instances while other instances (DXGI factory)
  // stay alive and later create the real device (2026-12-13 092416 log).
  // Only forget THIS instance: clearing all cached state here is what
  // made the following vkCreateDevice resolve through NULL and fail.
  // Never query through the instance after destroying it either — the
  // vendor driver dereferences a destroyed instance and crashes instead
  // of returning NULL (2026-12-13 085017 log).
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
      // Device should already be destroyed; if not, its handles die with
      // the instance, so just forget them (destroying history images on
      // a device whose instance is going away is not safe either).
      g.fg.reset();
      g.hist[0] = g.hist[1] = VK_NULL_HANDLE;
      g.hist_mem[0] = g.hist_mem[1] = VK_NULL_HANDLE;
      g.hist_view[0] = g.hist_view[1] = VK_NULL_HANDLE;
      g.device = VK_NULL_HANDLE;
      g.device_owner = VK_NULL_HANDLE;
      g.phys = VK_NULL_HANDLE;
      g.swapchain = VK_NULL_HANDLE;
      g.images.clear(); g.views.clear();
      g.pool = VK_NULL_HANDLE; g.pool_family = UINT32_MAX;
      std::memset(g.cmds, 0, sizeof g.cmds);
      std::memset(g.fences, 0, sizeof g.fences);
      std::memset(g.sems, 0, sizeof g.sems);
      g.queue_family.clear();
      g.hist_valid = false; g.fg_tried = false;
      g.sync2_enabled = g.storage_ext_enabled = g.float16_enabled = false;
    }
    if (g.instance == inst) g.instance = any_live_instance();
    ZLOG("vkDestroyInstance: owns_device %d, %zu live instances remain",
         int(owns_device), g.instance_api.size());
  }
  if (fn) fn(inst, alloc);
  else ZLOG("vkDestroyInstance unresolved; instance leaked");
}

VkResult VKAPI_CALL wrap_EnumeratePhysicalDevices(VkInstance inst, uint32_t* count,
                                                  VkPhysicalDevice* devices) {
  auto fn = real_fn<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices", inst);
  if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = fn(inst, count, devices);
  if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && devices && count) {
    for (uint32_t i = 0; i < *count; i++) g.phys_instance[devices[i]] = inst;
    ZLOG("vkEnumeratePhysicalDevices: %u devices on instance (%zu live instances)",
         *count, g.instance_api.size());
  }
  return r;
}

VkResult VKAPI_CALL wrap_EnumeratePhysicalDeviceGroups(
    VkInstance inst, uint32_t* count, VkPhysicalDeviceGroupProperties* groups) {
  auto fn = real_fn<PFN_vkEnumeratePhysicalDeviceGroups>(
      "vkEnumeratePhysicalDeviceGroups", inst);
  if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
  VkResult r = fn(inst, count, groups);
  if ((r == VK_SUCCESS || r == VK_INCOMPLETE) && groups && count) {
    for (uint32_t i = 0; i < *count; i++)
      for (uint32_t j = 0; j < groups[i].physicalDeviceCount; j++)
        g.phys_instance[groups[i].physicalDevices[j]] = inst;
  }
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

extern "C" PFN_vkVoidFunction rottr_zerofg_gipa(void* real_gipa, VkInstance inst,
                                                const char* name) {
  auto real = reinterpret_cast<PFN_vkGetInstanceProcAddr>(real_gipa);
  if (!multiplier() || !name) return real(inst, name);  // off: pure pass-through
  if (!g.real_gipa) g.real_gipa = real;
  if (inst) {
    // DXVK keeps several instances alive at once and destroys probe
    // instances while the factory instance lives on. Track every live
    // instance (apiVersion filled in by wrap_CreateInstance; 0 = seen
    // here first) instead of overwriting one cached handle, and do not
    // drop real_gdpa: it dispatches on the device argument.
    if (!g.instance_api.count(inst)) g.instance_api[inst] = 0;
    if (!instance_live(g.instance)) g.instance = inst;
    // Capture the real entry point while this instance is live. If DXVK
    // later destroys every instance we know about, the captured loader
    // trampoline still dispatches on the handle argument — resolving
    // through NULL instead returns NULL for non-global functions, which
    // is what failed the real vkCreateDevice in the 092416 log.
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
      return rottr_zerofg_gipa(reinterpret_cast<void*>(g.real_gipa), i, n);
    });
  if (auto f = lookup(name)) return f;
  return real(inst, name);
}
extern "C" void rottr_zerofg_reset() {
  // Called from SDL_main after stderr.log is open: if the first hook call
  // happened before the freopen (static init / driver probe), its one-time
  // log went to the original stderr and was lost (2026-12-13 logs had the
  // SDL_main marker but no hook line). Re-read env and log loudly here.
  std::lock_guard<std::mutex> lk(g.mu);
  g_multiplier = -1;
  g.disabled = false;
  g.disabled_reason = nullptr;
  g.presents = 0;
  g.gate_logged_mask = 0;
  ZLOG("reset at SDL_main, multiplier=%d", multiplier());
}
#else
// Host build: no ZeroFG, pure pass-through (signature matches prepare.py hook).
extern "C" void* rottr_zerofg_gipa(void* real_gipa, void* inst, const char* name) {
  using Gipa = void* (*)(void*, const char*);
  return reinterpret_cast<Gipa>(real_gipa)(inst, name);
}
#endif
