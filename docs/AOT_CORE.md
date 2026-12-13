# AOT core — status 2026-12-13

From-scratch native library in `app/src/main/cpp/aot/` (no JIT entry
point exists in it; a coverage miss is a logged hard failure to fix
by expanding the harvest).

## Landed

- **PE parser** — headers, sections, import table, `.pdata` function
  table, `-nolauncher`/Denuvo checks. Never executes guest code.
- **Harvest floor** — `.pdata` functions + direct `call`/`jmp` rel32
  targets outside them (leaf functions).
- **HLE routing** — every imported DLL maps to an explicit route
  (kernel / window-input / CRT / C++ stdlib / audio / sockets /
  registry / gamepad / movie / stub). Steam + EOS route to honest
  offline failure, never fake success.
- **DX11 hook point** — D3D11 is dynamically loaded by the game, so
  the Vulkan translation layer binds `D3D11CreateDevice*` at the
  dynamic-load boundary. DX12 entry points are never bound.
- **AOT bundle header** — `RAOT` v1, DX11-forced flag required,
  no-JIT flag bit must never be set. Bundles are game-derived and
  must never be redistributed.
- **Host test** (`tests/aot_core_test.cpp`, synthetic PE only) runs
  in CI before the APK build.

## Verified against the owner's ROTTR.exe (parse-only, not committed)

- `.pdata` functions: **72,050** (exact vs census)
- Imports: **912 in 37 DLLs** (exact vs census), **0 unrouted DLLs**
- `-nolauncher` present, no Denuvo section
- Harvest byte-scan floor: 72,050 + 5,593 leaf targets = **77,643**
  entries. This is a floor, not the final set: the census
  disassembly found 6,433 leaf targets / 78,483 minimum, because a
  byte scan cannot decode conditional branches and indirect targets.
  The decoder pass (real x86-64 length decoding, jump tables,
  vtable/callback discovery) is the next harvest step.

## Not yet

- x86-64 → ARM64 AOT translator (SSE2/XMM only, zero AVX per census)
- HLE implementations behind the routes (912 imports)
- DX11 → Vulkan layer behind the hook point
- Indirect-target coverage gate on device
- Nothing boots yet; no FPS claim.
