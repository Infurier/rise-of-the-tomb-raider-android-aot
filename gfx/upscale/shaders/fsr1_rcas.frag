#version 450
#extension GL_GOOGLE_include_directive : enable
// upscale-v1: AMD FidelityFX FSR 1 RCAS, FP32 (FSR_RCAS_F), official
// headers as in fsr1_easu.frag. pc.con0 is the official FsrRcasCon()
// value; pc.con1.xy is the output size, used only to clamp the cross
// taps inside the image (texelFetch outside is undefined in Vulkan,
// the official compute sample relies on imageLoad behaviour).
#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
layout(set = 0, binding = 0) uniform sampler2D uSrc;
layout(push_constant) uniform Push { uvec4 con0; uvec4 con1; uvec4 con2; uvec4 con3; } pc;
layout(location = 0) out vec4 oColor;

#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) {
    return texelFetch(uSrc, clamp(p, ASU2(0), ASU2(pc.con1.xy) - 1), 0);
}
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "ffx_fsr1.h"
void main() {
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, AU2(gl_FragCoord.xy), pc.con0);
    oColor = vec4(c, 1.0);
}
