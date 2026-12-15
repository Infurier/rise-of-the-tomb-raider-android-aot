# Rise of the Tomb Raider Android — Native AOT Port (on-device precompiled AOT, no JIT during gameplay)

**This is a native ARM64 Android port — not an emulator, and not a Wine / Box64 / GameHub wrapper.** At first launch the game code from your own PC copy is precompiled on-device to native ARM64 (AOT), then locked; gameplay runs native code with no JIT, inside a clean-room Win64 runtime (HLE) with a Direct3D 11 to Vulkan graphics backend. To be technically honest: it is not a source port — no original source code was used.

Unofficial port of **Rise of the Tomb Raider** (PC Steam, AppID `391220`, DirectX 11 forced, `-nolauncher`), with **zero game files** in this repo or APK — bring your own legally owned PC copy (`ROTTR.exe` + `.tiger` archives).

**Early release (v0.2.0).** It boots and plays on the author's phone, but performance is scene-dependent and several things below are honestly unproven. Not affiliated with or endorsed by Square Enix, Crystal Dynamics, Eidos Montréal, or Nixxes.

## Gameplay evidence

Real device captures, 2026-12-15: Redmi Turbo 4 Pro / Adreno 825, imported custom driver **Turnip v27.0.0-20261212-r2-A8xx** (the imported custom driver path). Exact build and settings were not recorded with these screenshots, so they are not claimed as the exact release APK. Performance is scene-dependent and these are samples, not a promise: heavier scenes measured roughly 8–20 FPS earlier, while these Mountain Peak samples show 38–40 FPS.

![Native snow/ice launcher on Adreno 825](docs/screenshots/rottr-launcher-adreno825.jpg)

Native snow/ice launcher: Start / Graphics / Controls / Options / Exit.

![ROTTR main menu, 64 FPS on Adreno 825](docs/screenshots/rottr-menu-64fps-turnip-r2.jpg)

In-game menu with a Mountain Peak save, HUD **64 FPS, CPU 40%, GPU 97%, battery 36°C**, native touch controls visible.

![ROTTR Mountain Peak gameplay, 38 FPS on Adreno 825](docs/screenshots/rottr-mountain-peak-38fps-turnip-r2.jpg)

Mountain Peak gameplay, HUD **38 FPS, CPU 56%, GPU 100%, battery 41°C**.

![ROTTR Mountain Peak gameplay, 40 FPS on Adreno 825](docs/screenshots/rottr-mountain-peak-40fps-turnip-r2.jpg)

Mountain Peak gameplay, HUD **40 FPS, CPU 65%, GPU 71%, battery 39°C**.

![Earlier ROTTR gameplay capture on Adreno 825](docs/screenshots/rottr-gameplay-ci33-adreno825.jpg)

Earlier real device capture, 2026-12-15: Redmi Turbo 4 Pro / Adreno 825, HUD **12 FPS, CPU 29%, GPU 71%, battery 37°C**, native touch controls visible. Honest caption: this is the earlier **main-branch CI #33 build** on the older graphics path, not proof of this release branch, and touch did not hide for the connected Switch Pro in that build (fixed later, CI #34/#35).

## How it works
- **CPU: on-device precompiled AOT only.** At first launch the clean-room Cranelift engine precompiles every harvested x86-64 function of *your* `ROTTR.exe` to ARM64 into a persistent cache on your phone, then **locks**. Gameplay runs pure native code; no JIT during gameplay, no compile-on-miss and no env/setting can re-enable lazy compilation (execution lookup is cache-only; an unharvested guest target is a loud named fatal, never silent JIT). First launch therefore takes a while.
- **Graphics: Direct3D 11 to Vulkan**, with the backend chosen by the launcher driver setting. System / Auto / bundled driver use the tested baseline path; only an imported custom driver uses the newer experimental path. Reason, from device tests: the newer path renders on imported Turnip 27 but the 3D scene stays black on the System Qualcomm driver.
- **Runtime:** clean-room Win64 HLE (KERNEL32/USER32/MSVCP140/CRT/SEH/input/audio), Steam/EOS offline-honest.
- **Loggers off** in the release build (runtime, watchdog, profiler, graphics-backend and AOT diagnostics; only crash/fatal reporting and one launch identity line remain). `W64_LOG=1` opts back in for debugging.
- Package `com.rottr.android`.

