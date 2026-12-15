"""Prepare the pinned zlib-licensed DXVK native 1.9.2b (d3d11 + dxgi) for
ARM64 Android and a headless Linux host.

  prepare.py <dxvk-native checkout> <output dir>

Generic ARM64/Android adaptations follow nfsu2-recompiled's
ports/dxvk_android/prepare.py (MIT); the Direct3D 11 parts are this project's.
Every patch asserts its anchor text, so a different DXVK revision fails loudly.
"""
import argparse, hashlib, pathlib, shutil, subprocess

PIN = "c8dc91fabd00cac11d697ccf07426e798393cd40"
ap = argparse.ArgumentParser()
ap.add_argument("source", type=pathlib.Path)
ap.add_argument("output", type=pathlib.Path)
args = ap.parse_args()
rev = subprocess.check_output(["git", "-C", str(args.source), "rev-parse", "HEAD"], text=True).strip()
if rev != PIN:
    raise SystemExit("Unexpected DXVK revision: " + rev)
if args.output.exists():
    shutil.rmtree(args.output)
args.output.mkdir(parents=True)
for d in ("src", "include"):
    shutil.copytree(args.source / d, args.output / d)
shutil.copy2(args.source / "LICENSE", args.output / "LICENSE")
here = pathlib.Path(__file__).parent
nfs = here / "include"
if not (nfs / "vulkan_android.h").is_file():
    nfs = here / ".." / ".." / "third_party" / "dxvk_android_include"
for h in ("vulkan_android.h", "vulkan_xlib.h"):
    shutil.copy2(nfs / h, args.output / "include/vulkan" / h)


def replace(path, old, new, count=1):
    f = args.output / path
    t = f.read_text()
    if t.count(old) < 1:
        raise SystemExit(f"Patch mismatch: {path}: {old[:60]!r}")
    f.write_text(t.replace(old, new, count) if count else t.replace(old, new))


# ---- ARM64: no x86 intrinsics -------------------------------------------
replace("src/util/util_bit.h", "#pragma once", "#pragma once\n#include <cstdint>")
replace("src/util/util_bit.h", "#ifndef _MSC_VER", "#if defined(__i386__) || defined(__x86_64__)\n#ifndef _MSC_VER")
replace("src/util/util_bit.h", '#include "util_likely.h"', '#endif // x86 intrinsics\n#include "util_likely.h"')
replace("src/util/util_bit.h", "#elif defined(__GNUC__) || defined(__clang__)\n    uint32_t res;",
        "#elif defined(__aarch64__) || defined(__arm__)\n    return n ? __builtin_ctz(n) : 32;\n    #elif defined(__GNUC__) || defined(__clang__)\n    uint32_t res;")
replace("src/util/util_bit.h", "#if defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)", "#if defined(__i386__) || defined(__x86_64__)")
replace("src/util/sync/sync_spinlock.h", "_mm_pause();",
        '#if defined(__aarch64__) || defined(__arm__)\n        asm volatile("yield");\n#else\n        _mm_pause();\n#endif')
replace("src/util/util_vector.h", "    __m128 value = _mm_load_ps(a.data);",
        "#if defined(__aarch64__) || defined(__arm__)\n    for (unsigned i = 0; i < 4; ++i) result.data[i] = a.data[i] == a.data[i] ? a.data[i] : 0.0f;\n#else\n    __m128 value = _mm_load_ps(a.data);")
replace("src/util/util_vector.h", "    _mm_store_ps(result.data, value);", "    _mm_store_ps(result.data, value);\n#endif")

# ---- logging: everything through one host hook (logcat / runtime log) ----
replace("src/util/log/log.cpp", '#include "log.h"\n',
        '#include "log.h"\nextern "C" __attribute__((weak)) void hp_dxvk_log(int level, const char* line);\n')
replace("src/util/log/log.cpp", "        std::cerr << prefix << line << std::endl;\n",
        "        std::cerr << prefix << line << std::endl;\n        if (hp_dxvk_log) hp_dxvk_log(int(level), line.c_str());\n")

# ---- Android presents landscape images as SUBOPTIMAL every frame ----------
replace("src/d3d11/d3d11_swapchain.cpp",
        "    if (status != VK_SUCCESS)\n      RecreateSwapChain(m_vsync);",
        "    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)\n      RecreateSwapChain(m_vsync);")

# ---- d3d11 and dxgi live in one library here: one logger instance ---------
replace("src/dxgi/dxgi_main.cpp", '  Logger Logger::s_instance("dxgi.log");\n', '  // logger instance: see d3d11_main.cpp (single library)\n')

# DXVK caps allocations at 80% of the reported heap on unified-memory devices.
# That presumes a real heap size; lavapipe (host tests) reports a fixed 2 GB,
# less than the game uses for one track. HP_DXVK_NO_HEAP_BUDGET=1 lifts the cap.
replace("src/dxvk/dxvk_memory.cpp",
        "        m_memHeaps[i].budget = (8 * m_memProps.memoryHeaps[i].size) / 10;",
        "        m_memHeaps[i].budget = env::getEnvVar(\"HP_DXVK_NO_HEAP_BUDGET\").empty() ? (8 * m_memProps.memoryHeaps[i].size) / 10 : 0;")

# Qualcomm's proprietary driver (seen on Adreno 830, driver 512.800.72): a fragment
# shader that declares the SignedZeroInfNanPreserve execution mode
# (VK_KHR_shader_float_controls) reads gl_FragCoord as (0,0). Every full-screen
# pass of the engine derives its texture coordinates from SV_Position, so the
# whole post-processing chain collapsed to one texel. d3d11.floatControls
# therefore defaults to off on that driver (a dxvk.conf entry still overrides).
replace("src/d3d11/d3d11_options.cpp",
        "    this->floatControls         = config.getOption<bool>(\"d3d11.floatControls\", true);",
        "    this->floatControls         = config.getOption<bool>(\"d3d11.floatControls\",\n"
        "      devInfo.khrDeviceDriverProperties.driverID != VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR);")
# ---- implicit flush at render-target changes under the bridge's control ----------
replace("src/d3d11/d3d11_context_imm.cpp", '          ID3D11DepthStencilView*           pDepthStencilView) {\n    FlushImplicit(TRUE);\n    \n    D3D11DeviceContext::OMSetRenderTargets(', '          ID3D11DepthStencilView*           pDepthStencilView) {\n    if (int m = hp_rp_mode()) { if (m == 2) Flush(); else TmBarrier(); } else if (hp_rt_change_flush()) FlushImplicit(TRUE);\n    \n    D3D11DeviceContext::OMSetRenderTargets(')
replace("src/d3d11/d3d11_context_imm.cpp", '    const UINT*                             pUAVInitialCounts) {\n    FlushImplicit(TRUE);\n\n    D3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews(', '    const UINT*                             pUAVInitialCounts) {\n    if (int m = hp_rp_mode()) { if (m == 2) Flush(); else TmBarrier(); } else if (hp_rt_change_flush()) FlushImplicit(TRUE);\n\n    D3D11DeviceContext::OMSetRenderTargetsAndUnorderedAccessViews(')
replace("src/d3d11/d3d11_context_imm.cpp", 'namespace dxvk {\n  \n  D3D11ImmediateContext::D3D11ImmediateContext(', '// tm: the bridge places the submission boundaries between render passes itself (rp_split\n// in gfx/d3d11_bridge.cpp), because on Adreno a boundary between certain passes decides\n// whether a frame comes out right. DXVK\'s timer-driven flush at a render-target change\n// would add one wherever 750 us happen to have passed. g_hp_dxvk_implicit_flush = 0 turns\n// that one off (the other implicit flushes -- query polls, busy resources -- stay);\n// HP_DXVK_IMPLICIT_FLUSH sets it, the bridge chooses the default.\nextern "C" { int g_hp_dxvk_implicit_flush = -1; int hp_rp_mode(void); }\nstatic inline bool hp_rt_change_flush() {\n  if (g_hp_dxvk_implicit_flush < 0) {\n    const char* e = getenv("HP_DXVK_IMPLICIT_FLUSH");\n    g_hp_dxvk_implicit_flush = e && *e ? atoi(e) : 1;\n  }\n  return g_hp_dxvk_implicit_flush != 0;\n}\n\nnamespace dxvk {\n  \n  D3D11ImmediateContext::D3D11ImmediateContext(')
replace("src/d3d11/d3d11_context_imm.cpp", '#include "d3d11_cmdlist.h"', '#include <cstdlib>\n#include "d3d11_cmdlist.h"')

# ---- Command buffers in flight ---------------------------------------------
# The bridge splits render passes with a Flush (one submission each) where Adreno needs it
# (gfx/d3d11_bridge.cpp, rp_split): ~40 submissions per frame in a race. DXVK 1.9 lets only
# 18 command buffers be submitted-but-unfinished; beyond that the CS thread waits for the
# GPU, so the next frame could not be recorded while the GPU drew this one and CPU and GPU
# ran one after the other (frame time = CPU + GPU, "in Present" ~ GPU time). 96 covers
# about two frames; the frame latency limit (3 frames) still bounds how far ahead the CPU runs.
replace("src/dxvk/dxvk_limits.h", "    MaxNumQueuedCommandBuffers  =    18,", "    MaxNumQueuedCommandBuffers  =    96,")

# ---- Render-pass split without a submission (TM_RP_BARRIER) --------------------
# The bridge's Adreno render-pass splits (rp_split) were Flushes: ~40 submissions per frame,
# costing CPU time and about a third of the GPU time. hp_dxvk_barrier() ends the render
# pass and records a full memory barrier instead, in the same command buffer.
replace("src/dxvk/dxvk_context.h", "    void flushCommandList();\n",
        "    void flushCommandList();\n\n    /** tm: end the render pass, full memory barrier (render-pass split without a submission) */\n    void tmFullBarrier();\n")
replace("src/dxvk/dxvk_context.cpp", "  void DxvkContext::beginQuery(const Rc<DxvkGpuQuery>& query) {",
        "  void DxvkContext::tmFullBarrier() {\n"
        "    this->spillRenderPass(true);\n"
        "    m_execBarriers.recordCommands(m_cmd);\n"
        "    this->emitMemoryBarrier(0,\n"
        "      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,\n"
        "      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);\n"
        "  }\n\n\n"
        "  void DxvkContext::beginQuery(const Rc<DxvkGpuQuery>& query) {")
replace("src/d3d11/d3d11_context_imm.h", "    void STDMETHODCALLTYPE Flush();\n",
        "    void STDMETHODCALLTYPE Flush();\n\n    void TmBarrier();\n")
replace("src/d3d11/d3d11_context_imm.cpp", "  void STDMETHODCALLTYPE D3D11ImmediateContext::Flush() {",
        "  void D3D11ImmediateContext::TmBarrier() {\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([] (DxvkContext* ctx) { ctx->tmFullBarrier(); });\n"
        "  }\n\n\n"
        "  void STDMETHODCALLTYPE D3D11ImmediateContext::Flush() {")
f = args.output / "src/d3d11/d3d11_context_imm.cpp"
f.write_text(f.read_text() + '\n// tm: called by the bridge (gfx/d3d11_bridge.cpp, rp_split)\n'
             'extern "C" void hp_dxvk_barrier(ID3D11DeviceContext* c) {\n'
             '  if (c->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) static_cast<dxvk::D3D11ImmediateContext*>(c)->TmBarrier();\n'
             '  else c->Flush();\n'
             '}\n')

# ---- Feature levels on smaller Adreno GPUs --------------------------------
# DXVK 1.9 asks for a set of Vulkan features per D3D feature level and offers the highest
# level whose set the GPU has. The Adreno 710 driver of the iPlay60 mini Turbo (driver
# 0615.84) lacks some of the 9_3..11_0 ones, so the game got level 9_2, took its low-end
# render path and crashed in it (0x007D1F40). Trackmania does not use stream output,
# multiple viewports or the other "nice to have" features below, so they are enabled when
# present and no longer decide the level. GPUs that have them all (Odin3, Adreno 830)
# behave exactly as before. The ones a GPU lacks are logged once.
D = "src/d3d11/d3d11_device.cpp"
import re
for feat in ("independentBlend", "multiViewport", "shaderImageGatherExtended", "dualSrcBlend", "imageCubeArray",
             "drawIndirectFirstInstance", "fragmentStoresAndAtomics", "multiDrawIndirect", "tessellationShader",
             "geometryShader", "shaderStorageImageWriteWithoutFormat",
             "depthClamp", "depthBiasClamp", "fillModeNonSolid", "sampleRateShading",
             "shaderClipDistance", "shaderCullDistance", "occlusionQueryPrecise", "fullDrawIndexUint32",
             "logicOp", "variableMultisampleRate", "vertexPipelineStoresAndAtomics"):
    m = re.search(r"\n( +enabled\.core\.features\.%s +)= VK_TRUE;" % feat, (args.output / D).read_text())
    if not m:
        raise SystemExit("Patch mismatch: %s: %s" % (D, feat))
    replace(D, m.group(1) + "= VK_TRUE;", m.group(1) + "= supported.core.features.%s;" % feat)
replace(D, "    enabled.shaderDrawParameters.shaderDrawParameters             = VK_TRUE;",
        "    enabled.shaderDrawParameters.shaderDrawParameters             = supported.shaderDrawParameters.shaderDrawParameters;")
replace(D, "      enabled.extTransformFeedback.transformFeedback              = VK_TRUE;\n      enabled.extTransformFeedback.geometryStreams                = VK_TRUE;",
        "      enabled.extTransformFeedback.transformFeedback              = supported.extTransformFeedback.transformFeedback;\n"
        "      enabled.extTransformFeedback.geometryStreams                = supported.extTransformFeedback.geometryStreams;")
replace(D, "    if (!adapter->checkFeatureSupport(features))\n      return false;",
        "    if (!adapter->checkFeatureSupport(features)) {\n"
        "      const auto& sf = adapter->features().core.features;\n"
        "      Logger::err(str::format(\"D3D11Device::CheckFeatureLevelSupport failed (fl=\", std::hex, featureLevel,\n"
        "        \" BC=\", sf.textureCompressionBC, \" GS=\", sf.geometryShader, \" clip=\", sf.shaderClipDistance,\n"
        "        \" cull=\", sf.shaderCullDistance, \" clamp=\", sf.depthClamp, \" nonSolid=\", sf.fillModeNonSolid,\n"
        "        \" sampleRate=\", sf.sampleRateShading, \" drawParam=\", adapter->features().shaderDrawParameters.shaderDrawParameters, \")\"));\n"
        "      return false;\n"
        "    }")
replace(D, "      enabled.core.features.vertexPipelineStoresAndAtomics        = supported.core.features.vertexPipelineStoresAndAtomics;\n    }\n    \n    return enabled;",
        "      enabled.core.features.vertexPipelineStoresAndAtomics        = supported.core.features.vertexPipelineStoresAndAtomics;\n    }\n    \n"
        "    static bool tmLogged = false;\n"
        "    if (!tmLogged && featureLevel >= D3D_FEATURE_LEVEL_11_0) {\n"
        "      tmLogged = true;\n"
        "      std::string m;\n"
        "      const auto& f = supported.core.features;\n"
        "      if (!f.geometryShader) m += \" geometryShader\";\n"
        "      if (!f.depthClamp) m += \" depthClamp\";\n"
        "      if (!f.fillModeNonSolid) m += \" fillModeNonSolid\";\n"
        "      if (!f.sampleRateShading) m += \" sampleRateShading\";\n"
        "      if (!f.shaderClipDistance) m += \" shaderClipDistance\";\n"
        "      if (!f.shaderCullDistance) m += \" shaderCullDistance\";\n"
        "      if (!f.occlusionQueryPrecise) m += \" occlusionQueryPrecise\";\n"
        "      if (!f.independentBlend) m += \" independentBlend\";\n"
        "      if (!f.multiViewport) m += \" multiViewport\";\n"
        "      if (!f.shaderImageGatherExtended) m += \" shaderImageGatherExtended\";\n"
        "      if (!f.dualSrcBlend) m += \" dualSrcBlend\";\n"
        "      if (!f.imageCubeArray) m += \" imageCubeArray\";\n"
        "      if (!f.drawIndirectFirstInstance) m += \" drawIndirectFirstInstance\";\n"
        "      if (!f.fragmentStoresAndAtomics) m += \" fragmentStoresAndAtomics\";\n"
        "      if (!f.vertexPipelineStoresAndAtomics) m += \" vertexPipelineStoresAndAtomics\";\n"
        "      if (!f.multiDrawIndirect) m += \" multiDrawIndirect\";\n"
        "      if (!f.tessellationShader) m += \" tessellationShader\";\n"
        "      if (!supported.shaderDrawParameters.shaderDrawParameters) m += \" shaderDrawParameters\";\n"
        "      if (!supported.extTransformFeedback.transformFeedback) m += \" transformFeedback\";\n"
        "      if (!m.empty()) Logger::warn(str::format(\"tm: GPU lacks optional features:\", m));\n"
        "    }\n"
        "    return enabled;")

# ---- House Party: Win32 waitable objects through the recompiled runtime ---------------------
# DXVK native has no Win32 events, so the frame latency waitable object (Unity's flip-model
# swap chain asks for one) threw, and ID3D11DeviceContext3::Flush1 never signalled its event.
# The runtime provides them as guest handles (runtime/src/k32_sync.c, hp_dxvk_* hooks).
HOOKS = ('#include <cstdint>\n'
         'extern "C" void* hp_dxvk_sem_create(uint32_t initial, uint32_t max);\n'
         'extern "C" void hp_dxvk_sem_release(void* h);\n'
         'extern "C" void hp_dxvk_event_set(void* h);\n'
         'extern "C" void hp_dxvk_handle_close(void* h);\n')
