# Changelog
## v0.1.0 (2026-12-13) — boot-test stage
- Adopted proven zwaetschge/SOTTR runtime architecture as library (credit in THIRD_PARTY_NOTICES), adapted to ROTTR: package com.rottr.android, ROTTR.exe, AppID 391220, Crystal Dynamics registry, DX11 forced, -nolauncher.
- **AOT-only**: precompile all harvested (.pdata) functions before guest entry, then lock; unharvested targets trap/log, no lazy JIT fallback during gameplay. Guest DLLs precompile at load time.
- DXVK-Native 1.9.2b D3D11→Vulkan, ZeroFG optional off by default, launcher/HUD/controller carried over, ROTTR icon concept.
- From-scratch translator/gate scaffold removed (research: reinventing solved problems).
- Boot not yet device-verified.
