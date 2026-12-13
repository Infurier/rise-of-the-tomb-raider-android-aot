# DX11 → Vulkan (DXVK-Native) integration plan

Status 2026-12-13: bridge config/binding layer, COM thunk
generator, pinned source fetch, Android WSI backend, and ARM64
cross-build in CI landed (`tools/build_dxvk_android.sh`,
`tools/dxvk-android/wsi_android.cpp`). CI cross-builds pinned
DXVK v2.6.2 with NDK clang, stages `libdxvk_d3d11.so` /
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
