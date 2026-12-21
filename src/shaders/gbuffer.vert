#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "gi/gi_common.glsl"

layout(location = 0) in vec4 inPosU;
layout(location = 1) in vec4 inNormalV;
layout(location = 2) in vec4 inTangent;
layout(location = 3) in vec4 inColorPad;

layout(set = 0, binding = 0) uniform FrameUBO {
    GpuFrameUniforms ubo;
};

layout(std430, set = 0, binding = 3) readonly buffer InstanceBuffer {
    GpuInstanceData instances[];
};

layout(push_constant) uniform GBufferPush {
    uint instanceId;
    uint materialId;
    uint pad0;
    uint pad1;
} push;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec4 outWorldTangent;
layout(location = 3) out vec2 outUV;
layout(location = 4) out vec3 outVertColor;
layout(location = 5) out vec4 outCurrClip;
layout(location = 6) out vec4 outPrevClip;
layout(location = 7) out flat uint outMaterialId;

void main() {
    GpuInstanceData inst = instances[push.instanceId];

    vec4 worldPos     = inst.model * vec4(inPosU.xyz, 1.0);
    vec4 prevWorldPos = inst.prevModel * vec4(inPosU.xyz, 1.0);

    mat3 model3 = mat3(inst.model);
    mat3 normalMat = transpose(inverse(model3));

    vec3 worldN = normalize(normalMat * inNormalV.xyz);
    vec3 worldT = model3 * inTangent.xyz;
    float tLen = length(worldT);
    if (tLen > 1e-5) {
        worldT /= tLen;
        // Re-orthogonalize tangent against normal
        worldT = normalize(worldT - worldN * dot(worldN, worldT));
    } else {
        vec3 tmpB;
        openpbrBuildONB(worldN, worldT, tmpB);
    }

    vec4 currClip = ubo.viewProj * worldPos;
    vec4 prevClip = ubo.prevViewProj * prevWorldPos;

    gl_Position     = currClip;
    outWorldPos     = worldPos.xyz;
    outWorldNormal  = worldN;
    outWorldTangent = vec4(worldT, inTangent.w);
    outUV           = vec2(inPosU.w, inNormalV.w);
    outVertColor    = inColorPad.rgb;
    outCurrClip     = currClip;
    outPrevClip     = prevClip;
    outMaterialId   = push.materialId;
}
