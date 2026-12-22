#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

#define GI_HAS_BINDLESS_TEXTURES 1
#include "gi/gi_common.glsl"

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec4 inWorldTangent;
layout(location = 3) in vec2 inUV;
layout(location = 4) in vec3 inVertColor;
layout(location = 5) in vec4 inCurrClip;
layout(location = 6) in vec4 inPrevClip;
layout(location = 7) in flat uint inMaterialId;
layout(location = 8) in flat float inDetSign;

layout(set = 0, binding = 0) uniform FrameUBO {
    GpuFrameUniforms ubo;
};

layout(std430, set = 0, binding = 1) readonly buffer MaterialBuffer {
    GpuOpenPBRMaterial materials[];
};

// Deferred G-Buffer MRTs
layout(location = 0) out vec4 outWorldPosDepth; // xyz = worldPos, w = linearViewDepth (>0)
layout(location = 1) out vec4 outNormalRough;   // xyz = shadingNormal, w = roughness
layout(location = 2) out vec4 outAlbedoMetal;   // rgb = baseColor (linear), a = metalness
layout(location = 3) out vec4 outEmissiveMatId; // rgb = linear scene emission, a = uintBitsToFloat(matId + 1)
layout(location = 4) out vec4 outMotionGeoNorm; // xy = motionUV (curr - prev), zw = octEncode(geoNormal)

