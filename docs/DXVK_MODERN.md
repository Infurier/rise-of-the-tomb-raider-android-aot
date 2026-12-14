# Modern DXVK 3.2.1 (dxvk-modern-v1)

Branch `modern-dxvk`. Upstream doitsujin/dxvk **v3.2.1**, pinned
`83247ae03db742faee609d31619a86dcdbfe0a3e`, fetched recursive at
build time into `third_party/dxvk-3.2.1` (never committed), Meson
cross-build for aarch64 Android 29, release (-O3). Why this version:
latest stable upstream 3.x, dxbc-spirv shader compiler, dynamic
rendering, descriptor-heap/binding-model work, present timing where
the driver offers it. No clean native-Android DXVK fork exists
(Winlator is Wine, Vortek is a wrapper), so this is upstream plus
this project's own Android WSI.

CI green is not device proof. First device test can black-screen or
crash: required Vulkan 1.3 feature bits on the System Adreno 825
driver are unproven (extension names were present in the dump, no
`graphics_pipeline_library`), and no 3.2.1 build of this port has
ever loaded on a device. The compatibility result is in the
Download log (`[dxvk] Found device:` / `Skipping: <reason>`).

## Reused earlier work

`1fa8436` in this repo's ancestry already CI-built pinned 3.2.1 for
ARM64 (Meson, NDK clang, WSI registration patches, a first Android
WSI), then was removed in `37cdb8a`; its first device gate failed at
dlopen extraction and it never loaded or presented. The fetch pin,
Meson cross file and registration patches are adapted from it. Its
WSI gaps (no acquire/release, no buffer geometry, no-op resize, no
resume recreation, env display mode) are replaced with the proven
1.9 `hp_wsi.cpp` lifecycle.

## Layout

Upstream shared libraries, plain sonames, 16-KiB pages:
`libdxvk_dxgi.so`, `libdxvk_d3d11.so` (D3D10 interfaces inside,
upstream layout), `libdxvk_d3d10core.so` (`enable_d3d10=true`).
`libmain.so` is DT_NEEDED-linked against dxgi+d3d11, so the Android
linker loads them from the APK like libSDL3 (`extractNativeLibs`
stays false; no dlopen path hunting, which is what failed in the
earlier attempt).

Upstream statically links its core into each library, so there are
two WSI drivers / loaders / loggers. All platform state stays in
libmain (`gfx/dxvk_modern/hp_platform.cpp`: acquired ANativeWindow,
render-size buffer geometry, surface generation, stable fake HWND,
present gate) and both libraries get the same `RottrDxvkHost`
callback table plus the custom-driver `vkGetInstanceProcAddr`,
registered by dlsym on each already-loaded library before driver
selection. Present gate, pacer, `[perf] perf-v1`, HUD present count
and the COM forwarding in `gfx/hp_d3d11.cpp` are unchanged.
Graphics, resolution and effects are untouched; the only DXVK
config line ever written is the pre-existing low-RAM/PanVK
`dxgi.maxDeviceMemory`, verified present in 3.2.1
(`src/dxgi/dxgi_options.cpp`).

Caches: `DXVK_SHADER_CACHE_PATH` (3.2.1 has no
`DXVK_STATE_CACHE_PATH`) points at
`user/dxvk_cache/<driver-key>/dxvk321/` for every driver, System
included, so 1.9 caches are never read or poisoned and a 1.9 build
still finds them untouched. First launch therefore recompiles
shaders/pipelines: expect a slower first load and stutter that a
second launch should not have.

## 1.9 local patches: keep / drop / reimplement

Checked against 3.2.1 source, not assumed:

- **Log hook — reimplemented.** Logger lines go to the runtime
  Download log; `DXVK_LOG_LEVEL=info` because compatibility is
  `Logger::info` in 3.2.1 and every info site is one-shot.
- **SUBOPTIMAL ignore — reimplemented, needed.** 3.2.1 has no
  `VK_SUBOPTIMAL_KHR` handling: any non-SUCCESS acquire/present
  recreates the swapchain. Android identity pre-transform presents
  SUBOPTIMAL every frame (proven in 1.9), so it is normalised to
  SUCCESS at the three acquires and the present.
- **Waitable frame-latency + Flush1 guest handles — reimplemented,
  needed.** Upstream native `util_win32_compat.h` stubs return
  nullptr/FALSE: NULL waitable object, Flush1/fence events never
  signal. Semaphores/events are guest handles again.
  `SetMaximumFrameLatency` itself is native in 3.2.1
  (`D3D11SwapChain::SetFrameLatency` releases the semaphore), so
  only the stubs underneath it were replaced.
