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

## Bundle builder + loader + dispatch + HLE files/threads/window

- **Bundle builder** (`aot/bundle.*`, CLI `tools/aot_bundle.cpp`):
  RAOT v2 serialization (entries, ARM64 code blob, dispatch/div
  relocations, imports, stats), SHA-256 exe identity prefix.
  Direct branches patched via the translator instruction map;
  uncovered direct targets are queued and translated at build
  time (never runtime). b.cond uses a companion-b pair for
  rel19 overflow. Verified on the owner's exe: **92,060 entries,
  7,600,864 words, 32.7 MB bundle, 3,530,134 guest instructions,
  9,517 coverage misses, 591,014 direct branches patched, 20,323
  companion veneers, 24 unresolved targets, 56,129 dispatch/div
  relocations, 912 import bindings**; build time ~4 s host.
  Bundles are game-derived: never committed/redistributed
  (`*.raot` gitignored).
- **Dispatch resolver** (`aot/dispatch.*`): exact entry/import/
  DXVK/proc token resolution, unresolved = counted miss + BRK
  stub, 128-bit div helpers. Register-preserving stub assembly
  is the next binding step.
- **Guest loader** (`aot/guest_loader.*`): PE relocations + IAT
  slots + TLS/stack/heap fields parsed; image mapped at preferred
  base (honest failure otherwise), imports bound to thunk tokens,
  AOT code patched then mapped executable via memfd (W^X).
  Unbound host stubs stay BRK-patched and counted.
- **HLE files/threads/window**: CreateFile/Read/Write/Find*,
  directory ops, file mapping, events/mutex/semaphore/critical
  sections/TLS, CreateThread via bound guest runner (honest
  ERROR_NOT_SUPPORTED without one), RegisterClass/CreateWindow,
  message queue + timers, key/mouse state, LoadLibrary/
  GetProcAddress tokens (DX11 -> DXVK token, DX12 never bound).
  Coverage on the owner's exe: **912 imports = 137 implemented +
  1 skeleton + 131 honest failure + 643 unimplemented**.
- **DXVK fetch + thunks**: `tools/fetch_dxvk.sh` pins
  doitsujin/dxvk **v3.2.1** (commit
  `83247ae03db742faee609d31619a86dcdbfe0a3e`, CI-cached, never
  committed); COM thunk generator emits preserve/marshal/blr/
  restore words (encodings verified with the clang AArch64
  assembler); `dxvk_load_library()` dlopens and resolves
  D3D11CreateDevice — `dxvk_available()` stays false until then.

## Entry trampoline + stub binding + HLE audio/sockets/MSVCP

- **Entry trampoline** (`aot/trampoline.*`): naked ARM64 entry
  saves host callee-saved regs, loads pinned guest regs/XMM,
  blr to translated entry, stores final state. Guest stack +
  fake TEB/PEB prepared with non-null LoaderLock/FastPebLock,
  TLS array, process parameters, `-nolauncher` command line.
- **Stub binding**: one generated import stub per binding
  (imports + 256 GetProcAddress tokens + 64 DXVK entries) in a
  memfd executable stub area; preserves x12-x15/q0-q15/x30,
  marshals Win64 args + xmm0-3, returns rax/xmm0. Dispatch stub
  resolves guest VA -> translated code / import stub / proc /
  DXVK stub / counted BRK miss. Div128 stubs trap on #DE.
  `HostStubs` addresses feed `patch_stub_relocations` directly.
- **HLE audio** (`aot/hle_extra.*`): WINMM waveOut/waveIn silent
  sink with real position clock (buffers complete, position
  advances in real time), mixer honest MMSYSERR_NODRIVER, MSACM
  honest ACMERR_NOTPOSSIBLE. No speaker output yet (AAudio next).
- **HLE sockets**: WS2_32 ordinal imports (29) resolve to names;
  POSIX-backed socket/bind/connect/send/recv/select/options with
  WSA error translation. DNS honest failure (no invented results).
- **HLE MSVCP140 subset**: _Mtx/_Cnd/_Lockit, facet refcounts,
  ctype/codecvt identity, _X* throw helpers (honest failure, no
  guest unwinding yet), data imports (locale::id, _BADOFF,
  vftables) bound to real storage in the loader. iostream
  object-layout methods deliberately not guessed.
- Coverage on the owner's exe: **912 imports = 244 implemented +
  1 skeleton + 131 honest failure + 536 unimplemented** (was 137
  implemented). Host tests cover stub encodings, TEB/PEB fields,
  dispatch resolution, waveOut write/position, UDP loopback
  (sandbox-tolerant), MSVCP mutex/data imports.
