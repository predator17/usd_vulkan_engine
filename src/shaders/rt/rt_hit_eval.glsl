// ============================================================================
// Unified Hardware-RT Hit Evaluation, Ray Cones, Normal Mapping, Primary-Ray
// G-Buffer Writer & Decoupled Bounce Traversal (Shared by RayTracer & PathTracer)
// ============================================================================
// Requires caller shader to declare BEFORE including this file:
//   - #define GI_HAS_BINDLESS_TEXTURES 1
//   - Set 0 bindings 0..6: FrameUBO, MaterialBuffer, LightBuffer, InstanceBuffer,
//                          SubMeshRefBuffer, bindlessTextures[], UdimTableBuffer
//   - Set 1 binding 0: accelerationStructureEXT topLevelAS
// Optional:
//   - #define RT_WRITE_GBUFFER 1 when Set 1 bindings 1..7 declare G-Buffer images
//     (gWorldPosDepth, gNormalRough, gAlbedoMetal, gEmissiveMatId,
//      gMotionGeoNorm, gObjectId, gClipDepth)
// ============================================================================
#ifndef USD_VK_RT_HIT_EVAL_GLSL
#define USD_VK_RT_HIT_EVAL_GLSL

#include "gi/gi_common.glsl"

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer RtVertexBufferBDA {
    GpuVertex vertices[];
};

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer RtIndexBufferBDA {
    uint indices[];
};

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer RtPrevPosBufferBDA {
    vec4 posWidth[];
};

// ============================================================================
// Ray Cones (Akenine-Moller et al. JCGT 2021) for Mip-Filtered UDIM Sampling
// ============================================================================

struct RayCone {
    float width;
    float spreadAngle;
};

RayCone rtInitPrimaryRayCone() {
    float invFy = 1.0 / max(abs(ubo.proj[1][1]), 1e-4);
    float resY  = max(ubo.viewportParams.y, 1.0);
    RayCone cone;
    cone.width = 0.0;
    cone.spreadAngle = atan(2.0 * invFy / resY);
    return cone;
}

RayCone rtPropagateRayCone(RayCone cone, float hitT, float surfaceSpread) {
    RayCone nextCone;
    nextCone.width = cone.width + cone.spreadAngle * max(hitT, 0.0);
    nextCone.spreadAngle = min(cone.spreadAngle + surfaceSpread, 1.25);
    return nextCone;
}

vec4 rtSampleSceneTextureLod(int slotOrUdim, vec2 uv, float lodBias) {
    if (slotOrUdim < 0) {
        return vec4(1.0);
    }
    vec2 resolvedUV;
    int resolved = resolveSceneTextureSlot(slotOrUdim, uv, resolvedUV);
    if (resolved < 0 || resolved >= MAX_BINDLESS_TEXTURES) {
        return vec4(1.0);
    }
    vec2 texSz = vec2(textureSize(bindlessTextures[nonuniformEXT(resolved)], 0));
    float maxMip = max(floor(log2(max(texSz.x, texSz.y))), 0.0);
    float texLod = clamp(lodBias + 0.5 * log2(max(texSz.x * texSz.y, 1.0)), 0.0, maxMip);
    return textureLod(bindlessTextures[nonuniformEXT(resolved)], resolvedUV, texLod);
}

// ============================================================================
// Camera Primary Ray Generation (Supports both TAAU-Jittered & Exact Unjittered)
// ============================================================================

void rtMakePrimaryRay(ivec2 px, ivec2 res, vec2 subPixelOffset, bool useProjJitter,
                      out vec3 outOrigin, out vec3 outDir) {
    vec2 uv  = (vec2(px) + subPixelOffset) / max(vec2(res), vec2(1.0));
    vec2 ndc = uv * 2.0 - 1.0;
    if (!useProjJitter) {
        // Cancel Halton jitter baked into ubo.proj[2].xy when tracing exact pixel center or PT jitter
        ndc -= vec2(ubo.proj[2][0], ubo.proj[2][1]);
    }
    vec4 viewTarget = ubo.invProj * vec4(ndc, 1.0, 1.0);
    vec3 viewDir = safeNormalize(viewTarget.xyz / max(abs(viewTarget.w), 1e-6), vec3(0.0, 0.0, -1.0));
    outOrigin = ubo.cameraPosTime.xyz;
    outDir    = safeNormalize((ubo.invView * vec4(viewDir, 0.0)).xyz, vec3(0.0, 0.0, -1.0));
}

// ============================================================================
// Unified RT Surface Hit Payload
// ============================================================================

