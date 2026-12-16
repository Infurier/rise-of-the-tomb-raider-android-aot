# Rise of the Tomb Raider — Android ARM64 (AOT, no JIT)

**Player Wiki: https://github.com/Rinto02/rise-of-the-tomb-raider-android-aot/wiki** · Latest release: v0.2.0 (Native AOT Port, Win-FG x2, SGSR1/FSR1)

Native Android ARM64 port-in-progress of **Rise of the Tomb Raider** (PC Steam, AppID `391220`, DirectX 11 forced, `-nolauncher`). No Wine, no Box64, no emulator, **zero game files** in this repo/APK — supply your own legally owned PC copy (ROTTR.exe + .tiger archives, ~25 GB).

## How it works
- **CPU: AOT only.** At first launch the clean-room Cranelift engine precompiles every harvested (.pdata) x86-64 function of your ROTTR.exe to ARM64 into a persistent cache, then **locks**: gameplay runs pure native code and unharvested targets trap/log (`[aot] MISS ...`) instead of compiling. No lazy JIT during gameplay.
- **Graphics:** DXVK-Native 1.9.2b, D3D11 → Vulkan (mobile TBDR-tuned), Turnip driver support. FPS cap 30/60/90/120. Core only for now: no frame generation or forced graphics switches until gameplay works.
- **Runtime:** clean-room Win64 HLE (KERNEL32/USER32/MSVCP140/CRT/SEH/input/audio), Steam/EOS offline-honest, Bink/Tobii/OpenVR stubbed.
- Package `com.rottr.android`, version 0.1.0 (boot-test stage).

## Census (owner's ROTTR.exe, 2026-12-13)
27,582,000 bytes, x86-64, **72,050 .pdata functions**, 912 imports / 37 DLLs, **zero AVX/YMM** (SSE2/XMM only), no Denuvo, `-nolauncher` present, DX11+DX12 in exe (DX11 forced). See `docs/CENSUS.md`.

## Status
Boot test pending on Redmi Turbo 4 Pro (Snapdragon 8s Gen 4, Adreno 825). No FPS claim yet; target is the owner's GameHub benchmark (80–100 stable, 120 peak) — target only until device log + HUD prove it.

## Credits
Runtime architecture adapted from [zwaetschge/resident-evil-2-android](https://github.com/zwaetschge/resident-evil-2-android) (MIT) via the author's Shadow of the Tomb Raider Android port. See `THIRD_PARTY_NOTICES.md`.

## Build
CI: `.github/workflows/build-aot-apk.yml` → artifact `rise-of-the-tomb-raider-android-aot-apk`. Local: `./build.sh --aot-only` (Docker).
