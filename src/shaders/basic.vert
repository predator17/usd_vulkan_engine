#version 450

// Vertex input
layout(location = 0) in vec3 inPosition;
layout(location = 1) in vec3 inColor;
layout(location = 2) in vec3 inNormal;

// Per-frame uniforms (set 0, binding 0)
layout(set = 0, binding = 0) uniform FrameUBO {
    mat4 view;
    mat4 proj;
    vec4 cameraPosTime; // xyz = camera world position, w = elapsed time
} ubo;

// Per-draw push constants (80 bytes <= 128-byte Vulkan minimum)
layout(push_constant) uniform PushConstants {
    mat4 model;
    vec4 highlightColor; // rgb = linear highlight color, a = blend weight (0=none, 1=selected)
} push;

// Output to fragment shader
layout(location = 0) out vec3 fragColor;
layout(location = 1) out vec3 fragNormal;
layout(location = 2) out vec3 fragWorldPos;
layout(location = 3) out flat vec4 fragHighlightColor;

void main() {
    vec4 worldPos = push.model * vec4(inPosition, 1.0);
    gl_Position = ubo.proj * ubo.view * worldPos;
    fragColor = inColor;
    fragHighlightColor = push.highlightColor;

    // Inverse-transpose normal matrix handles non-uniform scale accurately (guard singular/zero-scale)
    mat3 model3 = mat3(push.model);
    float det3 = determinant(model3);
    mat3 normalMatrix = (abs(det3) > 1e-12) ? transpose(inverse(model3)) : mat3(1.0);
    vec3 nrm = normalMatrix * inNormal;
    float nLen = length(nrm);
    fragNormal = (nLen > 1e-6) ? (nrm / nLen) : vec3(0.0, 1.0, 0.0);
    fragWorldPos = worldPos.xyz;
}
