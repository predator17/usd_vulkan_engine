#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#include "gi/gi_common.glsl"

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec4 inWorldTangent;
layout(location = 3) in vec2 inUV;
layout(location = 4) in vec3 inVertColor;
layout(location = 5) in vec4 inCurrClip;
layout(location = 6) in vec4 inPrevClip;
layout(location = 7) in flat uint inMaterialId;

layout(set = 0, binding = 0) uniform FrameUBO {
    GpuFrameUniforms ubo;
};

layout(std430, set = 0, binding = 1) readonly buffer MaterialBuffer {
    GpuOpenPBRMaterial materials[];
};

layout(set = 0, binding = 5) uniform sampler2D bindlessTextures[256];

// Deferred G-Buffer MRTs
layout(location = 0) out vec4 outWorldPosDepth; // xyz = worldPos, w = linearViewDepth (>0)
layout(location = 1) out vec4 outNormalRough;   // xyz = shadingNormal, w = roughness
layout(location = 2) out vec4 outAlbedoMetal;   // rgb = baseColor (linear), a = metalness
layout(location = 3) out vec4 outEmissiveMatId; // rgb = linear scene emission, a = uintBitsToFloat(matId + 1)
layout(location = 4) out vec4 outMotionGeoNorm; // xy = motionUV (curr - prev), zw = octEncode(geoNormal)

void main() {
    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(inMaterialId, matCount - 1u);
    GpuOpenPBRMaterial mat = materials[matIdx];

    // Geometric normal (flip for backfaces so thin surfaces shade properly)
    vec3 geoN = normalize(inWorldNormal);
    if (!gl_FrontFacing) {
        geoN = -geoN;
    }

    vec3 T = normalize(inWorldTangent.xyz - geoN * dot(geoN, inWorldTangent.xyz));
    float handedness = (inWorldTangent.w >= 0.0) ? 1.0 : -1.0;
    vec3 B = normalize(cross(geoN, T) * handedness);
    vec3 N = geoN;

    // Optional alpha cutout
    if (mat.texIndices1.w >= 0 && mat.texIndices1.w < 256) {
        float alphaSample = texture(bindlessTextures[nonuniformEXT(mat.texIndices1.w)], inUV).r;
        if (alphaSample * mat.transmissionColorOpacity.a < 0.25) {
            discard;
        }
    }

    // Normal mapping
    if (mat.texIndices0.w >= 0 && mat.texIndices0.w < 256) {
        vec3 tsN = texture(bindlessTextures[nonuniformEXT(mat.texIndices0.w)], inUV).xyz * 2.0 - 1.0;
        float nScale = max(mat.geometryParams.x, 0.0);
        tsN.xy *= nScale;
        tsN.z = max(tsN.z, 0.05);
        tsN = normalize(tsN);
        N = normalize(T * tsN.x + B * tsN.y + geoN * tsN.z);
    }

    // Base color, metalness, roughness with bindless texture modulation
    vec3 baseColor = max(mat.baseColorWeight.rgb, vec3(0.0)) * max(inVertColor, vec3(0.0));
    if (mat.texIndices0.x >= 0 && mat.texIndices0.x < 256) {
        baseColor *= texture(bindlessTextures[nonuniformEXT(mat.texIndices0.x)], inUV).rgb;
    }

    float metalness = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    if (mat.texIndices0.y >= 0 && mat.texIndices0.y < 256) {
        metalness *= texture(bindlessTextures[nonuniformEXT(mat.texIndices0.y)], inUV).r;
    }

    float roughness = clamp(mat.specularColorRoughness.a, 0.02, 1.0);
    if (mat.texIndices0.z >= 0 && mat.texIndices0.z < 256) {
        roughness = clamp(roughness * texture(bindlessTextures[nonuniformEXT(mat.texIndices0.z)], inUV).r, 0.02, 1.0);
    }

    // Linear HDR emission in scene radiance units (nits * 0.01)
    vec3 V = normalize(ubo.cameraPosTime.xyz - inWorldPos);
    GpuOpenPBRMaterial evalMat = mat;
    if (mat.texIndices1.x >= 0 && mat.texIndices1.x < 256) {
        evalMat.emissionColorLuminance.rgb *=
            texture(bindlessTextures[nonuniformEXT(mat.texIndices1.x)], inUV).rgb;
    }
    vec3 emissive = sanitizeColor(evalOpenPBREmission(evalMat, N, V) * OPENPBR_NIT_TO_RADIANCE);

    // Linear positive view-space depth
    vec4 viewPos = ubo.view * vec4(inWorldPos, 1.0);
    float linearDepth = max(-viewPos.z, 1e-4);

    // Screen-space UV motion vector (currUV - prevUV)
    vec2 currUV = (inCurrClip.xy / max(inCurrClip.w, 1e-5)) * 0.5 + 0.5;
    vec2 prevUV = (inPrevClip.xy / max(inPrevClip.w, 1e-5)) * 0.5 + 0.5;
    vec2 motion = currUV - prevUV;

    outWorldPosDepth = vec4(inWorldPos, linearDepth);
    outNormalRough   = vec4(N, roughness);
    outAlbedoMetal   = vec4(sanitizeColor(baseColor), metalness);
    outEmissiveMatId = vec4(emissive, uintBitsToFloat(matIdx + 1u));
    outMotionGeoNorm = vec4(motion, octEncodeNormal(geoN));
}
