# Third-Party Notices

This repository contains clean-room runtime, launcher, build tooling, and JIT glue code licensed under the MIT License (see `LICENSE`). It was forked from the MIT-licensed `resident-evil-2-android` Android recompilation runtime (Copyright (c) 2026 resident-evil-2-android contributors) and adapted for *Rise of the Tomb Raider*. It contains **no** copyrighted game binaries or game assets.

Building the Android APK fetches and links the following open-source third-party projects:

## Cranelift (`cranelift-codegen`, `cranelift-frontend`)
- **Project**: Bytecode Alliance / Wasmtime — <https://github.com/bytecodealliance/wasmtime>
- **License**: Apache License 2.0 with LLVM Exception
- **Usage**: On-device x86-64 → ARM64 / x86-64 code generation in the clean-room Lazy JIT (`jit/`).

## `iced-x86`
- **Project**: <https://github.com/icedland/iced>
- **License**: MIT License
- **Usage**: x86-64 instruction decoding in `jit/`.

## DXVK Native 1.9.2b
- **Project**: <https://github.com/Joshua-Ashton/dxvk-native> (upstream <https://github.com/doitsujin/dxvk>)
- **License**: zlib/libpng License
- **Usage**: Direct3D 11 & DXGI translation layer over Vulkan (with Android WSI in `gfx/dxvk/`).

## SDL3 (3.2.12)
- **Project**: <https://github.com/libsdl-org/SDL>
- **License**: zlib License
- **Usage**: Android Activity/window lifecycle, touch/mouse/gamepad input, and audio playback (`android/`).

## `libadrenotools`
- **Project**: <https://github.com/bylaws/libadrenotools>
- **License**: BSD-2-Clause License
- **Usage**: Custom Vulkan driver loading on Android (bundled Turnip and user-imported `.zip`/`.so` drivers).

## Mesa Turnip (Freedreno Vulkan Driver)
- **Project**: Mesa 3D (<https://gitlab.freedesktop.org/mesa/mesa>) / AdrenoToolsDrivers packaging
- **License**: MIT License
- **Usage**: Optional bundled open-source Vulkan driver (`libvulkan_turnip.so`). Note: on the current test device (Adreno 825) the bundled driver falls back to the system driver; a custom Turnip v27 A8xx build is the known-good selection there.

## `stb_vorbis` / `stb`
- **Project**: <https://github.com/nothings/stb>
- **License**: MIT / Public Domain (Unlicense)
- **Usage**: Optional runtime utility headers.

## ZeroFG
- **Project**: hy300leosquizz-ctrl — <https://github.com/hy300leosquizz-ctrl/ZeroFG>
- **License**: Apache License 2.0 OR GPL-2.0-or-later (used here under Apache-2.0)
- **Usage**: Optional Vulkan frame generation (x2/x3/x4, off by default) in the DXVK presenter hook (`gfx/dxvk/zerofg_presenter.cpp`); fetched pinned at build time into `third_party/ZeroFG`, never committed. Verified generating frames on device (v1.0.2, 2026-12-13, log `rottr-log-20261213-153015`: `ZeroFG ready 960x448 format 37 x2`, 1201 generated frames).

## Game Trademarks & Copyright
*Rise of the Tomb Raider*, *Tomb Raider*, and *Lara Croft* are trademarks of Square Enix Limited. This is an independent, unofficial open-source compatibility project and is not affiliated with or endorsed by Square Enix, Eidos Montréal, Crystal Dynamics, or Nixxes. You must own a legal PC copy of the game to supply the game files.

## Screenshots & Test Device

The screenshots in `docs/screenshots/` are the project author's own device captures (2026-12-12) showing the port running on a **Redmi Turbo 4 Pro · Snapdragon 8s Gen 4 (SM8735) · Adreno 825 · 12/256 GB · Android 17**, included as proof of the port working. They depict the game for identification/documentation purposes only; no game assets are distributed in this repository.

## Noto Sans
- **Project**: Google Noto Fonts — <https://github.com/notofonts>
- **License**: SIL Open Font License 1.1 (`android/app/src/main/assets/fonts/NotoSans-OFL.txt`)
- **Usage**: Bundled Medium/SemiBold for dynamic launcher text (device names, paths, status).

## Teko
- **Project**: The Teko Project Authors (Manushi Parikh, Jonny Pinhorn) — <https://github.com/googlefonts/teko>, taken unmodified from the official google/fonts repository (`ofl/teko/Teko[wght].ttf`, Version 2.000, google/fonts commit 97b86ff6f36da243cc5de16185f9e82eebec2970)
- **License**: SIL Open Font License 1.1 (`android/app/src/main/assets/fonts/Teko-OFL.txt`)
- **Usage**: Bundled variable font, instantiated at runtime at wght 600 for launcher menu/section/row labels, headings and finite setting values. Dynamic paths, device names and status stay Noto Sans.
