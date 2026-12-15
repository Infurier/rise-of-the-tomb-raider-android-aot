#version 450
#extension GL_GOOGLE_include_directive : enable
// upscale-v1: AMD FidelityFX FSR 1 EASU, FP32 (FSR_EASU_F), official
// ffx_a.h/ffx_fsr1.h vendored unmodified in gfx/upscale/ (MIT,
// GPUOpen-Effects/FidelityFX-FSR a21ffb8). Constants are the official
// FsrEasuCon() values computed on the CPU (fsr1_constants.cpp) and
// pushed; no textureSize, no half types, no float-controls modes.
#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(push_constant) uniform Push { uvec4 con0; uvec4 con1; uvec4 con2; uvec4 con3; } pc;
layout(location = 0) out vec4 oColor;

#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return textureGather(uSrc, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(uSrc, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(uSrc, p, 2); }
#include "ffx_fsr1.h"
void main() {
    AF3 c;
    FsrEasuF(c, AU2(gl_FragCoord.xy), pc.con0, pc.con1, pc.con2, pc.con3);
    oColor = vec4(c, 1.0);
}
