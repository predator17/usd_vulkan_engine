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

layout(std430, set = 0, binding = 4) readonly buffer SubMeshRefBuffer {
    GpuSubMeshRef subMeshRefs[];
};

layout(push_constant) uniform GBufferPush {
    uint instanceId;
    uint materialId;
    uint useIndirectDraw; // 0 = push constant mode, 1 = vkCmdDrawIndexedIndirectCount via gl_InstanceIndex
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
    uint instIdx = push.instanceId;
    uint matIdx  = push.materialId;
    if (push.useIndirectDraw != 0u) {
        GpuSubMeshRef subRef = subMeshRefs[gl_InstanceIndex];
        instIdx = subRef.flags >> 1u;
        matIdx  = subRef.materialIndex;
    }

    GpuInstanceData inst = instances[instIdx];

    vec4 worldPos     = inst.model * vec4(inPosU.xyz, 1.0);
    vec4 prevWorldPos = inst.prevModel * vec4(inPosU.xyz, 1.0);

    mat3 model3 = mat3(inst.model);
    float det3 = determinant(model3);
    float detSign = (det3 < 0.0) ? -1.0 : 1.0;
    mat3 normalMat = (abs(det3) > 1e-12) ? transpose(inverse(model3)) : mat3(1.0);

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
    // Remove camera sub-pixel Halton jitter from clip coordinates used for velocity vectors
    // so motion vectors stay strictly zero on static cameras (ubo.proj[2].xy == 0 when unjittered).
    vec4 unjitteredCurrClip = currClip;
    unjitteredCurrClip.xy += vec2(ubo.proj[2][0], ubo.proj[2][1]) * currClip.w;
    vec4 prevClip = ubo.prevViewProj * prevWorldPos;

    gl_Position     = currClip;
    outWorldPos     = worldPos.xyz;
    outWorldNormal  = worldN;
    outWorldTangent = vec4(worldT, inTangent.w);
    outUV           = vec2(inPosU.w, inNormalV.w);
    outVertColor    = inColorPad.rgb;
    outCurrClip     = unjitteredCurrClip;
    outPrevClip     = prevClip;
    outMaterialId   = matIdx;
    outDetSign      = detSign;
}