SW = "src/d3d11/d3d11_swapchain.cpp"
replace(SW, '#include "d3d11_swapchain.h"\n', '#include "d3d11_swapchain.h"\n' + HOOKS, 1)
replace(SW, '      throw DxvkError("DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT not supported on this platform.");',
        '      if (const char* hpMin = getenv("HP_FRAME_LATENCY")) m_frameLatency = std::max<uint32_t>(m_frameLatency, uint32_t(std::atoi(hpMin)));\n'
        '      m_frameLatencyEvent = hp_dxvk_sem_create(m_frameLatency ? m_frameLatency : 1, 16);')
replace(SW, '  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n#ifndef DXVK_NATIVE\n    CloseHandle(m_frameLatencyEvent);\n#endif',
        '  void D3D11SwapChain::DestroyFrameLatencyEvent() {\n#ifndef DXVK_NATIVE\n    CloseHandle(m_frameLatencyEvent);\n#else\n'
        '    if (m_frameLatencyEvent) hp_dxvk_handle_close(m_frameLatencyEvent);\n#endif')
replace(SW, '        ReleaseSemaphore(cFrameLatencyEvent, 1, nullptr);\n      });\n    }\n#endif',
        '        ReleaseSemaphore(cFrameLatencyEvent, 1, nullptr);\n      });\n    }\n#else\n'
        '    if (m_frameLatencyEvent) {\n'
        '      m_frameLatencySignal->setCallback(m_frameId, [cFrameLatencyEvent = m_frameLatencyEvent] () {\n'
        '        hp_dxvk_sem_release(cFrameLatencyEvent);\n'
        '      });\n'
        '    }\n#endif')
CI = "src/d3d11/d3d11_context_imm.cpp"
replace(CI, '#include <cstdlib>\n', '#include <cstdlib>\n' + HOOKS, 1)
replace(CI, '  void D3D11ImmediateContext::SignalEvent(HANDLE hEvent) {\n#ifndef DXVK_NATIVE',
        '  void D3D11ImmediateContext::SignalEvent(HANDLE hEvent) {\n#ifdef DXVK_NATIVE\n#define SetEvent(h) hp_dxvk_event_set(h)\n#endif\n#if 1')