- **GetFrameStatistics QPC — reimplemented, needed.** 3.2.1 fills
  it natively but in CLOCK_MONOTONIC nanoseconds; the guest QPF is
  10 MHz, i.e. 100x too fast. Only the returned `SyncQPCTime` is
  replaced with the guest clock.
- **Resume stale surface — reimplemented.** Surface generation
  check in `Presenter::updateSwapChain()` drives upstream's own
  dirty-surface recreation; Adreno does not reliably return
  SURFACE_LOST for the old window.
- **GIPA custom-driver hook — reimplemented** in both libraries;
  System leaves it unset and upstream `libvulkan.so` loading runs.
- **Qualcomm floatControls off — dropped.** `d3d11.floatControls`
  no longer exists in 3.2.1 (dxbc-spirv decides float controls);
  the 1.9 bug was documented on Adreno 830, unproven on 825. If the
  device test shows a collapsed post chain, this is the first
  suspect to revisit in dxbc-spirv options, with evidence.
- **Persistent VkPipelineCache — dropped.** 3.2.1 creates no
  VkPipelineCache; its shader cache plus the driver's own cache
  replace it.
- **Local async compile — dropped.** Modern upstream compiler
  workers.
- **TBDR/render-pass patches, implicit-flush control, command
  buffer limits — dropped.** Dynamic rendering; the 1.9 render-pass
  model they patched is gone.
- **Fence-backed GpuEvent, mega-compute-shader guard, memory-budget
  fallback, small memory chunks, heap budget — dropped for the
  first build.** All were 1.9/Adreno workarounds with no 3.2.1
  evidence yet; stacking them blind would hide what modern DXVK
  does on its own. Revisit only from a device log that shows the
  symptom.
- **GPU profiler — dropped** (`gpu-profiler=dropped`, no
  `HP_GPU_PROF` default, no 1-in-300 hitch). `[perf] perf-v1`
  CPU/present split remains.
- **Cutscene stretch — MISSING** (`cutscene=missing` in the log and
  CI markers). The 1.9 detection logic (`gfx/dxvk/hp_cutscene.h`)
  is reusable, its Vulkan present-blit plumbing is not, and the
  3.2.1 blitter/presenter is a different design. Cutscenes will
  have black sides again in this build. Port it only after 3.2.1
  is device-proven to boot and present.

## Expectations

No FPS promise. Device logs put CPU-record at roughly 44-96 ms in
heavy scenes (guest AOT + HLE + recording) alongside 41-56 ms GPU
graphics, so even a perfect renderer cannot reach emulator
80-120 FPS until the CPU side moves too. What modern DXVK can
plausibly change: shader quality/compile, descriptor and recording
cost, dynamic rendering on TBDR, present pacing. It can also be
slower, or not boot on the System driver at all.

## dxvk-modern-v2: COM bridge ranges (CI #36 device crash)

First device test crashed twice at the same place: DXVK found the
System Adreno 825, `CreateDXGIFactory` succeeded, and the first
guest COM call (`IDXGIFactory::EnumAdapters(0, out)`, vtable
slot 7) died as "dispatch to unknown guest address".
`runtime/src/native_call.c` registered only the ELF image
containing itself -- correct when DXVK 1.9 was statically linked
into libmain, wrong for shared `libdxvk_dxgi.so` /
`libdxvk_d3d11.so`. The vtable check missed too, so method
classification (float args, DXGI desc WCHAR conversion, Present,
fast context methods) would never have run.

v2 registers libmain plus every loaded DXVK library (DT_NEEDED
anchor symbols, plus any `libdxvk_*.so` by name) from
`dl_iterate_phdr` PT_LOAD spans, eagerly at DXVK wiring time,
logged once as `dxvk-modern-v2 com range ...` /
`com-libs=2/2`. `libdxvk_d3d10core.so` is not loaded by anything
and no D3D10 entry point is exposed to the guest, so 2/2 is the
accurate count; the name match picks it up if that ever changes.
Vtable slot probes are bounded to the registered images. This is
the general bridge, no per-method special case -- but it is still
not device proof: device/swapchain creation is the next thing
that can fail.

## dxvk-modern-v3: one Vulkan device per adapter (CI #37 exit)

