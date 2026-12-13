# Performance target — fastest AOT

Benchmark to beat (owner-reported, GameHub on the target device):
**ROTTR 80–100 FPS stable, 120 peak** on the Redmi Turbo 4 Pro
(Snapdragon 8s Gen 4, Adreno 825). That is the bar. It is a target,
not a claim: nothing in this repo boots yet, and no FPS number is
claimed until a device log + HUD screenshot prove it on this build.

## Why AOT can be fastest here

- **No JIT compile bursts** during play (the owner's heat complaint
  with lazy JIT) and no interpreter dispatch: guest code becomes
  native ARM64 ahead of time, direct branches are patched to direct
  ARM64 branches, guest registers are pinned in callee-saved regs.
- **No Wine/Box64 layer**: Win64 imports bind to HLE at the import
  boundary only; the hot loop is translated game code.
- **DX11 → Vulkan** is the GPU path (DX12 never bound). ROTTR is far
  lighter than SOTTR (GTX 650 minimum), so GPU headroom at 540p–720p
  is where 80–120 FPS has to come from.
- Translator coverage is measured against the real exe, not guessed:
  the hot integer core (mov/add/sub/cmp/test/logic/shifts/lea/
  load-store/branches) is covered first; every uncovered instruction
  is a recorded miss + BRK trap, never silent wrong code.

## Frame pacing (120 Hz panel)

- Present on the vsync grid; cap selectable 30/60/90/120/uncapped.
- At an 80–100 FPS base: **120 cap, ZeroFG off** — lowest latency,
  no generated-frame GPU cost.
- **ZeroFG is optional and off by default** (x2/x3/x4 switch). It is
  for heavy areas dropping toward 30–45 FPS, where x2 fills the
  120 Hz grid; the recommendation logic is in `aot/perf.cpp` and
  unit-tested. HUD FPS must count real frames only.

## Graphics switches

Each switch is individually on/off in the launcher model
(`aot/perf.h`): resolution scale 50/75/100%, texture low, shadow
low, contact shadows off, ambient occlusion off, SMAA (no MSAA),
trilinear anisotropic, CAS sharpening (paired with scale <100%),
volumetric off, tessellation off, screen reflections off, LOD low.
Presets: **Fastest** (75% + CAS, cheap passes off, 120 cap),
Balanced (100%, 90 cap), Quality (100%, 60 cap).
Binding switches to the game's own DX11 config keys is verified
against the game files before any switch is claimed to take effect
in game.

## Honest bottlenecks

1. Translator coverage (SSE2/XMM float core is the big remaining
   block; census: 417k XMM instructions, zero AVX).
2. DX11 → Vulkan layer quality (draw-call overhead at 100+ FPS).
3. HLE surface: 912 imports, currently 526 implemented,
   131 honest-failure (Steam/EOS/VR/Tobii), 255 unimplemented
   (KERNEL32 83, USER32 63, GDI32 16, bink2w64 17, HID 12,
   dbghelp 12, ADVAPI32 10, VCRUNTIME exception family 10, rest
   small). CRT (178) and MSVCP140 (134) are fully implemented
   except the VCRUNTIME exception-unwinding family.
4. Heat: steady-state GPU-bound; AOT removes compile heat, not
   rendering heat. Graphics switches + cap are the levers.
