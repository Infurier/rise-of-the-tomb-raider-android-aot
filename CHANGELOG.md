# Changelog
## Unreleased
- Boot log 2026-12-13 22:22: leaf-vtable harvest worked (77776 targets, 77771 ok, old miss gone), then MISS direct-call-only leaf 0x140cc7748 (xor eax,eax; cmp [global],eax; setne al; ret; 3 direct callers, zero pointer refs) x50 and crash in linker64 — miss handling recursed dispatch->jit->dispatch until host stack overflow. Harvest is now a closure: .pdata + entry point + vtable code pointers + direct call/jmp/cond and RIP-relative lea targets found by decoding every harvested entry, iterated for leaves-calling-leaves (log marker `pdata+leaf-vtable+direct-call harvest closure`). AOT misses now fail loudly with the exact target instead of recursing. Jump-table/EH-funclet indirect targets still uncovered and will trap/log as named misses.
- Boot log 2026-12-13: AOT precompile 72045/72050 ok, then MISS leaf target 0x140b39b40 (mov al,1;ret, vtable-referenced, no .pdata entry) x50 and crash in early CRT. Harvest now includes leaf functions referenced by aligned code pointers in non-writable sections (pdata+leaf-vtable), for main image and guest DLLs.
- Stable signing: persistent keystore in repo secrets (ROTTR_KEYSTORE_*), workflow fails loudly if missing; in-place updates from this build onward (one clean install may be needed over the previous ephemeral-signed APK). Cache save-on-failure + GHCR builder reuse already in workflow, verified.
## v0.1.0 (2026-12-13) — boot-test stage
- Adopted proven zwaetschge/SOTTR runtime architecture as library (credit in THIRD_PARTY_NOTICES), adapted to ROTTR: package com.rottr.android, ROTTR.exe, AppID 391220, Crystal Dynamics registry, DX11 forced, -nolauncher.
- **AOT-only**: precompile all harvested (.pdata) functions before guest entry, then lock; unharvested targets trap/log, no lazy JIT fallback during gameplay. Guest DLLs precompile at load time.
- DXVK-Native 1.9.2b D3D11→Vulkan, ZeroFG optional off by default, launcher/HUD/controller carried over, ROTTR icon concept.
- From-scratch translator/gate scaffold removed (research: reinventing solved problems).
- Boot not yet device-verified.