- **DXVK ARM64 CI**: `tools/build_dxvk_android.sh` cross-builds
  pinned DXVK v3.2.1 with NDK clang + custom Android WSI backend
  (`tools/dxvk-android/wsi_android.cpp`: ANativeWindow surface,
  env display mode, `rottr_dxvk_set_native_window` setter bound
  via `dxvk_set_native_window()`), stages
  `libdxvk_d3d11.so`/`libdxvk_dxgi.so` into jniLibs, CI verifies
  AArch64 + exports + APK contents. First CI run is the proof;
  until it is green this is wiring, not a verified library.

## Not yet

- Guest execution on device (entry trampoline is host-tested
  encodings + ARM64 asm; nothing has run the game yet)
- DXVK device creation / swapchain / first Present on device
- Remaining HLE surface (536 unimplemented: CRT bulk, MSVCP
  iostream layout, SetupAPI, HID/XInput, GDI32, Bink)
- AAudio output, indirect-target coverage gate on device
- Nothing boots yet; no FPS claim. Performance target and design:
  `docs/PERFORMANCE.md` (GameHub benchmark 80-100 stable, 120 peak).

## Execution gate + CRT/MSVCP + DXVK 3.2.1

- **CRT/MSVCP HLE** (`aot/hle_crt.*`): api-ms-win-crt-* (178),
  VCRUNTIME140 (10/20; exception-unwinding family stays an honest
  miss), MSVCP140 iostream/locale (134/134). FP dispatch through
  `hle_call_fp` (xmm0-3 in, xmm0 out) so math/convert results
  land in xmm0. Guest va_list printf/scanf, stdio over the game
  root, MSVC-layout basic_streambuf (xsgetn pulls through uflow),
  ios side-state, locale/facet objects, `_Fiopen`. Coverage on
  the owner's exe: **912 imports = 526 implemented + 131 honest
  failure + 255 unimplemented**.
- **Device execution gate** in the APK: SurfaceView launcher,
  `nativeExecutionGate` = census + harvest + HLE coverage + DXVK
  dlopen/device/swapchain/60 Presents on the real surface, with a
  BLOCKED/READY verdict naming every blocker. Guest code is not
  entered while blockers remain.
- **DXVK bumped v2.6.2 -> v3.2.1** (latest stable 2026-12-08;
  see `docs/DXVK.md` version-choice section). Android WSI backend
  updated for the 3.x interface; xcb/wayland WSI disabled.

## DXVK dlopen fix + remaining HLE (2026-12-13)

- **Device gate dlopen failure fixed**: gate screenshot showed
  `dlopen .../lib/arm64/libdxvk_d3d11.so: not found` — libs were
  unextracted in the APK (`lib/arm64-v8a/`) while
  `nativeLibraryDir` pointed at the empty `.../lib/arm64/`.
  Manifest `extractNativeLibs=true` + Gradle legacy jniLibs
  packaging (CI verifies the manifest flag in the APK), and
  `dxvk_load_library()` now tries soname first, preloads the
  dxgi sibling, then path + `arm64`/`arm64-v8a` variants with
  aggregated errors (`dxvk_library_candidates`, host-tested).
- **Remaining HLE batch** (`aot/hle_remaining.*` + runtime-
  integrated sync/file/registry): kernel32 time/date/locale/
  UTF-8<->UTF-16 conversion/console/SRW locks (real
  `shared_mutex`)/named events + waitable timers/FindFirstFileEx/
  registry enum, user32 display (120 Hz DEVMODE)/monitor/
  clipboard/props/dialog-state/menu/software-DC paint, GDI32
  software-DC model, ADVAPI32 RtlGenRandom, ole32 (CoCreateInstance
  honest `CLASS_E_CLASSNOTAVAILABLE`), dbghelp (no symbols),
  Bink honest no-decoder (`BinkOpen` NULL, movies skipped),
  SetupAPI/HID honest empty device set, shell32 folder paths,
  wininet/crypt32 honest offline failure, UxTheme/COMDLG32/
  IPHLPAPI/faultrep. Coverage on the owner's exe:
  **912 imports = 769 implemented + 131 honest failure + 12
  unimplemented** (RaiseException, DialogBoxParamW, VCRUNTIME
  exception/setjmp family 10 — counted misses, never fake
  success). Gate verdict now READY on exe+DXVK with HLE misses
  as a WARN, since the remaining misses trap honestly at the
  thunk boundary instead of corrupting guest state.
- Host test PASS (candidates, SRW, conversion, FILETIME/
  SYSTEMTIME round-trip, display settings, clipboard, honest
  failures, named event, waitable timer). Not device-verified:
  next step is the updated APK gate screenshot showing DXVK
  dlopen OK + Present 60/60.