CI #37 device log: COM ranges worked, factory/EnumAdapters worked,
and two explicit-adapter D3D11 devices (1 level, 11_0) were created
on the System Adreno 825. The third call -- null adapter, HARDWARE,
no feature levels -- failed in `vkCreateDevice` with
`VK_ERROR_FEATURE_NOT_PRESENT`, safe mode identically, and the game
exited cleanly before any swap chain.

Source check rejected the obvious fixes. The wrapper passes guest
arguments through unchanged (only the DEBUG flag is stripped).
3.2.1's null-adapter path already creates a DXGI factory and
enumerates adapter 0, which is the same singleton `DxvkInstance`
and the same `DxvkAdapter` as the explicit calls, so routing the
null adapter in the wrapper would be a no-op. Feature levels are
examined only after `createDevice()` (no levels means DXVK's
default 11_0..9_1 list), so they cannot cause this. The logged
enabled extensions/features were identical for the successful,
failing and safe-mode attempts. Old DXVK 1.9 returned `hr=1` for
this call: `S_FALSE`, its answer when device, context and swap
chain outputs are all null -- a no-output feature-level probe that
nevertheless creates and discards a full Vulkan device. After it,
the old log creates the real explicit device, the swap chain, and
later another null-adapter device, so bypassing only the probe
would leave the next real device to hit the same driver limit.

v3 therefore reuses one `DxvkDevice` per `DxvkAdapter` for every
D3D11 device and probe in the process (mutex-guarded, logged as
`dxvk-modern-v3 shared Vulkan device created/reused call=N`), and
the wrapper logs exact create-device arguments and output pointers.
D3D11 devices, contexts and swap chains remain separate; graphics,
caches and drivers are untouched, cutscene stretch is still
missing. Remaining risk is real: shared-device behaviour,
swap-chain creation, first Present, resume and Turnip are all
still unproven on device.

## dxvk-modern-v4: Qualcomm signed-zero float controls (CI #38 black scene)

CI #38 booted and presented on the System Adreno 825: menu text
visible, menu background and gameplay black, 5,096 presents, full
scene COM traffic, no crash. The four `-13` pipeline failures are
depth-only in effect (VS-only D16; three D24S8+B10G11R11 with color
write mask 0), cached null and never retried, and the first occurs
only after Syria load at present 4654 — they cannot explain the
already-black menu and are not claimed fixed here.

The dropped 1.9 workaround above is the evidence-supported suspect:
Qualcomm proprietary SignedZeroInfNanPreserve fragment shaders read
`gl_FragCoord` as `(0,0)`, collapsing fullscreen `SV_Position` post
passes. Pinned 3.2.1 copies the vk12 signed-zero properties with no
Qualcomm exception (`dxvk_device.cpp` `determineShaderOptions`), and
`dxvk_shader_ir.cpp` gates floatControls2 on the 32-bit signed-zero
flag. v4 clears only Sz16/32/64 on Qualcomm proprietary, leaving
Turnip, rounding and denorm modes untouched, and logs one
`dxvk-modern-v4 float-controls=sz-off-qualcomm` line with driver ID,
raw properties and final SPIR-V flags. DXVK's shader cache key
includes the full shader options, so old entries are not reused.
This is a decisive device test, not proof: if still black, rounding/
denorm modes, the DXVK 3.x descriptor/SPIR-V path on this driver, and
the depth-only pipeline failures remain separate suspects. Cutscene
stretch is still missing; graphics are untouched.

## dxvk-modern-v5: opaque alpha on present (CI #39 still black)

CI #39 logged the v4 float-controls line on the device and the scene
stayed black (user report), so signed-zero float controls were not
sufficient. A 1.9 workaround was missing from the keep/drop list
above: the present shaders forced `o_color.a = 1.0` because a game
back buffer with alpha=0 on 3D pixels and 1 on UI disappears under
Android composition. v5 ports it to the four 3.2.1 present shaders
and logs the swapchain format. Not device-verified. If still black,
alpha is ruled out (the presented RGB itself is black); next are
float rounding/denorm modes and the four failed pipelines.

## dual-dxvk-v1: backend chosen by the launcher's driver setting

Device result for v5 (2026-12-15): Turnip 27 (imported custom driver)
renders; the System Qualcomm driver still shows a black scene. The APK
therefore carries both backends: `libmain.so` (3.2.1) for an imported
custom driver, `libmain19.so` (DXVK native 1.9, as on `main`) for
System, Auto and the bundled Turnip. `RottrActivity.getLibraries()`
picks one before the `:game` process loads native code. Limit: if a
custom driver fails its probe and falls back to System, 3.2.1 is
already loaded and the scene will be black. Not device-verified.
