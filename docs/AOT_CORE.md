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

## Decoder harvest + translator skeleton + HLE stubs (2026-12-13)

Package is **`com.rottr.android`** everywhere (namespace,
applicationId, Java package, JNI symbol).

- **x86-64 decoder** (`aot/x86_decoder.*`) — from-scratch length/
  branch/RIP-relative decoder. VEX/EVEX flagged unsupported.
- **Decoder harvest** (`aot/decoder_harvest.*`) — recursive-descent
  sweep of every .pdata function (linear sweep is wrong: .pdata
  ranges embed switch jump tables), jump-table seeding (runs of
  >=4 dwords into the same function), leaf-entry recursion, and
  code-pointer candidates from data sections.
- **Translator skeleton** (`aot/translator.*`) — ARM64 encoders +
  hot integer core; uncovered instructions are recorded misses
  emitted as BRK traps. Direct call/jmp/jcc become relocations.
- **HLE stub registry** (`aot/hle_stubs.*`) — per-symbol binding:
  skeleton / honest failure (Steam/EOS/VR/Tobii) / unimplemented.
  Import symbols (incl. ordinals) are now parsed by name.
- **Perf model** (`aot/perf.*`) — see `docs/PERFORMANCE.md`:
  120 Hz grid pacing, graphics switches + presets, ZeroFG
  optional/off-by-default with recommendation logic.

### Verified against the owner's ROTTR.exe (parse-only, not committed)

- Decoder harvest: 72,050 functions swept, 3,114,265 instructions,
  **16 decode failures, VEX 2** (the census's stray decodes),
  185,648 direct call sites, 47,438 indirect calls, 2,398 indirect
  jumps; call/jmp targets outside .pdata 4,922 + 418; 17,887 code-
  pointer candidates, 6,008 added as entry candidates;
  **83,102 entry candidates** total. (Census byte-scan floor was
  78,483 including table/data false positives; pointer candidates
  are not swept as code, so the set is candidates for the coverage
  gate to confirm, not proven functions.)
- HLE coverage: **912 imports = 34 skeleton + 131 honest failure +
  747 unimplemented** (29 by ordinal).
- Translator skeleton over all .pdata functions: 3,111,955 guest
  instructions, **1,580,366 misses** (~49% covered) after the
  hot-core expansion (was 2,299,640). SSE2/XMM is the next block.

## SSE2 + HLE runtime + DXVK bridge (2026-12-13, autopilot)

- **Translator**: general ModRM/SIB/RIP addressing, 8/16/32/64-bit
  integer forms, SSE2 packed/scalar FP + integer NEON, shuffles,
  converts, compares, div, indirect call/jmp dispatch relocations
  (cond -2/-3 resolver; 128-bit div cond -4/-5). Verified against
  the owner's exe: **3,111,955 instructions, 6,495 misses (99.8%
  covered)**, up from 49.2%. Remaining misses are mostly parity
  branches, string ops, x87, and rare forms — each is a BRK trap,
  never silent wrong code. Known divergences documented in
  `translator.h` (packed min/max NaN, flag details).
- **HLE runtime** (`aot/hle_runtime.*`): real implementations for
  error/identity/time, heap + VirtualAlloc (mmap), in-memory
  registry, module handles (DX11 bridge token), system info
  (AVX never advertised), interlocked ops, user32 trivial queries,
  CRT errno. Coverage on the owner's exe: **912 imports = 51
  implemented + 5 skeleton + 131 honest failure + 725
  unimplemented** (29 by ordinal).
- **DXVK bridge** (`aot/dxvk_bridge.*`, plan in `docs/DXVK.md`):
  config/env/conf generation from the perf model, COM method table
  for the AOT thunk generator, present stats. Library not yet
  vendored: `dxvk_available()` is honestly false.
- Package remains **`com.rottr.android`** everywhere.

## Not yet

- AOT bundle builder + indirect dispatch resolver + guest loader
- COM thunk generator; DXVK-Native library vendoring (pinned fetch)
- Remaining HLE surface (725 unimplemented: files, threads, window/
  input, audio, sockets, MSVCP140)
- Indirect-target coverage gate on device
- Nothing boots yet; no FPS claim. Performance target and design:
  `docs/PERFORMANCE.md` (GameHub benchmark 80-100 stable, 120 peak).
