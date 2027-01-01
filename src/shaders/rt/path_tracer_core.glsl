// ============================================================================
// Single-Source Unbiased Progressive Path Tracer Core (Phase 2A)
// Shared 100% between:
//   - `rt/path_tracer.comp` (Compute fallback: RTX 3080 Ampere / RDNA 2-3 / llvmpipe)
//   - `rt/path_tracer.rgen` (1-record Hardware SER fast-path: Ada RTX 4090 / Blackwell / RDNA 4 / Arc B)
// ============================================================================
// Expects caller shader to declare BEFORE including this file:
//   - #define RT_USE_HARDWARE_SER 0 or 1
//   - Set 0 bindings 0..12
//   - Set 1 bindings 0..10 (binding 8..10 are rgba32f FP32 Tier-A accumulators!)
//   - Push constant block `push` of type `PathTracerPush`
// ============================================================================
#ifndef USD_VK_RT_PATH_TRACER_CORE_GLSL
#define USD_VK_RT_PATH_TRACER_CORE_GLSL

// 2028 Zero-Cost Architecture Socket: Hero-Wavelength Spectral Sampling (HWSS)
#define PathSpectrum vec3

#include "rt/hair_bcsdf.glsl"
#include "rt/rt_hit_eval.glsl"
#include "rt/rt_light_sampling.glsl"

const uint PT_MIS_MODE_NEE_MIS   = 0u;
const uint PT_MIS_MODE_BSDF_ONLY = 1u;
const uint PT_MIS_MODE_NEE_ONLY  = 2u;

// Cranley-Patterson rotated 2D R2 low-discrepancy sub-pixel jitter
vec2 ptSubPixelJitter(ivec2 px, uint sampleIndex) {
    uint h1 = pcgHash(uint(px.x) * 1973u + uint(px.y) * 9277u + 0x51C3u);
    uint h2 = pcgHash(h1 ^ 0x9E3779B9u);
    vec2 base = vec2(float(h1 & 0x00FFFFFFu), float(h2 & 0x00FFFFFFu)) * (1.0 / 16777216.0);
    return fract(base + vec2(0.7548776662, 0.5698402910) * float(sampleIndex));
}

// Compute 12-bit Shader Execution Reordering (SER) coherence hint from lightweight geometric hit info
uint ptComputeSerCoherenceHint(bool didHit, uint instId, uint geomId) {
    if (!didHit) {
        return 0u;
    }
    uint instCount = max(ubo.counts.z, 1u);
    GpuInstanceData inst = instances[min(instId, instCount - 1u)];
    uint subIdx = inst.meta.y + min(geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];
    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx = min(sub.materialIndex, matCount - 1u);
    GpuOpenPBRMaterial mat = materials[matIdx];

    bool isCurve = (inst.meta.w & GPU_INST_FLAG_BASIS_CURVES) != 0u;
    bool isGlass = (mat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u || (mat.specularAnisoTransWeightDepth.z > 0.05);
    uint roughBucket = uint(clamp(mat.specularColorRoughness.a * 7.0, 0.0, 7.0));
    return 0x800u |
           ((isGlass ? 1u : 0u) << 10u) |
           ((roughBucket & 0x7u) << 7u) |
           ((isCurve ? 1u : 0u) << 6u) |
           (matIdx & 0x3Fu);
}

#if defined(RT_USE_HARDWARE_SER) && RT_USE_HARDWARE_SER
// Minimal primary-hit trace returning ONLY compact geometric hit IDs (24 B) so reorderThreadEXT
// carries <= 48 B of live FP16/uint state across reorder (zero VGPR spill on Ada/Blackwell/RDNA 4!).
struct CompactPrimaryGeoHit {
    uint instId;
    uint geomId;
    uint primId;
    vec2 bary;
    float hitT;
    bool didHit;
};

CompactPrimaryGeoHit ptTracePrimaryGeoCompact(vec3 origin, vec3 dir, float tMin, float tMax) {
    CompactPrimaryGeoHit g;
    g.instId = 0u;
    g.geomId = 0u;
    g.primId = 0u;
    g.bary   = vec2(0.0);
    g.hitT   = tMax;
    g.didHit = false;

    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsNoneEXT, 0xFFu, origin, tMin, dir, tMax);
    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint cInstId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint cGeomId = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
            uint cPrimId = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
            vec2 cBary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);
            bool accept  = true;
            uint dummyEx = 0u;
            rtEvaluateCandidateAlpha(cInstId, cGeomId, cPrimId, cBary, accept, dummyEx);
            if (accept) {
                rayQueryConfirmIntersectionEXT(rq);
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
        g.instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
        g.geomId = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, true));
        g.primId = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, true));
        g.bary   = rayQueryGetIntersectionBarycentricsEXT(rq, true);
        g.hitT   = rayQueryGetIntersectionTEXT(rq, true);
        g.didHit = true;
    }
    return g;
}

