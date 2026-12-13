# Rise of the Tomb Raider PC — native AOT Android plan

Created 2026-12-13. Device: Redmi Turbo 4 Pro, Snapdragon 8s Gen 4,
Adreno 825, 12/256 GB.

## Direction (owner decisions, 2026-12-13)

- ROTTR PC native port, **AOT only — no JIT at all** (lazy JIT rejected:
  heating). Stricter than an AOT + lazy-fallback design; do not silently
  re-add a JIT.
- **New repo from scratch.** The old `ROTTR-Recomp-Android` interpreter
  work is not reused (measured 7.96 MIPS on device — far too slow for
  gameplay), and this is not a fork of the Shadow of the Tomb Raider
  Android port. Only the launcher-icon concept carries over
  (placeholder in `assets/`).
- DX11 forced (the game also offers DX12 — do not use it).
- Skip the Nixxes launcher, `-nolauncher` — verify in census.
- Target 60 FPS on phone. Target only, NOT proven until device test.
- Xbox 360 ROTTR remains paused — different project.

## Verified facts

- Denuvo was removed from the Steam build on 2021-11-23 (PCGamingWiki).
  Census must use a current Steam exe (AppID 391220).
- DirectX 11 by default (DX12 optional toggle).
- Minimum spec: i3-2100, 6 GB RAM, GTX 650 2 GB, 25 GB storage. Much
  lighter than Shadow of the Tomb Raider.
- Unknown until census: `ROTTR.exe` size, `.pdata` function count,
  AVX/YMM usage, import list, `-nolauncher` string, Steam/EOS/Bink DLL
  set.

## AOT coverage risk

With no JIT fallback, every indirect/unharvested target must be found
ahead of time or it fails. Coverage boot → menu → gameplay is the gate.
If misses appear, options (expand harvest vs. a slow fallback for rare
targets) go back to the owner — never re-add JIT without approval.

Heat: AOT removes on-device compile bursts; steady-state heat is
GPU-bound. ROTTR's lighter GPU load is the real heat advantage, if
settings confirm it.

## Steps

1. **Census `ROTTR.exe`** (needs owner): size/sections, `.pdata`
   function count, AVX/YMM scan, imports, `-nolauncher` string, DLL set.
2. **Estimate from census** — boot timeline only after census.
3. **AOT core from scratch**: DX11 forced, `-nolauncher`, native ARM64.
4. **Coverage gate**: log every AOT miss boot → menu → gameplay;
   expand harvest until misses are zero or owner decides on a fallback.
5. **Device proof before any claim**: log + HUD screenshot for
   FPS/GPU/temp. No 60 FPS claim until then.

## Rules

- No game files or game-derived binaries in this repo, ever.
- AOT APKs compiled from a game copy must never be redistributed.
- No fake Steam/EOS/DRM success.
