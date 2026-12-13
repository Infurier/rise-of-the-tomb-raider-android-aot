# DX11 → Vulkan (DXVK-Native) integration plan

Status 2026-12-13: bridge config/binding layer landed
(`app/src/main/cpp/aot/dxvk_bridge.*`); the DXVK-Native library
itself is **not yet vendored**, so `dxvk_available()` is honestly
false and `D3D11CreateDevice` resolves to an unimplemented HLE
miss. Nothing renders yet; no FPS claim.

## Route

1. **Fetch pinned at build time** (never committed): DXVK-Native
   ARM64 (D3D11/DXGI over Vulkan), same family the SOTTR port proved
   on the Adreno 825. Pin version + hash in the workflow; verify the
   artifact contains `libdxvk_d3d11.so` / `libdxvk_dxgi.so` before
   packaging.
2. **Module binding**: the game dynamically loads `d3d11.dll` /
   `dxgi.dll`. HLE `GetModuleHandle` already returns the bridge
   token for those names; `GetProcAddress` for
   `D3D11CreateDevice*` / `CreateDXGIFactory*` binds to bridge
   entry points. DX12 entry points are never bound (DX11 forced).
3. **COM thunks (AOT, no JIT)**: DXVK COM objects use AAPCS64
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