void main() {
    // Compute UV screen-space gradients in uniform control flow BEFORE any branches,
    // alpha-cutout discard, or UDIM fract(uv) so mip selection stays artifact-free at UDIM seams.
    // Scale gradients by renderScale when TemporalUpscaler renders below display resolution
    // (shifts hardware mip LOD by log2(renderScale) so TAAU resolves razor-sharp fine text!).
    uint rsFixed = (ubo.flags.w >> 8u) & 0xFFFFu;
    float uvGradScale = (rsFixed > 0u) ? clamp(float(rsFixed) * (1.0 / 1024.0), 0.5, 1.0) : 1.0;
    vec2 uvDdx = dFdx(inUV) * uvGradScale;
    vec2 uvDdy = dFdy(inUV) * uvGradScale;

    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(inMaterialId, matCount - 1u);
    GpuOpenPBRMaterial mat = materials[matIdx];

    // Geometric normal: flip for true backfaces (accounting for mirrored/negative-det instance transforms
    // where screen-space winding reverses even though normalMat already points outward)
    float nLen = length(inWorldNormal);
    vec3 geoN = (nLen > 1e-6) ? (inWorldNormal / nLen) : vec3(0.0, 1.0, 0.0);
    bool isFront = (inDetSign >= 0.0) ? gl_FrontFacing : !gl_FrontFacing;
    if (!isFront) {
        geoN = -geoN;
    }

    vec3 orthoT = inWorldTangent.xyz - geoN * dot(geoN, inWorldTangent.xyz);
    float orthoLen = length(orthoT);
    vec3 T;
    vec3 B;
    if (orthoLen > 1e-5) {
        T = orthoT / orthoLen;
        float handedness = ((inWorldTangent.w >= 0.0) ? 1.0 : -1.0) * inDetSign;
        B = normalize(cross(geoN, T) * handedness);
    } else {
        openpbrBuildONB(geoN, T, B);
    }
    vec3 N = geoN;

    // Classify dielectric glass vs backlit translucent skylight vs binary alpha-cutout (P0-3 / P0-4 / #192)
    bool isBacklit = (mat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
    bool isGlass   = !isBacklit && (
                         ((mat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                         (mat.specularAnisoTransWeightDepth.z > 0.05) ||
                         hasSceneTexture(mat.texIndices1.z));
    bool isCutout  = !isGlass && !isBacklit && ((mat.flags.x & OPENPBR_FLAG_ALPHA_CUTOUT) != 0u);

    bool hasOpTex = hasSceneTexture(mat.texIndices1.w);
    float opTexVal = hasOpTex
                         ? clamp(extractTexChannel(
                               sampleSceneTextureGrad(mat.texIndices1.w, inUV, uvDdx, uvDdy),
                               mat.flags.x, GI_MAT_CHAN_SHIFT_OPACITY), 0.0, 1.0)
                         : 1.0;
    float effAlpha = opTexVal * clamp(mat.transmissionColorOpacity.a, 0.0, 1.0);

    // Binary alpha cutout (decals/foliage): discard transparent fragments cleanly
    if (isCutout) {
        float cutoff = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
        if (effAlpha < cutoff) {
            discard;
        }
    }

    // Normal mapping
    vec4 normalSample;
    if (trySampleSceneTextureGrad(mat.texIndices0.w, inUV, uvDdx, uvDdy, normalSample)) {
        vec3 tsN = normalSample.xyz * 2.0 - 1.0;
        float nScale = max(mat.geometryParams.x, 0.0);
        tsN.xy *= nScale;
        tsN.z = max(tsN.z, 0.05);
        tsN = normalize(tsN);
        N = normalize(T * tsN.x + B * tsN.y + geoN * tsN.z);
    }

    // Base color, metalness, roughness, coatRoughness, transmission with bindless / multi-UDIM + channel swizzles
    // Multiply by vertex displayColor ONLY when explicitly requested by USD material (avoids Houdini groom debug colors!)
    vec3 vColMod = ((mat.flags.x & GI_MAT_FLAG_USE_VERTEX_COLOR) != 0u) ? max(inVertColor, vec3(0.0)) : vec3(1.0);
    vec3 baseColor = max(mat.baseColorWeight.rgb, vec3(0.0)) * vColMod;
    if (hasSceneTexture(mat.texIndices0.x)) {
        baseColor *= max(sampleSceneTextureGrad(mat.texIndices0.x, inUV, uvDdx, uvDdy).rgb, vec3(0.0));
    }

    float metalness = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    if (hasSceneTexture(mat.texIndices0.y)) {
        float mSample = clamp(extractTexChannel(
            sampleSceneTextureGrad(mat.texIndices0.y, inUV, uvDdx, uvDdy),
            mat.flags.x, GI_MAT_CHAN_SHIFT_METALLIC), 0.0, 1.0);
        metalness = clamp(metalness * mSample, 0.0, 1.0);
    }

    float roughness = clamp(mat.specularColorRoughness.a, 0.02, 1.0);
    if (hasSceneTexture(mat.texIndices0.z)) {
        float rSample = clamp(extractTexChannel(
            sampleSceneTextureGrad(mat.texIndices0.z, inUV, uvDdx, uvDdy),
            mat.flags.x, GI_MAT_CHAN_SHIFT_ROUGHNESS), 0.0, 1.0);
        roughness = clamp(roughness * rSample, 0.02, 1.0);
    }

    // Optional coatRoughnessTex modulation (when specular roughness is untextured and clearcoat dominates)
    if (mat.coatColorWeight.a > 0.25 && hasSceneTexture(mat.texIndices1.y) && !hasSceneTexture(mat.texIndices0.z)) {
        float crSample = clamp(extractTexChannel(
            sampleSceneTextureGrad(mat.texIndices1.y, inUV, uvDdx, uvDdy),
            mat.flags.x, GI_MAT_CHAN_SHIFT_COAT_ROUGH), 0.02, 1.0);
        roughness = openpbrCoatEffectiveRoughness(roughness, clamp(mat.coatRoughIorDarkAniso.x * crSample, 0.02, 1.0),
                                                  clamp(mat.coatColorWeight.a, 0.0, 1.0));
    }

    // Sample optional transmissionWeight texture (OpenPBR transmission_weight map)
    float transTexWeight = clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    if (hasSceneTexture(mat.texIndices1.z)) {
        float tSample = clamp(extractTexChannel(
            sampleSceneTextureGrad(mat.texIndices1.z, inUV, uvDdx, uvDdy),
            mat.flags.x, GI_MAT_CHAN_SHIFT_TRANSMISSION), 0.0, 1.0);
        transTexWeight = clamp(((transTexWeight > 1e-4) ? transTexWeight : 1.0) * tSample, 0.0, 1.0);
    }

    // Encode per-texel dielectric glass / backlit skylight transmission into signed RGBA16F outAlbedoMetal.a (< 0)
    // so mixed UDIM glass+mullion/beaker-label and roof-skylight+opaque-beam materials shade cleanly per texel!
    float packedMetalOrTrans = metalness;
    if (isGlass && metalness < 0.1) {
        float effTrans = max(transTexWeight,
                             hasOpTex ? (1.0 - effAlpha) : (1.0 - clamp(mat.transmissionColorOpacity.a, 0.0, 1.0)));
        if (effTrans > 0.02) {
            packedMetalOrTrans = -clamp(effTrans, 0.0, 1.0);
        }
    } else if (isBacklit && metalness < 0.1) {
        // For corrugated translucent skylight panels (e.g. bigPlasticPanels_M_geo opacity ~ 0.938..0.953 vs opaque roof 1.0),
        // encode negative translucent fraction ONLY on partial-opacity texels (effAlpha < 0.99) so opaque roof struts stay solid!
        if (effAlpha < 0.99) {
            float backlitFrac = clamp(max(1.0 - effAlpha, 0.03), 0.03, 0.99);
            packedMetalOrTrans = -backlitFrac;
        }
    }

    // Linear HDR emission in scene radiance units (nits * 0.01)
    vec3 V = normalize(ubo.cameraPosTime.xyz - inWorldPos);
    GpuOpenPBRMaterial evalMat = mat;
    if (hasSceneTexture(mat.texIndices1.x)) {
        evalMat.emissionColorLuminance.rgb *=
            max(sampleSceneTextureGrad(mat.texIndices1.x, inUV, uvDdx, uvDdy).rgb, vec3(0.0));
    }
    vec3 emissive = sanitizeColor(evalOpenPBREmission(evalMat, N, V) * OPENPBR_NIT_TO_RADIANCE);

    // Linear positive view-space depth
    vec4 viewPos = ubo.view * vec4(inWorldPos, 1.0);
    float linearDepth = max(-viewPos.z, 1e-4);

    // Screen-space UV motion vector (currUV - prevUV) with near-plane prevClip.w <= 0 guard (P2)
    vec2 motion = vec2(0.0);
    if (inCurrClip.w > 1e-4 && inPrevClip.w > 1e-4) {
        vec2 currUV = (inCurrClip.xy / inCurrClip.w) * 0.5 + 0.5;
        vec2 prevUV = (inPrevClip.xy / inPrevClip.w) * 0.5 + 0.5;
        motion = currUV - prevUV;
        if (any(isnan(motion)) || any(isinf(motion))) {
            motion = vec2(0.0);
        }
    }

    outWorldPosDepth = vec4(inWorldPos, linearDepth);
    outNormalRough   = vec4(N, roughness);
    outAlbedoMetal   = vec4(sanitizeColor(baseColor), packedMetalOrTrans);
    outEmissiveMatId = vec4(emissive, uintBitsToFloat(matIdx + 1u));
    outMotionGeoNorm = vec4(motion, octEncodeNormal(geoN));
}
