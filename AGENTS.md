# AGENTS.md
- ROTTR PC native Android port. **AOT only, no JIT during gameplay** (`w64_jit_init` precompiles all harvested functions and locks unconditionally before guest entry, guest DLLs at load time; execution lookup cache-only, no compile-on-miss/env toggle — the `ROTTR_AOT_ONLY=0` debug escape is deleted; an unresolvable guest target is a loud named fatal). `jit/`/`W64_LAZY_JIT`/`rottrjit-v6` are legacy internal names, not behavior. Never re-add lazy fallback or an AOT-off switch.
- Package `com.rottr.android`. DX11 forced, `-nolauncher`, Steam AppID 391220, registry `Crystal Dynamics\Rise of the Tomb Raider`.
- Census: 72,050 functions, 912 imports, zero AVX, no Denuvo (docs/CENSUS.md).
- No game files committed; AOT bundles derived from a game copy never redistributed.
- CI green is not device proof. Boot milestone: guest entry → first Present → logos → menu, from device log.
- Credit zwaetschge runtime + hy300leosquizz-ctrl ZeroFG.
