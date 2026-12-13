# DX11 → Vulkan (DXVK-Native) integration plan

Status 2026-12-13: bridge config/binding layer, COM thunk
generator, pinned source fetch, Android WSI backend, and ARM64
cross-build in CI landed (`tools/build_dxvk_android.sh`,
`tools/dxvk-android/wsi_android.cpp`). CI cross-builds pinned
DXVK v3.2.1 with NDK clang, stages `libdxvk_d3d11.so` /
`libdxvk_dxgi.so` into the APK, and verifies AArch64 + exports +
APK contents. `dxvk_available()` is still honestly false until
`dxvk_load_library()` dlopens the built library on device and
resolves `D3D11CreateDevice`; the launcher hands the
ANativeWindow via `dxvk_set_native_window()` and
`DXVK_WSI_DRIVER=Android` is set in the bridge environment.
The launcher now runs a device execution gate
(`nativeExecutionGate`): census + harvest + HLE coverage, then
`dxvk_probe_device_swapchain()` dlopens the staged library from
the APK native lib dir, hands the SurfaceView ANativeWindow to
the WSI backend, calls D3D11CreateDeviceAndSwapChain, clears the
back buffer and Presents 60 frames, releasing everything. The
gate report names the failing stage + HRESULT; guest code is not
entered while blockers remain. Device verification of the probe
is the next step (screenshot of the gate report); no FPS claim.

First device gate run (2026-12-13) failed at dlopen:
`.../lib/arm64/libdxvk_d3d11.so not found`. Root cause:
`nativeLibraryDir` reports `.../lib/arm64`, but with
`extractNativeLibs` off the libraries were never extracted there
(they sit in `lib/arm64-v8a/` inside the APK), so a full-path
dlopen fails. Fix, both layers: (1) `android:extractNativeLibs=
"true"` + Gradle `packaging.jniLibs.useLegacyPackaging = true`
so libs extract to `nativeLibraryDir`; CI verifies the manifest
flag in the built APK. (2) `dxvk_load_library()` tries the bare
soname first (linker namespace resolves it from APK or extracted
dir alike), preloads the `libdxvk_dxgi.so` sibling, then the
given path and `arm64` <-> `arm64-v8a` variants, aggregating
every candidate error into the gate report.

## Version choice (checked 2026-12-13)

DXVK 3.x exists: latest stable is **v3.2.1** (2026-12-08,
commit `83247ae03db742faee609d31619a86dcdbfe0a3e`, verified via
GitHub API `releases/latest`). We use it instead of the earlier
v2.6.2 pin. Why it fits the native ARM64 route:

- DXVK-Native meson options remain (`native_sdl2/sdl3/glfw/xcb/
  wayland` feature options); we disable all of them and register
  only our Android WSI backend (`DXVK_WSI_DRIVER=Android`).
- Shader target is still Vulkan 1.3 (`--target-env vulkan1.3`),
  which the Adreno 825 + Turnip stack meets.
- 3.0 replaced the legacy shader compiler with dxbc-spirv
  (submodule, fetched pinned); 3.2 adds VK_EXT_present_timing
  frame pacing and descriptor-heap work; 3.2.1 is the bug-fix
  release on top (incl. a Turnip crash workaround for Unity
  titles).
- WSI interface changes vs 2.6.2 handled in our backend:
  `saveWindowState`/`restoreWindowState` added,
  `leaveFullscreenMode` lost its bool argument, WSI sources split
  into monitor/platform/window files (patch anchors updated in
  `tools/build_dxvk_android.sh`).

Caveat: the execution gate must re-prove dlopen + device +
swapchain + Present on the Redmi Turbo 4 Pro with 3.2.1; CI
cross-build green is not device proof. If 3.2.1 fails on device,
fall back to the v2.6.2 pin (commit
`9d6f54a1ade20d1d27dd421024717a636f3d8c68`) and record why.

## Route

1. ~~**Fetch pinned at build time**~~ done. ~~**Meson cross-build
   for Android ARM64**~~ wired in CI with custom Android WSI
   (ANativeWindow surface, env display mode); APK library
   contents verified in CI. Device dlopen is the next gate.
2. **Module binding**: the game dynamically loads `d3d11.dll` /
   `dxgi.dll`. HLE `GetModuleHandle` already returns the bridge
   token for those names; `GetProcAddress` for
   `D3D11CreateDevice*` / `CreateDXGIFactory*` binds to bridge
   entry points. DX12 entry points are never bound (DX11 forced).
3. **COM thunks (AOT, no JIT)** — generator landed
   (`generate_com_thunk`, encodings assembler-verified): DXVK COM
   objects use AAPCS64
   vtables; translated guest code calls vtables with Win64
   conventions. Thunks are generated ahead of time per signature
   class (`dxvk_com_methods()` table): preserve pinned guest regs
   (x12–x15, q0–q15), marshal rcx/rdx/r8/r9/stack → x0–x7/stack,
   call, marshal rax/xmm0 back. Float-arg methods
   (`ClearRenderTargetView` etc.) use the FP class.
4. **Config from the perf model**: async shader compile on (no
   compile stutter at 80–120 FPS), state cache in app-private
   storage, compiler threads capped so they stay off the prime
   cores, `maxFrameLatency = 1`, DXVK HUD off (launcher HUD counts
   real frames; ZeroFG generated frames counted separately by the
   presenter).
5. **Present path**: `IDXGISwapChain::Present` thunk notes real
   presents (`present_stats()`), frame pacer aligns to the 120 Hz
   grid; ZeroFG (optional, off by default) sits in the Vulkan
   presenter exactly as in the SOTTR port, fail-open.

## Verification gates

- Library present in APK + `dxvk_available()` true on device.
- `D3D11CreateDevice` returns a real device (log line), swapchain
  created at launcher resolution, first Present succeeds.
- Only then: menu screenshot, gameplay HUD FPS/GPU/temp vs the
  GameHub benchmark (80–100 stable, 120 peak). Target, not claim.
