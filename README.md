# Rise of the Tomb Raider — Android AOT

Unofficial native Android port project for the **PC version** of
*Rise of the Tomb Raider*, built from scratch.

> Status: **census done, AOT core landed (PE parser, harvest floor, HLE routing, DX11 hook point).** Nothing boots yet. No FPS claim is
> made until a device log and HUD screenshot prove it.

## Direction

- **AOT only — no JIT.** x86-64 game code is compiled ahead of time to
  native ARM64. No lazy JIT, no on-device compile bursts during play.
  If AOT coverage misses appear, they are harvested ahead of time or
  brought back for a decision — a JIT is never silently re-added.
- **DX11 forced.** The game also offers DX12 in its launcher; DX12 is not
  used. D3D11 is translated to Vulkan (DXVK-style route).
- **Skip the Nixxes launcher** (`-nolauncher`, to be verified in the exe
  census).
- **From scratch.** This repo does not reuse the old
  `ROTTR-Recomp-Android` interpreter work and is not a fork of the
  Shadow of the Tomb Raider Android port. The only carried-over concept
  is the launcher icon (placeholder in `assets/` until the final artwork
  is dropped in).
- **Target device:** Redmi Turbo 4 Pro — Snapdragon 8s Gen 4, Adreno 825,
  12/256 GB. Target 60 FPS is a goal only, not proven.

## Why this route

- Denuvo was removed from the Steam build on 2021-11-23; census must use a
  current Steam copy (AppID 391220).
- DX11 by default; minimum spec GTX 650 / 25 GB — much lighter than
  Shadow of the Tomb Raider, so GPU heat headroom should be far better.
- The Xbox 360 port's scene-color problem lived in the Xenos resolve
  path; the PC DX11 route avoids that entirely.

## Plan

1. ~~Census `ROTTR.exe`~~ — **done 2026-12-13** ([`docs/CENSUS.md`](docs/CENSUS.md)):
   26.3 MiB, 72,050 `.pdata` functions (+6,433 leaf targets outside
   `.pdata`), **zero AVX/YMM, SSE2 only**, 912 imports / 37 DLLs,
   `-nolauncher` present, no Denuvo. Harvester: `tools/aot_harvest.py`.
   The APK imports your exe and re-verifies the census on device.
2. **AOT core** — in progress ([`docs/AOT_CORE.md`](docs/AOT_CORE.md)):
   PE parser + harvest floor (77,643 entries byte-scan; census floor
   78,483) + HLE routing for all 912 imports / 37 DLLs + DX11 hook
   point landed and host-tested in CI. Next: decoder harvest pass,
   x86-64→ARM64 translator, HLE implementations, DX11→Vulkan layer.
3. **Coverage gate** — log every AOT miss boot → menu → gameplay on
   device; expand the harvest until misses are zero.
4. **Device proof before any claim** — log + HUD screenshot for
   FPS / GPU % / temperature.

See [`docs/PLAN.md`](docs/PLAN.md) for the full plan.

## Rules

- No game files, executables, or game-derived binaries are ever committed
  to this repo. You must supply your own legally obtained copy.
- AOT builds compiled from a game copy must never be redistributed.
- No fake success stubs for Steam/EOS/DRM checks.
- Not affiliated with Square Enix, Crystal Dynamics, Eidos Montréal, or
  Nixxes.
