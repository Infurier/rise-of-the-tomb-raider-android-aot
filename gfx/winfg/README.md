# Win-FG in ROTTR (winfg-v1)

Vendored compute engine from The412Banner/win-fg v0.3.0, commit
`fbc69ed6c5bf16b824d0a29bd8b171675101f9dd`, MIT (`LICENSE`), with the AMD
FidelityFX optical-flow notice (`NOTICE_FIDELITYFX_OPTICALFLOW.md`) and
upstream `THIRD-PARTY.md`. Engine + model-3 shader sources only: no Vulkan
layer, no capture mode, no model 4 (broken/heavy upstream, never shipped).

ROTTR changes, all marked `ROTTR` in the sources:

- Adreno 825 `textureSize` device-loss fixes, reimplemented here from the
  functional description only (credit to phforner0 for finding the bug;
  no AGPL/GPL code copied): downsample fetches the exact 2x2 texels,
  expand derives the finest flow extent from the UBO level (the engine now
  passes the real finest level, not 0), flow regularization uses
  `imageSize` of its storage output, and the global-motion reduce reads
  its level extent from the unused `gmAppT.zw`. Shaders recompiled with
  glslang 16.7.0, `--target-env vulkan1.1`, and verified free of
  `OpImageQuerySizeLod` (textureSize); storage `imageSize` is kept.
- Coarsest flow level reads a dedicated zero image instead of being its
  own sampled predictor and storage output in one dispatch.
- Global-motion reduce skipped when GM is off; scratch UBOs/descriptor
  sets freed on resize and destroy; `record()` returns bool.
- Logging also goes to stderr so the exported diagnostic log keeps it.

Host presenter: `winfg_presenter.cpp`, shared by libmain (DXVK 3.2.1) and
libmain19 (DXVK-Native 1.9). x2 only, alpha 0.5, single-flight, FIFO,
owned history + RGBA8 generated image, fail-open with a loud reason.
