#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "gi/gi_common.glsl"

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer PrevPosBuffer {
    vec4 posWidth[];
};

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
    uint triBase;         // prototype-global triangle offset = indexOffset / 3 (direct-draw mode)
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
layout(location = 9) out flat uint outIsCurve;
layout(location = 10) out flat uint outInstanceId;
layout(location = 11) out flat uint outTriBase;

void main() {
    uint instIdx = push.instanceId;
    uint matIdx  = push.materialId;
    uint triBase = push.triBase;
    if (push.useIndirectDraw != 0u) {
        GpuSubMeshRef subRef = subMeshRefs[gl_InstanceIndex];
        instIdx = subRef.flags >> 1u;
        matIdx  = subRef.materialIndex;
        triBase = subRef.indexOffset / 3u;
    }

    GpuInstanceData inst = instances[instIdx];
    bool isCurveInst   = ((inst.meta.w & GPU_INST_FLAG_BASIS_CURVES) != 0u);
    bool isRibbonCurve = isCurveInst && (abs(inColorPad.a) > 1e-6);

    // Optional per-vertex previous-frame local position + signed ribbon half-width for animated geocaches/curves
    // (prevVertMeta.xy == 0 when static or paused -> zero overhead & zero stale velocity!)
    bool hasPrevVert = false;
    vec4 prevPW = vec4(inPosU.xyz, inColorPad.a);
    if (inst.prevVertMeta.x != 0u || inst.prevVertMeta.y != 0u) {
        uint vIdx = uint(gl_VertexIndex);
        if (vIdx >= inst.prevVertMeta.z) {
            uint localIdx = vIdx - inst.prevVertMeta.z;
            if (localIdx < inst.prevVertMeta.w) {
                uint64_t prevBDA = uint64_t(inst.prevVertMeta.x) | (uint64_t(inst.prevVertMeta.y) << 32ul);
                prevPW = PrevPosBuffer(prevBDA).posWidth[localIdx];
                hasPrevVert = true;
            }
        }
    }

    mat3 model3 = mat3(inst.model);
    float det3 = determinant(model3);
    float detSign = (det3 < 0.0) ? -1.0 : 1.0;
    mat3 normalMat = (abs(det3) > 1e-12) ? transpose(inverse(model3)) : mat3(1.0);

    vec4 worldPos;
    vec4 prevWorldPos;
    vec4 motionCurrClip;
    vec3 worldN;
    vec3 worldT;
    float tangentW = inTangent.w;

    if (isRibbonCurve) {
        // Reconstruct exact local centerline from 3D ribbon vertex (preserving 3D expanded VB for RT BLAS):
        // Locked sign contract: inTangent.xyz = unit frameT, inNormalV.xyz = faceNormal = normalize(cross(frameT, sideAxis)),
        // so cross(inNormalV.xyz, inTangent.xyz) == +sideAxis, and inColorPad.a = signed half-width (±radius).
        vec3 origSide = cross(inNormalV.xyz, inTangent.xyz);
        float sLen = length(origSide);
        vec3 origSideUnit = (sLen > 1e-6) ? (origSide / sLen) : vec3(1.0, 0.0, 0.0);
        vec3 localCenter = (sLen > 1e-6) ? (inPosU.xyz - origSideUnit * inColorPad.a) : inPosU.xyz;
        vec3 prevLocalCenter = hasPrevVert
                                   ? ((sLen > 1e-6) ? (prevPW.xyz - origSideUnit * prevPW.w) : prevPW.xyz)
                                   : localCenter;

        vec3 worldCenter     = (inst.model * vec4(localCenter, 1.0)).xyz;
        vec3 prevWorldCenter = (inst.prevModel * vec4(prevLocalCenter, 1.0)).xyz;

        vec3 rawT = model3 * inTangent.xyz;
        float tLen = length(rawT);
        worldT = (tLen > 1e-6) ? (rawT / tLen) : vec3(0.0, 1.0, 0.0);

        vec3 toCam = ubo.cameraPosTime.xyz - worldCenter;
        float toCamLen = length(toCam);
        vec3 viewDir = (toCamLen > 1e-6) ? (toCam / toCamLen) : vec3(0.0, 0.0, 1.0);

        // Camera-facing ribbon width axis orthogonal to viewDir and worldT
        vec3 rawCamSide = cross(viewDir, worldT);
        float csLen = length(rawCamSide);
        vec3 camSide;
        if (csLen > 1e-4) {
            camSide = rawCamSide / csLen;
        } else {
            vec3 fallbackSide = model3 * origSideUnit;
            float fsLen = length(fallbackSide);
            camSide = (fsLen > 1e-6) ? (fallbackSide / fsLen) : vec3(1.0, 0.0, 0.0);
        }

        // Conservative sub-pixel footprint floor: eliminates edge-on dropout & Halton coverage flipping
        // while keeping fluffy tail strands airy & wispy. Scales smoothly at sub-native TAAU renderScale
        // (byte-identical 0.28 / 1.35 at Native 1.0x; capped at 0.34 / 1.60 at 0.67x so fur never fattens).
        uint rsFixed = (ubo.flags.w >> 8u) & 0xFFFFu;
        float renderScale = (rsFixed > 0u) ? clamp(float(rsFixed) * (1.0 / 1024.0), 0.5, 1.0) : 1.0;
        float lowResT   = clamp((1.0 - renderScale) * (1.0 / 0.33), 0.0, 1.0);
        float minPxFrac = mix(0.28, 0.34, lowResT);
        float radiusCap = mix(1.35, 1.60, lowResT);

        float worldRadius = abs(inColorPad.a) * length(model3 * origSideUnit);
        vec4 centerClip = ubo.viewProj * vec4(worldCenter, 1.0);
        float worldPx = (2.0 * max(centerClip.w, 0.01)) /
                        max(abs(ubo.proj[1][1]) * max(ubo.viewportParams.y, 1.0), 1e-4);
        float effRadius = max(worldRadius, min(minPxFrac * worldPx, worldRadius * radiusCap));

        float sideSign = (inColorPad.a >= 0.0) ? 1.0 : -1.0;
        worldPos       = vec4(worldCenter + camSide * (sideSign * effRadius), 1.0);
        prevWorldPos   = vec4(prevWorldCenter, 1.0);
        motionCurrClip = centerClip;

        // Cylindrical normal facing camera (refined per-fragment in gbuffer.frag)
        vec3 cylN = viewDir - worldT * dot(viewDir, worldT);
        float cylLen = length(cylN);
        worldN = (cylLen > 1e-5) ? (cylN / cylLen) : viewDir;
        tangentW = 1.0;
    } else {
        worldPos     = inst.model * vec4(inPosU.xyz, 1.0);
        prevWorldPos = inst.prevModel * vec4(prevPW.xyz, 1.0);

        vec3 rawN = normalMat * inNormalV.xyz;
        float nLen = length(rawN);
        worldN = (nLen > 1e-6) ? (rawN / nLen) : vec3(0.0, 1.0, 0.0);
        worldT = model3 * inTangent.xyz;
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
        motionCurrClip = ubo.viewProj * worldPos;
    }

    vec4 currClip = isRibbonCurve ? (ubo.viewProj * worldPos) : motionCurrClip;
    // Remove camera sub-pixel Halton jitter from clip coordinates used for velocity vectors
    // so motion vectors stay strictly zero on static cameras (ubo.proj[2].xy == 0 when unjittered).
    // For billboard ribbons, motionCurrClip & prevClip come from worldCenter/prevWorldCenter
    // so camera orbit produces zero false billboard velocity!
    vec4 unjitteredCurrClip = motionCurrClip;
    unjitteredCurrClip.xy += vec2(ubo.proj[2][0], ubo.proj[2][1]) * motionCurrClip.w;
    vec4 prevClip = ubo.prevViewProj * prevWorldPos;

    gl_Position     = currClip;
    outWorldPos     = worldPos.xyz;
    outWorldNormal  = worldN;
    outWorldTangent = vec4(worldT, tangentW);
    outUV           = vec2(inPosU.w, inNormalV.w);
    outVertColor    = inColorPad.rgb;
    outCurrClip     = unjitteredCurrClip;
    outPrevClip     = prevClip;
    outMaterialId   = matIdx;
    outDetSign      = detSign;
    outIsCurve      = (isCurveInst ? 1u : 0u) | (isRibbonCurve ? 2u : 0u);
    outInstanceId   = instIdx;
    outTriBase      = triBase;
}