# ---- HP_DXVK_ADRENO_SIM=1: a desktop GPU reports what the Adreno 730 lacks ----------------
# Host test aid (lavapipe): without these the game takes other paths than on the device.
AD = "src/dxvk/dxvk_adapter.cpp"
replace(AD, "    m_deviceExtensions = DxvkNameSet::enumDeviceExtensions(m_vki, m_handle);",
        "    m_deviceExtensions = DxvkNameSet::enumDeviceExtensions(m_vki, m_handle);\n"
        "    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {\n"
        "      DxvkExt a = { VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "      DxvkExt b = { VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "      DxvkExt c = { VK_EXT_4444_FORMATS_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "      m_deviceExtensions.disableExtension(a); m_deviceExtensions.disableExtension(b); m_deviceExtensions.disableExtension(c);\n"
        "    }")
replace(AD, "    this->queryDeviceFeatures();\n    this->queryDeviceQueues();",
        "    this->queryDeviceFeatures();\n"
        "    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {\n"
        "      auto& f = m_deviceFeatures.core.features;\n"
        "      f.multiViewport = VK_FALSE; f.shaderFloat64 = VK_FALSE; f.shaderInt64 = VK_FALSE;\n"
        "      Logger::warn(\"HP_DXVK_ADRENO_SIM: no multiViewport, float64/int64, viewport index layer, depth clip enable, 4444\");\n"
        "    }\n"
        "    this->queryDeviceQueues();")

# ---- HP_DXVK_EDS=0: without VK_EXT_extended_dynamic_state (dynamic vertex strides) -----------
# A debugging switch: some Qualcomm drivers are reported to fetch vertices with wrong dynamic
# strides. It was not the cause of the Tab S8 mosaic (odd swap chain height, HouseActivity).
replace(AD, "    this->queryDeviceFeatures();\n    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {",
        "    {\n"
        "      std::string eds = env::getEnvVar(\"HP_DXVK_EDS\");\n"
                "      if (eds == \"0\") {\n"
        "        DxvkExt e = { VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, DxvkExtMode::Optional };\n"
        "        m_deviceExtensions.disableExtension(e);\n"
        "        Logger::info(\"VK_EXT_extended_dynamic_state disabled (HP_DXVK_EDS=0)\");\n"
        "      }\n"
        "    }\n"
        "    this->queryDeviceFeatures();\n    if (!env::getEnvVar(\"HP_DXVK_ADRENO_SIM\").empty()) {")

# ---- free empty memory chunks ----------------------------------------------------------------
# DXVK 1.9 never returns a 128 MB chunk to the driver once allocated, so loading peaks (staging
# buffers for texture uploads) stay resident: House Party's menu held 2.8 GB of GPU memory for
# 1.25 GB in use, and Android killed the game while it loaded the house on an 8 GB tablet.
# Empty chunks are freed now, keeping one spare per memory type.
MH = "src/dxvk/dxvk_memory.h"
replace(MH, "    void free(\n            VkDeviceSize  offset,\n            VkDeviceSize  length);\n    \n  private:\n    \n    struct FreeSlice {",
        "    void free(\n            VkDeviceSize  offset,\n            VkDeviceSize  length);\n\n"
        "    /** hp: true when nothing in the chunk is allocated */\n"
        "    bool isEmpty() const {\n"
        "      return m_freeList.size() == 1 && m_freeList[0].offset == 0 && m_freeList[0].length == m_memory.memSize;\n"
        "    }\n    \n  private:\n    \n    struct FreeSlice {")
MC = "src/dxvk/dxvk_memory.cpp"
replace(MC, "          VkDeviceSize          length) {\n    chunk->free(offset, length);\n  }",
        "          VkDeviceSize          length) {\n    chunk->free(offset, length);\n\n"
        "    if (chunk->isEmpty()) {\n"
        "      uint32_t empty = 0;\n"
        "      for (const auto& c : type->chunks)\n"
        "        empty += c->isEmpty() ? 1 : 0;\n"
        "      if (empty > 1) {\n"
        "        for (auto i = type->chunks.begin(); i != type->chunks.end(); i++) {\n"
        "          if (i->ptr() == chunk) { type->chunks.erase(i); break; }   // the destructor frees the device memory\n"
        "        }\n"
        "      }\n"
        "    }\n  }")

# ---- HP_MEMLOG: device memory allocations (sizes, memory type, heap totals) ---------------------
replace(MC, "namespace dxvk {\n", "namespace dxvk {\n\n"
        "  // hp: HP_MEMLOG=1 logs device memory allocations of 8 MB and more and every 64 MB step of a heap\n"
        "  static void hpMemLog(const char* op, uint32_t typeId, VkDeviceSize size, bool dedicated, VkDeviceSize heapTotal) {\n"
        "    static int on = -1;\n"
        "    if (on < 0) on = env::getEnvVar(\"HP_MEMLOG\").empty() ? 0 : 1;\n"
        "    static VkDeviceSize lastStep = 0;\n"
        "    VkDeviceSize step = heapTotal >> 26;\n"
        "    if (!on || (size < (8u << 20) && step == lastStep)) return;\n"
        "    lastStep = step;\n"
        "    Logger::warn(str::format(\"hp mem \", op, \" type \", typeId, dedicated ? \" dedicated \" : \" \", size >> 10, \" KB, heap now \", heapTotal >> 20, \" MB\"));\n"
        "  }\n", 1)
replace(MC, "    type->heap->stats.memoryAllocated += size;\n    m_device->adapter()->notifyHeapMemoryAlloc(type->heapId, size);\n",
        "    type->heap->stats.memoryAllocated += size;\n    m_device->adapter()->notifyHeapMemoryAlloc(type->heapId, size);\n"
        "    hpMemLog(\"alloc\", type->memTypeId, size, dedAllocInfo != nullptr, type->heap->stats.memoryAllocated);\n")
replace(MC, "    type->heap->stats.memoryAllocated -= memory.memSize;\n    m_device->adapter()->notifyHeapMemoryFree(type->heapId, memory.memSize);\n",
        "    type->heap->stats.memoryAllocated -= memory.memSize;\n    m_device->adapter()->notifyHeapMemoryFree(type->heapId, memory.memSize);\n"
        "    hpMemLog(\"free\", type->memTypeId, memory.memSize, false, type->heap->stats.memoryAllocated);\n")

# ---- smaller memory chunks ----------------------------------------------------------------------
# 128 MB chunks per memory type (and per priority) cost hundreds of MB on a phone where GPU memory
# is system memory: a D3D11 device that Unity only creates to probe the GPU held 768 MB. Chunks
# are 32 MB now (HP_DXVK_CHUNK_MB overrides); bigger allocations get their own device memory.
replace(MC, "#include \"dxvk_device.h\"\n", "#include <cstdlib>\n\n#include \"dxvk_device.h\"\n", 1)
replace(MC, "    // Default to a chunk size of 128 MiB\n    VkDeviceSize chunkSize = 128 << 20;\n",
        "    // hp: 32 MiB chunks (HP_DXVK_CHUNK_MB)\n    VkDeviceSize chunkSize = 32 << 20;\n"
        "    std::string hpChunk = env::getEnvVar(\"HP_DXVK_CHUNK_MB\");\n"
        "    if (!hpChunk.empty() && std::atoi(hpChunk.c_str()) > 0)\n"
        "      chunkSize = VkDeviceSize(std::atoi(hpChunk.c_str())) << 20;\n")
replace(MC, "  DxvkMemoryAllocator::~DxvkMemoryAllocator() {\n    \n  }",
        "  DxvkMemoryAllocator::~DxvkMemoryAllocator() {\n"
        "    if (!env::getEnvVar(\"HP_MEMLOG\").empty())\n"
        "      Logger::warn(\"hp mem allocator destroyed\");\n  }")

# Device-local resources of a quarter chunk and more get their own device memory: freed render
# targets and shadow maps would otherwise leave holes in the chunks that smaller allocations rarely
# fill. Host-visible memory (staging, dynamic buffers - short-lived, every frame) stays in chunks:
# a vkAllocateMemory per upload cost ~5 % of the main thread on Adreno (kgsl ioctls).
replace(MC, "    if (size >= type->chunkSize || dedAllocInfo) {\n      DxvkDeviceMemory devMem = this->tryAllocDeviceMemory(",
        "    if (size >= (isDeviceLocal && !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? type->chunkSize / 4 : type->chunkSize) || dedAllocInfo) {\n      DxvkDeviceMemory devMem = this->tryAllocDeviceMemory(")

# ---- GetFrameStatistics: a real SyncQPCTime ------------------------------------------------------
# DXVK native fills SyncQPCTime only on Windows. Unity derives its unscaled clock from it: with the
# caller's uninitialised stack value Time.unscaledTime froze (43080.6 s) and unscaledDeltaTime sat at
# its 1e-5 minimum, so every UI pop-in animation (settings, dialogue, game menu) stayed at ~0 scale.
# The guest's QueryPerformanceCounter clock (runtime) is used now; the refresh counts follow the
# present count (one refresh per present).
DS = "src/dxgi/dxgi_swapchain.cpp"
replace(DS, '#include "dxgi_swapchain.h"\n', '#include "dxgi_swapchain.h"\n\nextern "C" uint64_t w64_qpc(void);\n', 1)
replace(DS, "    pStats->PresentRefreshCount = 0;\n    pStats->SyncRefreshCount = 0;\n#ifdef _WIN32\n    QueryPerformanceCounter(&pStats->SyncQPCTime);\n#endif\n",
        "    pStats->PresentRefreshCount = m_presentCount;\n    pStats->SyncRefreshCount = m_presentCount;\n#ifdef _WIN32\n    QueryPerformanceCounter(&pStats->SyncQPCTime);\n#else\n"
        "    pStats->SyncQPCTime.QuadPart = int64_t(w64_qpc());\n#endif\n")

# ---- SetMaximumFrameLatency on the waitable object --------------------------------------------
# DXVK native raised the waitable semaphore only on Windows: when Unity asked for 2 queued frames
# after creating the swap chain the guest still waited for every frame to be presented before
# starting the next (CPU and GPU each ~30 % busy on the Odin 3). The runtime semaphore is raised
# now; HP_FRAME_LATENCY sets a minimum.
replace(SW, "#ifdef _WIN32\n    if (m_frameLatencyEvent) {\n      // Windows DXGI does not seem to handle the case where the new maximum\n",
        "    if (const char* hpMin = getenv(\"HP_FRAME_LATENCY\"))\n      MaxLatency = std::max<UINT>(MaxLatency, UINT(std::atoi(hpMin)));\n"
        "    Logger::warn(str::format(\"hp: SetMaximumFrameLatency \", MaxLatency, \" (was \", m_frameLatency, \")\"));\n"
        "#ifndef _WIN32\n    if (m_frameLatencyEvent && MaxLatency > m_frameLatency) {\n"
        "      for (UINT i = m_frameLatency; i < MaxLatency; i++)\n        hp_dxvk_sem_release(m_frameLatencyEvent);\n    }\n#endif\n"
        "#ifdef _WIN32\n    if (m_frameLatencyEvent) {\n      // Windows DXGI does not seem to handle the case where the new maximum\n")

# ---- Android background/resume: recreate VkSurfaceKHR when ANativeWindow changes ----------------
# On Android, leaving the app destroys the ANativeWindow and returning provides a new one. DXVK 1.9
# only recreates m_surface when vkGetPhysicalDeviceSurfaceCapabilitiesKHR returns SURFACE_LOST,
# which Adreno does not reliably return before vkCreateSwapchainKHR fails (killing Unity on resume).
PH = "src/vulkan/vulkan_presenter.h"
PC = "src/vulkan/vulkan_presenter.cpp"
replace(PH, "    bool hasSwapChain() const {\n      return m_swapchain;\n    }\n",
        "    bool hasSwapChain() const {\n      return m_swapchain;\n    }\n\n"
        "    bool surfaceStale() const;\n")
replace(PH, "    uint32_t m_imageIndex = 0;\n",
        "    uint64_t m_surfaceGen = 0;\n    uint32_t m_imageIndex = 0;\n")
replace(PC, '#include "../wsi/wsi_presenter.h"\n',
        '#include "../wsi/wsi_presenter.h"\n\n'
        'extern "C" __attribute__((weak)) uint64_t hp_wsi_surface_gen(void);\n')
replace(PC, "  PresenterInfo Presenter::info() const {\n",
        "  bool Presenter::surfaceStale() const {\n"
        "    return hp_wsi_surface_gen && m_surfaceGen != hp_wsi_surface_gen();\n"
        "  }\n\n"
        "  PresenterInfo Presenter::info() const {\n")
replace(PC, "    if (m_swapchain)\n      destroySwapchain();\n",
        "    if (m_swapchain)\n      destroySwapchain();\n\n"
        "#ifdef __ANDROID__\n"
        "    if (m_surface)\n"
        "      destroySurface();\n"
        "    {\n"
        "      VkResult sr = createSurface();\n"
        "      if (sr != VK_SUCCESS) {\n"
        "        m_info.imageCount = 0;\n"
        "        m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };\n"
        "        return sr == VK_ERROR_SURFACE_LOST_KHR ? VK_SUCCESS : sr;\n"
        "      }\n"
        "      if (hp_wsi_surface_gen)\n"
        "        m_surfaceGen = hp_wsi_surface_gen();\n"
        "    }\n"
        "#endif\n")
replace(PC, "    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),\n        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS)\n      return status;\n",
        "    if ((status = m_vkd->vkCreateSwapchainKHR(m_vkd->device(),\n        &swapInfo, nullptr, &m_swapchain)) != VK_SUCCESS) {\n"
        "#ifdef __ANDROID__\n"
        "      if (status == VK_ERROR_SURFACE_LOST_KHR || status == VK_ERROR_NATIVE_WINDOW_IN_USE_KHR) {\n"
        "        m_info.imageCount = 0;\n"
        "        m_info.format     = { VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };\n"
        "        return VK_SUCCESS;\n"
        "      }\n"
        "#endif\n"
        "      return status;\n"
        "    }\n")
replace(SW, "    if (status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR)\n      RecreateSwapChain(m_vsync);",
        "    if ((status != VK_SUCCESS && status != VK_SUBOPTIMAL_KHR) || !m_presenter->hasSwapChain() || m_presenter->surfaceStale())\n      RecreateSwapChain(m_vsync);")

CH = "src/d3d11/d3d11_context_imm.h"
replace(CH, '#ifndef DXVK_NATIVE\n#include "../util/sync/sync_signal.h"\n#endif', '#include "../util/sync/sync_signal.h"')
replace(CH, '#ifndef DXVK_NATIVE\n    Rc<sync::CallbackFence> m_eventSignal;\n#endif', '    Rc<sync::CallbackFence> m_eventSignal;')

# ---- HP_STUTTER: lightweight pipeline compile timing hook (no-op when HP_STUTTER unset) --------
for _pf, _is_c in (("src/dxvk/dxvk_graphics.cpp", "0"), ("src/dxvk/dxvk_compute.cpp", "1")):
    replace(_pf, "namespace dxvk {\n", 'extern "C" __attribute__((weak)) void hp_stutter_add_pipe(int is_compute, uint64_t us);\n\nnamespace dxvk {\n', 1)
    replace(_pf,
            "    // Time pipeline compilation for debugging purposes\n"
            "    dxvk::high_resolution_clock::time_point t0, t1;\n\n"
            "    if (Logger::logLevel() <= LogLevel::Debug)\n"
            "      t0 = dxvk::high_resolution_clock::now();\n",
            "    // Time pipeline compilation for debugging purposes\n"
            "    dxvk::high_resolution_clock::time_point t0 = dxvk::high_resolution_clock::now(), t1;\n", 1)
    replace(_pf,
            "    if (Logger::logLevel() <= LogLevel::Debug) {\n"
            "      t1 = dxvk::high_resolution_clock::now();\n",
            "    t1 = dxvk::high_resolution_clock::now();\n"
            "    if (hp_stutter_add_pipe) {\n"
            "      auto us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();\n"
            f"      hp_stutter_add_pipe({_is_c}, uint64_t(us > 0 ? us : 0));\n"
            "    }\n"
            "    if (Logger::logLevel() <= LogLevel::Debug) {\n", 1)

# ---- Persistent Vulkan pipeline cache (VkPipelineCache -> vk_pipeline.cache) --------------------
# DXVK 1.9 creates an empty VkPipelineCache every launch and never persists Adreno's compiled
# binary shaders to disk, so every launch recompiles all SPIR-V pipelines from scratch.
PCH = "src/dxvk/dxvk_pipecache.h"
PCC = "src/dxvk/dxvk_pipecache.cpp"
replace(PCH,
        "#include <fstream>\n",
        "#include <fstream>\n#include <mutex>\n")
replace(PCH,
        "    VkPipelineCache handle() const {\n      return m_handle;\n    }\n",
        "    VkPipelineCache handle() const {\n      return m_handle;\n    }\n\n"
        "    void noteCompiled();\n"
        "    void saveToDisk();\n")
replace(PCH,
        "    Rc<vk::DeviceFn>        m_vkd;\n    VkPipelineCache         m_handle;\n",
        "    Rc<vk::DeviceFn>        m_vkd;\n    VkPipelineCache         m_handle;\n"
        "    std::string             m_path;\n"
        "    std::mutex              m_saveMu;\n"
        "    std::atomic<uint32_t>   m_dirty{0};\n"
        "    std::atomic<bool>       m_anyCompiled{false};\n"
        "    std::atomic<int64_t>    m_lastSaveMs{0};\n"
        "    std::atomic<bool>       m_saving{false};\n")
replace(PCC,
        '#include "dxvk_pipecache.h"\n\nnamespace dxvk {',
        '#include "dxvk_pipecache.h"\n'
        '#include <cstdio>\n#include <mutex>\n#include <thread>\n#include <vector>\n\n'
        'namespace dxvk {\n'
        '  static std::mutex g_hpPipeCacheMu;\n'
        '  static DxvkPipelineCache* g_hpPipeCache = nullptr;\n'
        '}\n'
        'extern "C" void hp_dxvk_save_pipeline_cache(void) {\n'
        '  std::lock_guard<std::mutex> l(dxvk::g_hpPipeCacheMu);\n'
        '  if (dxvk::g_hpPipeCache) dxvk::g_hpPipeCache->saveToDisk();\n'
        '}\n\n'
        'namespace dxvk {')
replace(PCC,
        "    info.initialDataSize  = 0;\n    info.pInitialData     = nullptr;\n    \n"
        "    if (m_vkd->vkCreatePipelineCache(m_vkd->device(),\n        &info, nullptr, &m_handle) != VK_SUCCESS)\n"
        "      throw DxvkError(\"DxvkPipelineCache: Failed to create cache\");\n  }",
        "    std::vector<char> blob;\n"
        "    std::string dir = env::getEnvVar(\"DXVK_STATE_CACHE_PATH\");\n"
        "    if (!dir.empty()) {\n"
        "      m_path = dir + (*dir.rbegin() == '/' ? \"\" : \"/\") + \"vk_pipeline.cache\";\n"
        "      std::ifstream in(m_path, std::ios::binary | std::ios::ate);\n"
        "      if (in) {\n"
        "        auto sz = in.tellg();\n"
        "        if (sz > 0 && sz <= (64 << 20)) {\n"
        "          blob.resize(size_t(sz));\n"
        "          in.seekg(0);\n"
        "          if (!in.read(blob.data(), sz)) blob.clear();\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "    info.initialDataSize  = blob.size();\n"
        "    info.pInitialData     = blob.empty() ? nullptr : blob.data();\n"
        "    if (m_vkd->vkCreatePipelineCache(m_vkd->device(),\n        &info, nullptr, &m_handle) != VK_SUCCESS) {\n"
        "      info.initialDataSize = 0; info.pInitialData = nullptr;\n"
        "      if (m_vkd->vkCreatePipelineCache(m_vkd->device(),\n          &info, nullptr, &m_handle) != VK_SUCCESS)\n"
        "        throw DxvkError(\"DxvkPipelineCache: Failed to create cache\");\n"
        "    } else if (!blob.empty()) {\n"
        "      Logger::warn(str::format(\"hp: loaded VkPipelineCache (\", blob.size() >> 10, \" KB)\"));\n"
        "    }\n"
        "    std::lock_guard<std::mutex> l(g_hpPipeCacheMu);\n"
        "    g_hpPipeCache = this;\n"
        "  }\n\n"
        "  void DxvkPipelineCache::noteCompiled() {\n"
        "    if (m_path.empty()) return;\n"
        "    m_anyCompiled.store(true, std::memory_order_relaxed);\n"
        "    uint32_t d = m_dirty.fetch_add(1, std::memory_order_relaxed) + 1;\n"
        "    if (d < 32) return;\n"
        "    auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(\n"
        "      dxvk::high_resolution_clock::now().time_since_epoch()).count();\n"
        "    int64_t prev = m_lastSaveMs.load(std::memory_order_relaxed);\n"
        "    if (nowMs - prev < 15000) return;\n"
        "    if (!m_lastSaveMs.compare_exchange_strong(prev, nowMs)) return;\n"
        "    m_dirty.store(0, std::memory_order_relaxed);\n"
        "    if (m_saving.exchange(true)) return;\n"
        "    Rc<DxvkPipelineCache> self(this);\n"
        "    std::thread([self] () {\n"
        "      self->saveToDisk();\n"
        "      self->m_saving.store(false);\n"
        "    }).detach();\n"
        "  }\n\n"
        "  void DxvkPipelineCache::saveToDisk() {\n"
        "    if (m_path.empty() || !m_handle || !m_anyCompiled.load(std::memory_order_relaxed)) return;\n"
        "    std::lock_guard<std::mutex> sl(m_saveMu);\n"
        "    size_t sz = 0;\n"
        "    if (m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_handle, &sz, nullptr) != VK_SUCCESS || sz == 0)\n"
        "      return;\n"
        "    std::vector<char> buf(sz);\n"
        "    if (m_vkd->vkGetPipelineCacheData(m_vkd->device(), m_handle, &sz, buf.data()) != VK_SUCCESS || sz == 0)\n"
        "      return;\n"
        "    std::string tmp = m_path + \".tmp\";\n"
        "    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);\n"
        "    if (out && out.write(buf.data(), std::streamsize(sz))) {\n"
        "      out.close();\n"
        "      std::rename(tmp.c_str(), m_path.c_str());\n"
        "    }\n"
        "  }")
replace(PCC,
        "  DxvkPipelineCache::~DxvkPipelineCache() {\n"
        "    m_vkd->vkDestroyPipelineCache(\n      m_vkd->device(), m_handle, nullptr);\n  }",
        "  DxvkPipelineCache::~DxvkPipelineCache() {\n"
        "    { std::lock_guard<std::mutex> l(g_hpPipeCacheMu);\n"
        "      if (g_hpPipeCache == this) g_hpPipeCache = nullptr; }\n"
        "    saveToDisk();\n"
        "    m_vkd->vkDestroyPipelineCache(\n      m_vkd->device(), m_handle, nullptr);\n  }")

# ---- Lock-free pipeline compile + Async graphics pipeline compilation (dxvk-async) --------------
# 1) Never hold sync::Spinlock m_mutex across vkCreateGraphicsPipelines / vkCreateComputePipelines
#    (previously a background state-cache compile stalled the render thread on a 100%-CPU spinlock).
# 2) Compile new graphics pipelines asynchronously on low-priority worker threads (default on
#    Android; DXVK_ASYNC=0 disables) so camera turns / new NPCs don't hitch for 30-150 ms.
GH = "src/dxvk/dxvk_graphics.h"
GC = "src/dxvk/dxvk_graphics.cpp"
CC = "src/dxvk/dxvk_compute.cpp"
PMH = "src/dxvk/dxvk_pipemanager.h"
PMC = "src/dxvk/dxvk_pipemanager.cpp"
SCC = "src/dxvk/dxvk_state_cache.cpp"

replace(GH,
        "    VkPipeline pipeline() const {\n      return m_pipeline;\n    }\n",
        "    VkPipeline pipeline() const {\n      return m_pipeline;\n    }\n\n"
        "    void setPipeline(VkPipeline pipe) {\n      m_pipeline = pipe;\n    }\n")
replace(GH,
        "    void compilePipeline(\n      const DxvkGraphicsPipelineStateInfo&    state,\n      const DxvkRenderPass*                   renderPass);\n",
        "    void compilePipeline(\n      const DxvkGraphicsPipelineStateInfo&    state,\n      const DxvkRenderPass*                   renderPass);\n\n"
        "    void compilePipelineAsync(\n      const DxvkGraphicsPipelineStateInfo&    state,\n      const DxvkRenderPass*                   renderPass);\n")

replace(PMH,
        "#include <mutex>\n#include <unordered_map>\n",
        "#include <atomic>\n#include <condition_variable>\n#include <mutex>\n#include <queue>\n#include <unordered_map>\n#include <vector>\n")
replace(PMH,
        "    void stopWorkerThreads() const;\n",
        "    void stopWorkerThreads();\n\n"
        "    bool asyncEnabled() const { return m_asyncEnabled; }\n\n"
        "    void queueAsyncCompile(\n"
        "            DxvkGraphicsPipeline*           pipe,\n"
        "      const DxvkGraphicsPipelineStateInfo&  state,\n"
        "      const DxvkRenderPass*                 renderPass);\n")
replace(PMH,
        "    std::unordered_map<\n"
        "      DxvkGraphicsPipelineShaders,\n"
        "      DxvkGraphicsPipeline,\n"
        "      DxvkHash, DxvkEq> m_graphicsPipelines;\n",
        "    std::unordered_map<\n"
        "      DxvkGraphicsPipelineShaders,\n"
        "      DxvkGraphicsPipeline,\n"
        "      DxvkHash, DxvkEq> m_graphicsPipelines;\n\n"
        "    struct AsyncJob {\n"
        "      DxvkGraphicsPipeline*         pipe;\n"
        "      DxvkGraphicsPipelineStateInfo state;\n"
        "      const DxvkRenderPass*         renderPass;\n"
        "    };\n"
        "    bool                            m_asyncEnabled = false;\n"
        "    std::atomic<bool>               m_asyncStop{false};\n"
        "    dxvk::mutex                     m_asyncMu;\n"
        "    dxvk::condition_variable        m_asyncCv;\n"
        "    std::queue<AsyncJob>            m_asyncQueue;\n"
        "    std::vector<dxvk::thread>       m_asyncThreads;\n"
        "    void asyncWorkerFunc();\n")

replace(PMC,
        '#include "dxvk_state_cache.h"\n',
        '#include "dxvk_state_cache.h"\n#include <sys/resource.h>\n')
replace(PMC,
        "    if (useStateCache != \"0\" && device->config().enableStateCache)\n      m_stateCache = new DxvkStateCache(device, this, passManager);\n  }",
        "    if (useStateCache != \"0\" && device->config().enableStateCache)\n      m_stateCache = new DxvkStateCache(device, this, passManager);\n\n"
        "    std::string asyncEnv = env::getEnvVar(\"DXVK_ASYNC\");\n"
        "#ifdef __ANDROID__\n"
        "    m_asyncEnabled = asyncEnv.empty() || asyncEnv != \"0\";\n"
        "#else\n"
        "    m_asyncEnabled = !asyncEnv.empty() && asyncEnv != \"0\";\n"
        "#endif\n"
        "    if (m_asyncEnabled) {\n"
        "      uint32_t n = 2;\n"
        "      Logger::warn(str::format(\"hp: DXVK async pipeline compiler enabled (\", n, \" threads)\"));\n"
        "      for (uint32_t i = 0; i < n; i++)\n"
        "        m_asyncThreads.emplace_back([this] () { asyncWorkerFunc(); });\n"
        "    }\n  }")
replace(PMC,
        "  DxvkPipelineManager::~DxvkPipelineManager() {\n    \n  }",
        "  DxvkPipelineManager::~DxvkPipelineManager() {\n    stopWorkerThreads();\n  }\n\n"
        "  void DxvkPipelineManager::queueAsyncCompile(\n"
        "          DxvkGraphicsPipeline*           pipe,\n"
        "    const DxvkGraphicsPipelineStateInfo&  state,\n"
        "    const DxvkRenderPass*                 renderPass) {\n"
        "    { std::lock_guard<dxvk::mutex> lock(m_asyncMu);\n"
        "      if (m_asyncStop.load()) return;\n"
        "      m_asyncQueue.push({ pipe, state, renderPass });\n"
        "    }\n"
        "    m_asyncCv.notify_one();\n"
        "  }\n\n"
        "  void DxvkPipelineManager::asyncWorkerFunc() {\n"
        "    env::setThreadName(\"dxvk-async\");\n"
        "    setpriority(PRIO_PROCESS, 0, 10);\n"
        "    for (;;) {\n"
        "      AsyncJob job;\n"
        "      { std::unique_lock<dxvk::mutex> lock(m_asyncMu);\n"
        "        m_asyncCv.wait(lock, [this] () { return !m_asyncQueue.empty() || m_asyncStop.load(); });\n"
        "        if (m_asyncQueue.empty()) break;\n"
        "        job = std::move(m_asyncQueue.front());\n"
        "        m_asyncQueue.pop();\n"
        "      }\n"
        "      job.pipe->compilePipelineAsync(job.state, job.renderPass);\n"
        "    }\n"
        "  }")
replace(PMC,
        "  void DxvkPipelineManager::stopWorkerThreads() const {\n"
        "    if (m_stateCache != nullptr)\n"
        "      m_stateCache->stopWorkerThreads();\n  }",
        "  void DxvkPipelineManager::stopWorkerThreads() {\n"
        "    if (m_stateCache != nullptr)\n"
        "      m_stateCache->stopWorkerThreads();\n"
        "    { std::lock_guard<dxvk::mutex> lock(m_asyncMu);\n"
        "      m_asyncStop.store(true);\n"
        "    }\n"
        "    m_asyncCv.notify_all();\n"
        "    for (auto& t : m_asyncThreads)\n"
        "      if (t.joinable()) t.join();\n"
        "    m_asyncThreads.clear();\n  }")

replace(GC,
        "  DxvkGraphicsPipeline::~DxvkGraphicsPipeline() {\n"
        "    for (const auto& instance : m_pipelines)\n"
        "      this->destroyPipeline(instance.pipeline());\n  }",
        "  DxvkGraphicsPipeline::~DxvkGraphicsPipeline() {\n"
        "    for (const auto& instance : m_pipelines)\n"
        "      if (instance.pipeline())\n"
        "        this->destroyPipeline(instance.pipeline());\n  }")
replace(GC,
        "  VkPipeline DxvkGraphicsPipeline::getPipelineHandle(\n"
        "    const DxvkGraphicsPipelineStateInfo& state,\n"
        "    const DxvkRenderPass*                renderPass) {\n"
        "    DxvkGraphicsPipelineInstance* instance = nullptr;\n\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "    \n"
        "      instance = this->findInstance(state, renderPass);\n"
        "      \n"
        "      if (instance)\n"
        "        return instance->pipeline();\n"
        "      \n"
        "      instance = this->createInstance(state, renderPass);\n"
        "    }\n"
        "    \n"
        "    if (!instance)\n"
        "      return VK_NULL_HANDLE;\n\n"
        "    this->writePipelineStateToCache(state, renderPass->format());\n"
        "    return instance->pipeline();\n"
        "  }\n\n\n"
        "  void DxvkGraphicsPipeline::compilePipeline(\n"
        "    const DxvkGraphicsPipelineStateInfo& state,\n"
        "    const DxvkRenderPass*                renderPass) {\n"
        "    std::lock_guard<sync::Spinlock> lock(m_mutex);\n\n"
        "    if (!this->findInstance(state, renderPass))\n"
        "      this->createInstance(state, renderPass);\n"
        "  }",
        "  VkPipeline DxvkGraphicsPipeline::getPipelineHandle(\n"
        "    const DxvkGraphicsPipelineStateInfo& state,\n"
        "    const DxvkRenderPass*                renderPass) {\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);\n"
        "      if (instance)\n"
        "        return instance->pipeline();\n"
        "      if (m_pipeMgr->asyncEnabled()\n"
        "       && !m_flags.test(DxvkGraphicsPipelineFlag::HasTransformFeedback)\n"
        "       && this->validatePipelineState(state)) {\n"
        "        m_pipelines.emplace_back(state, renderPass, VK_NULL_HANDLE);\n"
        "        m_pipeMgr->queueAsyncCompile(this, state, renderPass);\n"
        "        return VK_NULL_HANDLE;\n"
        "      }\n"
        "    }\n"
        "    if (!this->validatePipelineState(state))\n"
        "      return VK_NULL_HANDLE;\n"
        "    VkPipeline handle = this->createPipeline(state, renderPass);\n"
        "    if (!handle)\n"
        "      return VK_NULL_HANDLE;\n"
        "    bool inserted = false;\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);\n"
        "      if (instance) {\n"
        "        if (!instance->pipeline()) { instance->setPipeline(handle); inserted = true; }\n"
        "        else { this->destroyPipeline(handle); handle = instance->pipeline(); }\n"
        "      } else {\n"
        "        m_pipelines.emplace_back(state, renderPass, handle);\n"
        "        inserted = true;\n"
        "      }\n"
        "    }\n"
        "    if (inserted) {\n"
        "      m_pipeMgr->m_numGraphicsPipelines += 1;\n"
        "      this->writePipelineStateToCache(state, renderPass->format());\n"
        "      m_pipeMgr->m_cache->noteCompiled();\n"
        "    }\n"
        "    return handle;\n"
        "  }\n\n\n"
        "  void DxvkGraphicsPipeline::compilePipeline(\n"
        "    const DxvkGraphicsPipelineStateInfo& state,\n"
        "    const DxvkRenderPass*                renderPass) {\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);\n"
        "      if (instance && instance->pipeline())\n"
        "        return;\n"
        "    }\n"
        "    if (!this->validatePipelineState(state))\n"
        "      return;\n"
        "    VkPipeline handle = this->createPipeline(state, renderPass);\n"
        "    if (!handle)\n"
        "      return;\n"
        "    bool inserted = false;\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      DxvkGraphicsPipelineInstance* instance = this->findInstance(state, renderPass);\n"
        "      if (instance) {\n"
        "        if (!instance->pipeline()) { instance->setPipeline(handle); inserted = true; }\n"
        "        else { this->destroyPipeline(handle); }\n"
        "      } else {\n"
        "        m_pipelines.emplace_back(state, renderPass, handle);\n"
        "        inserted = true;\n"
        "      }\n"
        "    }\n"
        "    if (inserted) {\n"
        "      m_pipeMgr->m_numGraphicsPipelines += 1;\n"
        "      m_pipeMgr->m_cache->noteCompiled();\n"
        "    }\n"
        "  }\n\n\n"
        "  void DxvkGraphicsPipeline::compilePipelineAsync(\n"
        "    const DxvkGraphicsPipelineStateInfo& state,\n"
        "    const DxvkRenderPass*                renderPass) {\n"
        "    this->compilePipeline(state, renderPass);\n"
        "    this->writePipelineStateToCache(state, renderPass->format());\n"
        "  }")

# Also release spinlock during compute pipeline creation & mark cache dirty
replace(CC,
        "  VkPipeline DxvkComputePipeline::getPipelineHandle(\n"
        "    const DxvkComputePipelineStateInfo& state) {\n"
        "    DxvkComputePipelineInstance* instance = nullptr;\n\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n\n"
        "      instance = this->findInstance(state);\n\n"
        "      if (instance)\n"
        "        return instance->pipeline();\n"
        "    \n"
        "      // If no pipeline instance exists with the given state\n"
        "      // vector, create a new one and add it to the list.\n"
        "      instance = this->createInstance(state);\n"
        "    }\n"
        "    \n"
        "    if (!instance)\n"
        "      return VK_NULL_HANDLE;\n\n"
        "    this->writePipelineStateToCache(state);\n"
        "    return instance->pipeline();\n"
        "  }\n\n\n"
        "  void DxvkComputePipeline::compilePipeline(\n"
        "    const DxvkComputePipelineStateInfo& state) {\n"
        "    std::lock_guard<sync::Spinlock> lock(m_mutex);\n\n"
        "    if (!this->findInstance(state))\n"
        "      this->createInstance(state);\n"
        "  }",
        "  VkPipeline DxvkComputePipeline::getPipelineHandle(\n"
        "    const DxvkComputePipelineStateInfo& state) {\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      DxvkComputePipelineInstance* instance = this->findInstance(state);\n"
        "      if (instance)\n"
        "        return instance->pipeline();\n"
        "    }\n"
        "    VkPipeline handle = this->createPipeline(state);\n"
        "    if (!handle)\n"
        "      return VK_NULL_HANDLE;\n"
        "    bool inserted = false;\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      DxvkComputePipelineInstance* instance = this->findInstance(state);\n"
        "      if (instance) { this->destroyPipeline(handle); handle = instance->pipeline(); }\n"
        "      else { m_pipelines.emplace_back(state, handle); inserted = true; }\n"
        "    }\n"
        "    if (inserted) {\n"
        "      m_pipeMgr->m_numComputePipelines += 1;\n"
        "      this->writePipelineStateToCache(state);\n"
        "      m_pipeMgr->m_cache->noteCompiled();\n"
        "    }\n"
        "    return handle;\n"
        "  }\n\n\n"
        "  void DxvkComputePipeline::compilePipeline(\n"
        "    const DxvkComputePipelineStateInfo& state) {\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      if (this->findInstance(state)) return;\n"
        "    }\n"
        "    VkPipeline handle = this->createPipeline(state);\n"
        "    if (!handle) return;\n"
        "    bool inserted = false;\n"
        "    { std::lock_guard<sync::Spinlock> lock(m_mutex);\n"
        "      if (this->findInstance(state)) this->destroyPipeline(handle);\n"
        "      else { m_pipelines.emplace_back(state, handle); inserted = true; }\n"
        "    }\n"
        "    if (inserted) {\n"
        "      m_pipeMgr->m_numComputePipelines += 1;\n"
        "      m_pipeMgr->m_cache->noteCompiled();\n"
        "    }\n"
        "  }")

# Lower state-cache compiler thread count (2 on Android) & priority (nice +10) so pre-warming
# does not starve Unity's main thread or job workers.
replace(SCC,
        '#include "dxvk_state_cache.h"\n',
        '#include "dxvk_state_cache.h"\n#include <sys/resource.h>\n')
replace(SCC,
        "    if (numWorkers <  1) numWorkers =  1;\n    if (numWorkers > 32) numWorkers = 32;\n",
        "    if (numWorkers <  1) numWorkers =  1;\n"
        "#ifdef __ANDROID__\n"
        "    if (numWorkers >  2) numWorkers =  2;\n"
        "#else\n"
        "    if (numWorkers > 32) numWorkers = 32;\n"
        "#endif\n")
replace(SCC,
        '    env::setThreadName("dxvk-shader");\n',
        '    env::setThreadName("dxvk-shader");\n    setpriority(PRIO_PROCESS, 0, 10);\n')

# ---- Android/Adreno: fence-backed DxvkGpuEvent (avoid broken host vkGetEventStatus) -------------
# Qualcomm Adreno Vulkan drivers fail to observe GPU vkCmdSetEvent via host vkGetEventStatus
# (returns VK_EVENT_RESET forever), causing UE5's D3D11_QUERY_EVENT sync loop to stall ~1.2 s/frame.
# Track the event with DxvkAccess::Write on the command list so isInUse(Write) clears as soon as
# the command list's VkFence completes on the GPU.
replace("src/dxvk/dxvk_context.cpp",
        "    m_cmd->trackResource<DxvkAccess::None>(event);\n",
        "#ifdef __ANDROID__\n"
        "    m_cmd->trackResource<DxvkAccess::Write>(event);\n"
        "#else\n"
        "    m_cmd->trackResource<DxvkAccess::None>(event);\n"
        "#endif\n")
replace("src/dxvk/dxvk_gpu_event.cpp",
        "    VkResult status = m_vkd->vkGetEventStatus(\n"
        "      m_vkd->device(), m_handle.event);\n",
        "#ifdef __ANDROID__\n"
        "    return this->isInUse(DxvkAccess::Write)\n"
        "      ? DxvkGpuEventStatus::Pending\n"
        "      : DxvkGpuEventStatus::Signaled;\n"
        "#endif\n"
        "    VkResult status = m_vkd->vkGetEventStatus(\n"
        "      m_vkd->device(), m_handle.event);\n")

# ---- Android SurfaceFlinger: force opaque alpha = 1.0 on swapchain present ---------------------
# UE5's PostProcessTonemap writes alpha=0 into DXGI_FORMAT_R10G10B10A2_UNORM backbuffers while
# 2D UMG UI writes alpha=1. Android SurfaceFlinger / screencap composites SurfaceView RGBA_8888
# alpha over the black window background, making the entire 3D scene invisible unless present
# forces o_color.a = 1.0f.
for _pf in (
    "src/dxvk/shaders/dxvk_present_frag.frag",
    "src/dxvk/shaders/dxvk_present_frag_blit.frag",
    "src/dxvk/shaders/dxvk_present_frag_ms.frag",
    "src/dxvk/shaders/dxvk_present_frag_ms_amd.frag",
):
    replace(_pf,
            "      o_color.a);\n"
            "  }\n"
            "}",
            "      1.0f);\n"
            "  }\n"
            "  o_color.a = 1.0f;\n"
            "}")

# ---- Qualcomm Adreno proprietary driver: guard mega compute uber-shaders -----------------------
# Adreno 830/840 proprietary compiler hangs the GPU watchdog
# (Adreno-GSL log_gpu_snapshot -> VK_ERROR_DEVICE_LOST) on >300 KB single-workgroup compute
# uber-shaders with dozens of nested loops and OpControlBarriers (e.g. RE Engine 308-610 KB
# GPU cloth/chain solver). Keep the threshold at 300 KB so RE Engine's 209-278 KB tiled-lighting
# and post-process compute shaders run normally (avoiding color/top-edge noise on Adreno 840).
# Record uncompressed SPIR-V size once at shader creation and skip
# dispatching mega compute shaders on Qualcomm proprietary drivers (HP_ADRENO_SAFE_CS=0 opts out).
replace("src/dxvk/dxvk_shader.h",
        "    std::string debugName() const {\n      return m_key.toString();\n    }\n",
        "    std::string debugName() const {\n      return m_key.toString();\n    }\n\n"
        "    size_t spirvBytes() const {\n      return m_spirvBytes;\n    }\n")
replace("src/dxvk/dxvk_shader.h",
        "    VkShaderStageFlagBits m_stage;\n    SpirvCompressedBuffer m_code;\n",
        "    VkShaderStageFlagBits m_stage;\n    SpirvCompressedBuffer m_code;\n    size_t                m_spirvBytes = 0;\n")
replace("src/dxvk/dxvk_shader.cpp",
        "  : m_stage(stage), m_code(code), m_interface(iface),\n    m_options(options), m_constData(std::move(constData)) {",
        "  : m_stage(stage), m_code(code), m_spirvBytes(code.size()), m_interface(iface),\n    m_options(options), m_constData(std::move(constData)) {")
replace("src/dxvk/dxvk_context.cpp",
        '#include "dxvk_context.h"\n',
        '#include "dxvk_context.h"\n#include <algorithm>\n#include <cstdlib>\n#include <cstring>\n#include <mutex>\n#include <unordered_set>\n')
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::dispatch(\n          uint32_t x,\n          uint32_t y,\n          uint32_t z) {\n",
        "  static bool hpAdrenoSkipMegaCs(const Rc<DxvkDevice>& dev, const Rc<DxvkShader>& cs) {\n"
        "    if (cs == nullptr) return false;\n"
        "    static const char* sk_env = getenv(\"HP_SKIP_SHADERS\"); if (const char* sk = sk_env) {\n"
        "      if (*sk && cs->debugName().find(sk) != std::string::npos) return true;\n"
        "    }\n"
        "    static int safeCs = -1;\n"
        "    if (safeCs < 0) { const char* e = getenv(\"HP_ADRENO_SAFE_CS\"); safeCs = (e && *e) ? atoi(e) : 1; }\n"
        "    if (!safeCs) return false;\n"
        "    const auto& drv = dev->adapter()->devicePropertiesExt().khrDeviceDriverProperties;\n"
        "    if (drv.driverID != VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR) return false;\n"
        "    if (cs->spirvBytes() < 300000u) return false;\n"
        "    static std::mutex mu;\n"
        "    static std::unordered_set<size_t> logged;\n"
        "    size_t h = cs->getHash();\n"
        "    std::lock_guard<std::mutex> lk(mu);\n"
        "    if (logged.insert(h).second)\n"
        "      Logger::warn(str::format(\"hp: Qualcomm Adreno guard skipping mega compute shader \", cs->debugName(), \" (\", cs->spirvBytes(), \" B)\"));\n"
        "    return true;\n"
        "  }\n\n"
        "  void DxvkContext::dispatch(\n          uint32_t x,\n          uint32_t y,\n          uint32_t z) {\n"
        "    if (hpAdrenoSkipMegaCs(m_device, m_state.cp.shaders.cs)) return;\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::dispatchIndirect(\n          VkDeviceSize      offset) {\n",
        "  void DxvkContext::dispatchIndirect(\n          VkDeviceSize      offset) {\n"
        "    if (hpAdrenoSkipMegaCs(m_device, m_state.cp.shaders.cs)) return;\n")

# ---- Qualcomm Adreno VK_EXT_memory_budget quirk & UMA Android VRAM cap ---------
# Adreno proprietary Vulkan drivers advertise VK_EXT_memory_budget but can report
# heapBudget[i] == 0, causing DXGI QueryVideoMemoryInfo() to return 0.00 GB Budget
# and forcing RE Engine into Low-VRAM eviction mode with a red "0.00 GB" warning.
# Fall back to 60% of the physical heap size whenever heapBudget is 0, and cap
# reported local VRAM on Android UMA devices at 8 GiB so high-RAM handhelds stay
# safely inside Android LMK headroom while unlocking High textures cleanly.
replace("src/dxvk/dxvk_adapter.cpp",
        "      if (m_hasMemoryBudget) {\n"
        "        info.heaps[i].memoryBudget    = memBudget.heapBudget[i];\n"
        "        info.heaps[i].memoryAllocated = memBudget.heapUsage[i];\n"
        "      } else {\n"
        "        info.heaps[i].memoryBudget    = memProps.memoryProperties.memoryHeaps[i].size;\n"
        "        info.heaps[i].memoryAllocated = m_heapAlloc[i].load();\n"
        "      }",
        "      VkDeviceSize heapSize = memProps.memoryProperties.memoryHeaps[i].size;\n"
        "      if (m_hasMemoryBudget && memBudget.heapBudget[i] > 0) {\n"
        "        info.heaps[i].memoryBudget    = memBudget.heapBudget[i];\n"
        "        info.heaps[i].memoryAllocated = memBudget.heapUsage[i];\n"
        "      } else {\n"
        "        info.heaps[i].memoryBudget    = (heapSize * 6) / 10;\n"
        "        info.heaps[i].memoryAllocated = m_heapAlloc[i].load();\n"
        "      }")
replace("src/dxgi/dxgi_adapter.cpp",
        "    pVideoMemoryInfo->AvailableForReservation = pVideoMemoryInfo->Budget / 2;\n"
        "    pVideoMemoryInfo->CurrentReservation      = m_memReservation[segmentId];\n"
        "    return S_OK;",
        "#ifdef __ANDROID__\n"
        "    if (MemorySegmentGroup == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {\n"
        "      const UINT64 kUmaMax = 8ull << 30;\n"
        "      if (pVideoMemoryInfo->Budget > kUmaMax)\n"
        "        pVideoMemoryInfo->Budget = kUmaMax;\n"
        "    }\n"
        "#endif\n"
        "    static bool s_loggedVmem = false;\n"
        "    if (!s_loggedVmem && MemorySegmentGroup == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {\n"
        "      s_loggedVmem = true;\n"
        "      Logger::info(str::format(\"DXGI: QueryVideoMemoryInfo(LOCAL) budget=\",\n"
        "        (pVideoMemoryInfo->Budget >> 20), \" MiB usage=\",\n"
        "        (pVideoMemoryInfo->CurrentUsage >> 20), \" MiB\"));\n"
        "    }\n"
        "    pVideoMemoryInfo->AvailableForReservation = pVideoMemoryInfo->Budget / 2;\n"
        "    pVideoMemoryInfo->CurrentReservation      = m_memReservation[segmentId];\n"
        "    return S_OK;")
replace("src/dxgi/dxgi_adapter.cpp",
        "    pDesc->DedicatedVideoMemory           = deviceMemory;",
        "#ifdef __ANDROID__\n"
        "    if (deviceMemory > (8ull << 30))\n"
        "      deviceMemory = (8ull << 30);\n"
        "#endif\n"
        "    pDesc->DedicatedVideoMemory           = deviceMemory;")

# ---- Custom Vulkan driver hook (libadrenotools / Turnip / user custom .zip/.so) ----------------
# winfg-v1: the loader entry is a trampoline over the raw driver GIPA
# (gfx/winfg/winfg_presenter.cpp); a custom driver swaps the raw entry
# underneath, Win-FG off is a pure pass-through.
replace("src/vulkan/vulkan_loader.cpp",
        "  static const PFN_vkGetInstanceProcAddr GetInstanceProcAddr = vkGetInstanceProcAddr;\n",
        "  static PFN_vkGetInstanceProcAddr GetInstanceProcAddrRaw = vkGetInstanceProcAddr;\n"
        "  extern \"C\" PFN_vkVoidFunction rottr_winfg_gipa(void* real, VkInstance inst, const char* name);\n"
        "  static PFN_vkVoidFunction VKAPI_CALL rottrGipa(VkInstance inst, const char* name) {\n"
        "    return rottr_winfg_gipa(reinterpret_cast<void*>(GetInstanceProcAddrRaw), inst, name);\n"
        "  }\n"
        "  static PFN_vkGetInstanceProcAddr GetInstanceProcAddr = rottrGipa;\n"
        "  extern \"C\" void dxvkAndroidSetInstanceProcAddr(void* entry) {\n"
        "    if (entry) GetInstanceProcAddrRaw = reinterpret_cast<PFN_vkGetInstanceProcAddr>(entry);\n"
        "  }\n")

# ---- Adreno TBDR & GPU optimization A/B switches + HP_GPU_PROF hardware timestamp profiler ----
# 1) Full implicit-flush control for ExecuteCommandList / UpdateSubresource* (HP_DXVK_FULL_NO_IFLUSH=1)
replace("src/d3d11/d3d11_context_imm.cpp",
        "    // As an optimization, flush everything if the\n"
        "    // number of pending draw calls is high enough.\n"
        "    FlushImplicit(FALSE);",
        "    static int fullNoIflush = -1;\n"
        "    if (fullNoIflush < 0) { const char* e = getenv(\"HP_DXVK_FULL_NO_IFLUSH\"); fullNoIflush = (e && atoi(e) != 0) ? 1 : 0; }\n"
        "    if (!fullNoIflush) FlushImplicit(FALSE);")
replace("src/d3d11/d3d11_context_imm.cpp",
        "    FlushImplicit(FALSE);\n\n"
        "    D3D11DeviceContext::UpdateSubresource(",
        "    { static int f = -1; if (f < 0) { const char* e = getenv(\"HP_DXVK_FULL_NO_IFLUSH\"); f = (e && atoi(e) != 0) ? 1 : 0; }\n"
        "      if (!f) FlushImplicit(FALSE); }\n\n"
        "    D3D11DeviceContext::UpdateSubresource(")
replace("src/d3d11/d3d11_context_imm.cpp",
        "    FlushImplicit(FALSE);\n\n"
        "    D3D11DeviceContext::UpdateSubresource1(",
        "    { static int f = -1; if (f < 0) { const char* e = getenv(\"HP_DXVK_FULL_NO_IFLUSH\"); f = (e && atoi(e) != 0) ? 1 : 0; }\n"
        "      if (!f) FlushImplicit(FALSE); }\n\n"
        "    D3D11DeviceContext::UpdateSubresource1(")

# 1b) Optional FlushImplicit interval override (HP_DXVK_FLUSH_US; default stays MinFlushIntervalUs=750
# because larger intervals lower KGSL gpu_busy below msm-adreno-tz ramp thresholds on Adreno 730 Turnip)
# + Render-Pass-Aware Implicit Flush (HP_DXVK_RP_SAFE_FLUSH, default 1 on Android with TBDR_OPT):
# never splits an active render pass (e.g. 527-draw 4-MRT G-buffer or 270-draw shadow map) on a
# 750 us timer heuristic; defers the submit until the natural end of the active render pass (next
# RT switch or compute dispatch), eliminating mid-G-buffer GMEM spills while keeping GPU 99% fed.
replace("src/d3d11/d3d11_context_imm.cpp",
        "      uint32_t delay = MinFlushIntervalUs\n"
        "                     + IncFlushIntervalUs * pending;\n",
        "      static int hpFlushUs = -1;\n"
        "      if (hpFlushUs < 0) {\n"
        "        const char* e = getenv(\"HP_DXVK_FLUSH_US\");\n"
        "        hpFlushUs = (e && *e) ? atoi(e) : int(MinFlushIntervalUs);\n"
        "      }\n"
        "      uint32_t baseUs = uint32_t(hpFlushUs > 0 ? hpFlushUs : int(MinFlushIntervalUs));\n"
        "      uint32_t incUs  = baseUs > MinFlushIntervalUs ? (baseUs / 3) : uint32_t(IncFlushIntervalUs);\n"
        "      uint32_t delay  = baseUs + incUs * pending;\n")
replace("src/d3d11/d3d11_context_imm.cpp",
        "      // Prevent flushing too often in short intervals.\n"
        "      if (now - m_lastFlush >= std::chrono::microseconds(delay))\n"
        "        Flush();\n",
        "      // Prevent flushing too often in short intervals.\n"
        "      if (now - m_lastFlush >= std::chrono::microseconds(delay)) {\n"
        "        static int rpSafe = -1;\n"
        "        if (rpSafe < 0) {\n"
        "          const char* e = getenv(\"HP_DXVK_RP_SAFE_FLUSH\");\n"
        "          const char* t = getenv(\"HP_DXVK_TBDR_OPT\");\n"
        "#ifdef __ANDROID__\n"
        "          int tbdr = (t && *t) ? atoi(t) : 1;\n"
        "          rpSafe = (e && *e) ? atoi(e) : tbdr;\n"
        "#else\n"
        "          rpSafe = (e && *e) ? atoi(e) : 0;\n"
        "#endif\n"
        "        }\n"
        "        if (rpSafe > 0)\n"
        "          HpFlushImplicit();\n"
        "        else\n"
        "          Flush();\n"
        "      }\n")

# 2) Disable robustBufferAccess / robustBufferAccess2 / robustImageAccess2 on Android by default
# (keeps nullDescriptor = VK_TRUE for D3D11 safety; HP_DXVK_NO_ROBUST=0 re-enables bounds checks).
replace("src/d3d11/d3d11_device.cpp",
        "    enabled.core.features.robustBufferAccess                      = VK_TRUE;\n",
        "    const std::string hpNoRobEnv = env::getEnvVar(\"HP_DXVK_NO_ROBUST\");\n"
        "#ifdef __ANDROID__\n"
        "    const bool hpNoRobust = hpNoRobEnv.empty() || hpNoRobEnv != \"0\";\n"
        "#else\n"
        "    const bool hpNoRobust = !hpNoRobEnv.empty() && hpNoRobEnv != \"0\";\n"
        "#endif\n"
        "    enabled.core.features.robustBufferAccess                      = hpNoRobust ? VK_FALSE : supported.core.features.robustBufferAccess;\n")
replace("src/d3d11/d3d11_device.cpp",
        "    enabled.extRobustness2.robustBufferAccess2                    = supported.extRobustness2.robustBufferAccess2;\n"
        "    enabled.extRobustness2.robustImageAccess2                     = supported.extRobustness2.robustImageAccess2;\n",
        "    enabled.extRobustness2.robustBufferAccess2                    = hpNoRobust ? VK_FALSE : supported.extRobustness2.robustBufferAccess2;\n"
        "    enabled.extRobustness2.robustImageAccess2                     = hpNoRobust ? VK_FALSE : supported.extRobustness2.robustImageAccess2;\n"
        "    if (hpNoRobust) Logger::info(\"hp: robustBuffer/ImageAccess disabled on Android (nullDescriptor kept)\");\n")

# 3) Env overrides for ignoreGraphicsBarriers, invariantPosition (default false on Android), useRawSsbo
replace("src/d3d11/d3d11_options.cpp",
        "#include <unordered_map>\n",
        "#include <cstdlib>\n#include <cstring>\n#include <unordered_map>\n")
replace("src/d3d11/d3d11_options.cpp",
        "    this->ignoreGraphicsBarriers = config.getOption<bool>(\"d3d11.ignoreGraphicsBarriers\", false);\n",
        "    this->ignoreGraphicsBarriers = config.getOption<bool>(\"d3d11.ignoreGraphicsBarriers\", false);\n"
        "    if (const char* e = getenv(\"HP_DXVK_IGB\")) if (!strcmp(e, \"1\")) this->ignoreGraphicsBarriers = true;\n")
replace("src/d3d11/d3d11_options.cpp",
        "    this->invariantPosition     = config.getOption<bool>(\"d3d11.invariantPosition\", true);\n",
        "#ifdef __ANDROID__\n"
        "    this->invariantPosition     = config.getOption<bool>(\"d3d11.invariantPosition\", false);\n"
        "#else\n"
        "    this->invariantPosition     = config.getOption<bool>(\"d3d11.invariantPosition\", true);\n"
        "#endif\n"
        "    if (const char* e = getenv(\"HP_DXVK_NO_INVPOS\")) this->invariantPosition = (!strcmp(e, \"0\"));\n")
replace("src/dxvk/dxvk_options.cpp",
        "#include \"dxvk_options.h\"\n",
        "#include \"dxvk_options.h\"\n#include <cstdlib>\n#include <cstring>\n")
replace("src/dxvk/dxvk_options.cpp",
        "    useRawSsbo            = config.getOption<Tristate>(\"dxvk.useRawSsbo\",             Tristate::Auto);\n",
        "    useRawSsbo            = config.getOption<Tristate>(\"dxvk.useRawSsbo\",             Tristate::Auto);\n"
        "    if (const char* r = getenv(\"HP_DXVK_RAW_SSBO\")) {\n"
        "      if (!strcmp(r, \"1\")) useRawSsbo = Tristate::True; else if (!strcmp(r, \"0\")) useRawSsbo = Tristate::False;\n"
        "    }\n")

# 4) Render-pass subpass-dependency & TBDR storeOp optimization
#    - HP_DXVK_RP_OPT (default 2 on Android): omits unconditional 0->0 self-subpass dependency
#      (The game emits 0 RT readback barriers) and narrows 0->EXTERNAL stages so VS of Pass N+1 overlaps FS of Pass N.
#    - VK_QCOM_render_pass_store_ops / VK_EXT_load_store_op_none (HP_DXVK_TBDR_OPT, default 1 on Android):
#      uses VK_ATTACHMENT_STORE_OP_NONE_QCOM (1000301000) for read-only depth/stencil attachments so Adreno/Mali
#      TBDR GPUs never flush unmodified depth/stencil tiles from GMEM back to LPDDR5X RAM.
replace("src/dxvk/dxvk_extensions.h",
        "    DxvkExt khrCreateRenderPass2              = { VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,                DxvkExtMode::Optional };\n",
        "    DxvkExt khrCreateRenderPass2              = { VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,                DxvkExtMode::Optional };\n"
        "    DxvkExt extLoadStoreOpNone                = { \"VK_EXT_load_store_op_none\",                              DxvkExtMode::Optional };\n"
        "    DxvkExt qcomRenderPassStoreOps            = { VK_QCOM_RENDER_PASS_STORE_OPS_EXTENSION_NAME,             DxvkExtMode::Optional };\n")
replace("src/dxvk/dxvk_adapter.cpp",
        "    std::array<DxvkExt*, 28> devExtensionList = {{\n",
        "    std::array<DxvkExt*, 30> devExtensionList = {{\n")
replace("src/dxvk/dxvk_adapter.cpp",
        "      &devExtensions.khrCreateRenderPass2,\n",
        "      &devExtensions.khrCreateRenderPass2,\n"
        "      &devExtensions.extLoadStoreOpNone,\n"
        "      &devExtensions.qcomRenderPassStoreOps,\n")
replace("src/dxvk/dxvk_renderpass.h",
        "    DxvkRenderPass(\n"
        "      const Rc<vk::DeviceFn>&       vkd,\n"
        "      const DxvkRenderPassFormat&   fmt);\n",
        "    DxvkRenderPass(\n"
        "      const Rc<vk::DeviceFn>&       vkd,\n"
        "      const DxvkRenderPassFormat&   fmt,\n"
        "            bool                    hasStoreOpNone = false);\n")
replace("src/dxvk/dxvk_renderpass.h",
        "    Rc<vk::DeviceFn>        m_vkd;\n"
        "    DxvkRenderPassFormat    m_format;\n"
        "    VkRenderPass            m_default;\n",
        "    Rc<vk::DeviceFn>        m_vkd;\n"
        "    DxvkRenderPassFormat    m_format;\n"
        "    bool                    m_hasStoreOpNone;\n"
        "    VkRenderPass            m_default;\n")
replace("src/dxvk/dxvk_renderpass.h",
        "    const Rc<vk::DeviceFn> m_vkd;\n",
        "    const Rc<vk::DeviceFn> m_vkd;\n"
        "    bool                   m_hasStoreOpNone = false;\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "#include \"dxvk_renderpass.h\"\n",
        "#include \"dxvk_renderpass.h\"\n#include <cstdlib>\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "  DxvkRenderPass::DxvkRenderPass(\n"
        "    const Rc<vk::DeviceFn>&       vkd,\n"
        "    const DxvkRenderPassFormat&   fmt)\n"
        "  : m_vkd(vkd), m_format(fmt),\n"
        "    m_default(createRenderPass(DxvkRenderPassOps())) {",
        "  DxvkRenderPass::DxvkRenderPass(\n"
        "    const Rc<vk::DeviceFn>&       vkd,\n"
        "    const DxvkRenderPassFormat&   fmt,\n"
        "          bool                    hasStoreOpNone)\n"
        "  : m_vkd(vkd), m_format(fmt),\n"
        "    m_hasStoreOpNone(hasStoreOpNone),\n"
        "    m_default(createRenderPass(DxvkRenderPassOps())) {")
replace("src/dxvk/dxvk_renderpass.cpp",
        "      desc.loadOp         = ops.depthOps.loadOpD;\n"
        "      desc.storeOp        = VK_ATTACHMENT_STORE_OP_STORE;\n"
        "      desc.stencilLoadOp  = ops.depthOps.loadOpS;\n"
        "      desc.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;\n",
        "      static int tbdrStore = -1;\n"
        "      if (tbdrStore < 0) { const char* e = getenv(\"HP_DXVK_TBDR_OPT\"); tbdrStore = (e && *e) ? atoi(e) : 1; }\n"
        "      bool roD = m_hasStoreOpNone && tbdrStore > 0\n"
        "              && (m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL\n"
        "               || m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);\n"
        "      bool roS = m_hasStoreOpNone && tbdrStore > 0\n"
        "              && (m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL\n"
        "               || m_format.depth.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);\n"
        "      desc.loadOp         = ops.depthOps.loadOpD;\n"
        "      desc.storeOp        = roD ? VK_ATTACHMENT_STORE_OP_NONE_QCOM : VK_ATTACHMENT_STORE_OP_STORE;\n"
        "      desc.stencilLoadOp  = ops.depthOps.loadOpS;\n"
        "      desc.stencilStoreOp = roS ? VK_ATTACHMENT_STORE_OP_NONE_QCOM : VK_ATTACHMENT_STORE_OP_STORE;\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "  DxvkRenderPassPool::DxvkRenderPassPool(const DxvkDevice* device)\n"
        "  : m_vkd(device->vkd()) {\n"
        "    \n"
        "  }",
        "  DxvkRenderPassPool::DxvkRenderPassPool(const DxvkDevice* device)\n"
        "  : m_vkd(device->vkd()) {\n"
        "    m_hasStoreOpNone = device->extensions().qcomRenderPassStoreOps\n"
        "                    || device->extensions().extLoadStoreOpNone;\n"
        "    if (m_hasStoreOpNone)\n"
        "      Logger::info(\"hp: TBDR read-only depth VK_ATTACHMENT_STORE_OP_NONE enabled\");\n"
        "  }")
replace("src/dxvk/dxvk_renderpass.cpp",
        "      std::tuple(m_vkd, fmt));",
        "      std::tuple(m_vkd, fmt, m_hasStoreOpNone));")
replace("src/dxvk/dxvk_renderpass.cpp",
        "    if (ops.barrier.srcStages & (\n"
        "          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) {\n"
        "      subpassDeps[subpassDepCount++] = { 0, 0,\n"
        "        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,\n"
        "        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,\n"
        "        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,\n"
        "        VK_ACCESS_SHADER_READ_BIT,\n"
        "        VK_DEPENDENCY_BY_REGION_BIT };\n"
        "    }\n\n"
        "    if (ops.barrier.srcStages && ops.barrier.dstStages) {\n"
        "      subpassDeps[subpassDepCount++] = {\n"
        "        0, VK_SUBPASS_EXTERNAL,\n"
        "        ops.barrier.srcStages,\n"
        "        ops.barrier.dstStages,\n"
        "        ops.barrier.srcAccess,\n"
        "        ops.barrier.dstAccess, 0 };\n"
        "    }",
        "    static int rpOpt = -1;\n"
        "    if (rpOpt < 0) {\n"
        "      const char* e = getenv(\"HP_DXVK_RP_OPT\");\n"
        "#ifdef __ANDROID__\n"
        "      rpOpt = (e && *e) ? atoi(e) : 2;\n"
        "#else\n"
        "      rpOpt = (e && *e) ? atoi(e) : 0;\n"
        "#endif\n"
        "    }\n"
        "    if (rpOpt < 1 && (ops.barrier.srcStages & (\n"
        "          VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT |\n"
        "          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT))) {\n"
        "      subpassDeps[subpassDepCount++] = { 0, 0,\n"
        "        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,\n"
        "        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,\n"
        "        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,\n"
        "        VK_ACCESS_SHADER_READ_BIT,\n"
        "        VK_DEPENDENCY_BY_REGION_BIT };\n"
        "    }\n\n"
        "    if (ops.barrier.srcStages && ops.barrier.dstStages) {\n"
        "      VkPipelineStageFlags srcS = ops.barrier.srcStages;\n"
        "      VkPipelineStageFlags dstS = ops.barrier.dstStages;\n"
        "      if (rpOpt >= 2 && renderStages) {\n"
        "        if (srcS == VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT) srcS = renderStages;\n"
        "        if (dstS == VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)\n"
        "          dstS = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT\n"
        "               | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT\n"
        "               | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT\n"
        "               | VK_PIPELINE_STAGE_TRANSFER_BIT;\n"
        "      }\n"
        "      subpassDeps[subpassDepCount++] = {\n"
        "        0, VK_SUBPASS_EXTERNAL,\n"
        "        srcS, dstS,\n"
        "        ops.barrier.srcAccess,\n"
        "        ops.barrier.dstAccess, 0 };\n"
        "    }")

# 5) TBDR Full-Screen Opaque Overwrite LOAD_OP_DONT_CARE + Selective Deferred Clear Flushing
#    (HP_DXVK_TBDR_OPT, default 1 on Android):
#    (a) Fullscreen overwrite: checks fresh framebuffer BEFORE updateFramebuffer() runs (fixes
#        the earlier bug where GpRenderPassBound of pass N blocked pass N+1!), supports both
#        Draw(3/4/6) and DrawIndexed(3/4/6) with 0 vertex bindings, triangle list/strip, allows
#        depthTest=ALWAYS, and matches colorWriteMask against each VkFormat's actual channel mask
#        (R=0x1, RG=0x3, RGB/B10G11R11=0x7, RGBA=0xF).
#    (b) Selective m_deferredClears: compute dispatches (commitComputeState), unrelated SRV binds
#        (prepareImage), and depth prepasses (flushClears(true)) no longer flush unrelated pending
#        RT clears (like G-buffer MRTs) into standalone 0-draw RAM-write passes; those clears stay
#        deferred until their own render pass opens with hardware GMEM LOAD_OP_CLEAR.
#    (c) Silence per-frame D3D11 CopyImage texel-size FUSE logging storm (log once per format pair).
replace("src/d3d11/d3d11_context.cpp",
        "    if (dstFormatInfo->elementSize != srcFormatInfo->elementSize) {\n"
        "      Logger::err(\"D3D11: CopyImage: Incompatible texel size\");\n"
        "      return;\n"
        "    }\n",
        "    if (dstFormatInfo->elementSize != srcFormatInfo->elementSize) {\n"
        "      static std::atomic<uint32_t> s_copyLogCount{0};\n"
        "      if (s_copyLogCount.fetch_add(1, std::memory_order_relaxed) < 8)\n"
        "        Logger::warn(str::format(\"D3D11: CopyImage: Incompatible texel size (src fmt=\",\n"
        "          int(pSrcTexture->GetPackedFormat()), \" sz=\", srcFormatInfo->elementSize,\n"
        "          \" -> dst fmt=\", int(pDstTexture->GetPackedFormat()), \" sz=\", dstFormatInfo->elementSize, \")\"));\n"
        "      return;\n"
        "    }\n")
replace("src/dxvk/dxvk_shader.h",
        "    ExportsViewportIndexLayerFromVertexStage,\n  };",
        "    ExportsViewportIndexLayerFromVertexStage,\n    HasDiscard,\n  };")
replace("src/dxvk/dxvk_shader.cpp",
        "      if (ins.opCode() == spv::OpCapability) {\n",
        "      if (ins.opCode() == spv::OpKill || ins.opCode() == spv::OpDemoteToHelperInvocationEXT)\n"
        "        m_flags.set(DxvkShaderFlag::HasDiscard);\n\n"
        "      if (ins.opCode() == spv::OpCapability) {\n")
replace("src/dxvk/dxvk_context.h",
        "    void flushClears(\n"
        "            bool                      useRenderPass);\n",
        "    void flushClears(\n"
        "            bool                      useRenderPass);\n\n"
        "    void hpFlushDeferredClearsForImage(\n"
        "      const Rc<DxvkImage>&            image,\n"
        "      const VkImageSubresourceRange&  subresources);\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::draw(\n"
        "          uint32_t vertexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstVertex,\n"
        "          uint32_t firstInstance) {\n"
        "    if (this->commitGraphicsState<false, false>()) {\n",
        "  static bool hpTbdrOptEnabled() {\n"
        "    static int on = -1;\n"
        "    if (on < 0) {\n"
        "      const char* e = getenv(\"HP_DXVK_TBDR_OPT\");\n"
        "#ifdef __ANDROID__\n"
        "      on = (e && *e) ? atoi(e) : 1;\n"
        "#else\n"
        "      on = (e && *e) ? atoi(e) : 0;\n"
        "#endif\n"
        "    }\n"
        "    return on > 0;\n"
        "  }\n\n"
        "  static uint32_t hpFormatChannelMask(VkFormat fmt) {\n"
        "    switch (fmt) {\n"
        "      case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM: case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8_SRGB:\n"
        "      case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:\n"
        "      case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:\n"
        "        return 0x1u;\n"
        "      case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:\n"
        "      case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM: case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:\n"
        "      case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:\n"
        "        return 0x3u;\n"
        "      case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32:\n"
        "      case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:\n"
        "      case VK_FORMAT_R8G8B8_UNORM: case VK_FORMAT_R16G16B16_SFLOAT: case VK_FORMAT_R32G32B32_SFLOAT:\n"
        "        return 0x7u;\n"
        "      default:\n"
        "        return 0xFu;\n"
        "    }\n"
        "  }\n\n"
        "  void DxvkContext::draw(\n"
        "          uint32_t vertexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstVertex,\n"
        "          uint32_t firstInstance) {\n"
        "    m_hpFsOpaqueHint = instanceCount == 1 && (vertexCount == 3 || vertexCount == 4 || vertexCount == 6);\n"
        "    bool hpOk = this->commitGraphicsState<false, false>();\n"
        "    m_hpFsOpaqueHint = false;\n"
        "    if (hpOk) {\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::drawIndexed(\n"
        "          uint32_t indexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstIndex,\n"
        "          uint32_t vertexOffset,\n"
        "          uint32_t firstInstance) {\n"
        "    if (this->commitGraphicsState<true, false>()) {\n",
        "  void DxvkContext::drawIndexed(\n"
        "          uint32_t indexCount,\n"
        "          uint32_t instanceCount,\n"
        "          uint32_t firstIndex,\n"
        "          uint32_t vertexOffset,\n"
        "          uint32_t firstInstance) {\n"
        "    m_hpFsOpaqueHint = instanceCount == 1 && (indexCount == 3 || indexCount == 4 || indexCount == 6);\n"
        "    bool hpOk = this->commitGraphicsState<true, false>();\n"
        "    m_hpFsOpaqueHint = false;\n"
        "    if (hpOk) {\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::flushClears(\n"
        "          bool                      useRenderPass) {\n"
        "    for (const auto& clear : m_deferredClears) {\n"
        "      int32_t attachmentIndex = -1;\n\n"
        "      if (useRenderPass && m_state.om.framebuffer->isFullSize(clear.imageView))\n"
        "        attachmentIndex = m_state.om.framebuffer->findAttachment(clear.imageView);\n\n"
        "      this->performClear(clear.imageView, attachmentIndex,\n"
        "        clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "    }\n\n"
        "    m_deferredClears.clear();\n"
        "  }\n",
        "  void DxvkContext::hpFlushDeferredClearsForImage(\n"
        "    const Rc<DxvkImage>&            image,\n"
        "    const VkImageSubresourceRange&  subresources) {\n"
        "    if (m_deferredClears.empty() || image == nullptr)\n"
        "      return;\n"
        "    bool is3D = image->info().type == VK_IMAGE_TYPE_3D;\n"
        "    std::vector<DxvkDeferredClear> todo;\n"
        "    for (auto it = m_deferredClears.begin(); it != m_deferredClears.end(); ) {\n"
        "      if (it->imageView->image() == image\n"
        "       && (is3D || vk::checkSubresourceRangeOverlap(it->imageView->subresources(), subresources))) {\n"
        "        todo.push_back(*it);\n"
        "        it = m_deferredClears.erase(it);\n"
        "      } else {\n"
        "        ++it;\n"
        "      }\n"
        "    }\n"
        "    if (todo.empty())\n"
        "      return;\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound))\n"
        "      this->spillRenderPass(true);\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassSuspended) && m_state.om.framebuffer != nullptr) {\n"
        "      if (image->info().usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) {\n"
        "        for (uint32_t i = 0; i < MaxNumRenderTargets; i++) {\n"
        "          const DxvkAttachment& att = m_state.om.framebuffer->getColorTarget(i);\n"
        "          if (att.view != nullptr && att.view->image() == image\n"
        "           && (is3D || vk::checkSubresourceRangeOverlap(att.view->subresources(), subresources))) {\n"
        "            this->transitionColorAttachment(m_execBarriers, att, m_rtLayouts.color[i]);\n"
        "            m_rtLayouts.color[i] = image->info().layout;\n"
        "          }\n"
        "        }\n"
        "      } else if (image->info().usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) {\n"
        "        const DxvkAttachment& att = m_state.om.framebuffer->getDepthTarget();\n"
        "        if (att.view != nullptr && att.view->image() == image\n"
        "         && (is3D || vk::checkSubresourceRangeOverlap(att.view->subresources(), subresources))) {\n"
        "          this->transitionDepthAttachment(m_execBarriers, att, m_rtLayouts.depth);\n"
        "          m_rtLayouts.depth = image->info().layout;\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "    for (const auto& c : todo) {\n"
        "      this->performClear(c.imageView, -1, c.discardAspects, c.clearAspects, c.clearValue);\n"
        "      if (m_profFrame) m_profClrSplit++;\n"
        "    }\n"
        "  }\n\n\n"
        "  void DxvkContext::flushClears(\n"
        "          bool                      useRenderPass) {\n"
        "    if (m_deferredClears.empty())\n"
        "      return;\n"
        "    if (useRenderPass && hpTbdrOptEnabled() && m_state.om.framebuffer != nullptr) {\n"
        "      if (m_state.gp.pipeline != nullptr) {\n"
        "        auto layout = m_state.gp.pipeline->layout();\n"
        "        for (uint32_t i = 0; i < layout->bindingCount() && !m_deferredClears.empty(); i++) {\n"
        "          const DxvkDescriptorSlot binding = layout->binding(i);\n"
        "          if (binding.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE\n"
        "           || binding.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE\n"
        "           || binding.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {\n"
        "            const auto& iv = m_rc[binding.slot].imageView;\n"
        "            if (iv != nullptr)\n"
        "              this->hpFlushDeferredClearsForImage(iv->image(), iv->imageSubresources());\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "      std::vector<DxvkDeferredClear> keep;\n"
        "      keep.reserve(m_deferredClears.size());\n"
        "      for (const auto& clear : m_deferredClears) {\n"
        "        int32_t attachmentIndex = -1;\n"
        "        if (m_state.om.framebuffer->isFullSize(clear.imageView))\n"
        "          attachmentIndex = m_state.om.framebuffer->findAttachment(clear.imageView);\n"
        "        if (attachmentIndex >= 0) {\n"
        "          this->performClear(clear.imageView, attachmentIndex,\n"
        "            clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "          if (m_profFrame) m_profClrMerged++;\n"
        "        } else {\n"
        "          bool overlapsFb = false;\n"
        "          for (uint32_t ai = 0; ai < m_state.om.framebuffer->numAttachments(); ai++) {\n"
        "            const auto& att = m_state.om.framebuffer->getAttachment(ai);\n"
        "            if (att.view != nullptr && att.view->checkSubresourceOverlap(clear.imageView)) {\n"
        "              overlapsFb = true; break;\n"
        "            }\n"
        "          }\n"
        "          if (overlapsFb) {\n"
        "            this->performClear(clear.imageView, -1,\n"
        "              clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "            if (m_profFrame) m_profClrSplit++;\n"
        "          } else {\n"
        "            keep.push_back(clear);\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "      m_deferredClears = std::move(keep);\n"
        "      return;\n"
        "    }\n"
        "    auto clears = std::move(m_deferredClears);\n"
        "    m_deferredClears.clear();\n"
        "    for (const auto& clear : clears) {\n"
        "      int32_t attachmentIndex = -1;\n\n"
        "      if (useRenderPass && m_state.om.framebuffer->isFullSize(clear.imageView))\n"
        "        attachmentIndex = m_state.om.framebuffer->findAttachment(clear.imageView);\n\n"
        "      this->performClear(clear.imageView, attachmentIndex,\n"
        "        clear.discardAspects, clear.clearAspects, clear.clearValue);\n"
        "      if (m_profFrame) { if (attachmentIndex >= 0) m_profClrMerged++; else m_profClrSplit++; }\n"
        "    }\n"
        "  }\n")
replace("src/dxvk/dxvk_context.cpp",
        "    // Flush clears if there are any since they may affect the image\n"
        "    if (!m_deferredClears.empty() && flushClears)\n"
        "      this->spillRenderPass(false);\n",
        "    // Flush only deferred clears that actually overlap this image\n"
        "    if (!m_deferredClears.empty() && flushClears) {\n"
        "      if (hpTbdrOptEnabled())\n"
        "        this->hpFlushDeferredClearsForImage(image, subresources);\n"
        "      else\n"
        "        this->spillRenderPass(false);\n"
        "    }\n")
replace("src/dxvk/dxvk_context.cpp",
        "  bool DxvkContext::commitComputeState() {\n"
        "    this->spillRenderPass(false);\n\n"
        "    if (m_flags.test(DxvkContextFlag::CpDirtyPipeline)) {\n"
        "      if (unlikely(!this->updateComputePipeline()))\n"
        "        return false;\n"
        "    }\n"
        "    \n"
        "    if (m_flags.any(\n"
        "          DxvkContextFlag::CpDirtyResources,\n"
        "          DxvkContextFlag::CpDirtyDescriptorBinding))\n"
        "      this->updateComputeShaderResources();\n",
        "  bool DxvkContext::commitComputeState() {\n"
        "    if (m_hpDeferredFlush)\n"
        "      this->flushCommandList();\n\n"
        "    if (hpTbdrOptEnabled()) {\n"
        "      if (m_flags.test(DxvkContextFlag::GpRenderPassBound))\n"
        "        this->spillRenderPass(true);\n"
        "      if (m_flags.test(DxvkContextFlag::GpRenderPassSuspended)) {\n"
        "        m_flags.clr(DxvkContextFlag::GpRenderPassSuspended);\n"
        "        this->transitionRenderTargetLayouts(m_gfxBarriers, false);\n"
        "        m_gfxBarriers.recordCommands(m_cmd);\n"
        "      }\n"
        "    } else {\n"
        "      this->spillRenderPass(false);\n"
        "    }\n\n"
        "    if (m_flags.test(DxvkContextFlag::CpDirtyPipeline)) {\n"
        "      if (unlikely(!this->updateComputePipeline()))\n"
        "        return false;\n"
        "    }\n"
        "    \n"
        "    if (m_flags.any(\n"
        "          DxvkContextFlag::CpDirtyResources,\n"
        "          DxvkContextFlag::CpDirtyDescriptorBinding))\n"
        "      this->updateComputeShaderResources();\n"
        "    if (hpTbdrOptEnabled() && !m_deferredClears.empty() && m_state.cp.pipeline != nullptr) {\n"
        "      auto layout = m_state.cp.pipeline->layout();\n"
        "      for (uint32_t i = 0; i < layout->bindingCount() && !m_deferredClears.empty(); i++) {\n"
        "        const DxvkDescriptorSlot binding = layout->binding(i);\n"
        "        if (binding.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE\n"
        "         || binding.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE\n"
        "         || binding.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {\n"
        "          const auto& iv = m_rc[binding.slot].imageView;\n"
        "          if (iv != nullptr)\n"
        "            this->hpFlushDeferredClearsForImage(iv->image(), iv->imageSubresources());\n"
        "        }\n"
        "      }\n"
        "    }\n")
replace("src/dxvk/dxvk_context.cpp",
        "  template<bool Indexed, bool Indirect>\n"
        "  bool DxvkContext::commitGraphicsState() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpDirtyPipeline)) {\n",
        "  template<bool Indexed, bool Indirect>\n"
        "  bool DxvkContext::commitGraphicsState() {\n"
        "    if (m_hpDeferredFlush && m_flags.test(DxvkContextFlag::GpDirtyFramebuffer))\n"
        "      this->flushCommandList();\n\n"
        "    if (m_flags.test(DxvkContextFlag::GpDirtyPipeline)) {\n")
replace("src/dxvk/dxvk_context.cpp",
        "    if (m_flags.test(DxvkContextFlag::GpDirtyFramebuffer))\n"
        "      this->updateFramebuffer();\n\n"
        "    if (!m_flags.test(DxvkContextFlag::GpRenderPassBound))\n"
        "      this->startRenderPass();\n",
        "    const bool hpSameSuspendedFb = m_flags.test(DxvkContextFlag::GpRenderPassSuspended)\n"
        "                                && m_state.om.framebuffer != nullptr\n"
        "                                && m_state.om.framebuffer->hasTargets(m_state.om.renderTargets);\n"
        "    const bool hpFreshFb = !hpSameSuspendedFb\n"
        "                        && (m_flags.test(DxvkContextFlag::GpDirtyFramebuffer)\n"
        "                         || !m_flags.test(DxvkContextFlag::GpRenderPassBound));\n"
        "    if (m_flags.test(DxvkContextFlag::GpDirtyFramebuffer))\n"
        "      this->updateFramebuffer();\n\n"
        "    if (!m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      if (m_hpFsOpaqueHint && hpFreshFb && m_state.om.framebuffer != nullptr && hpTbdrOptEnabled()) {\n"
        "        VkPrimitiveTopology topo = m_state.gp.state.ia.primitiveTopology();\n"
        "        bool triTopo = (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);\n"
        "        bool depthNoClip = !m_state.gp.state.ds.enableDepthTest()\n"
        "                        || m_state.gp.state.ds.depthCompareOp() == VK_COMPARE_OP_ALWAYS;\n"
        "        if (triTopo\n"
        "         && m_state.gp.state.il.bindingCount() == 0\n"
        "         && m_state.gp.shaders.fs != nullptr\n"
        "         && !m_state.gp.shaders.fs->flags().test(DxvkShaderFlag::HasDiscard)\n"
        "         && depthNoClip\n"
        "         && !m_state.gp.state.ds.enableStencilTest()\n"
        "         && m_state.gp.state.rs.viewportCount() >= 1) {\n"
        "          const DxvkFramebufferSize fbSz = m_state.om.framebuffer->size();\n"
        "          const VkViewport& vp = m_state.vp.viewports[0];\n"
        "          const VkRect2D& sc = m_state.vp.scissorRects[0];\n"
        "          float vpH = vp.height < 0.0f ? -vp.height : vp.height;\n"
        "          float vpY = vp.height < 0.0f ? (vp.y + vp.height) : vp.y;\n"
        "          bool fullVp = vp.x <= 0.5f && vpY <= 0.5f\n"
        "                     && (vp.x + vp.width) >= float(fbSz.width) - 0.5f\n"
        "                     && (vpY + vpH) >= float(fbSz.height) - 0.5f\n"
        "                     && sc.offset.x <= 0 && sc.offset.y <= 0\n"
        "                     && (sc.offset.x + int32_t(sc.extent.width)) >= int32_t(fbSz.width)\n"
        "                     && (sc.offset.y + int32_t(sc.extent.height)) >= int32_t(fbSz.height);\n"
        "          if (fullVp) {\n"
        "            uint32_t outSlots = m_state.gp.shaders.fs->interfaceSlots().outputSlots;\n"
        "            for (uint32_t ci = 0; ci < MaxNumRenderTargets; ci++) {\n"
        "              const DxvkAttachment& att = m_state.om.framebuffer->getColorTarget(ci);\n"
        "              if (att.view == nullptr) continue;\n"
        "              if (m_state.om.renderPassOps.colorOps[ci].loadOp != VK_ATTACHMENT_LOAD_OP_LOAD) continue;\n"
        "              if (att.view->imageInfo().type == VK_IMAGE_TYPE_3D || att.view->info().numLayers != 1) continue;\n"
        "              if (m_state.gp.state.omBlend[ci].blendEnable()) continue;\n"
        "              if (!(outSlots & (1u << ci))) continue;\n"
        "              uint32_t needMask = hpFormatChannelMask(att.view->info().format);\n"
        "              if ((m_state.gp.state.omBlend[ci].colorWriteMask() & needMask) != needMask) continue;\n"
        "              m_state.om.renderPassOps.colorOps[ci].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;\n"
        "              m_rtLayouts.color[ci] = VK_IMAGE_LAYOUT_UNDEFINED;\n"
        "              if (m_profFrame) m_profOptLc++;\n"
        "            }\n"
        "          }\n"
        "        }\n"
        "      }\n"
        "      this->startRenderPass();\n"
        "    }\n")

# 6) HP_GPU_PROF=1 hardware Vulkan vkCmdWriteTimestamp + per-frame DXVK counter profiler
replace("src/dxvk/dxvk_context.h",
        "    /** tm: end the render pass, full memory barrier (render-pass split without a submission) */\n"
        "    void tmFullBarrier();\n",
        "    /** tm: end the render pass, full memory barrier (render-pass split without a submission) */\n"
        "    void tmFullBarrier();\n\n"
        "    void hpProfEndFrame(bool doProf = true);\n"
        "    void hpFlushCommandListSafe();\n")
replace("src/dxvk/dxvk_context.h",
        "    std::array<DxvkComputePipeline*,   256> m_cpLookupCache = { };\n",
        "    std::array<DxvkComputePipeline*,   256> m_cpLookupCache = { };\n\n"
        "    struct HpProfEntry {\n"
        "      char kind; uint32_t qStart, qEnd, w, h, aux, draws; uint8_t loadC, loadD;\n"
        "      std::string shader;\n"
        "    };\n"
        "    VkQueryPool m_profPool = VK_NULL_HANDLE;\n"
        "    uint64_t m_profFrame = 0;\n"
        "    bool m_profSnap = false;\n"
        "    bool m_profResetDone = false;\n"
        "    uint32_t m_profNextQ = 0;\n"
        "    uint32_t m_profSubmits = 0, m_profRps = 0, m_profLoadC = 0, m_profLoadD = 0, m_profOptLc = 0, m_profClrMerged = 0, m_profClrSplit = 0, m_profSpills = 0, m_profDraws = 0, m_profCs = 0, m_profReadback = 0;\n"
        "    bool m_hpFsOpaqueHint = false;\n"
        "    bool m_hpDeferredFlush = false;\n"
        "    int32_t m_profOpenRp = -1;\n"
        "    uint64_t m_profRpStartDraws = 0;\n"
        "    std::vector<HpProfEntry> m_profEntries;\n")
replace("src/d3d11/d3d11_context_imm.h",
        "    void TmBarrier();\n",
        "    void TmBarrier();\n"
        "    void HpProfEndFrame();\n"
        "    void HpFlushImplicit();\n")
replace("src/d3d11/d3d11_context_imm.cpp",
        "  void D3D11ImmediateContext::TmBarrier() {\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([] (DxvkContext* ctx) { ctx->tmFullBarrier(); });\n"
        "  }\n",
        "  void D3D11ImmediateContext::TmBarrier() {\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([] (DxvkContext* ctx) { ctx->tmFullBarrier(); });\n"
        "  }\n\n"
        "  void D3D11ImmediateContext::HpProfEndFrame() {\n"
        "    static int on = -1;\n"
        "    if (on < 0) { const char* e = getenv(\"HP_GPU_PROF\"); on = (e && atoi(e) != 0) ? 1 : 0; }\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    EmitCs([cProf = (on != 0)] (DxvkContext* ctx) { ctx->hpProfEndFrame(cProf); });\n"
        "  }\n\n"
        "  void D3D11ImmediateContext::HpFlushImplicit() {\n"
        "    m_parent->FlushInitContext();\n"
        "    D3D10DeviceLock lock = LockContext();\n"
        "    if (m_csIsBusy || !m_csChunk->empty()) {\n"
        "      EmitCs([] (DxvkContext* ctx) {\n"
        "        ctx->hpFlushCommandListSafe();\n"
        "      });\n"
        "      FlushCsChunk();\n"
        "      m_lastFlush = dxvk::high_resolution_clock::now();\n"
        "      m_csIsBusy  = false;\n"
        "    }\n"
        "  }\n")
replace("src/d3d11/d3d11_swapchain.cpp",
        "    // Flush pending rendering commands before\n"
        "    auto immediateContext = static_cast<D3D11ImmediateContext*>(deviceContext.ptr());\n"
        "    immediateContext->Flush();\n",
        "    // Flush pending rendering commands before\n"
        "    auto immediateContext = static_cast<D3D11ImmediateContext*>(deviceContext.ptr());\n"
        "    immediateContext->HpProfEndFrame();\n"
        "    immediateContext->Flush();\n")
replace("src/dxvk/dxvk_context.cpp",
        "  DxvkContext::~DxvkContext() {\n    \n  }",
        "  DxvkContext::~DxvkContext() {\n"
        "    if (m_profPool) m_device->vkd()->vkDestroyQueryPool(m_device->vkd()->device(), m_profPool, nullptr);\n  }")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::flushCommandList() {\n"
        "    m_device->submitCommandList(",
        "  void DxvkContext::hpFlushCommandListSafe() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      m_hpDeferredFlush = true;\n"
        "      return;\n"
        "    }\n"
        "    m_hpDeferredFlush = false;\n"
        "    this->flushCommandList();\n"
        "  }\n\n"
        "  void DxvkContext::flushCommandList() {\n"
        "    m_hpDeferredFlush = false;\n"
        "    if (m_profFrame) m_profSubmits++;\n"
        "    m_device->submitCommandList(")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::tmFullBarrier() {",
        "  void DxvkContext::hpProfEndFrame(bool doProf) {\n"
        "    if (!m_deferredClears.empty()) this->spillRenderPass(false);\n"
        "    if (!doProf) return;\n"
        "    static constexpr uint32_t kProfMaxQ = 2048;\n"
        "    if (!m_profPool) {\n"
        "      VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };\n"
        "      qi.queryType = VK_QUERY_TYPE_TIMESTAMP;\n"
        "      qi.queryCount = kProfMaxQ;\n"
        "      m_device->vkd()->vkCreateQueryPool(m_device->vkd()->device(), &qi, nullptr, &m_profPool);\n"
        "    }\n"
        "    m_profFrame++;\n"
        "    if (m_profSnap && m_profPool) {\n"
        "      this->flushCommandList();\n"
        "      m_device->waitForIdle();\n"
        "      uint32_t nq = m_profNextQ;\n"
        "      std::vector<uint64_t> ts(nq, 0);\n"
        "      double periodMs = double(m_device->adapter()->deviceProperties().limits.timestampPeriod) * 1e-6;\n"
        "      if (nq > 0 && m_device->vkd()->vkGetQueryPoolResults(m_device->vkd()->device(), m_profPool, 0, nq,\n"
        "            nq * sizeof(uint64_t), ts.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {\n"
        "        struct Row { double ms; HpProfEntry e; };\n"
        "        std::vector<Row> rows;\n"
        "        double sumGfx = 0, sumCs = 0;\n"
        "        uint64_t minT = ~0ull, maxT = 0;\n"
        "        for (auto& e : m_profEntries) {\n"
        "          if (e.qEnd < nq && e.qStart < nq && ts[e.qEnd] >= ts[e.qStart]) {\n"
        "            if (ts[e.qStart] < minT) minT = ts[e.qStart];\n"
        "            if (ts[e.qEnd] > maxT) maxT = ts[e.qEnd];\n"
        "            double ms = double(ts[e.qEnd] - ts[e.qStart]) * periodMs;\n"
        "            if (e.kind == 'G') sumGfx += ms; else sumCs += ms;\n"
        "            rows.push_back({ ms, e });\n"
        "          }\n"
        "        }\n"
        "        double spanMs = (maxT >= minT && minT != ~0ull) ? double(maxT - minT) * periodMs : 0.0;\n"
        "        Logger::warn(str::format(\"[gpuprof] f=\", m_profFrame, \" submits=\", m_profSubmits, \" rps=\", m_profRps,\n"
        "          \" (loadC=\", m_profLoadC, \" optLc=\", m_profOptLc, \" clrM=\", m_profClrMerged, \" clrS=\", m_profClrSplit, \" loadD=\", m_profLoadD, \") spills=\", m_profSpills,\n"
        "          \" draws=\", m_profDraws, \" cs=\", m_profCs, \" rtb=\", m_profReadback,\n"
        "          \" | span=\", int(spanMs * 100) / 100.0, \"ms gfx=\", int(sumGfx * 100) / 100.0,\n"
        "          \"ms cs=\", int(sumCs * 100) / 100.0, \"ms entries=\", rows.size()));\n"
        "        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ms > b.ms; });\n"
        "        for (size_t i = 0; i < rows.size() && i < 25; i++) {\n"
        "          const auto& r = rows[i];\n"
        "          if (r.e.kind == 'G')\n"
        "            Logger::warn(str::format(\"[gpuprof] #\", i + 1, \" GFX \", int(r.ms * 1000) / 1000.0, \"ms \",\n"
        "              r.e.w, \"x\", r.e.h, \" rt=\", r.e.aux, \" drw=\", r.e.draws,\n"
        "              \" lc=\", int(r.e.loadC), \" ld=\", int(r.e.loadD), \" \", r.e.shader));\n"
        "          else\n"
        "            Logger::warn(str::format(\"[gpuprof] #\", i + 1, \" CS  \", int(r.ms * 1000) / 1000.0, \"ms \",\n"
        "              r.e.w, \"x\", r.e.h, \"x\", r.e.aux, \" spv=\", r.e.draws, \"B \", r.e.shader));\n"
        "        }\n"
        "      }\n"
        "      m_profSnap = false;\n"
        "    }\n"
        "    m_profSubmits = m_profRps = m_profLoadC = m_profLoadD = m_profOptLc = m_profClrMerged = m_profClrSplit = m_profSpills = m_profDraws = m_profCs = m_profReadback = 0;\n"
        "    m_profEntries.clear();\n"
        "    m_profNextQ = 0;\n"
        "    m_profOpenRp = -1;\n"
        "    if (m_profPool && (m_profFrame % 300 == 250)) {\n"
        "      m_profSnap = true;\n"
        "      m_profResetDone = false;\n"
        "    }\n"
        "  }\n\n"
        "  void DxvkContext::tmFullBarrier() {")
replace("src/dxvk/dxvk_context.cpp",
        "    m_cmd->cmdBeginRenderPass(&info,\n"
        "      VK_SUBPASS_CONTENTS_INLINE);\n",
        "    if (m_profFrame) {\n"
        "      m_profRps++;\n"
        "      uint8_t lc = 0, ld = 0;\n"
        "      uint32_t nc = 0;\n"
        "      for (uint32_t ci = 0; ci < MaxNumRenderTargets; ci++) {\n"
        "        if (framebuffer->getColorTarget(ci).view != nullptr) {\n"
        "          nc++;\n"
        "          if (ops.colorOps[ci].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) lc = 1;\n"
        "        }\n"
        "      }\n"
        "      if (framebuffer->getDepthTarget().view != nullptr && ops.depthOps.loadOpD == VK_ATTACHMENT_LOAD_OP_LOAD) ld = 1;\n"
        "      if (lc) m_profLoadC++;\n"
        "      if (ld) m_profLoadD++;\n"
        "      if (m_profSnap && m_profPool && m_profNextQ + 2 <= 2048) {\n"
        "        if (!m_profResetDone) { m_cmd->cmdResetQueryPool(m_profPool, 0, 2048); m_profResetDone = true; }\n"
        "        uint32_t qs = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_profPool, qs);\n"
        "        m_profOpenRp = int32_t(m_profEntries.size());\n"
        "        m_profRpStartDraws = m_cmd->statCounters().getCtr(DxvkStatCounter::CmdDrawCalls);\n"
        "        m_profEntries.push_back({ 'G', qs, 2048, fbSize.width, fbSize.height, nc, 0, lc, ld, std::string() });\n"
        "      }\n"
        "    }\n"
        "    m_cmd->cmdBeginRenderPass(&info,\n"
        "      VK_SUBPASS_CONTENTS_INLINE);\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::renderPassUnbindFramebuffer() {\n"
        "    m_cmd->cmdEndRenderPass();\n"
        "  }",
        "  void DxvkContext::renderPassUnbindFramebuffer() {\n"
        "    m_cmd->cmdEndRenderPass();\n"
        "    if (m_profOpenRp >= 0) {\n"
        "      auto& e = m_profEntries[m_profOpenRp];\n"
        "      uint64_t dc = m_cmd->statCounters().getCtr(DxvkStatCounter::CmdDrawCalls);\n"
        "      e.draws = uint32_t(dc >= m_profRpStartDraws ? dc - m_profRpStartDraws : 0);\n"
        "      m_profDraws += e.draws;\n"
        "      if (m_state.gp.shaders.fs != nullptr) e.shader = m_state.gp.shaders.fs->debugName();\n"
        "      if (m_profNextQ < 2048) {\n"
        "        e.qEnd = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_profPool, e.qEnd);\n"
        "      }\n"
        "      m_profOpenRp = -1;\n"
        "    }\n"
        "  }")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::spillRenderPass(bool suspend) {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n",
        "  void DxvkContext::spillRenderPass(bool suspend) {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      if (m_profFrame && suspend) m_profSpills++;\n")
replace("src/dxvk/dxvk_context.cpp",
        "      m_cmd->cmdDispatch(x, y, z);\n",
        "      uint32_t hpQs = 2048;\n"
        "      if (m_profFrame) {\n"
        "        m_profCs++;\n"
        "        if (m_profSnap && m_profPool && m_profNextQ + 2 <= 2048) {\n"
        "          if (!m_profResetDone) { m_cmd->cmdResetQueryPool(m_profPool, 0, 2048); m_profResetDone = true; }\n"
        "          hpQs = m_profNextQ++;\n"
        "          m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_profPool, hpQs);\n"
        "        }\n"
        "      }\n"
        "      m_cmd->cmdDispatch(x, y, z);\n"
        "      if (hpQs < 2048) {\n"
        "        uint32_t hpQe = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_profPool, hpQe);\n"
        "        const auto& cs = m_state.cp.shaders.cs;\n"
        "        m_profEntries.push_back({ 'C', hpQs, hpQe, x, y, z, cs != nullptr ? uint32_t(cs->spirvBytes()) : 0u, 0, 0, cs != nullptr ? cs->debugName() : std::string() });\n"
        "      }\n")
replace("src/dxvk/dxvk_context.cpp",
        "      m_cmd->cmdDispatchIndirect(\n"
        "        bufferSlice.handle,\n"
        "        bufferSlice.offset);\n",
        "      uint32_t hpQs = 2048;\n"
        "      if (m_profFrame) {\n"
        "        m_profCs++;\n"
        "        if (m_profSnap && m_profPool && m_profNextQ + 2 <= 2048) {\n"
        "          if (!m_profResetDone) { m_cmd->cmdResetQueryPool(m_profPool, 0, 2048); m_profResetDone = true; }\n"
        "          hpQs = m_profNextQ++;\n"
        "          m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, m_profPool, hpQs);\n"
        "        }\n"
        "      }\n"
        "      m_cmd->cmdDispatchIndirect(\n"
        "        bufferSlice.handle,\n"
        "        bufferSlice.offset);\n"
        "      if (hpQs < 2048) {\n"
        "        uint32_t hpQe = m_profNextQ++;\n"
        "        m_cmd->cmdWriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, m_profPool, hpQe);\n"
        "        const auto& cs = m_state.cp.shaders.cs;\n"
        "        m_profEntries.push_back({ 'C', hpQs, hpQe, 0, 0, 0, cs != nullptr ? uint32_t(cs->spirvBytes()) : 0u, 0, 0, cs != nullptr ? cs->debugName() : std::string() });\n"
        "      }\n")
replace("src/dxvk/dxvk_context.cpp",
        "  void DxvkContext::emitRenderTargetReadbackBarrier() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n",
        "  void DxvkContext::emitRenderTargetReadbackBarrier() {\n"
        "    if (m_flags.test(DxvkContextFlag::GpRenderPassBound)) {\n"
        "      if (m_profFrame) m_profReadback++;\n")

# ---- gfx-perf-v2: profiler attachment formats/layouts + GPU gap, stencil ops ----
# The 2026-12-15 log shows the expensive passes but not what they render into:
# DXVK 1.9 keeps every UAV-capable image in VK_IMAGE_LAYOUT_GENERAL for life
# (d3d11_texture.cpp OptimizeLayout + DxvkImage::pickLayout), which on a
# tiling driver can forfeit attachment compression, and only the attachment
# formats/layouts of the top passes can prove or reject that here. Snapshot
# frames only; no steady-state cost. gap = span - gfx - cs is the GPU time
# between timestamped passes (starvation/barriers), which was 14-17 ms of
# the heavy snapshots and must not be read as shader time.
# VERDICT (CI #31 log, 65 snapshots, 862 logged attachments): GENERAL is
# REJECTED. Every colour attachment is /2 COLOR_ATTACHMENT_OPTIMAL
# (c122 B10G11R11_UFLOAT, c97 RGBA16F, c92 RGBA16_SNORM, c9 R8, c64
# A2B10G10R10, c100 R32F), depth is d129 D24S8 in /3 or /1000117000
# DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL, the 8192x4096 shadow map
# d124 D16/3; not one /1 GENERAL, and att.layout is the layout used while
# rendering (pickLayout), so no attachment forfeits compression that way.
# The profiler stays ONE more build anyway: gap grew to 13-28 ms of the
# heavy snapshots (span 57-95, gfx 32-67, cs 7-12), i.e. untimestamped
# starvation/barriers/transfers is now the open question, and CI #32's
# CPU work can only be judged on the GPU side against these same
# snapshots. One waitForIdle hitch per 300 presents; drop HP_GPU_PROF
# after that comparison.
replace("src/dxvk/dxvk_context.cpp",
        "        m_profEntries.push_back({ 'G', qs, 2048, fbSize.width, fbSize.height, nc, 0, lc, ld, std::string() });\n",
        "        std::string hpFmts;\n"
        "        for (uint32_t ci = 0; ci < MaxNumRenderTargets; ci++) {\n"
        "          const DxvkAttachment& att = framebuffer->getColorTarget(ci);\n"
        "          if (att.view != nullptr)\n"
        "            hpFmts += \" c\" + std::to_string(int(att.view->info().format)) + \"/\" + std::to_string(int(att.layout));\n"
        "        }\n"
        "        if (framebuffer->getDepthTarget().view != nullptr)\n"
        "          hpFmts += \" d\" + std::to_string(int(framebuffer->getDepthTarget().view->info().format)) + \"/\" + std::to_string(int(framebuffer->getDepthTarget().layout));\n"
        "        m_profEntries.push_back({ 'G', qs, 2048, fbSize.width, fbSize.height, nc, 0, lc, ld, hpFmts });\n")
replace("src/dxvk/dxvk_context.cpp",
        "      if (m_state.gp.shaders.fs != nullptr) e.shader = m_state.gp.shaders.fs->debugName();\n",
        "      if (m_state.gp.shaders.fs != nullptr) e.shader += \" \" + m_state.gp.shaders.fs->debugName();\n")
replace("src/dxvk/dxvk_context.cpp",
        "          \"ms cs=\", int(sumCs * 100) / 100.0, \"ms entries=\", rows.size()));\n",
        "          \"ms cs=\", int(sumCs * 100) / 100.0, \"ms gap=\", int((spanMs - sumGfx - sumCs) * 100) / 100.0, \"ms entries=\", rows.size()));\n")
# A depth format without a stencil aspect has no stencil to load or store;
# say DONT_CARE instead of LOAD/STORE so no driver keeps a stencil tile
# alive for it. Image-identical by definition (there is no stencil).
replace("src/dxvk/dxvk_renderpass.cpp",
        "      desc.stencilLoadOp  = ops.depthOps.loadOpS;\n"
        "      desc.stencilStoreOp = roS ? VK_ATTACHMENT_STORE_OP_NONE_QCOM : VK_ATTACHMENT_STORE_OP_STORE;\n",
        "      bool hasStencil = (imageFormatInfo(m_format.depth.format)->aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) != 0;\n"
        "      desc.stencilLoadOp  = hasStencil ? ops.depthOps.loadOpS : VK_ATTACHMENT_LOAD_OP_DONT_CARE;\n"
        "      desc.stencilStoreOp = !hasStencil ? VK_ATTACHMENT_STORE_OP_DONT_CARE\n"
        "                          : roS ? VK_ATTACHMENT_STORE_OP_NONE_QCOM : VK_ATTACHMENT_STORE_OP_STORE;\n")
replace("src/dxvk/dxvk_renderpass.cpp",
        "      Logger::info(\"hp: TBDR read-only depth VK_ATTACHMENT_STORE_OP_NONE enabled\");\n",
        "      Logger::info(\"hp: TBDR read-only depth VK_ATTACHMENT_STORE_OP_NONE enabled\");\n"
        "    Logger::warn(\"gfx-perf-v2 tbdr-opt rp-opt2 robust-off async+pipeline-cache (DXVK 1.9.2b, no graphics cuts)\");\n")

# ---- cutscene-stretch-v2: pillarbox crop in the present blit ------------------
# Device screenshots (2026-12-15): menu and gameplay fill the 960x448
# swapchain, the cinematic is centred with black side bars (123 px each side
# of a 2048x945 screenshot = 57-58 px of 960, exactly symmetric, picture
# 1.89:1 -- not 16:9, so no assumed aspect is safe). The bars are in the
# finished back buffer, so the clean runtime fix is in DXVK's own present
# blit, which already takes a source rect: sample 12 full-width scanlines
# of the back buffer every 2nd present (12*960*4 = 46 KB, copied in the
# present command list, read back only after its fence signals -- never a
# wait, never a full-frame readback, and a still-pending fence skips the
# sample, so it self-throttles when the GPU is behind; v1's every-4th plus
# 3 strict samples with resets was the seconds-long onset the user saw).
# hp_cutscene.h (unit-tested) latches: strict symmetric-bar + real-content
# proof to start, held through dark shots/fades/black frames, released
# only on 4 consecutive lit-to-both-edges samples. Gameplay, menus,
# loading and dark scenes never start it; HP_CUTSCENE_STRETCH=0 opts out.
# Blur check (CI #31, user felt graphics lower): nothing here or in
# gfx-perf-v2 can blur gameplay. Not cropping passes the stock empty
# VkRect2D, so the blitter takes the identical path, shader and sampler
# as CI #30 (prepare.py patches no blitter code at all); stencil
# DONT_CARE only fires where there is no stencil aspect (the D16 shadow
# map; scene depth is D24S8); -O3 has no -ffast-math and records the same
# Vulkan work. Log confirms 960x448, 8192x4096 shadow, same registry.
# The one real resample is the crop itself: 844x448 stretched to 960 wide
# by the stock linear sampler, i.e. the requested stretch, cutscene only.
# Android touch/HUD overlays are not in this image and do not move; the
# game's own cursor, if shown in a cropped cinematic, would be stretched
# with the picture while tap mapping stays in swapchain coordinates.
shutil.copy2(here / "hp_cutscene.h", args.output / "src/d3d11/hp_cutscene.h")
replace("src/d3d11/d3d11_swapchain.h",
        '#include "../util/sync/sync_signal.h"\n',
        '#include "../util/sync/sync_signal.h"\n\n#include "hp_cutscene.h"\n')
replace("src/d3d11/d3d11_swapchain.h",
        "    bool                    m_dirty = true;\n",
        "    Rc<DxvkBuffer>          m_hpCutBuf;\n"
        "    Rc<sync::Fence>         m_hpCutFence;\n"
        "    uint64_t                m_hpCutSeq = 0, m_hpCutPending = 0, m_hpCutPresents = 0;\n"
        "    uint32_t                m_hpCutW = 0, m_hpCutH = 0;\n"
        "    hp_cut::State           m_hpCut;\n"
        "    bool                    m_hpCutLogged = false;\n\n"
        "    bool                    m_dirty = true;\n")
replace("src/d3d11/d3d11_swapchain.h",
        "    HRESULT PresentImage(UINT SyncInterval);\n",
        "    HRESULT PresentImage(UINT SyncInterval);\n\n"
        "    bool HpCutEnabled();\n"
        "    void HpCutPoll();\n"
        "    void HpCutSample();\n"
        "    VkRect2D HpCutSrcRect();\n")
replace("src/d3d11/d3d11_swapchain.cpp",
        "  HRESULT D3D11SwapChain::PresentImage(UINT SyncInterval) {\n",
        r"""  bool D3D11SwapChain::HpCutEnabled() {
    static int on = -1;
    if (on < 0) { const char* e = getenv("HP_CUTSCENE_STRETCH"); on = (e && *e && std::atoi(e) == 1) ? 1 : 0; } // stretch-off-v1: opt-in debug only, v2 late onset/flap rejected
    if (!on || m_swapImage == nullptr)
      return false;
    const auto& info = m_swapImage->info();
    // Wide swapchains only, single-sampled 4-byte colour: anything else
    // keeps the stock full-frame blit untouched.
    return info.sampleCount == VK_SAMPLE_COUNT_1_BIT
        && m_swapImage->formatInfo()->elementSize == 4
        && info.extent.width >= 320 && info.extent.height >= 160
        && info.extent.width * 100 >= info.extent.height * 195;
  }

  void D3D11SwapChain::HpCutPoll() {
    if (!m_hpCutPending || m_hpCutFence == nullptr || m_hpCutFence->value() < m_hpCutPending)
      return;
    m_hpCutPending = 0;
    hp_cut::Detection d = hp_cut::detect(
      static_cast<const uint8_t*>(m_hpCutBuf->mapPtr(0)), 12,
      int(m_hpCutW), int(m_hpCutW * 4));
    if (m_hpCut.feed(d))
      Logger::warn(str::format("cutscene-stretch-v2 ", m_hpCut.activeBar ? "ON" : "OFF",
        " bar=", m_hpCut.activeBar, "px of ", m_hpCutW, "x", m_hpCutH,
        " reason=", m_hpCut.reason,
        " (sample left=", d.left, " right=", d.right, " content=", d.contentPct,
        "% lit=", d.litPct, "% edgeRows=", d.edgeRowsL, "/", d.edgeRowsR, ")"));
  }

  void D3D11SwapChain::HpCutSample() {
    if (!HpCutEnabled() || m_hpCutPending || (m_hpCutPresents++ % 2) != 0)
      return;
    const auto& info = m_swapImage->info();
    if (m_hpCutBuf == nullptr || m_hpCutW != info.extent.width || m_hpCutH != info.extent.height) {
      m_hpCutW = info.extent.width;
      m_hpCutH = info.extent.height;
      m_hpCut.reset();
      DxvkBufferCreateInfo bufInfo;
      bufInfo.size   = VkDeviceSize(12) * m_hpCutW * 4;
      bufInfo.usage  = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      bufInfo.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
      bufInfo.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
      m_hpCutBuf = m_device->createBuffer(bufInfo,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
        | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
      m_hpCutFence = new sync::Fence();
      if (!m_hpCutLogged) {
        m_hpCutLogged = true;
        Logger::warn(str::format("cutscene-stretch-v2 stretch-off-v1-opt-in armed ", m_hpCutW, "x", m_hpCutH,
          " (12 scanlines every 2 presents, latch on proven bars, off only on sustained bars-gone)"));
      }
    }
    for (uint32_t r = 0; r < 12; r++) {
      VkImageSubresourceLayers layers = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
      m_context->copyImageToBuffer(m_hpCutBuf, VkDeviceSize(r) * m_hpCutW * 4,
        VkDeviceSize(m_hpCutW * 4), VkDeviceSize(m_hpCutW * 4), m_swapImage, layers,
        VkOffset3D { 0, int32_t(((r * 2 + 1) * m_hpCutH) / 24), 0 },
        VkExtent3D { m_hpCutW, 1, 1 });
    }
    m_hpCutPending = ++m_hpCutSeq;
    m_context->signal(m_hpCutFence, m_hpCutPending);
  }

  VkRect2D D3D11SwapChain::HpCutSrcRect() {
    VkRect2D rect = VkRect2D();
    if (m_hpCut.activeBar > 0 && HpCutEnabled()
     && m_hpCutW == m_swapImage->info().extent.width
     && m_hpCutH == m_swapImage->info().extent.height) {
      rect.offset = { m_hpCut.activeBar, 0 };
      rect.extent = { m_hpCutW - uint32_t(2 * m_hpCut.activeBar), m_hpCutH };
    }
    return rect;
  }


  HRESULT D3D11SwapChain::PresentImage(UINT SyncInterval) {
""")
replace("src/d3d11/d3d11_swapchain.cpp",
        "    // Bump our frame id.\n    ++m_frameId;\n",
        "    HpCutPoll();\n\n    // Bump our frame id.\n    ++m_frameId;\n")
replace("src/d3d11/d3d11_swapchain.cpp",
        "      m_blitter->presentImage(m_context.ptr(),\n"
        "        m_imageViews.at(imageIndex), VkRect2D(),\n"
        "        m_swapImageView, VkRect2D());\n",
        "      if (i == 0)\n"
        "        HpCutSample();\n\n"
        "      m_blitter->presentImage(m_context.ptr(),\n"
        "        m_imageViews.at(imageIndex), VkRect2D(),\n"
        "        m_swapImageView, HpCutSrcRect());\n")



# ---- upscale-v1: 1:1 top-left present rect ---------------------------
# Same architecture as the 3.2.1 patch in tools/build_dxvk_android.sh:
# panel-sized surface/swapchain, internal game, DXVK blits the back
# buffer 1:1 into the top-left desc rect (empty dst rect would mean the
# full panel image, i.e. a bilinear stretch) and publishes the actual
# desc as ROTTR_UPSCALE_SRC for the presenter hook. Off passes the stock
# empty rect, byte-identical. Cutscene stretch is opt-in debug only and
# its source crop composes with this destination rect unchanged.
replace("src/d3d11/d3d11_swapchain.cpp",
        '#include "d3d11_swapchain.h"\n',
        '#include "d3d11_swapchain.h"\n\n#include <cstdio>\n#include <cstdlib>\n#include <cstring>\n')
replace("src/d3d11/d3d11_swapchain.cpp",
        "  bool D3D11SwapChain::HpCutEnabled() {\n",
        r"""  static VkRect2D HpUpscaleDstRect(uint32_t w, uint32_t h) {
    const char* up = std::getenv("ROTTR_UPSCALE");
    if (!up || (std::strcmp(up, "sgsr1") && std::strcmp(up, "fsr1")))
      return VkRect2D();  // stock: full swapchain image
    static uint32_t lastW = 0, lastH = 0;
    if (w != lastW || h != lastH) {
      lastW = w; lastH = h;
      char buf[32];
      std::snprintf(buf, sizeof(buf), "%ux%u", w, h);
      setenv("ROTTR_UPSCALE_SRC", buf, 1);
      Logger::warn(str::format("upscale-v1 dxvk19 1:1 top-left src=", w, "x", h, " mode=", up));
    }
    VkRect2D rect = VkRect2D();
    rect.extent = { w, h };
    return rect;
  }

  bool D3D11SwapChain::HpCutEnabled() {
""")
replace("src/d3d11/d3d11_swapchain.cpp",
        "        m_imageViews.at(imageIndex), VkRect2D(),\n"
        "        m_swapImageView, HpCutSrcRect());\n",
        "        m_imageViews.at(imageIndex), HpUpscaleDstRect(m_desc.Width, m_desc.Height),\n"
        "        m_swapImageView, HpCutSrcRect());\n")


(args.output / "version.h").write_text('#define DXVK_VERSION "native-1.9.2b-rottr-android"\n')
(args.output / "PINNED_REVISION").write_text(PIN + "\n")
(args.output / "PREPARE_SHA256").write_text(hashlib.sha256(pathlib.Path(__file__).read_bytes()).hexdigest() + "\n")
print("Prepared DXVK", PIN, "->", args.output)
