#version 460

layout(location = 0) out vec2 outUV;

void main() {
    // Fullscreen triangle covering [-1, 1] NDC with UV in [0, 1]
    vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    outUV = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
