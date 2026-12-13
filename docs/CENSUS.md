# ROTTR.exe census — 2026-12-13

Owner-supplied current Steam `ROTTR.exe`, parsed read-only (never run,
never committed).

| Field | Value |
|---|---|
| Size | 27,582,000 bytes (26.3 MiB) |
| SHA-256 | `4daad0e31a0b64bf5cc079881ba254c5f5392ce506444a7f8b38c28076437c7f` |
| Machine | x86-64 PE32+, image base `0x140000000`, entry RVA `0xcc7170` |
| Image size | `0x37f0000` (55.9 MiB virtual) |
| Sections | 12 — `.text` 13.0 MiB, `.rdata` 2.7 MiB, `.data` 30.1 MiB virtual / 1.3 MiB raw, `.pdata` 0.85 MiB, `.shader` 6.7 MiB, `.tls`, `.rsrc` 1.6 MiB, `.reloc` |
| Denuvo | **none** — no Denuvo section or string |
| `-nolauncher` | **present** (1 ASCII hit) — Nixxes launcher skip verified |
| DX11 / DX12 | both present (`PCDX11*` and `PCDX12*` classes); DX11 forced by design |
| `.tiger` | 8 references — bigfile archives as expected |

## Functions / AOT harvest

- `.pdata` unwind entries: **72,050 functions**, 12,666,776 code bytes,
  average 176 bytes, largest 25,633 bytes.
- Direct `call`/`jmp` to `.text`: 260,703 sites, 74,948 unique targets.
  - 25,386 targets are `.pdata` function starts.
  - 43,129 targets are inside a `.pdata` function (internal blocks /
    tail jumps) — covered by harvesting whole functions.
  - **6,433 targets are outside `.pdata`** — leaf functions with no
    unwind info. The AOT harvester must add direct targets recursively;
    harvesting `.pdata` alone would miss them and, with no JIT, fail.
- Minimum harvest set: 72,050 + 6,433 = **78,483 entry points**, before
  indirect-target discovery (vtables, jump tables, callbacks).

Comparison: Shadow of the Tomb Raider was 88,490 functions / 38 MiB.
ROTTR is smaller on every axis.

## Instruction set

Full `.text` disassembly (3,655,295 lines):

- **YMM/ZMM registers: 0. AVX: effectively none** (2 stray `vaddss`
  decodes in data-like bytes, no VEX-encoded code paths).
- XMM instructions: 417,352 — SSE2-class code only.

The AOT translator needs x86-64 integer + SSE2/XMM only. No AVX work.

## Imports — 37 DLLs, 912 imports

| DLL | Imports | Route |
|---|---:|---|
| KERNEL32.dll | 173 | HLE |
| MSVCP140.dll | 134 | HLE (C++ stdlib) |
| EOSSDK-Win64-Shipping.dll | 102 | offline stub, honest failure |
| USER32.dll | 101 | HLE window/input |
| api-ms-win-crt-* (11 DLLs) | 178 | HLE CRT |
| WINMM.dll | 31 | audio HLE |
| WS2_32.dll | 29 | sockets HLE |
| VCRUNTIME140.dll | 20 | HLE |
| ADVAPI32.dll | 17 | registry/crypto HLE |
| bink2w64.dll | 17 | movie stub/decode |
| GDI32.dll | 16 | launcher-dialog HLE |
| steam_api64.dll | 13 | offline stub, honest failure |
| dbghelp.dll | 12 | crash-dump stub |
| HID.DLL | 12 | gamepad HLE |
| stream_engine.dll (Tobii) | 9 | stub |
| openvr_api.dll | 7 | stub (no VR) |
| CRYPT32 / SETUPAPI / MSACM32 | 7 / 6 / 6 | HLE/stub |
| ole32, SHELL32, WININET, rest | 6, 4, 4, … | HLE/stub |

No delay imports. D3D11 is loaded dynamically (57 `d3d11` references) —
the DX11 entry point is resolved at runtime, which is where the Vulkan
translation layer hooks in.

## Verdict

AOT-only is feasible on instruction set and size: SSE2-only, 78.5k
harvest entries, no DRM, launcher skippable. The hard parts are the
912-import HLE surface and indirect-target coverage — both measurable
with the harvester in `tools/` before any boot claim.
