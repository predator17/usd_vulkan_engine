#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "gi/gi_common.glsl"

layout(location = 0) in vec2 inUV;

layout(set = 0, binding = 0) uniform sampler2D hdrInput;

layout(push_constant) uniform TonemapPush {
    float exposure;
    uint  tonemapMode; // 0=ACES, 1=AgX, 2=None
    uint  debugView;
    uint  pad;
} push;

layout(location = 0) out vec4 outColor;

void main() {
    vec3 hdr = sanitizeColor(texture(hdrInput, inUV).rgb);

    // Non-radiometric G-buffer / diagnostic visualizations bypass exposure & filmic curve
    bool isDiagnostic = (push.debugView == DEBUG_VIEW_ALBEDO) ||
                        (push.debugView == DEBUG_VIEW_NORMALS) ||
                        (push.debugView == DEBUG_VIEW_ROUGHNESS_METALLIC) ||
                        (push.debugView == DEBUG_VIEW_MOTION_VECTORS);

    vec3 ldr;
    if (isDiagnostic) {
        ldr = clamp(hdr, 0.0, 1.0);
    } else {
        vec3 exposed = hdr * max(push.exposure, 1e-4);
        if (push.tonemapMode == 0u) {
            ldr = tonemapACES(exposed);
        } else if (push.tonemapMode == 1u) {
            ldr = tonemapAgX(exposed);
        } else {
            ldr = clamp(exposed, 0.0, 1.0);
        }
    }

    // Output linear [0, 1] directly to B8G8R8A8_SRGB swapchain (hardware sRGB OETF; NO double gamma!)
    outColor = vec4(ldr, 1.0);
}
