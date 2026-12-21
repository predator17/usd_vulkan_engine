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
layout(location = 8) out flat float outDetSign;

void main() {
    GpuInstanceData inst = instances[push.instanceId];

    vec4 worldPos     = inst.model * vec4(inPosU.xyz, 1.0);
    vec4 prevWorldPos = inst.prevModel * vec4(inPosU.xyz, 1.0);

    mat3 model3 = mat3(inst.model);
    float detSign = (determinant(model3) < 0.0) ? -1.0 : 1.0;
    mat3 normalMat = transpose(inverse(model3));

    vec3 rawN = normalMat * inNormalV.xyz;
    float nLen = length(rawN);
    vec3 worldN = (nLen > 1e-6) ? (rawN / nLen) : vec3(0.0, 1.0, 0.0);
    vec3 worldT = model3 * inTangent.xyz;
    float tLen = length(worldT);
    if (tLen > 1e-5) {
        worldT /= tLen;
        // Re-orthogonalize tangent against normal
        vec3 orthoT = worldT - worldN * dot(worldN, worldT);
        float orthoLen = length(orthoT);
        if (orthoLen > 1e-5) {
            worldT = orthoT / orthoLen;
        } else {
            vec3 tmpB;
            openpbrBuildONB(worldN, worldT, tmpB);
        }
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
    outDetSign      = detSign;
}
