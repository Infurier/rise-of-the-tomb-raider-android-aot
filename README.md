# Rise of the Tomb Raider — Android ARM64 (precompiled AOT, dual DXVK)

Unofficial native Android ARM64 port of **Rise of the Tomb Raider** (PC Steam, AppID `391220`, DirectX 11 forced, `-nolauncher`). No Wine, no Box64, no emulator, and **zero game files** in this repo or APK — bring your own legally owned PC copy (`ROTTR.exe` + `.tiger` archives).

**Early release (v0.1.0).** It boots and plays on the author's phone, but performance is low and several things below are honestly unproven. Not affiliated with or endorsed by Square Enix, Crystal Dynamics, Eidos Montréal, or Nixxes.

## Gameplay evidence

![ROTTR PC AOT gameplay on Adreno 825](docs/screenshots/rottr-gameplay-ci33-adreno825.jpg)

Real device capture, 2026-12-15: Redmi Turbo 4 Pro / Adreno 825, HUD **12 FPS, CPU 29%, GPU 71%, battery 37°C**, native touch controls visible. Honest caption: this is the earlier **main-branch CI #33 old-DXVK build**, not proof of the dual/modern DXVK branch, and touch did not hide for the connected Switch Pro in that build (fixed later, CI #34/#35).

## How it works
- **CPU: on-device precompiled AOT only.** At first launch the clean-room Cranelift engine precompiles every harvested x86-64 function of *your* `ROTTR.exe` to ARM64 into a persistent cache on your phone, then **locks**. Gameplay runs pure native code; no JIT during gameplay. First launch therefore takes a while.
- **Graphics: dual DXVK, chosen by the launcher driver setting.** System / Auto / bundled Turnip use DXVK-Native 1.9; only an imported custom driver gets modern DXVK 3.2.1. Reason, from device tests: DXVK 3.2.1 renders on imported Turnip 27 but the 3D scene stays black on the System Qualcomm driver (see `docs/DXVK_MODERN.md`).
- **Runtime:** clean-room Win64 HLE (KERNEL32/USER32/MSVCP140/CRT/SEH/input/audio), Steam/EOS offline-honest.
- **Loggers off** in the release build (runtime, watchdog, profiler, DXVK and AOT diagnostics; only crash/fatal reporting and one launch identity line remain). `W64_LOG=1` opts back in for debugging.
- Package `com.rottr.android`.

## Features
- Snow/ice launcher with a single **Start**, Graphics / Controls / Options, and full gamepad navigation
- Native dynamic touch controls (navigation, gameplay, weapon and aim states) with a per-button editor; touch is always on and hides only for a real external gamepad
- Physical gamepad as gamepad only (XInput; the old keyboard mirror that broke B/Y is deleted — author-confirmed fixed)
- Private app saves (`data/data`) with safe migration — note: **uninstalling deletes the new private saves**
- Heavy-actions-only rumble, slim FPS/CPU/GPU/battery HUD, driver import (custom Turnip `.zip`/`.so`), per-driver shader caches

## Honest status / known issues
- Author device: Redmi Turbo 4 Pro, Snapdragon 8s Gen 4, Adreno 825. Roughly **8–20 FPS scene-dependent** on the old DXVK path (lighter scenes higher), heat low at those frame rates, no freeze after private saves. **No 80–120 FPS promise** — that is an emulator benchmark target, not this port's result.
- The dual-DXVK switch and modern-DXVK FPS are **not fully device-proven** yet; if an imported custom driver fails its probe and falls back to System, DXVK 3.2.1 is already loaded and the scene can be black.
- Cutscene full-screen stretch is **missing on this branch** (black sides return).
- Late texture pop-in after loading is known and deferred; the launcher Low preset has no proven in-game consumer, so internal graphics are not proven lowered.
- No frame generation (ZeroFG was removed/deferred), no cutscene SKIP button (skip input unproven), and a later locked AOT miss on an untested path is possible.

## Install
1. Install the release APK (ARM64 Android).
2. Import your own PC game folder in the launcher.
3. First launch precompiles the AOT cache on your phone — let it finish.
4. System Vulkan is the safe first test. Imported Turnip is the experimental modern-DXVK path.

## Credits
Runtime architecture adapted from [zwaetschge/resident-evil-2-android](https://github.com/zwaetschge/resident-evil-2-android) (MIT) via the author's Shadow of the Tomb Raider Android port. DXVK, Cranelift, SDL3, Mesa Turnip, libadrenotools and fonts: see `THIRD_PARTY_NOTICES.md`.

## Build
GitHub Actions: `.github/workflows/build-aot-apk.yml`. Clean source only; game files and AOT caches are never committed or redistributed.
