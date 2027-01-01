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
layout(location = 9) in flat uint inIsCurve;
layout(location = 10) in flat uint inInstanceId;
layout(location = 11) in flat uint inTriBase;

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
layout(location = 3) out vec4 outEmissiveMatId; // rgb = linear scene emission, a = packMatIdCurve(matId + 1, isCurve)
layout(location = 4) out vec4 outMotionGeoNorm; // xy = motionUV (curr - prev), zw = octEncode(geoNormal)
layout(location = 5) out uvec2 outObjectId;     // r = gpuInstId + 1 (0=sky), g = prototype-global triangle index

void main() {
    // Compute UV screen-space gradients in uniform control flow BEFORE any branches,
    // alpha-cutout discard, or UDIM fract(uv) so mip selection stays artifact-free at UDIM seams.
    // Scale gradients by renderScale when TemporalUpscaler renders below display resolution
    // (shifts hardware mip LOD by log2(renderScale) so TAAU resolves razor-sharp fine text!).
    // Disable negative mip bias on BasisCurves so sub-pixel fur strands do not texture-alias at 0.67x.
    uint rsFixed = (ubo.flags.w >> 8u) & 0xFFFFu;
    float uvGradScale = (rsFixed > 0u) ? clamp(float(rsFixed) * (1.0 / 1024.0), 0.5, 1.0) : 1.0;
    float effUvGradScale = (inIsCurve != 0u) ? 1.0 : uvGradScale;
    vec2 uvDdx = dFdx(inUV) * effUvGradScale;
    vec2 uvDdy = dFdy(inUV) * effUvGradScale;

    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(inMaterialId, matCount - 1u);
    GpuOpenPBRMaterial mat = materials[matIdx];

    bool isCurve       = (inIsCurve != 0u);
    bool isRibbonCurve = ((inIsCurve & 2u) != 0u);

    vec3 toCamV = ubo.cameraPosTime.xyz - inWorldPos;
    float toCamVLen = length(toCamV);
    vec3 V = (toCamVLen > 1e-6) ? (toCamV / toCamVLen) : vec3(0.0, 0.0, 1.0);

    vec3 geoN;
    vec3 T;
    vec3 B;
    vec3 N;

    if (isRibbonCurve) {
        // Physically faithful Kajiya-Kay cylindrical normal facing camera:
        // coherent across parallel neighboring strands, zero gl_FrontFacing / dot(N,V) flipping!
        float tLen = length(inWorldTangent.xyz);
        vec3 curveT = (tLen > 1e-5) ? (inWorldTangent.xyz / tLen) : vec3(0.0, 1.0, 0.0);
        vec3 cyl = V - curveT * dot(V, curveT);
        float cLen = length(cyl);
        vec3 nCyl = (cLen > 1e-5) ? (cyl / cLen) : V;
        geoN = nCyl;
        N    = nCyl;
        T    = curveT;
        vec3 rawB = cross(geoN, T);
        float bLen = length(rawB);
        if (bLen > 1e-5) {
            B = rawB / bLen;
        } else {
            openpbrBuildONB(geoN, T, B);
        }
    } else {
        // Geometric normal: flip for true backfaces (accounting for mirrored/negative-det instance transforms
        // where screen-space winding reverses even though normalMat already points outward)
        float nLen = length(inWorldNormal);
        geoN = (nLen > 1e-6) ? (inWorldNormal / nLen) : vec3(0.0, 1.0, 0.0);
        bool isFront = (inDetSign >= 0.0) ? gl_FrontFacing : !gl_FrontFacing;
        if (!isFront) {
            geoN = -geoN;
        }

        vec3 orthoT = inWorldTangent.xyz - geoN * dot(geoN, inWorldTangent.xyz);
        float orthoLen = length(orthoT);
        if (orthoLen > 1e-5) {
            T = orthoT / orthoLen;
            float handedness = ((inWorldTangent.w >= 0.0) ? 1.0 : -1.0) * inDetSign;
            B = normalize(cross(geoN, T) * handedness);
        } else {
            openpbrBuildONB(geoN, T, B);
        }
        N = geoN;
    }

    // Normal mapping (skip on billboarded ribbon curves so Kajiya-Kay cylindrical N_cyl stays pure!)
    // Evaluated BEFORE alpha-cutout discard so Kaplanyan/Toksvig dFdx(N)/dFdy(N) run strictly in
    // uniform quad control flow (zero derivative UB on cutout silhouette edges).
    vec4 normalSample;
    if (!isRibbonCurve && trySampleSceneTextureGrad(mat.texIndices0.w, inUV, uvDdx, uvDdy, normalSample)) {
        vec3 tsN = normalSample.xyz * 2.0 - 1.0;
        float nScale = max(mat.geometryParams.x, 0.0);
        tsN.xy *= nScale;
        tsN.z = max(tsN.z, 0.05);
        tsN = safeNormalize(tsN, vec3(0.0, 0.0, 1.0));
        N = safeNormalize(T * tsN.x + B * tsN.y + geoN * tsN.z, geoN);
    }

    vec3 dNdx = dFdx(N);
    vec3 dNdy = dFdy(N);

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
    if ((mat.flags.x & GI_MAT_FLAG_OPAQUE_FABRIC) != 0u && metalness < 0.1) {
        roughness = max(roughness, clamp(mat.dispersionCoatRotFabric.z, 0.45, 1.0));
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
    // Defense-in-depth guard: opacity-derived glass never encodes refractive transmission on rough matte texels.
    float packedMetalOrTrans = metalness;
    if (isGlass && metalness < 0.1) {
        bool opacityDerivedGlass = !hasSceneTexture(mat.texIndices1.z) && (transTexWeight <= 0.02);
        bool roughMatteTexel = opacityDerivedGlass && (roughness >= 0.45) && (effAlpha >= 0.45);
        if (!roughMatteTexel) {
            float effTrans = max(transTexWeight,
                                 hasOpTex ? (1.0 - effAlpha) : (1.0 - clamp(mat.transmissionColorOpacity.a, 0.0, 1.0)));
            if (effTrans > 0.02) {
                packedMetalOrTrans = -clamp(effTrans, 0.0, 1.0);
            }
        }
    } else if (isBacklit && metalness < 0.1) {
        // For corrugated translucent skylight panels (e.g. bigPlasticPanels_M_geo opacity ~ 0.938..0.953 vs opaque roof 1.0),
        // encode negative translucent fraction ONLY on partial-opacity texels (effAlpha < 0.99) so opaque roof struts stay solid!
        if (effAlpha < 0.99) {
            float backlitFrac = clamp(max(1.0 - effAlpha, 0.03), 0.03, 0.99);
            packedMetalOrTrans = -backlitFrac;
        }
    }

    // Apply Tokuyoshi & Kaplanyan (I3D 2019) / Vlachos (GDC 2015) geometric specular anti-aliasing for
    // high-curvature micro-bevels & thin wires (derivatives pre-computed above discard). Smoothly ramp
    // out macro curvature (nVar <= 0.002 -> 0, full strength by 0.020) so well-sampled curved glossy
    // spheres/buttons preserve crisp pinpoint catchlights (r < 0.05) without a hard roughness cliff while
    // sub-Nyquist bevels/coils/ribs still receive full specular AA (capped at aaRough2 = 0.18).
    if (!isCurve && !(isGlass && packedMetalOrTrans < -0.1)) {
        float nVar = dot(dNdx, dNdx) + dot(dNdy, dNdy);
        if (!isnan(nVar) && !isinf(nVar)) {
            float excessVar = nVar * smoothstep(0.002, 0.020, nVar);
            float aaRough2 = min(2.0 * excessVar, 0.18);
            roughness = sqrt(clamp(roughness * roughness + aaRough2, 0.0004, 1.0));
        }
    }

    // Linear HDR emission in scene radiance units (nits * 0.01)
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
    outEmissiveMatId = vec4(emissive, packMatIdCurve(matIdx + 1u, isCurve));
    outMotionGeoNorm = vec4(motion, octEncodeNormal(geoN));
    outObjectId      = uvec2(inInstanceId + 1u, inTriBase + uint(gl_PrimitiveID));
}
