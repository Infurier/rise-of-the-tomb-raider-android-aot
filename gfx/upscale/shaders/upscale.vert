#version 450
// upscale-v1 fullscreen triangle; gl_FragCoord is the only position
// source in the fragment shaders (no textureSize anywhere).
void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
