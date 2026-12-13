# AGENTS.md
- ROTTR PC native Android port. **AOT only, no JIT during gameplay** (precompile all harvested functions at first launch, then lock; misses trap/log). Never re-add lazy fallback silently.
- Package `com.rottr.android`. DX11 forced, `-nolauncher`, Steam AppID 391220, registry `Crystal Dynamics\Rise of the Tomb Raider`.
- Census: 72,050 functions, 912 imports, zero AVX, no Denuvo (docs/CENSUS.md).
- No game files committed; AOT bundles derived from a game copy never redistributed.
- CI green is not device proof. Boot milestone: guest entry → first Present → logos → menu, from device log.
- Credit zwaetschge runtime + hy300leosquizz-ctrl ZeroFG.
