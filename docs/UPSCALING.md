# Clarity, FSR1/SGSR1 upscaling, RE2 wiring (upscale-v1 / gfx-clarity-v1 / re2-wiring-v1)

Status: **SGSR1 + Win-FG x2 device-proven 2026-12-15** on Redmi Turbo 4
Pro / Adreno 825, imported Turnip v27 r2 A8xx: 1560x720 to 2772x1280
panel, Balanced, FXAA, Motion Blur/DOF off, cap 60. Log: 48,000 input /
47,983 generated / 95,983 output frames, 95,983 upscaled, up-fallback 0,
no crash; author reported shimmering very low. The early ACTIVE line was
in the truncated part of that export. FSR1 and System-driver upscaling
remain unproven. Upscaling still defaults **Off**.

## Clarity
- Launcher resolution rows show the actual render pixels for the panel,
  never a fictional "720p": on the 2772x1280 test panel 960x448,
  1280x592 (byte-identical to the old modes), 1386x640, 1560x720,
  1950x900, Native 2772x1280. Saved 900/1080 migrate to the true-height
  modes; small panels dedupe by pixel count.
- Anti-Aliasing Off/FXAA/SMAA (default SMAA), Motion Blur and Depth of
  Field rows (default off), all written to the game's real registry
  values only. SSAA is not offered: nonzero values are unproven.
- ROTTR has no TAA. Shimmer may **reduce**, it will not vanish.

## Spatial upscaling: SGSR1 and FSR1 (default Off)
Truthful panel swapchain + DXVK 1:1 top-left blit + one shared
presenter-hook upscaler for both backends. The game, DXGI, registry,
display modes and window size stay at the internal render size; only the
Android surface geometry becomes panel-sized. Each DXVK backend publishes
its actual swapchain description (`ROTTR_UPSCALE_SRC`) and the hook trusts
that, never a guess. Off is the stock path byte-for-byte.

- **SGSR1**: official Snapdragon GSR 1 mobile shader (BSD-3-Clause,
  notice shipped in the APK), one pass. Upstream measured 0.29-0.48 ms
  for 1240x576 input on Snapdragon 888/8 Gen 1/8 Gen 2; this phone is
  unmeasured.
- **FSR1**: official AMD FidelityFX FSR 1 headers unmodified (MIT), EASU
  + RCAS fragment passes, FP32. Two full-panel passes, so expect roughly
  2-4x SGSR1's cost; unmeasured here.
- Sharpen Low/Default/High (SGSR 1.2/1.6/2.0, RCAS stops 1.0/0.5/0.2).
- Win-FG x2 still generates at internal resolution; generated and real
  frames are both upscaled, same pacing and counters. Upscaling alone
  forces no FIFO, adds no swapchain images and never sleeps.
- Fail-open: any gate failure (destination not larger, non-8-bit-UNORM,
  missing transfer usage, object creation) presents a LINEAR full-panel
  blit with a named log line, never a top-left corner picture.

## Why there is no FSR2 / FSR3 / SGSR2 row
Temporal upscaling needs inputs this runtime does not have, and a label
without them would be fake:

- per-pixel **motion vectors** (the game never exposes them here;
  Win-FG's optical flow is not FSR2 input),
- **identified depth** buffer,
- **camera jitter** sequence,
- **near/far planes and FOV**.

DLSS is likewise absent (no NVIDIA GPU, no NGX). No exe disassembly or
hooks were used to look for these.

## RE2-inherited wiring (re2-wiring-v1)
Census headline: no dead user-visible switch existed in CI48; every
launcher row was already wired. This build additionally wires:

- UCRT WinMain command line (narrow returned a sibling port's exe name,
  wide was unregistered) to the one kernel32 builder.
- Options **Language** row: 14 exact Steam spellings, validated,
  english fallback. The language files must be in your own game copy.
- External mouse: motion/buttons/wheel to cursor + WM messages + raw
  input, DirectInput GUID_SysMouse is a real mouse device.
- Physical-gamepad rumble with the same heavy-actions-only gate; the
  phone vibrator is silent while a hardware pad is present.
- DLC/GFSDK/NVAPI/SteamUserStats **diagnostics only** in the log. No DLC
  is faked or unlocked.
- Dead code deleted (settings_defaults, uncalled JNI).

Not done, deliberately: core-only perf switches, ZeroFG, IGB/TSO/
affinity/gyro/VSync, Media Foundation work, fake DLC, CPU-count
heuristic change, and Bink (a project of its own, not a switch).