## Features
- Snow/ice launcher with a single **Start**, Graphics / Controls / Options, and full gamepad navigation
- Native dynamic touch controls (navigation, gameplay, weapon and aim states) with a per-button editor; touch is always on and hides only for a real external gamepad
- Physical gamepad as gamepad only (XInput; the old keyboard mirror that broke B/Y is deleted — author-confirmed fixed)
- Private app saves (`data/data`) with safe migration — note: **uninstalling deletes the new private saves**
- Heavy-actions-only rumble (physical pad when present, phone otherwise), slim FPS/CPU/GPU/battery HUD, driver import (custom Turnip `.zip`/`.so`), per-driver shader caches
- Launcher presets now write the game's **real graphics settings** (textures, filtering, LOD and effects), not an ignored config file
- Actual-pixel resolution rows (for example 960×448, 1280×592, 1386×640, 1560×720, 1950×900 and Native on the test panel), Anti-Aliasing Off/FXAA/SMAA, Motion Blur / Depth of Field switches
- Optional **Win-FG x2 frame generation** (default off). The HUD shows the measured real→screen shift, for example `20→40` — never fake arithmetic
- Optional real **SGSR1 / FSR1 spatial upscaling** (default Off) with sharpening, working together with Win-FG. **Recommended low-shimmer setup on the test phone: 1560×720, Balanced, FXAA, Motion Blur Off, Depth of Field Off, SGSR1, Win-FG x2, cap 60** — device-tested 2026-12-15, author reported shimmering very low. FSR1 and System-driver upscaling are not device-proven yet
- Game Language row (files must be in your copy), external mouse, heavy-actions-only physical-gamepad rumble — see `docs/UPSCALING.md`, including why there is no fake FSR2/FSR3/SGSR2 row (no motion vectors, identified depth, jitter, near/far/FOV)

## Honest status / known issues
- Author device: Redmi Turbo 4 Pro, Snapdragon 8s Gen 4, Adreno 825. Performance is **scene-dependent**: heavier scenes measured roughly **8–20 FPS** earlier, while the Mountain Peak samples above show **38–40 FPS** on the imported custom driver path (exact build/settings not recorded). **No 80–120 FPS promise** — that is an emulator benchmark target, not this port's result.
- The driver-path switch is **not fully device-proven** yet on other phones; if an imported custom driver fails its probe and falls back to System after the newer backend is loaded, the scene can be black — switch back to System and relaunch.
- Cutscene stretch is **off deliberately on both graphics paths**: pixel-bar detection only onsets after a movie starts and can toggle in dark shots, so no stretch ships until a proven at-start movie signal exists. Black sides stay, stable.
- Late texture pop-in after loading can still happen, especially while first-run caches build. Presets write real game settings, but every preset/phone combination is not device-proven.
- ROTTR has no TAA, so shimmering can reduce but not be promised gone; FXAA hid it better than SMAA on the test phone. Win-FG + SGSR1 are device-proven on the imported Turnip path above; FSR1, System-driver upscaling, external mouse, non-English language files and physical-pad rumble still need device proof. The movie-only SKIP detector may not appear (it did not in the author's test). A later locked AOT miss on an untested path is possible.

## Install
1. Install the release APK (ARM64 Android).
2. Import your own PC game folder in the launcher.
3. First launch precompiles the AOT cache on your phone — let it finish.
4. System Vulkan is the safe first test. An imported custom driver is the experimental path.

## Credits
- **zwaetschge** — [resident-evil-2-android](https://github.com/zwaetschge/resident-evil-2-android) runtime architecture (MIT), via the author's Shadow of the Tomb Raider Android port
- **The412Banner** — Win-FG frame generation (MIT); **phforner0** — found the Adreno 825 textureSize device-loss bug (fixes here are an independent reimplementation)
- **AMD FidelityFX** — FSR1 (MIT); **SnapdragonGameStudios / Qualcomm** — SGSR1 (BSD-3-Clause)
- Third-party graphics backend, Cranelift, SDL3, Mesa Turnip, libadrenotools and fonts, with full license attribution: see `THIRD_PARTY_NOTICES.md`.

## Build
GitHub Actions: `.github/workflows/build-aot-apk.yml`. Clean source only; game files and AOT caches are never committed or redistributed.