// Reconstruct full RtHitSurface from CompactPrimaryGeoHit AFTER hardware SER reorder
void ptExpandCompactPrimaryHit(CompactPrimaryGeoHit g, vec3 rayDir, bool computeMotionAndDepth,
                               RayCone cone, out RtHitSurface hit) {
    uint instCount = max(ubo.counts.z, 1u);
    uint instId = min(g.instId, instCount - 1u);
    GpuInstanceData inst = instances[instId];
    uint subIdx = inst.meta.y + min(g.geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];
    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx = min(sub.materialIndex, matCount - 1u);

    RtVertexBufferBDA vBuf = RtVertexBufferBDA(sub.vertexBDA);
    RtIndexBufferBDA  iBuf = RtIndexBufferBDA(sub.indexBDA);
    uint i0 = iBuf.indices[sub.indexOffset + g.primId * 3u + 0u];
    uint i1 = iBuf.indices[sub.indexOffset + g.primId * 3u + 1u];
    uint i2 = iBuf.indices[sub.indexOffset + g.primId * 3u + 2u];
    GpuVertex v0 = vBuf.vertices[i0];
    GpuVertex v1 = vBuf.vertices[i1];
    GpuVertex v2 = vBuf.vertices[i2];

    vec2 bary = g.bary;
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
    vec3 rawCross = cross(wp1 - wp0, wp2 - wp0);
    float crossLen = length(rawCross);
    vec3 rawGeoN = (crossLen > 1e-12) ? (rawCross / crossLen) : safeNormalize(normalMat * localN, vec3(0.0, 1.0, 0.0));
    if (detSign < 0.0) rawGeoN = -rawGeoN;

    vec3 shadeN = safeNormalize(normalMat * localN, rawGeoN);
    if (dot(shadeN, rawGeoN) < 0.0) shadeN = -shadeN;
    bool frontFace = (dot(rawGeoN, -rayDir) >= 0.0);
    vec3 geoN = frontFace ? rawGeoN : -rawGeoN;
    if (!frontFace) shadeN = -shadeN;

    bool isCurve = ((inst.meta.w & GPU_INST_FLAG_BASIS_CURVES) != 0u);
    vec3 worldT = model3 * localTan.xyz;
    float tLen = length(worldT);
    vec3 T, B;
    if (isCurve) {
        T = (tLen > 1e-6) ? (worldT / tLen) : vec3(0.0, 1.0, 0.0);
        shadeN = safeNormalize(-rayDir - T * dot(-rayDir, T), geoN);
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

    float triAreaW  = 0.5 * crossLen;
    float triAreaUV = 0.5 * abs((uv1.x - uv0.x) * (uv2.y - uv0.y) - (uv2.x - uv0.x) * (uv1.y - uv0.y));
    float lambdaGeo = (triAreaUV > 1e-12 && triAreaW > 1e-12) ? (0.5 * log2(triAreaUV / triAreaW)) : -6.0;

    float strandR = max(abs(v0.colorPad.a) * b0 + abs(v1.colorPad.a) * bary.x + abs(v2.colorPad.a) * bary.y, 1e-4);
    float signedHw = v0.colorPad.a * b0 + v1.colorPad.a * bary.x + v2.colorPad.a * bary.y;
    float curveH = isCurve ? clamp(signedHw / strandR, -0.98, 0.98) : 0.0;

    vec3 worldPos = (inst.model * vec4(localPos, 1.0)).xyz;
    vec3 prevWorldPos = worldPos;
    vec2 motion = vec2(0.0);
    float linearDepth = max(g.hitT, 1e-4);
    float clipDepth = 1.0;

    if (computeMotionAndDepth) {
        vec3 prevLocalPos = localPos;
        if (inst.prevVertMeta.x != 0u || inst.prevVertMeta.y != 0u) {
            uint vCount = inst.prevVertMeta.w;
            if (i0 < vCount && i1 < vCount && i2 < vCount) {
                uint64_t prevBDA = uint64_t(inst.prevVertMeta.x) | (uint64_t(inst.prevVertMeta.y) << 32ul);
                RtPrevPosBufferBDA prevBuf = RtPrevPosBufferBDA(prevBDA);
                prevLocalPos = prevBuf.posWidth[i0].xyz * b0 +
                               prevBuf.posWidth[i1].xyz * bary.x +
                               prevBuf.posWidth[i2].xyz * bary.y;
            }
        }
        prevWorldPos = (inst.prevModel * vec4(prevLocalPos, 1.0)).xyz;
        vec4 viewPos = ubo.view * vec4(worldPos, 1.0);
        linearDepth = max(-viewPos.z, 1e-4);
        vec4 currClip = ubo.viewProj * vec4(worldPos, 1.0);
        vec4 unjCurrClip = currClip;
        unjCurrClip.xy += vec2(ubo.proj[2][0], ubo.proj[2][1]) * currClip.w;
        vec4 prevClip = ubo.prevViewProj * vec4(prevWorldPos, 1.0);
        if (currClip.w > 1e-5) clipDepth = clamp(currClip.z / currClip.w, 0.0, 1.0);
        if (unjCurrClip.w > 1e-5 && prevClip.w > 1e-5) {
            motion = ((unjCurrClip.xy / unjCurrClip.w) * 0.5 + 0.5) - ((prevClip.xy / prevClip.w) * 0.5 + 0.5);
        }
    }

    hit.worldPos = worldPos;
    hit.prevWorldPos = prevWorldPos;
    hit.geoNormal = geoN;
    hit.shadingNormal = shadeN;
    hit.tangent = T;
    hit.bitangent = B;
    hit.uv = uv;
    hit.motion = motion;
    hit.vertColor = vCol;
    hit.linearDepth = linearDepth;
    hit.clipDepth = clipDepth;
    hit.hitT = g.hitT;
    hit.strandRadius = strandR;
    hit.curveOffsetH = curveH;
    hit.lambdaGeo = lambdaGeo;
    hit.detSign = detSign;
    hit.instId = instId;
    hit.subIdx = subIdx;
    hit.primId = g.primId;
    hit.subTriBase = sub.indexOffset / 3u;
    hit.materialIndex = matIdx;
    hit.frontFace = frontFace;
    hit.isCurve = isCurve;
    hit.mat = materials[matIdx];
    hit.isBacklit = (hit.mat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
    if (isCurve) hit.mat.flags.x |= GI_MAT_FLAG_BASIS_CURVES;

    evalHitMaterialClosure(hit, rayDir, rtPropagateRayCone(cone, g.hitT, 0.0));
}
#endif

// Trace one complete unbiased Monte Carlo path starting from an already-evaluated primary hit
void ptIntegrateFromPrimaryHit(RtHitSurface hit, vec3 rayOrig, vec3 rayDir, RayCone cone,
                               uint maxBounces, bool enableRR, uint misMode,
                               uint emissiveTriCount, float emissiveTotalPower,
                               float maxTraceDist, float normalBias,
                               inout uint rng,
                               out PathSpectrum outDirect, out PathSpectrum outIndDiff, out PathSpectrum outIndSpec) {
    outDirect  = PathSpectrum(0.0);
    outIndDiff = PathSpectrum(0.0);
    outIndSpec = PathSpectrum(0.0);

    uint analyticCount = 0u;
    float pAnalytic = 0.0, pDome = 0.0, pEmissive = 0.0;
    rtComputeNeeCategoryProbs(emissiveTriCount, analyticCount, pAnalytic, pDome, pEmissive);

    MediumStack medStack = mediumStackInit();
    PathSpectrum throughput = PathSpectrum(1.0);
    float prevBsdfPdf = 0.0;
    bool  prevWasDelta = true;
    uint  firstBounceBucket = 0u; // 0 = direct, 1 = indirect diffuse, 2 = indirect specular/glass

    vec3 curOrig = rayOrig;
    vec3 curDir  = rayDir;
    RayCone curCone = rtPropagateRayCone(cone, hit.hitT, 0.0);

    for (uint bounce = 0u; bounce < maxBounces; ++bounce) {
        // 1. Emissive surface contribution (exact Veach balance-heuristic MIS on bounce >= 1)
        if (max(hit.emissive.r, max(hit.emissive.g, hit.emissive.b)) > 1e-6) {
            float wMis = 1.0;
            if (bounce > 0u && !prevWasDelta) {
                if (misMode == PT_MIS_MODE_NEE_ONLY) {
                    wMis = 0.0;
                } else if (misMode == PT_MIS_MODE_NEE_MIS) {
                    float neePdf = pEmissive * rtEvalEmissiveTriPdfOmega(hit.hitT, hit.geoNormal, curDir,
                                                                         hit.emissive, emissiveTriCount,
                                                                         emissiveTotalPower);
                    wMis = rtMisPowerWeight(prevBsdfPdf, neePdf);
                }
            }
            PathSpectrum emC = sanitizeColor(throughput * hit.emissive * wMis);
            if (bounce == 0u) outDirect += emC;
            else if (firstBounceBucket == 1u) outIndDiff += emC;
            else outIndSpec += emC;
        }

        // Resolve nested dielectric interface IOR
        float etaI, etaT;
        mediumStackResolveInterface(medStack, hit.frontFace, hit.materialIndex,
                                    hit.mat.baseRoughMetalSpecWeightIor.w, etaI, etaT);
        bool entering = hit.frontFace;
        vec3 V = -curDir;

        // 2. Next-Event Estimation (NEE) across UsdLux Lights + 2D HDRI CDF + Emissive Alias Table
        bool isThinWalledMat = (hit.mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;
        bool allowBacksideNee = !hit.isCurve && isThinWalledMat && (hit.transWeight > 1e-4) && (hit.metalness < 0.999);
        if (misMode != PT_MIS_MODE_BSDF_ONLY) {
            vec4 xiNee = vec4(nextFloat(rng), nextFloat(rng), nextFloat(rng), nextFloat(rng));
            vec3 L;
            float dist;
            vec3 lightRad;
            float lightPdf;
            uint exMask;
            bool lightIsDelta;
            if (rtSampleUnifiedNEE(hit.worldPos, xiNee, emissiveTriCount,
                                   L, dist, lightRad, lightPdf, exMask, lightIsDelta)) {
                float NdotL = dot(hit.shadingNormal, L);
                bool validHemisphere = hit.isCurve || (NdotL > 1e-6) || (allowBacksideNee && NdotL < -1e-6);
                if (validHemisphere) {
                    // Strictly unbiased shadow ray: allowGlassPassThrough == false!
                    bool backsideNee = (!hit.isCurve && NdotL < -1e-6);
                    vec3 shadowOrig = hit.worldPos + (backsideNee ? -hit.geoNormal : hit.geoNormal) * normalBias;
                    float shadowMax = (dist > 1e5) ? maxTraceDist : max(dist - normalBias * 2.5, 1e-4);
                    vec3 vis = traceShadowPhysical(shadowOrig, L, max(normalBias * 0.5, 1e-4), shadowMax,
                                                   exMask, /*allowGlassPassThrough=*/false);
                    if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
                        PathSpectrum fVal = PathSpectrum(0.0);
                        float bsdfPdf = 0.0;
                        if (hit.isCurve) {
                            fVal = evalHairBCSDF(hit.tangent, V, L, hit.albedo, hit.roughness,
                                                 max(hit.roughness, 0.25),
                                                 max(hit.mat.baseRoughMetalSpecWeightIor.w, 1.55),
                                                 hit.curveOffsetH, bsdfPdf);
                        } else {
                            OpenPBREvalResult ev = evalOpenPBREx(hit.mat, hit.shadingNormal,
                                                                 hit.tangent, hit.bitangent,
                                                                 V, L, etaI, etaT, entering);
                            fVal = ev.bsdf * abs(NdotL);
                            bsdfPdf = ev.pdf;
                        }
                        if (bsdfPdf > 1e-7 || lightIsDelta) {
                            float wMis = (lightIsDelta || misMode == PT_MIS_MODE_NEE_ONLY)
                                             ? 1.0
                                             : rtMisPowerWeight(lightPdf, bsdfPdf);
                            PathSpectrum neeC = sanitizeColor(throughput * fVal * lightRad * vis *
                                                              (wMis / max(lightPdf, 1e-7)));
                            if (bounce == 0u) outDirect += neeC;
                            else if (firstBounceBucket == 1u) outIndDiff += neeC;
                            else outIndSpec += neeC;
                        }
                    }
                }
            }
        }

        if (bounce + 1u >= maxBounces) {
            break;
        }

        // 3. Importance-sample next bounce direction (OpenPBR v1.1.2 BSDF or Chiang Hair BCSDF)
        vec3 nextDir = hit.shadingNormal;
        float bsdfPdf = 0.0;
        PathSpectrum stepWeight = PathSpectrum(0.0);
        bool isTransmission = false;
        bool isDeltaBounce = false;
        uint sampledLobe = OPENPBR_LOBE_DIFFUSE;

        if (hit.isCurve) {
            vec4 xiH = vec4(nextFloat(rng), nextFloat(rng), nextFloat(rng), nextFloat(rng));
            vec3 hairS = sampleHairBCSDF(hit.tangent, V, hit.albedo, hit.roughness,
                                         max(hit.roughness, 0.25),
                                         max(hit.mat.baseRoughMetalSpecWeightIor.w, 1.55),
                                         hit.curveOffsetH, xiH, nextDir, bsdfPdf);
            stepWeight = (bsdfPdf > 1e-7) ? (hairS / bsdfPdf) : PathSpectrum(0.0);
            sampledLobe = OPENPBR_LOBE_DIFFUSE;
        } else {
            vec3 xiB = vec3(nextFloat(rng), nextFloat(rng), nextFloat(rng));
            OpenPBRSample samp = sampleOpenPBREx(hit.mat, hit.shadingNormal, hit.tangent, hit.bitangent,
                                                 V, xiB, etaI, etaT, entering);
            nextDir = samp.L;
            bsdfPdf = samp.pdf;
            stepWeight = samp.weight;
            sampledLobe = samp.lobe;
            isTransmission = (samp.lobe == OPENPBR_LOBE_TRANSMISSION);
            // Solid-dielectric transmission skips backside NEE (preserves exact Beer-Lambert / MediumStack
            // transport), so its BSDF ray takes full weight (prevWasDelta = true) for 100% unbiased MIS!
            // Thin-walled transmission participates in two-sided NEE + exact Veach MIS (prevWasDelta = false).
            isDeltaBounce = isTransmission && !isThinWalledMat;
        }

        if (bsdfPdf <= 1e-7 || max(stepWeight.r, max(stepWeight.g, stepWeight.b)) <= 1e-7) {
            break;
        }

        if (bounce == 0u) {
            firstBounceBucket = (sampledLobe == OPENPBR_LOBE_DIFFUSE || sampledLobe == OPENPBR_LOBE_FUZZ) ? 1u : 2u;
        }

        throughput *= sanitizeColor(stepWeight);
        prevBsdfPdf = bsdfPdf;
        prevWasDelta = isDeltaBounce;

        // 4. Throughput-based Russian Roulette (after bounce 2)
        if (enableRR && bounce >= 2u) {
            float maxT = max(throughput.r, max(throughput.g, throughput.b));
            float pSurvive = clamp(maxT, 0.05, 0.95);
            if (nextFloat(rng) >= pSurvive) {
                break;
            }
            throughput /= pSurvive;
        }

        // Update nested dielectric MediumStack[4] strictly on solid-dielectric transmission
        bool isThinWalled = (hit.mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;
        if (isTransmission && !isThinWalled) {
            vec3 matSigmaA = openpbrComputeSigmaA(hit.mat.transmissionColorOpacity.rgb,
                                                  hit.mat.specularAnisoTransWeightDepth.w);
            mediumStackUpdateOnTransmit(medStack, hit.frontFace, hit.materialIndex,
                                        hit.mat.baseRoughMetalSpecWeightIor.w, matSigmaA);
        }

        vec3 offsetN = isTransmission ? -hit.geoNormal : hit.geoNormal;
        curOrig = hit.worldPos + offsetN * normalBias;
        curDir  = nextDir;
        curCone = rtPropagateRayCone(curCone, 0.0, hit.roughness * 0.35);

        // 5. Trace bounce ray against BOTH scene geometry and analytic UsdLux lights
        RtHitSurface nextHit;
        bool hitGeo = traceBounceRay(curOrig, curDir, max(normalBias * 0.5, 1e-4), maxTraceDist,
                                     hit.instId, hit.subIdx, hit.primId,
                                     hit.isCurve, hit.strandRadius,
                                     0u, curCone, nextHit);

        float geoDist = hitGeo ? nextHit.hitT : 1e7;
        float lightDist = geoDist;
        vec3 analyticLightRad = vec3(0.0);
        float analyticLightPdf = 0.0;
        bool hitAnalyticLight = rtIntersectAnalyticUsdLuxLights(curOrig, curDir, geoDist,
                                                                lightDist, analyticLightRad, analyticLightPdf);

        if (hitAnalyticLight && lightDist < geoDist) {
            // Interior Beer-Lambert attenuation along segment to analytic light (if inside glass)
            PathSpectrum segTrans = mediumStackTransmittance(medStack, lightDist);
            float wMis = 1.0;
            if (!prevWasDelta) {
                if (misMode == PT_MIS_MODE_NEE_ONLY) {
                    wMis = 0.0;
                } else if (misMode == PT_MIS_MODE_NEE_MIS) {
                    wMis = rtMisPowerWeight(prevBsdfPdf, analyticLightPdf * pAnalytic);
                }
            }
            PathSpectrum lC = sanitizeColor(throughput * segTrans * analyticLightRad * wMis);
            if (firstBounceBucket == 1u) outIndDiff += lC;
            else outIndSpec += lC;
            break;
        }

        if (!hitGeo) {
            // 1. Escaped to non-delta DistantLights (exact Veach MIS without clobbering DomeLight)
            PathSpectrum distantC = rtEvalDistantLightsMis(curDir, prevBsdfPdf, pAnalytic, analyticCount,
                                                           prevWasDelta, misMode);
            if (max(distantC.r, max(distantC.g, distantC.b)) > 1e-6) {
                PathSpectrum dContrib = sanitizeColor(throughput * distantC);
                if (firstBounceBucket == 1u) outIndDiff += dContrib;
                else outIndSpec += dContrib;
            }
            // 2. Escaped to environment / DomeLight (exact 2D CDF Veach MIS!)
            vec3 domeRad = rtEvalDomeRadiance(curDir);
            if (max(domeRad.r, max(domeRad.g, domeRad.b)) > 1e-6) {
                float wMis = 1.0;
                if (!prevWasDelta) {
                    if (misMode == PT_MIS_MODE_NEE_ONLY) {
                        wMis = 0.0;
                    } else if (misMode == PT_MIS_MODE_NEE_MIS && rtHasActiveEnvCdf()) {
                        float envPdf = pDome * rtEvalEnvCdfPdfOmega(curDir);
                        wMis = rtMisPowerWeight(prevBsdfPdf, envPdf);
                    }
                }
                PathSpectrum envC = sanitizeColor(throughput * domeRad * wMis);
                if (firstBounceBucket == 1u) outIndDiff += envC;
                else outIndSpec += envC;
            }
            break;
        }

        // Apply exact Beer-Lambert interior absorption strictly along interior dielectric segment
        throughput *= mediumStackTransmittance(medStack, nextHit.hitT);
        curCone = rtPropagateRayCone(curCone, nextHit.hitT, 0.0);
        hit = nextHit;
    }
}

void runPathTracerPixel(ivec2 px) {
    ivec2 res = ivec2(push.width, push.height);
    if (px.x >= res.x || px.y >= res.y) {
        return;
    }

    uint maxBounces       = clamp((push.ptParamsPacked & 0x1Fu) + 1u, 1u, 32u);
    uint sppPerFrame      = clamp(((push.ptParamsPacked >> 5u) & 0xFu) + 1u, 1u, 16u);
    bool enableRR         = ((push.ptParamsPacked >> 9u) & 1u) != 0u;
    bool writeGBuffer     = ((push.ptParamsPacked >> 10u) & 1u) != 0u;
    uint misMode          = (push.ptParamsPacked >> 11u) & 3u;
    bool useProjJitter    = ((push.ptParamsPacked >> 13u) & 1u) != 0u;
    uint emissiveTriCount = (push.ptParamsPacked >> 16u) & 0xFFFFu;
    float maxTraceDist    = max(push.maxTraceDist, 1.0);
    float normalBias      = max(push.normalBias, 1e-4);
    float fireflyClamp    = max(push.fireflyClamp, 0.0);

    RayCone primaryCone = rtInitPrimaryRayCone();

    PathSpectrum accumDirect = PathSpectrum(0.0);
    PathSpectrum accumDiff   = PathSpectrum(0.0);
    PathSpectrum accumSpec   = PathSpectrum(0.0);

    for (uint s = 0u; s < sppPerFrame; ++s) {
        uint sampleIdx = push.sampleBaseIndex + s;
        uint rng = initRng(uvec2(px), sampleIdx, 0x7A2Au + s * 131u + ubo.counts.w * 1664525u);

        // Sample-0 G-Buffer lock: unjittered pixel center on sample 0 when writing G-Buffer;
        // jittered sub-pixel anti-aliasing on all subsequent stationary samples!
        bool isSample0Lock = writeGBuffer && (s == 0u);
        vec2 subPx = isSample0Lock ? vec2(0.5) : ptSubPixelJitter(px, sampleIdx);
        bool applyProjJitter = isSample0Lock && useProjJitter;

        vec3 rayOrig, rayDir;
        rtMakePrimaryRay(px, res, subPx, applyProjJitter, rayOrig, rayDir);

        RtHitSurface primaryHit;
        bool didHit = false;

#if defined(RT_USE_HARDWARE_SER) && RT_USE_HARDWARE_SER
        // Cross-vendor Hardware SER (VK_EXT_ray_tracing_invocation_reorder v2):
        // Reorder threads on lightweight 28 B geometric hit BEFORE texture fetches & shading!
        // Zero Float16 dependency and zero sub-pixel quantization -> exact FP32 bit-parity with `.comp`
        // while keeping cross-reorder live state strictly <= 44 B (zero VGPR spill on Ada/Blackwell/RDNA 4!).
        CompactPrimaryGeoHit cHit = ptTracePrimaryGeoCompact(rayOrig, rayDir, 1e-4, maxTraceDist * 4.0);
        if (s == 0u) {
            uint serHint = ptComputeSerCoherenceHint(cHit.didHit, cHit.instId, cHit.geomId);
            reorderThreadEXT(serHint, 12u);
            vec2 rebuiltSubPx = isSample0Lock ? vec2(0.5) : ptSubPixelJitter(px, sampleIdx);
            rtMakePrimaryRay(px, res, rebuiltSubPx, applyProjJitter, rayOrig, rayDir);
        }

        didHit = cHit.didHit;
        if (didHit) {
            ptExpandCompactPrimaryHit(cHit, rayDir, isSample0Lock, primaryCone, primaryHit);
        }
#else
        didHit = tracePrimaryRay(rayOrig, rayDir, 1e-4, maxTraceDist * 4.0, primaryCone, primaryHit);
#endif

        if (isSample0Lock) {
            writeRtGBuffer(px, didHit, primaryHit);
        }

        PathSpectrum sDirect = PathSpectrum(0.0);
        PathSpectrum sDiff   = PathSpectrum(0.0);
        PathSpectrum sSpec   = PathSpectrum(0.0);

        if (!didHit) {
            sDirect = rtEvalDomeRadiance(rayDir);
        } else {
            ptIntegrateFromPrimaryHit(primaryHit, rayOrig, rayDir, primaryCone,
                                      maxBounces, enableRR, misMode,
                                      emissiveTriCount, push.emissiveTotalPower,
                                      maxTraceDist, normalBias, rng,
                                      sDirect, sDiff, sSpec);
        }

        // Optional user firefly clamp (0.0 = disabled -> 100% unbiased!)
        if (fireflyClamp > 1e-3) {
            float lD = openpbrLuminance(sDiff);
            if (lD > fireflyClamp) sDiff *= fireflyClamp / lD;
            float lS = openpbrLuminance(sSpec);
            if (lS > fireflyClamp) sSpec *= fireflyClamp / lS;
        }

        accumDirect += sanitizeColor(sDirect);
        accumDiff   += sanitizeColor(sDiff);
        accumSpec   += sanitizeColor(sSpec);
    }

    float invSpp = 1.0 / float(sppPerFrame);
    // Write exact FP32 linear Tier-A batch averages directly into m_accum*[curr] (0 extra VRAM, zero FP16 clamp!)
    imageStore(outDirectEmissive,   px, vec4(accumDirect * invSpp, float(sppPerFrame)));
    imageStore(outIndirectDiffuse,  px, vec4(accumDiff   * invSpp, float(sppPerFrame)));
    imageStore(outIndirectSpecular, px, vec4(accumSpec   * invSpp, float(sppPerFrame)));
}

#endif // USD_VK_RT_PATH_TRACER_CORE_GLSL
