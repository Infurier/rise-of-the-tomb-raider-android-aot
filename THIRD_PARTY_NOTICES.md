# Third-Party Notices

This repository contains clean-room runtime, launcher, build tooling, and JIT glue code licensed under the MIT License (see `LICENSE`). It was forked from the MIT-licensed `resident-evil-2-android` Android recompilation runtime (Copyright (c) 2026 resident-evil-2-android contributors) and adapted for *Rise of the Tomb Raider*. It contains **no** copyrighted game binaries or game assets.

Building the Android APK fetches and links the following open-source third-party projects:

## Cranelift (`cranelift-codegen`, `cranelift-frontend`)
- **Project**: Bytecode Alliance / Wasmtime — <https://github.com/bytecodealliance/wasmtime>
- **License**: Apache License 2.0 with LLVM Exception
- **Usage**: On-device x86-64 → ARM64 / x86-64 code generation in the clean-room on-device AOT engine (`jit/`, legacy directory name; no JIT during gameplay).

## `iced-x86`
- **Project**: <https://github.com/icedland/iced>
- **License**: MIT License
- **Usage**: x86-64 instruction decoding in `jit/`.

## DXVK 3.2.1
- **Project**: <https://github.com/doitsujin/dxvk>, pinned v3.2.1 commit `83247ae03db742faee609d31619a86dcdbfe0a3e`, fetched at build time with its pinned submodules, never committed
- **License**: zlib/libpng License (Copyright (c) 2017 Philip Rebohle, 2019 Joshua Ashton, 2019 Robin Kertels, 2023 Jeffrey Ellison)
- **Usage**: Direct3D 11, D3D10 and DXGI translation layer over Vulkan, Meson cross-build with this project's Android WSI backend (`gfx/dxvk_modern/`, `tools/build_dxvk_android.sh`). On this branch DXVK 3.2.1 is used only for an imported custom driver; DXVK-Native 1.9.2b (`gfx/dxvk/`, same zlib/libpng DXVK license) is also compiled as `libmain19.so` for System/Auto/bundled drivers (dual-dxvk-v1).

## dxbc-spirv (DXVK submodule)
- **License**: MIT License (Copyright (c) 2025 Philip Rebohle)
- **Usage**: DXBC to SPIR-V shader compiler inside DXVK 3.2.1.

## libdisplay-info (DXVK submodule)
- **License**: MIT License (Copyright (c) 2022 The libdisplay-info Contributors)
- **Usage**: EDID/display parsing linked into DXVK's WSI.

## Vulkan-Headers / SPIRV-Headers (DXVK submodules)
- **License**: Apache License 2.0 OR MIT (Khronos Group); SPIRV-Headers Khronos MIT-style license
- **Usage**: Build-time headers.

## MinGW-w64 DirectX headers (DXVK native headers submodule)
- **License**: LGPL v2.1+ for the headers themselves (`COPYING.MinGW-w64.txt` / submodule README in the fetched tree; data-structure/macro headers, using them does not make LGPL apply to this project, per LGPLv2.1 section 5)
- **Usage**: Direct3D/DXGI interface headers for the native build.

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

## Win-FG
- **Project**: The412Banner/win-fg — <https://github.com/The412Banner/win-fg>, v0.3.0 commit `fbc69ed6c5bf16b824d0a29bd8b171675101f9dd`
- **License**: MIT License (Copyright (c) 2026 The412Banner); its optical-flow passes are adapted from the MIT-licensed AMD FidelityFX SDK (see `gfx/winfg/NOTICE_FIDELITYFX_OPTICALFLOW.md`)
- **Usage**: optional Win-FG x2 frame generation (`gfx/winfg/`, engine + model-3 shaders only, default off). The Adreno 825 `textureSize` device-loss bug was found by phforner0; the fixes here are our own reimplementation, no AGPL/GPL code copied.

## AMD FidelityFX FSR 1
- **Project**: GPUOpen-Effects/FidelityFX-FSR — <https://github.com/GPUOpen-Effects/FidelityFX-FSR>, commit `a21ffb8f6c13233ba336352bdff293894c706575`
- **License**: MIT License (Copyright (c) 2021 Advanced Micro Devices, Inc.; `gfx/upscale/LICENSE_FSR1.txt`, also shipped in the APK as `assets/licenses/FSR1-MIT.txt`)
- **Usage**: `ffx_a.h` and `ffx_fsr1.h` vendored unmodified (`gfx/upscale/`); our own fragment EASU + RCAS passes call the official code. Optional spatial upscaling, default off. Not endorsed by AMD.

## Snapdragon Game Super Resolution 1 (SGSR1)
- **Project**: SnapdragonGameStudios/snapdragon-gsr — <https://github.com/SnapdragonGameStudios/snapdragon-gsr>, commit `d926f074bcb9d714e179f1ce0fcb9ee2eeb5074e`
- **License**: BSD-3-Clause (Copyright (c) 2023 Qualcomm Innovation Center, Inc.; shader copyright 2025 Qualcomm Innovation Center, Inc.; `gfx/upscale/LICENSE_SGSR1.txt`, also shipped in the APK as `assets/licenses/SGSR1-BSD-3-Clause.txt`, per the binary-distribution clause)
- **Usage**: official `sgsr1_shader_mobile.frag` filter adapted to GLSL 450 push constants (`gfx/upscale/shaders/sgsr1.frag`, copyright/SPDX retained). Optional spatial upscaling, default off. Neither the name of the copyright holder nor its contributors is used to endorse or promote this project.

## Game Trademarks & Copyright
*Rise of the Tomb Raider*, *Tomb Raider*, and *Lara Croft* are trademarks of Square Enix Limited. This is an independent, unofficial open-source compatibility project and is not affiliated with or endorsed by Square Enix, Eidos Montréal, Crystal Dynamics, or Nixxes. You must own a legal PC copy of the game to supply the game files.

## Screenshots & Test Device

Gameplay screenshots in this repository are the project author's own device captures showing the port running on a **Redmi Turbo 4 Pro · Snapdragon 8s Gen 4 (SM8735) · Adreno 825 · 12/256 GB · Android 17**, included as proof of the port working. They depict the game for identification/documentation purposes only; no game assets are distributed in this repository.

## Noto Sans
- **Project**: Google Noto Fonts — <https://github.com/notofonts>
- **License**: SIL Open Font License 1.1 (`android/app/src/main/assets/fonts/NotoSans-OFL.txt`)
- **Usage**: Bundled Medium/SemiBold for dynamic launcher text (device names, paths, status).

## Teko
- **Project**: The Teko Project Authors (Manushi Parikh, Jonny Pinhorn) — <https://github.com/googlefonts/teko>, taken unmodified from the official google/fonts repository (`ofl/teko/Teko[wght].ttf`, Version 2.000, google/fonts commit 97b86ff6f36da243cc5de16185f9e82eebec2970)
- **License**: SIL Open Font License 1.1 (`android/app/src/main/assets/fonts/Teko-OFL.txt`)
- **Usage**: Bundled variable font, instantiated at runtime at wght 600 for launcher menu/section/row labels, headings and finite setting values. Dynamic paths, device names and status stay Noto Sans.