struct RtHitSurface {
    vec3  worldPos;
    vec3  prevWorldPos;
    vec3  geoNormal;
    vec3  smoothNormal;   // Smooth interpolated vertex normal (pre-normal-map; matches gbuffer.frag outMotionGeoNorm.zw)
    vec3  shadingNormal;
    vec3  tangent;
    vec3  bitangent;
    vec2  uv;
    vec2  motion;
    vec3  vertColor;
    vec3  albedo;
    vec3  emissive;
    float metalness;
    float roughness;
    float transWeight;
    float linearDepth;
    float clipDepth;
    float hitT;
    float strandRadius;
    float curveOffsetH;   // Transverse fiber coordinate h in [-1, 1] for Chiang Hair BCSDF
    float lambdaGeo;      // 0.5 * log2(triAreaUV / triAreaWorld) for ray-cone LOD
    float detSign;
    uint  instId;
    uint  subIdx;
    uint  primId;
    uint  subTriBase;
    uint  materialIndex;
    bool  frontFace;
    bool  isBacklit;
    bool  isCurve;
    GpuOpenPBRMaterial mat;
};

// Lightweight non-opaque candidate check (alpha-cutout / shadow-link)
void rtEvaluateCandidateAlpha(uint instId, uint geomId, uint primId, vec2 bary,
                              out bool outShouldAccept, out uint outInstExcludeMask) {
    uint instCount = max(ubo.counts.z, 1u);
    instId = min(instId, instCount - 1u);
    GpuInstanceData inst = instances[instId];
    outInstExcludeMask = (inst.meta.w >> 8u) & 0xFFu;

    uint subIdx = inst.meta.y + min(geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];

    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(sub.materialIndex, matCount - 1u);
    GpuOpenPBRMaterial mat = materials[matIdx];

    bool isBacklit = (mat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
    bool isGlass   = !isBacklit && (
                         ((mat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                         (mat.specularAnisoTransWeightDepth.z > 0.05) ||
                         hasSceneTexture(mat.texIndices1.z));
    if (isGlass || isBacklit) {
        outShouldAccept = true;
        return;
    }

    bool isCutout = ((mat.flags.x & OPENPBR_FLAG_ALPHA_CUTOUT) != 0u) ||
                    hasSceneTexture(mat.texIndices1.w) ||
                    (mat.transmissionColorOpacity.a < 0.99);
    if (!isCutout) {
        outShouldAccept = true;
        return;
    }

    float opVal = 1.0;
    if (hasSceneTexture(mat.texIndices1.w)) {
        RtVertexBufferBDA vBuf = RtVertexBufferBDA(sub.vertexBDA);
        RtIndexBufferBDA  iBuf = RtIndexBufferBDA(sub.indexBDA);
        uint i0 = iBuf.indices[sub.indexOffset + primId * 3u + 0u];
        uint i1 = iBuf.indices[sub.indexOffset + primId * 3u + 1u];
        uint i2 = iBuf.indices[sub.indexOffset + primId * 3u + 2u];
        GpuVertex v0 = vBuf.vertices[i0];
        GpuVertex v1 = vBuf.vertices[i1];
        GpuVertex v2 = vBuf.vertices[i2];
        float b0 = 1.0 - bary.x - bary.y;
        vec2 uv = vec2(v0.posU.w, v0.normalV.w) * b0 +
                  vec2(v1.posU.w, v1.normalV.w) * bary.x +
                  vec2(v2.posU.w, v2.normalV.w) * bary.y;
        opVal = clamp(extractTexChannel(sampleSceneTexture(mat.texIndices1.w, uv),
                                        mat.flags.x, GI_MAT_CHAN_SHIFT_OPACITY), 0.0, 1.0);
    }
    float effAlpha = opVal * clamp(mat.transmissionColorOpacity.a, 0.0, 1.0);
    float cutoff   = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
    outShouldAccept = (effAlpha >= cutoff);
}

// Geodesically bends a perturbed shading normal toward the geometric normal (strictly when needed)
// so that dot(N, V) > 0 AND mirror reflection reflect(-V, N) lies strictly above the geometric plane
// (dot(R, geoN) >= thresh). Guarantees zero pitch-black grazing/normal-mapped holes while leaving
// already-valid shading normals 100% untouched.
vec3 rtEnsureValidShadingNormal(vec3 geoN, vec3 V, vec3 shadeN) {
    float c = dot(shadeN, geoN);
    if (c < 0.02) {
        shadeN = safeNormalize(shadeN - geoN * (c - 0.02), geoN);
        c = dot(shadeN, geoN);
    }

    float b = dot(geoN, V);
    if (b <= 1e-4) {
        return geoN;
    }

    float a = dot(shadeN, V);
    float thresh = min(0.9 * b, 0.05);
    // Exact mirror-reflection elevation above geometric plane: dot(2 * a * shadeN - V, geoN) = 2 * a * c - b
    float C = 2.0 * a * c - (b + thresh);
    if (C >= 0.0) {
        return (a > 1e-4) ? shadeN : geoN;
    }

    // Minimum s > 0 for N(s) = normalize(shadeN + s * geoN) satisfying dot(R(N(s)), geoN) == thresh:
    //   A * s^2 + 2 * B * s + C = 0, with A = b - thresh >= 0.1 * b > 0, C < 0 => unique positive root.
    // Cancellation-free branch avoids precision loss in -B + sqrt(B^2 - A*C) when B > 0.
    float A = max(b - thresh, 1e-5);
    float B = a - c * thresh;
    float sqrtDisc = sqrt(max(B * B - A * C, 0.0));
    float s = (B >= 0.0) ? ((-C) / max(B + sqrtDisc, 1e-6)) : ((-B + sqrtDisc) / A);
    vec3 validN = safeNormalize(shadeN + geoN * max(s, 0.0), geoN);
    if (dot(validN, V) <= 1e-4) {
        return geoN;
    }
    return validN;
}

// Re-orthonormalize (T, B) to match an updated shading normal while preserving tangent orientation & handedness.
void rtOrthonormalizeTangentFrame(vec3 N, inout vec3 T, inout vec3 B, float handedSign) {
    vec3 orthoT = T - N * dot(N, T);
    float len2 = dot(orthoT, orthoT);
    if (len2 > 1e-10) {
        T = orthoT * inversesqrt(len2);
        vec3 rawB = cross(N, T) * handedSign;
        float bLen2 = dot(rawB, rawB);
        if (bLen2 > 1e-10) {
            B = rawB * inversesqrt(bLen2);
            return;
        }
    }
    openpbrBuildONB(N, T, B);
}

// Resolve dielectric interface IORs & entering flag cleanly for solid dielectrics vs thin-walled/opaque surfaces.
// Only non-thin-walled transmissive dielectrics own a bulk interior medium; opaque & thin-walled backfaces
// sit in the surrounding medium (medStack top) and MUST NOT trigger fake glass->air TIR or drop coat/fuzz.
void rtResolveSurfaceInterface(const MediumStack medStack, const RtHitSurface hit,
                               out float etaI, out float etaT, out bool entering) {
    bool isThinWalled = (hit.mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;
    bool isSolidDielectric = !isThinWalled && (hit.transWeight > 1e-4) && (hit.metalness < 0.999);
    if (isSolidDielectric) {
        mediumStackResolveInterface(medStack, hit.frontFace, hit.materialIndex,
                                    hit.mat.baseRoughMetalSpecWeightIor.w, etaI, etaT);
        entering = hit.frontFace;
    } else {
        etaI = mediumStackCurrentIor(medStack);
        etaT = max(hit.mat.baseRoughMetalSpecWeightIor.w, 1.0001);
        entering = true;
    }
}

// ============================================================================
// 2028 Zero-Cost Architecture Socket: Neural Materials / NTC Closure Evaluation
// Evaluates ray-cone filtered textures, tangent-space normal mapping & OpenPBR
// closure fields on a committed geometric hit.
// ============================================================================
void evalHitMaterialClosure(inout RtHitSurface hit, vec3 rayDir, RayCone cone) {
    float absNdotV = max(abs(dot(hit.geoNormal, -rayDir)), 0.12);
    float footprint = max(cone.width / absNdotV, 1e-5);
    float lodBias = hit.lambdaGeo + log2(footprint);

    vec2 uv = hit.uv;

    // 1. Tangent-space normal mapping, reflection-horizon guard & tangent-frame re-orthonormalization
    //    (skipped on BasisCurves cylindrical fibers)
    if (!hit.isCurve) {
        vec3 basisN = hit.shadingNormal;
        float handed = (dot(cross(basisN, hit.tangent), hit.bitangent) >= 0.0) ? 1.0 : -1.0;
        bool normalChanged = false;

        if (hasSceneTexture(hit.mat.texIndices0.w)) {
            vec3 mapN = rtSampleSceneTextureLod(hit.mat.texIndices0.w, uv, lodBias).xyz * 2.0 - 1.0;
            float nScale = max(hit.mat.geometryParams.x, 0.0);
            mapN.xy *= nScale;
            mapN.z = max(mapN.z, 0.05);
            if (dot(mapN, mapN) > 1e-6) {
                mapN = normalize(mapN);
                hit.shadingNormal = safeNormalize(
                    hit.tangent * mapN.x + hit.bitangent * mapN.y + hit.shadingNormal * mapN.z,
                    hit.shadingNormal);
                normalChanged = true;
            }
        }

        vec3 validN = rtEnsureValidShadingNormal(hit.geoNormal, -rayDir, hit.shadingNormal);
        if (dot(validN, hit.shadingNormal) < 0.999999) {
            hit.shadingNormal = validN;
            normalChanged = true;
        }

        if (normalChanged) {
            rtOrthonormalizeTangentFrame(hit.shadingNormal, hit.tangent, hit.bitangent, handed);
        }
    }

    // 2. Base color & vertex color modulation
    vec3 baseCol = max(hit.mat.baseColorWeight.rgb, vec3(0.0));
    if (hasSceneTexture(hit.mat.texIndices0.x)) {
        baseCol *= max(rtSampleSceneTextureLod(hit.mat.texIndices0.x, uv, lodBias).rgb, vec3(0.0));
    }
    if ((hit.mat.flags.x & GI_MAT_FLAG_USE_VERTEX_COLOR) != 0u) {
        baseCol *= max(hit.vertColor, vec3(0.0));
    }
    hit.mat.baseColorWeight.rgb = baseCol;
    hit.albedo = sanitizeColor(baseCol * clamp(hit.mat.baseColorWeight.a, 0.0, 1.0));

    // 3. Metalness
    float metal = clamp(hit.mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    if (hasSceneTexture(hit.mat.texIndices0.y)) {
        float mS = clamp(extractTexChannel(rtSampleSceneTextureLod(hit.mat.texIndices0.y, uv, lodBias),
                                           hit.mat.flags.x, GI_MAT_CHAN_SHIFT_METALLIC), 0.0, 1.0);
        metal = clamp(metal * mS, 0.0, 1.0);
    }
    hit.mat.baseRoughMetalSpecWeightIor.y = metal;
    hit.metalness = metal;

    // 4. Specular roughness (+ #5 OpaqueFabric matte yarn floor)
    float rough = clamp(hit.mat.specularColorRoughness.a, 0.02, 1.0);
    if (hasSceneTexture(hit.mat.texIndices0.z)) {
        float rS = clamp(extractTexChannel(rtSampleSceneTextureLod(hit.mat.texIndices0.z, uv, lodBias),
                                           hit.mat.flags.x, GI_MAT_CHAN_SHIFT_ROUGHNESS), 0.0, 1.0);
        rough = clamp(rough * rS, 0.02, 1.0);
    }
    if ((hit.mat.flags.x & GI_MAT_FLAG_OPAQUE_FABRIC) != 0u && metal < 0.1) {
        rough = max(rough, clamp(hit.mat.dispersionCoatRotFabric.z, 0.45, 1.0));
    }
    hit.mat.specularColorRoughness.a = rough;
    hit.roughness = rough;

    // 5. Coat roughness, specularColorTex, transmissionColorTex, iorTex
    if (hasSceneTexture(hit.mat.texIndices1.y)) {
        float crS = clamp(extractTexChannel(rtSampleSceneTextureLod(hit.mat.texIndices1.y, uv, lodBias),
                                            hit.mat.flags.x, GI_MAT_CHAN_SHIFT_COAT_ROUGH), 0.02, 1.0);
        hit.mat.coatRoughIorDarkAniso.x = clamp(hit.mat.coatRoughIorDarkAniso.x * crS, 0.02, 1.0);
    }
    if (hasSceneTexture(hit.mat.texIndices2.y)) {
        hit.mat.specularColorRoughness.rgb *=
            max(rtSampleSceneTextureLod(hit.mat.texIndices2.y, uv, lodBias).rgb, vec3(0.0));
    }
    if (hasSceneTexture(hit.mat.texIndices2.x)) {
        hit.mat.transmissionColorOpacity.rgb *=
            max(rtSampleSceneTextureLod(hit.mat.texIndices2.x, uv, lodBias).rgb, vec3(0.0));
    }
    if (hasSceneTexture(hit.mat.texIndices2.z)) {
        float iorS = extractTexChannel(rtSampleSceneTextureLod(hit.mat.texIndices2.z, uv, lodBias),
                                       hit.mat.flags.x, GI_MAT_CHAN_SHIFT_IOR);
        if (iorS > 1.0 && iorS < 4.0) {
            hit.mat.baseRoughMetalSpecWeightIor.w = iorS;
        }
    }

    // 6. Auto-fuzz modulation (#6 invariant)
    if ((hit.mat.flags.x & GI_MAT_FLAG_FUZZ_TINT_ALBEDO) != 0u) {
        hit.mat.fuzzColorWeight.a = evalAutoFuzzWeight(hit.mat.fuzzColorWeight.a, rough);
        hit.mat.fuzzColorWeight.rgb = mix(vec3(1.0), hit.albedo, 0.72);
    }

    // 7. Transmission / opacity classification (#6 textured-metal guard preserved)
    bool hasOpTex    = hasSceneTexture(hit.mat.texIndices1.w);
    bool hasTransTex = hasSceneTexture(hit.mat.texIndices1.z);
    float opVal = hasOpTex
                      ? clamp(extractTexChannel(rtSampleSceneTextureLod(hit.mat.texIndices1.w, uv, lodBias),
                                                hit.mat.flags.x, GI_MAT_CHAN_SHIFT_OPACITY), 0.0, 1.0)
                      : 1.0;
    float effAlpha = opVal * clamp(hit.mat.transmissionColorOpacity.a, 0.0, 1.0);

    float transW = clamp(hit.mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    if (hasTransTex) {
        float tS = clamp(extractTexChannel(rtSampleSceneTextureLod(hit.mat.texIndices1.z, uv, lodBias),
                                           hit.mat.flags.x, GI_MAT_CHAN_SHIFT_TRANSMISSION), 0.0, 1.0);
        transW = clamp(((transW > 1e-4) ? transW : 1.0) * tS, 0.0, 1.0);
    }

    bool isGlass = !hit.isBacklit && (
                       ((hit.mat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                       (transW > 0.05));
    if (isGlass && metal < 0.1) {
        bool opacityDerivedGlass = !hasTransTex && (transW <= 0.02);
        bool roughMatteTexel = opacityDerivedGlass && (rough >= 0.45) && (effAlpha >= 0.45);
        if (roughMatteTexel) {
            transW = 0.0;
        } else {
            transW = clamp(max(transW,
                               hasOpTex ? (1.0 - effAlpha) : (1.0 - clamp(hit.mat.transmissionColorOpacity.a, 0.0, 1.0))),
                           0.0, 1.0);
        }
    } else if (hit.isBacklit && metal < 0.1) {
        transW = (effAlpha < 0.99) ? clamp(1.0 - effAlpha, 0.03, 0.99) : 0.0;
    } else {
        transW = 0.0;
    }
    hit.mat.specularAnisoTransWeightDepth.z = transW;
    hit.transWeight = transW;

    // 8. Emission (OpenPBR nits * 0.01 = linear scene radiance)
    if (hasSceneTexture(hit.mat.texIndices1.x)) {
        hit.mat.emissionColorLuminance.rgb *=
            max(rtSampleSceneTextureLod(hit.mat.texIndices1.x, uv, lodBias).rgb, vec3(0.0));
    }
    hit.emissive = sanitizeColor(evalOpenPBREmission(hit.mat, hit.shadingNormal, -rayDir) * OPENPBR_NIT_TO_RADIANCE);
}

// Reconstruct full world-space surface geometry + tangent basis + ray-cone area factor from committed hit IDs
// Shared identically by tracePrimaryRay/traceBounceRay (.comp) and HW SER ptExpandCompactPrimaryHit (.rgen).
void rtPopulateHitFromIds(uint instId, uint geomId, uint primId, vec2 bary, float hitT,
                          vec3 rayDir, bool computeMotionAndDepth, RayCone cone, out RtHitSurface hit) {
    uint instCount = max(ubo.counts.z, 1u);
    instId = min(instId, instCount - 1u);
    GpuInstanceData inst = instances[instId];

    uint subIdx = inst.meta.y + min(geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];

    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(sub.materialIndex, matCount - 1u);

    RtVertexBufferBDA vBuf = RtVertexBufferBDA(sub.vertexBDA);
    RtIndexBufferBDA  iBuf = RtIndexBufferBDA(sub.indexBDA);

    uint i0 = iBuf.indices[sub.indexOffset + primId * 3u + 0u];
    uint i1 = iBuf.indices[sub.indexOffset + primId * 3u + 1u];
    uint i2 = iBuf.indices[sub.indexOffset + primId * 3u + 2u];

    GpuVertex v0 = vBuf.vertices[i0];
    GpuVertex v1 = vBuf.vertices[i1];
    GpuVertex v2 = vBuf.vertices[i2];

    float b0 = 1.0 - bary.x - bary.y;
    vec3 localPos = v0.posU.xyz * b0 + v1.posU.xyz * bary.x + v2.posU.xyz * bary.y;
    vec3 localN   = v0.normalV.xyz * b0 + v1.normalV.xyz * bary.x + v2.normalV.xyz * bary.y;
    vec4 localTan = v0.tangent * b0 + v1.tangent * bary.x + v2.tangent * bary.y;
    vec2 uv0      = vec2(v0.posU.w, v0.normalV.w);
    vec2 uv1      = vec2(v1.posU.w, v1.normalV.w);
    vec2 uv2      = vec2(v2.posU.w, v2.normalV.w);
    vec2 uv       = uv0 * b0 + uv1 * bary.x + uv2 * bary.y;
    vec3 vCol     = v0.colorPad.rgb * b0 + v1.colorPad.rgb * bary.x + v2.colorPad.rgb * bary.y;

    mat3 model3 = mat3(inst.model);
    float det3  = determinant(model3);
    float detSign = (det3 < 0.0) ? -1.0 : 1.0;
    mat3 normalMat = (abs(det3) > 1e-12) ? transpose(inverse(model3)) : mat3(1.0);

    vec3 wp0 = (inst.model * vec4(v0.posU.xyz, 1.0)).xyz;
    vec3 wp1 = (inst.model * vec4(v1.posU.xyz, 1.0)).xyz;
    vec3 wp2 = (inst.model * vec4(v2.posU.xyz, 1.0)).xyz;

    vec3 e1 = wp1 - wp0;
    vec3 e2 = wp2 - wp0;
    vec3 rawCross = cross(e1, e2);
    float crossLen = length(rawCross);
    vec3 rawGeoN = (crossLen > 1e-12) ? (rawCross / crossLen) : safeNormalize(normalMat * localN, vec3(0.0, 1.0, 0.0));
    if (detSign < 0.0) {
        rawGeoN = -rawGeoN;
    }

    vec3 shadeN = safeNormalize(normalMat * localN, rawGeoN);
    if (dot(shadeN, rawGeoN) < 0.0) {
        shadeN = -shadeN;
    }

    bool frontFace = (dot(rawGeoN, -rayDir) >= 0.0);
    vec3 geoN = frontFace ? rawGeoN : -rawGeoN;
    if (!frontFace) {
        shadeN = -shadeN;
    }

    // Orthonormal tangent frame (preserving BasisCurves fiber tangent directly!)
    bool isCurve = ((inst.meta.w & GPU_INST_FLAG_BASIS_CURVES) != 0u);
    vec3 worldT = model3 * localTan.xyz;
    float tLen = length(worldT);
    vec3 T, B;
    if (isCurve) {
        T = (tLen > 1e-6) ? (worldT / tLen) : vec3(0.0, 1.0, 0.0);
        // For cylindrical fibers, point shading normal toward viewer orthogonally to fiber tangent
        vec3 toView = safeNormalize(-rayDir - T * dot(-rayDir, T), geoN);
        shadeN = toView;
        B = safeNormalize(cross(shadeN, T), vec3(1.0, 0.0, 0.0));
    } else if (tLen > 1e-5) {
        worldT /= tLen;
        vec3 orthoT = worldT - shadeN * dot(shadeN, worldT);
        float oLen = length(orthoT);
        if (oLen > 1e-5) {
            T = orthoT / oLen;
            float handed = ((localTan.w >= 0.0) ? 1.0 : -1.0) * detSign;
            B = safeNormalize(cross(shadeN, T) * handed, vec3(0.0, 1.0, 0.0));
        } else {
            openpbrBuildONB(shadeN, T, B);
        }
    } else {
        openpbrBuildONB(shadeN, T, B);
    }

    // Smooth pre-normal-map vertex normal (matches gbuffer.frag outMotionGeoNorm.zw so À-Trous/SVGF/TAAU
    // filter smoothly across curved-mesh quads while preserving razor-sharp edges on split-normal hard faces)
    vec3 smoothN = shadeN;

    // Ray-cone UV-to-world differential area factor
    float triAreaW  = 0.5 * crossLen;
    float triAreaUV = 0.5 * abs((uv1.x - uv0.x) * (uv2.y - uv0.y) - (uv2.x - uv0.x) * (uv1.y - uv0.y));
    float lambdaGeo = (triAreaUV > 1e-12 && triAreaW > 1e-12)
                          ? (0.5 * log2(triAreaUV / triAreaW))
                          : -6.0;

    // Interpolated curve strand radius & transverse offset h in [-1, 1]
    float hw0 = abs(v0.colorPad.a);
    float hw1 = abs(v1.colorPad.a);
    float hw2 = abs(v2.colorPad.a);
    float strandR = max(hw0 * b0 + hw1 * bary.x + hw2 * bary.y, 1e-4);
    float signedHw = v0.colorPad.a * b0 + v1.colorPad.a * bary.x + v2.colorPad.a * bary.y;
    float curveH = isCurve ? clamp(signedHw / strandR, -0.98, 0.98) : 0.0;

    vec3 worldPos = (inst.model * vec4(localPos, 1.0)).xyz;
    vec3 prevWorldPos = worldPos;
    vec2 motion = vec2(0.0);
    float linearDepth = max(hitT, 1e-4);
    float clipDepth = 1.0;

    if (computeMotionAndDepth) {
        vec3 prevLocalPos = localPos;
        if (inst.prevVertMeta.x != 0u || inst.prevVertMeta.y != 0u) {
            uint vCount = inst.prevVertMeta.w;
            if (i0 < vCount && i1 < vCount && i2 < vCount) {
                uint64_t prevBDA = uint64_t(inst.prevVertMeta.x) | (uint64_t(inst.prevVertMeta.y) << 32ul);
                RtPrevPosBufferBDA prevBuf = RtPrevPosBufferBDA(prevBDA);
                vec3 p0 = prevBuf.posWidth[i0].xyz;
                vec3 p1 = prevBuf.posWidth[i1].xyz;
                vec3 p2 = prevBuf.posWidth[i2].xyz;
                prevLocalPos = p0 * b0 + p1 * bary.x + p2 * bary.y;
            }
        }
        prevWorldPos = (inst.prevModel * vec4(prevLocalPos, 1.0)).xyz;

        vec4 viewPos = ubo.view * vec4(worldPos, 1.0);
        linearDepth = max(-viewPos.z, 1e-4);

        vec4 currClip = ubo.viewProj * vec4(worldPos, 1.0);
        vec4 unjCurrClip = currClip;
        unjCurrClip.xy += vec2(ubo.proj[2][0], ubo.proj[2][1]) * currClip.w;
        vec4 prevClip = ubo.prevViewProj * vec4(prevWorldPos, 1.0);

        if (currClip.w > 1e-5) {
            clipDepth = clamp(currClip.z / currClip.w, 0.0, 1.0);
        }
        if (unjCurrClip.w > 1e-5 && prevClip.w > 1e-5) {
            vec2 currUV = (unjCurrClip.xy / unjCurrClip.w) * 0.5 + 0.5;
            vec2 prevUV = (prevClip.xy / prevClip.w) * 0.5 + 0.5;
            motion = currUV - prevUV;
        }
    }

    hit.worldPos      = worldPos;
    hit.prevWorldPos  = prevWorldPos;
    hit.geoNormal     = geoN;
    hit.smoothNormal  = smoothN;
    hit.shadingNormal = shadeN;
    hit.tangent       = T;
    hit.bitangent     = B;
    hit.uv            = uv;
    hit.motion        = motion;
    hit.vertColor     = vCol;
    hit.linearDepth   = linearDepth;
    hit.clipDepth     = clipDepth;
    hit.hitT          = hitT;
    hit.strandRadius  = strandR;
    hit.curveOffsetH  = curveH;
    hit.lambdaGeo     = lambdaGeo;
    hit.detSign       = detSign;
    hit.instId        = instId;
    hit.subIdx        = subIdx;
    hit.primId        = primId;
    hit.subTriBase    = sub.indexOffset / 3u;
    hit.materialIndex = matIdx;
    hit.frontFace     = frontFace;
    hit.isCurve       = isCurve;
    hit.mat           = materials[matIdx];
    hit.isBacklit     = (hit.mat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
    if (isCurve) {
        hit.mat.flags.x |= GI_MAT_FLAG_BASIS_CURVES;
    }

    RayCone hitCone = rtPropagateRayCone(cone, hitT, 0.0);
    evalHitMaterialClosure(hit, rayDir, hitCone);
}

// Reconstruct full world-space surface geometry + tangent basis + ray-cone area factor from a committed rayQuery hit
void rtPopulateCommittedHit(rayQueryEXT rq, vec3 rayOrigin, vec3 rayDir, bool computeMotionAndDepth,
                            RayCone cone, out RtHitSurface hit) {
    uint instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
    uint geomId = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, true));
    uint primId = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true));
    vec2 bary   = rayQueryGetIntersectionBarycentricsEXT(rq, true);
    float hitT  = rayQueryGetIntersectionTEXT(rq, true);
    rtPopulateHitFromIds(instId, geomId, primId, bary, hitT, rayDir, computeMotionAndDepth, cone, hit);
}

// ============================================================================
// Decoupled Primary Ray Trace (NO 1.5 cm BasisCurves Skip! Exact Raster Parity)
// ============================================================================
bool tracePrimaryRay(vec3 origin, vec3 dir, float tMin, float tMax, RayCone cone, out RtHitSurface hit) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsNoneEXT, 0xFFu, origin, tMin, dir, tMax);

    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint cInstId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint cGeomId = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
            uint cPrimId = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
            vec2 cBary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            bool accept = true;
            uint dummyEx = 0u;
            rtEvaluateCandidateAlpha(cInstId, cGeomId, cPrimId, cBary, accept, dummyEx);
            if (accept) {
                rayQueryConfirmIntersectionEXT(rq);
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        return false;
    }

    rtPopulateCommittedHit(rq, origin, dir, /*computeMotionAndDepth=*/true, cone, hit);
    return true;
}

// ============================================================================
// Decoupled Bounce Ray Trace (Same-Prim Skip + 2.5*strandRadius Curve Offset)
// ============================================================================
bool traceBounceRay(vec3 origin, vec3 dir, float tMin, float tMax,
                    uint srcInstId, uint srcSubIdx, uint srcPrimId,
                    bool srcIsCurve, float srcStrandRadius,
                    uint excludeMask, RayCone cone, out RtHitSurface hit) {
    float effTMin = srcIsCurve ? max(tMin, 2.5 * max(srcStrandRadius, 1e-4)) : tMin;
    uint cullMask = (excludeMask == 0u) ? 0xFFu : (0x80u | ((~excludeMask) & 0x7Fu));

    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsNoneEXT, cullMask, origin, effTMin, dir, tMax);

    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint cInstId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint cGeomId = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
            uint cPrimId = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
            vec2 cBary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            uint instCount = max(ubo.counts.z, 1u);
            uint clampedInst = min(cInstId, instCount - 1u);
            GpuInstanceData inst = instances[clampedInst];
            uint cSubIdx = inst.meta.y + min(cGeomId, max(inst.meta.z, 1u) - 1u);

            // Exact self-intersection skip for curved/thin geometry without arbitrary 2.5 cm world distance bias
            if (clampedInst == srcInstId && cSubIdx == srcSubIdx && cPrimId == srcPrimId) {
                continue;
            }

            bool accept = true;
            uint instExMask = 0u;
            rtEvaluateCandidateAlpha(clampedInst, cGeomId, cPrimId, cBary, accept, instExMask);
            if ((excludeMask != 0u) && ((instExMask & excludeMask) != 0u)) {
                continue;
            }
            if (accept) {
                rayQueryConfirmIntersectionEXT(rq);
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT) {
        return false;
    }

    rtPopulateCommittedHit(rq, origin, dir, /*computeMotionAndDepth=*/false, cone, hit);
    return true;
}

#if defined(RT_WRITE_GBUFFER) && RT_WRITE_GBUFFER
// Write exact #9 / #17 / #18 / #35 6-MRT G-Buffer + storage R32F gClipDepth from RT primary ray
void writeRtGBuffer(ivec2 px, bool didHit, RtHitSurface hit) {
    if (!didHit) {
        imageStore(gWorldPosDepth, px, vec4(0.0, 0.0, 0.0, 0.0));
        imageStore(gNormalRough,   px, vec4(0.0, 1.0, 0.0, 1.0));
        imageStore(gAlbedoMetal,   px, vec4(0.0, 0.0, 0.0, 0.0));
        imageStore(gEmissiveMatId, px, vec4(0.0, 0.0, 0.0, 0.0));
        imageStore(gMotionGeoNorm, px, vec4(0.0, 0.0, 0.0, 0.0));
        imageStore(gObjectId,      px, uvec4(0u, 0u, 0u, 0u));
        imageStore(gClipDepth,     px, vec4(1.0, 0.0, 0.0, 1.0));
        return;
    }

    float packedMetalOrTrans = hit.metalness;
    if ((hit.isBacklit || hit.transWeight > 0.02) && hit.metalness < 0.1) {
        packedMetalOrTrans = -clamp(hit.transWeight, 0.0, 1.0);
    }

    imageStore(gWorldPosDepth, px, vec4(hit.worldPos, hit.linearDepth));
    imageStore(gNormalRough,   px, vec4(hit.shadingNormal, hit.roughness));
    imageStore(gAlbedoMetal,   px, vec4(hit.albedo, packedMetalOrTrans));
    imageStore(gEmissiveMatId, px, vec4(hit.emissive, packMatIdCurve(hit.materialIndex + 1u, hit.isCurve)));
    imageStore(gMotionGeoNorm, px, vec4(hit.motion, octEncodeNormal(hit.smoothNormal)));
    imageStore(gObjectId,      px, uvec4(hit.instId + 1u, hit.subTriBase + hit.primId, 0u, 0u));
    imageStore(gClipDepth,     px, vec4(hit.clipDepth, 0.0, 0.0, 1.0));
}
#endif

#endif // USD_VK_RT_HIT_EVAL_GLSL
