// upscale-v1: official FSR1 constant setup, isolated in its own TU so
// the vendored ffx_a.h A_CPU macros never leak into the presenter.
#pragma once
#include <cstdint>
namespace rottr_upscale {
// FsrEasuCon(con0..3, src, src, dst): 16 u32 push constants.
void fsr1_easu_constants(uint32_t out[16], uint32_t src_w, uint32_t src_h,
                         uint32_t dst_w, uint32_t dst_h);
// FsrRcasCon(con0, stops); con1.xy = output size for tap clamping.
void fsr1_rcas_constants(uint32_t out[16], float stops,
                         uint32_t dst_w, uint32_t dst_h);
}  // namespace rottr_upscale
