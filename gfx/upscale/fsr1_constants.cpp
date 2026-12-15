// upscale-v1: AMD FidelityFX FSR 1 (MIT, GPUOpen-Effects/FidelityFX-FSR
// a21ffb8, headers vendored unmodified beside this file). The official
// CPU constant setup, exactly as ffx_fsr1.h documents it.
#include "fsr1_constants.h"
#include <cmath>
#include <cstring>
#define A_CPU 1
#define A_GCC 1
#include "ffx_a.h"
#include "ffx_fsr1.h"

namespace rottr_upscale {
void fsr1_easu_constants(uint32_t out[16], uint32_t src_w, uint32_t src_h,
                         uint32_t dst_w, uint32_t dst_h) {
  FsrEasuCon(out, out + 4, out + 8, out + 12,
             float(src_w), float(src_h), float(src_w), float(src_h),
             float(dst_w), float(dst_h));
}
void fsr1_rcas_constants(uint32_t out[16], float stops,
                         uint32_t dst_w, uint32_t dst_h) {
  std::memset(out, 0, 16 * sizeof(uint32_t));
  FsrRcasCon(out, stops);
  out[4] = dst_w;
  out[5] = dst_h;
}
}  // namespace rottr_upscale
