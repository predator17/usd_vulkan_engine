// ============================================================================
// Shared Hardware-RT BDA Geometry Fetch, Transparent Glass/Skylight/Cutout Traversal,
// Per-Light Shadow-Link Exclusion, Full-Sweep Deterministic + RIS Multi-Light
// Evaluation & Surface Cache Helpers
// ============================================================================
// Requires caller shader to have declared:
//   - #define GI_HAS_BINDLESS_TEXTURES 1 before including gi/gi_common.glsl
//   - Set 0 bindings 0..6: FrameUBO, MaterialBuffer, LightBuffer, InstanceBuffer,
//                          SubMeshRefBuffer, bindlessTextures[], UdimTableBuffer
//   - Set 1 binding 0 (when GI_USE_RAY_QUERY == 1): accelerationStructureEXT topLevelAS
// ============================================================================
#ifndef USD_VK_GI_RT_HELPERS_GLSL
#define USD_VK_GI_RT_HELPERS_GLSL

#include "gi/gi_common.glsl"

// Cranley-Patterson rotated 2D R2 low-discrepancy sequence across frames per compute invocation
vec2 lowDiscrepancyXi(uint salt) {
    uvec2 id = gl_GlobalInvocationID.xy;
    uint h1 = pcgHash(id.x * 1973u + id.y * 9277u + salt * 26699u);
    uint h2 = pcgHash(h1 ^ 0x9E3779B9u);
    vec2 base = vec2(float(h1 & 0x00FFFFFFu), float(h2 & 0x00FFFFFFu)) * (1.0 / 16777216.0);
    return fract(base + vec2(0.7548776662, 0.5698402910) * float(ubo.counts.w & 4095u));
}

// Aggregate shadow-link exclusion mask authored on scene DomeLights (e.g. dmp_skydome_alab01)
uint getDomeShadowExcludeMask() {
    uint mask = 0u;
    uint lightCount = ubo.counts.x;
    for (uint i = 0u; i < lightCount; ++i) {
        if (uint(lights[i].positionType.w + 0.5) == LIGHT_TYPE_DOME) {
            mask |= (floatBitsToUint(lights[i].domeRotRow0.w) & 0xFFu);
        }
    }
    return mask;
}

#if GI_USE_RAY_QUERY
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer VertexBufferBDA {
    GpuVertex vertices[];
};

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer IndexBufferBDA {
    uint indices[];
};

struct HitSurface {
    vec3  worldPos;
    vec3  geoNormal;
    vec3  shadingNormal;
    vec2  uv;
    vec3  albedo;
    vec3  emissive;
    float metalness;
    float roughness;
    float transWeight;
    uint  materialIndex;
    float hitT;
    bool  frontFace;
    bool  isBacklit;
    bool  isCurve;
    GpuOpenPBRMaterial mat;
};

// Lightweight candidate evaluation invoked ONLY for non-opaque BLAS geometries
// (glass, backlit skylights, alpha-cutout, and multi-group shadow-link excluded instances)
void evaluateCandidateSurface(uint instId,
                              uint geomId,
                              uint primId,
                              vec2 bary,
                              out GpuOpenPBRMaterial outMat,
                              out bool outIsGlass,
                              out bool outIsBacklit,
                              out float outEffAlpha,
                              out float outEffTrans,
                              out uint outInstExcludeMask)
{
    uint instCount = max(ubo.counts.z, 1u);
    instId = min(instId, instCount - 1u);
    GpuInstanceData inst = instances[instId];
    outInstExcludeMask = (inst.meta.w >> 8u) & 0xFFu;

    uint subIdx = inst.meta.y + min(geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];

    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(sub.materialIndex, matCount - 1u);
    outMat = materials[matIdx];

    outIsBacklit = (outMat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
    outIsGlass   = !outIsBacklit && (
                       ((outMat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                       (outMat.specularAnisoTransWeightDepth.z > 0.05) ||
                       hasSceneTexture(outMat.texIndices1.z));

    bool hasOpTex    = hasSceneTexture(outMat.texIndices1.w);
    bool hasTransTex = hasSceneTexture(outMat.texIndices1.z);
    bool hasRoughTex = hasSceneTexture(outMat.texIndices0.z);
    float opTexVal    = 1.0;
    float transTexVal = 1.0;
    float roughTexVal = 1.0;
    bool opacityDerivedGlass = outIsGlass && !hasTransTex && (clamp(outMat.specularAnisoTransWeightDepth.z, 0.0, 1.0) <= 0.02);
    bool needRoughForGuard   = opacityDerivedGlass && hasRoughTex;

    if (hasOpTex || hasTransTex || needRoughForGuard) {
        VertexBufferBDA vBuf = VertexBufferBDA(sub.vertexBDA);
        IndexBufferBDA  iBuf = IndexBufferBDA(sub.indexBDA);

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
        if (hasOpTex) {
            opTexVal = clamp(extractTexChannel(sampleSceneTexture(outMat.texIndices1.w, uv),
                                               outMat.flags.x, GI_MAT_CHAN_SHIFT_OPACITY), 0.0, 1.0);
        }
        if (hasTransTex) {
            transTexVal = clamp(extractTexChannel(sampleSceneTexture(outMat.texIndices1.z, uv),
                                                  outMat.flags.x, GI_MAT_CHAN_SHIFT_TRANSMISSION), 0.0, 1.0);
        }
        if (needRoughForGuard && (opTexVal * clamp(outMat.transmissionColorOpacity.a, 0.0, 1.0) >= 0.45)) {
            roughTexVal = clamp(extractTexChannel(sampleSceneTexture(outMat.texIndices0.z, uv),
                                                  outMat.flags.x, GI_MAT_CHAN_SHIFT_ROUGHNESS), 0.0, 1.0);
        }
    }

    outEffAlpha = opTexVal * clamp(outMat.transmissionColorOpacity.a, 0.0, 1.0);
    float baseTransW = clamp(outMat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    if (hasTransTex) {
        baseTransW = clamp(((baseTransW > 1e-4) ? baseTransW : 1.0) * transTexVal, 0.0, 1.0);
    }

    if (outIsGlass) {
        float candRough = clamp(outMat.specularColorRoughness.a * roughTexVal, 0.02, 1.0);
        bool roughMatteTexel = opacityDerivedGlass && (candRough >= 0.45) && (outEffAlpha >= 0.45);
        if (roughMatteTexel) {
            outEffTrans = 0.0;
        } else {
            outEffTrans = clamp(max(baseTransW,
                                    hasOpTex ? (1.0 - outEffAlpha) : (1.0 - clamp(outMat.transmissionColorOpacity.a, 0.0, 1.0))),
                                0.0, 1.0);
        }
    } else if (outIsBacklit) {
        outEffTrans = (outEffAlpha < 0.99) ? clamp(1.0 - outEffAlpha, 0.0, 1.0) : 0.0;
    } else {
        outEffTrans = 0.0;
    }
}

// Hardware-RT shadow transmittance query with UsdLux shadowLink:excludes + backlit skylight & glass support:
//   - Single-group shadowLink exclusions (bits 0..6) are skipped IN HARDWARE via TLAS cullMask!
//   - Multi-group & bit-7 exclusions are skipped cleanly in the candidate loop via instExcludeMask!
//   - Backlit translucent skylight panels (effAlpha < 0.99) transmit warm sunlight while solid roof ribs block!
//   - Dielectric glass/windowpanes transmit attenuated sunlight while opaque mullions/labels block!
vec3 traceShadowTransmittance(vec3 origin, vec3 dir, float tMin, float tMax, uint lightExcludeMask) {
    if (tMax <= tMin) {
        return vec3(1.0);
    }
    // Bit 7 (0x80) = normal & multi-group instances; bits 0..6 = single-group shadow-excluded instances
    uint cullMask = 0x80u | ((~lightExcludeMask) & 0x7Fu);

    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        topLevelAS,
        gl_RayFlagsNoneEXT,
        cullMask,
        origin,
        tMin,
        dir,
        tMax);

    vec3 transmittance = vec3(1.0);
    int glassHits = 0;
    uint instCount = max(ubo.counts.z, 1u);

    [[dont_unroll]]
    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint instFlags = instances[min(instId, instCount - 1u)].meta.w;

            // Zero-texture fast path for BasisCurves candidates (Issue #5B-1):
            //  - Skip millimeter-range (< 1.5 cm) curve-on-mesh contact acne without touching BDA/textures
            //  - Immediately confirm + terminate opaque macro curve shadows (>= 1.5 cm)
            if ((instFlags & GPU_INST_FLAG_BASIS_CURVES) != 0u) {
                if (rayQueryGetIntersectionTEXT(rq, false) < 0.015) {
                    continue;
                }
                uint curveExcludeMask = (instFlags >> 8u) & 0xFFu;
                if ((curveExcludeMask & lightExcludeMask) != 0u) {
                    continue;
                }
                if ((instFlags & GPU_INST_FLAG_NON_OPAQUE_MAT) == 0u) {
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                    break;
                }
            }

            uint geomId = rayQueryGetIntersectionGeometryIndexEXT(rq, false);
            uint primId = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
            vec2 bary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            GpuOpenPBRMaterial mat;
            bool isGlass;
            bool isBacklit;
            float effAlpha;
            float effTrans;
            uint instExcludeMask;
            evaluateCandidateSurface(instId, geomId, primId, bary,
                                     mat, isGlass, isBacklit, effAlpha, effTrans, instExcludeMask);

            // Per-light UsdLux collection:shadowLink:excludes (exact across all 8 bits & multi-group instances)
            if ((instExcludeMask & lightExcludeMask) != 0u) {
                continue;
            }

            if (isBacklit) {
                if (effAlpha >= 0.99) {
                    // Opaque roof framing / solid beams block light cleanly (casts diagonal skylight sunbars!)
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                } else {
                    // Corrugated translucent skylight panels (e.g. bigPlasticPanels_M_geo opacity=0.938..0.953)
                    // transmit warm amber scattered sunlight preserving diagonal slat contrast & dark pewter highlights!
                    float panelTrans = mix(0.45, 0.60, clamp((1.0 - effAlpha) * 6.0, 0.0, 1.0));
                    vec3 warmTint = mix(vec3(1.0), clamp(mat.baseColorWeight.rgb * 1.35, vec3(0.68), vec3(1.0)), 0.30)
                                  * vec3(1.04, 0.90, 0.70);
                    transmittance *= warmTint * panelTrans;
                    ++glassHits;
                    if (glassHits >= 6 || max(transmittance.r, max(transmittance.g, transmittance.b)) < 0.02) {
                        rayQueryConfirmIntersectionEXT(rq);
                        rayQueryTerminateEXT(rq);
                    }
                }
            } else if (isGlass) {
                if (effTrans < 0.08) {
                    // Opaque mullion, window frame, or painted glass label blocks light
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                } else {
                    vec3 glassTint = mix(vec3(1.0), clamp(mat.transmissionColorOpacity.rgb, vec3(0.20), vec3(1.0)), 0.35);
                    float passFrac = clamp(0.18 + 0.78 * effTrans, 0.0, 0.96);
                    transmittance *= glassTint * passFrac;
                    ++glassHits;
                    if (glassHits >= 8 || max(transmittance.r, max(transmittance.g, transmittance.b)) < 0.02) {
                        rayQueryConfirmIntersectionEXT(rq);
                        rayQueryTerminateEXT(rq);
                    }
                }
            } else if ((mat.flags.x & OPENPBR_FLAG_ALPHA_CUTOUT) != 0u ||
                       hasSceneTexture(mat.texIndices1.w) ||
                       mat.transmissionColorOpacity.a < 0.99) {
                float cutoff = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
                if (effAlpha >= cutoff) {
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                }
            } else {
                // Non-opaque solely due to multi-group shadow-linking (not excluded for this light) -> solid blocker
                rayQueryConfirmIntersectionEXT(rq);
                rayQueryTerminateEXT(rq);
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
        return vec3(0.0);
    }
    return transmittance;
}

vec3 traceShadowTransmittance(vec3 origin, vec3 dir, float tMin, float tMax) {
    return traceShadowTransmittance(origin, dir, tMin, tMax, 0u);
}

bool traceShadowRay(vec3 origin, vec3 dir, float tMin, float tMax) {
    vec3 tr = traceShadowTransmittance(origin, dir, tMin, tMax, 0u);
    return max(tr.r, max(tr.g, tr.b)) > 0.02;
}

bool traceClosestHit(vec3 origin,
                     vec3 dir,
                     float tMin,
                     float tMax,
                     bool flipBackface,
                     bool skipTransparentGlass,
                     uint excludeMask,
                     out HitSurface hit)
{
    uint cullMask = (excludeMask == 0u) ? 0xFFu : (0x80u | ((~excludeMask) & 0x7Fu));

    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        topLevelAS,
        gl_RayFlagsNoneEXT,
        cullMask,
        origin,
        tMin,
        dir,
        tMax);

    uint instCount = max(ubo.counts.z, 1u);

    [[dont_unroll]]
    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint instFlags = instances[min(instId, instCount - 1u)].meta.w;

            // Zero-texture fast path for BasisCurves candidates (Issue #5B-1):
            //  - Skip millimeter-range (< 1.5 cm) curve-on-mesh indirect-GI/reflection acne
            //  - Immediately confirm opaque macro curve hits (>= 1.5 cm) without BDA/texture fetches
            if ((instFlags & GPU_INST_FLAG_BASIS_CURVES) != 0u) {
                if (rayQueryGetIntersectionTEXT(rq, false) < 0.015) {
                    continue;
                }
                uint curveExcludeMask = (instFlags >> 8u) & 0xFFu;
                if (excludeMask != 0u && (curveExcludeMask & excludeMask) != 0u) {
                    continue;
                }
                if ((instFlags & GPU_INST_FLAG_NON_OPAQUE_MAT) == 0u) {
                    rayQueryConfirmIntersectionEXT(rq);
                    continue;
                }
            }

            uint geomId = rayQueryGetIntersectionGeometryIndexEXT(rq, false);
            uint primId = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
            vec2 bary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            GpuOpenPBRMaterial mat;
            bool isGlass;
            bool isBacklit;
            float effAlpha;
            float effTrans;
            uint instExcludeMask;
            evaluateCandidateSurface(instId, geomId, primId, bary,
                                     mat, isGlass, isBacklit, effAlpha, effTrans, instExcludeMask);

            if (excludeMask != 0u && (instExcludeMask & excludeMask) != 0u) {
                continue;
            }

            if (isGlass) {
                // P0-4: Lower skip threshold from 0.35 -> 0.05 so lightly tinted glass passes cleanly when requested
                if (!(skipTransparentGlass && effTrans >= 0.05)) {
                    rayQueryConfirmIntersectionEXT(rq);
                }
            } else if (isBacklit) {
                // Keep backlit skylight panels visible to bounce rays so shadeHardwareHit emits warm skylight glow!
                rayQueryConfirmIntersectionEXT(rq);
            } else if ((mat.flags.x & OPENPBR_FLAG_ALPHA_CUTOUT) != 0u ||
                       hasSceneTexture(mat.texIndices1.w) ||
                       mat.transmissionColorOpacity.a < 0.99) {
                float cutoff = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
                if (effAlpha >= cutoff) {
                    rayQueryConfirmIntersectionEXT(rq);
                }
            } else {
                rayQueryConfirmIntersectionEXT(rq);
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionTriangleEXT) {
        return false;
    }

    uint instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, true);
    uint geomId = rayQueryGetIntersectionGeometryIndexEXT(rq, true);
    uint primId = rayQueryGetIntersectionPrimitiveIndexEXT(rq, true);
    vec2 bary   = rayQueryGetIntersectionBarycentricsEXT(rq, true);
    hit.hitT      = rayQueryGetIntersectionTEXT(rq, true);
    hit.frontFace = rayQueryGetIntersectionFrontFaceEXT(rq, true);

    instId = min(instId, instCount - 1u);
    GpuInstanceData inst = instances[instId];
    uint subIdx = inst.meta.y + min(geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];

    VertexBufferBDA vBuf = VertexBufferBDA(sub.vertexBDA);
    IndexBufferBDA  iBuf = IndexBufferBDA(sub.indexBDA);

    uint i0 = iBuf.indices[sub.indexOffset + primId * 3u + 0u];
    uint i1 = iBuf.indices[sub.indexOffset + primId * 3u + 1u];
    uint i2 = iBuf.indices[sub.indexOffset + primId * 3u + 2u];

    GpuVertex v0 = vBuf.vertices[i0];
    GpuVertex v1 = vBuf.vertices[i1];
    GpuVertex v2 = vBuf.vertices[i2];

    float b0 = 1.0 - bary.x - bary.y;
    float b1 = bary.x;
    float b2 = bary.y;

    vec3 localPos = v0.posU.xyz * b0 + v1.posU.xyz * b1 + v2.posU.xyz * b2;
    vec3 localN   = v0.normalV.xyz * b0 + v1.normalV.xyz * b1 + v2.normalV.xyz * b2;
    vec2 uv       = vec2(v0.posU.w, v0.normalV.w) * b0 +
                    vec2(v1.posU.w, v1.normalV.w) * b1 +
                    vec2(v2.posU.w, v2.normalV.w) * b2;
    vec3 vColor   = v0.colorPad.rgb * b0 + v1.colorPad.rgb * b1 + v2.colorPad.rgb * b2;

    vec3 localTriN = cross(v1.posU.xyz - v0.posU.xyz, v2.posU.xyz - v0.posU.xyz);
    mat3 model3    = mat3(inst.model);
    float det3     = determinant(model3);
    // P0-4: Mirrored instances (det < 0) reverse triangle winding -> flip frontFace to match world-space outward normal!
    if (det3 < 0.0) {
        hit.frontFace = !hit.frontFace;
    }
    // P2: Guard inverse(mat3) against singular/zero-scale instances
    mat3 normalMat = (abs(det3) > 1e-12) ? transpose(inverse(model3)) : mat3(1.0);

    hit.worldPos = (inst.model * vec4(localPos, 1.0)).xyz;
    vec3 gN = normalMat * localTriN;
    float gLen = length(gN);
    vec3 fallbackN = normalMat * localN;
    float fLen = length(fallbackN);
    hit.geoNormal = (gLen > 1e-6) ? (gN / gLen) : ((fLen > 1e-6) ? (fallbackN / fLen) : vec3(0.0, 1.0, 0.0));

    hit.shadingNormal = (fLen > 1e-6) ? (fallbackN / fLen) : hit.geoNormal;

    if (flipBackface && dot(hit.geoNormal, -dir) < 0.0) {
        hit.geoNormal     = -hit.geoNormal;
        hit.shadingNormal = -hit.shadingNormal;
    }
    if (dot(hit.shadingNormal, hit.geoNormal) < 0.0) {
        hit.shadingNormal = -hit.shadingNormal;
    }

    hit.uv = uv;
    uint matCount = max(ubo.counts.y, 1u);
    hit.materialIndex = min(sub.materialIndex, matCount - 1u);
    hit.mat = materials[hit.materialIndex];
    hit.isBacklit = (hit.mat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
    hit.isCurve   = ((inst.meta.w & GPU_INST_FLAG_BASIS_CURVES) != 0u) ||
                    ((hit.mat.flags.x & GI_MAT_FLAG_BASIS_CURVES) != 0u);

    // For ribbon BasisCurves secondary RT hits (glossy workbench reflections & GI bounces),
    // replace random flat-ribbon normal with smooth Kajiya-Kay cylindrical normal facing -dir
    // using interpolated vertex curve tangent (eliminates orange pulsing reflection puddle under fur!).
    bool isRibbonHit = hit.isCurve &&
                       (max(abs(v0.colorPad.a), max(abs(v1.colorPad.a), abs(v2.colorPad.a))) > 1e-6);
    if (isRibbonHit) {
        vec3 localT = v0.tangent.xyz * b0 + v1.tangent.xyz * b1 + v2.tangent.xyz * b2;
        vec3 worldT = model3 * localT;
        float tLen  = length(worldT);
        float dLen  = length(dir);
        vec3 viewHit = (dLen > 1e-6) ? (-dir / dLen) : vec3(0.0, 1.0, 0.0);
        if (tLen > 1e-5) {
            worldT /= tLen;
            vec3 cylH = viewHit - worldT * dot(viewHit, worldT);
            float cLen = length(cylH);
            vec3 nCylH = (cLen > 1e-5) ? (cylH / cLen) : viewHit;
            hit.geoNormal     = nCylH;
            hit.shadingNormal = nCylH;
        } else {
            hit.geoNormal     = viewHit;
            hit.shadingNormal = viewHit;
        }
    }

    // Evaluate bindless / multi-UDIM textures on hit surface with per-slot channel swizzles
    vec3 hitVColMod = ((hit.mat.flags.x & GI_MAT_FLAG_USE_VERTEX_COLOR) != 0u) ? max(vColor, vec3(0.0)) : vec3(1.0);
    vec3 baseColor = max(hit.mat.baseColorWeight.rgb, vec3(0.0)) * hitVColMod;
    if (hasSceneTexture(hit.mat.texIndices0.x)) {
        baseColor *= max(sampleSceneTexture(hit.mat.texIndices0.x, uv).rgb, vec3(0.0));
    }
    hit.mat.baseColorWeight.rgb = baseColor;
    hit.albedo = baseColor * clamp(hit.mat.baseColorWeight.a, 0.0, 1.0);

    float metal = clamp(hit.mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    if (hasSceneTexture(hit.mat.texIndices0.y)) {
        float mS = clamp(extractTexChannel(sampleSceneTexture(hit.mat.texIndices0.y, uv),
                                           hit.mat.flags.x, GI_MAT_CHAN_SHIFT_METALLIC), 0.0, 1.0);
        metal = clamp(metal * mS, 0.0, 1.0);
    }
    hit.mat.baseRoughMetalSpecWeightIor.y = metal;
    hit.metalness = metal;

    float rough = clamp(hit.mat.specularColorRoughness.a, 0.02, 1.0);
    if (hasSceneTexture(hit.mat.texIndices0.z)) {
        float rS = clamp(extractTexChannel(sampleSceneTexture(hit.mat.texIndices0.z, uv),
                                           hit.mat.flags.x, GI_MAT_CHAN_SHIFT_ROUGHNESS), 0.0, 1.0);
        rough = clamp(rough * rS, 0.02, 1.0);
    }
    hit.mat.specularColorRoughness.a = rough;
    hit.roughness = rough;

    if (hasSceneTexture(hit.mat.texIndices1.y)) {
        float crS = clamp(extractTexChannel(sampleSceneTexture(hit.mat.texIndices1.y, uv),
                                            hit.mat.flags.x, GI_MAT_CHAN_SHIFT_COAT_ROUGH), 0.02, 1.0);
        hit.mat.coatRoughIorDarkAniso.x = clamp(hit.mat.coatRoughIorDarkAniso.x * crS, 0.02, 1.0);
    }

    // P0-4 / #192: Accurately evaluate hit.transWeight from transmissionTex AND opacityTex glass!
    bool hitHasOpTex    = hasSceneTexture(hit.mat.texIndices1.w);
    bool hitHasTransTex = hasSceneTexture(hit.mat.texIndices1.z);
    float hitOpVal = hitHasOpTex
                         ? clamp(extractTexChannel(sampleSceneTexture(hit.mat.texIndices1.w, uv),
                                                   hit.mat.flags.x, GI_MAT_CHAN_SHIFT_OPACITY), 0.0, 1.0)
                         : 1.0;
    float hitEffAlpha = hitOpVal * clamp(hit.mat.transmissionColorOpacity.a, 0.0, 1.0);

    float hitTransW = clamp(hit.mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    if (hitHasTransTex) {
        float tS = clamp(extractTexChannel(sampleSceneTexture(hit.mat.texIndices1.z, uv),
                                           hit.mat.flags.x, GI_MAT_CHAN_SHIFT_TRANSMISSION), 0.0, 1.0);
        hitTransW = clamp(((hitTransW > 1e-4) ? hitTransW : 1.0) * tS, 0.0, 1.0);
    }

    bool hitIsGlass = !hit.isBacklit && (
                          ((hit.mat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                          (hitTransW > 0.05));
    if (hitIsGlass && metal < 0.1) {
        bool opacityDerivedGlass = !hitHasTransTex && (hitTransW <= 0.02);
        bool roughMatteTexel = opacityDerivedGlass && (rough >= 0.45) && (hitEffAlpha >= 0.45);
        if (roughMatteTexel) {
            hitTransW = 0.0;
        } else {
            hitTransW = clamp(max(hitTransW,
                                  hitHasOpTex ? (1.0 - hitEffAlpha) : (1.0 - clamp(hit.mat.transmissionColorOpacity.a, 0.0, 1.0))),
                              0.0, 1.0);
        }
    } else if (hit.isBacklit && metal < 0.1) {
        hitTransW = (hitEffAlpha < 0.99) ? clamp(1.0 - hitEffAlpha, 0.03, 0.99) : 0.0;
    } else {
        hitTransW = 0.0;
    }
    hit.mat.specularAnisoTransWeightDepth.z = hitTransW;
    hit.transWeight = hitTransW;

    if (hasSceneTexture(hit.mat.texIndices1.x)) {
        hit.mat.emissionColorLuminance.rgb *= max(sampleSceneTexture(hit.mat.texIndices1.x, uv).rgb, vec3(0.0));
    }
    hit.emissive = sanitizeColor(evalOpenPBREmission(hit.mat, hit.shadingNormal, -dir) * OPENPBR_NIT_TO_RADIANCE);
    return true;
}

bool traceClosestHit(vec3 origin, vec3 dir, float tMin, float tMax, bool flipBackface, bool skipTransparentGlass, out HitSurface hit) {
    return traceClosestHit(origin, dir, tMin, tMax, flipBackface, skipTransparentGlass, 0u, hit);
}

bool traceClosestHit(vec3 origin, vec3 dir, float tMin, float tMax, bool flipBackface, out HitSurface hit) {
    return traceClosestHit(origin, dir, tMin, tMax, flipBackface, false, 0u, hit);
}
#endif // GI_USE_RAY_QUERY

// ============================================================================
// Environment / DomeLight Evaluation (With World-to-Local Dome Rotation!)
// ============================================================================

vec3 evalEnvironmentRadiance(vec3 dir) {
    vec3 total = vec3(0.0);
    uint lightCount = ubo.counts.x;
    for (uint i = 0u; i < lightCount; ++i) {
        GpuLight l = lights[i];
        uint lType = uint(l.positionType.w + 0.5);
        if (lType != LIGHT_TYPE_DOME) {
            continue;
        }
        // Apply exact DomeLight world-to-local rotation (P0-6)
        vec3 localDir = vec3(
            dot(l.domeRotRow0.xyz, dir),
            dot(l.domeRotRow1.xyz, dir),
            dot(l.domeRotRow2.xyz, dir));
        float ldLen = length(localDir);
        localDir = (ldLen > 1e-6) ? (localDir / ldLen) : safeNormalize(dir, vec3(0.0, 1.0, 0.0));

        int envSlot = int(floor(l.extra.y + 0.5));
        if (envSlot >= 0 && envSlot < MAX_BINDLESS_TEXTURES) {
            vec2 uv = dirToEquirectUV(localDir);
            vec3 texVal = textureLod(bindlessTextures[nonuniformEXT(envSlot)], uv, 0.0).rgb;
            total += sanitizeColor(texVal) * l.colorParam.rgb * l.directionIntensity.w;
        } else {
            total += evalStudioDomeRadiance(localDir, l.colorParam.rgb, l.directionIntensity.w);
        }
    }
    return sanitizeColor(total);
}

// ============================================================================
// Shared UsdLux Light Sample Geometry & Physical Attenuation Helpers (P0-6)
// ============================================================================

// Uniform, continuous UsdLux DistantLight solid-angle integration (zero 0.15 rad cliff!):
//   normalize == true  -> intensity is irradiance directly
//   normalize == false -> intensity is radiance, irradiance = intensity * 2*PI*(1 - cos(halfAngle))
float distantLightEffectiveIntensity(GpuLight l) {
    float effInt = l.directionIntensity.w;
    if (l.extra.x < 0.5) {
        float halfAngle = clamp(l.colorParam.w * 0.5, 1e-4, 1.5);
        float solidAngle = OPENPBR_TWO_PI * (1.0 - cos(halfAngle));
        effInt *= solidAngle;
    }
    return effInt;
}

// Deterministic (zero-RNG) analytic irradiance estimate at light center for pixel-coherent
// top-K key light partitioning (zero random missing of dominant lights like lgt_sun_area_01!)
float estimateLocalLightWeight(GpuLight l, vec3 worldPos, vec3 shadeN) {
    uint lType = uint(l.positionType.w + 0.5);
    float effInt = l.directionIntensity.w;
    if (effInt <= 0.0 || lType == LIGHT_TYPE_DOME || lType == LIGHT_TYPE_DISTANT) {
        return 0.0;
    }

    vec3 toC = l.positionType.xyz - worldPos;
    float d2 = dot(toC, toC);
    float dist = sqrt(max(d2, 1e-6));
    vec3 L = toC / dist;

    // Account for area light extent so nearby large panels don't cull prematurely at grazing angles
    float extent = 0.0;
    if (lType == LIGHT_TYPE_RECT) {
        extent = 0.5 * (l.tangentUWidth.w + l.tangentVHeight.w);
    } else if (lType == LIGHT_TYPE_CYLINDER) {
        extent = 0.5 * l.tangentUWidth.w + l.colorParam.w;
    } else {
        extent = l.colorParam.w;
    }
    float sinHorizon = clamp(extent / max(dist, 1e-4), 0.0, 1.0);
    float NdotL = clamp(dot(shadeN, L) + sinHorizon * 0.65, 0.0, 1.0);
    if (NdotL <= 1e-4) {
        return 0.0;
    }

    float geom = 0.0;
    if (lType == LIGHT_TYPE_RECT) {
        vec3 emitDir = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        bool twoSided = (l.extra.w > 0.5);
        float cosL = twoSided ? max(abs(dot(emitDir, -L)), 0.35)
                              : clamp(dot(emitDir, -L) + sinHorizon * 0.35, 0.0, 1.0);
        if (cosL <= 1e-4) return 0.0;
        float normFactor = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
        geom = (cosL * normFactor) / max(d2, 0.04);
    } else if (lType == LIGHT_TYPE_CYLINDER) {
        float r = max(l.colorParam.w, 1e-3);
        float len = max(l.tangentUWidth.w, 1e-3);
        float effArea = (l.extra.x > 0.5) ? 0.5 : (OPENPBR_PI * r * len);
        geom = (0.64 * effArea) / max(d2, r * r + 0.02);
    } else if (lType == LIGHT_TYPE_SPHERE) {
        float r = max(l.colorParam.w, 1e-3);
        uint lFlags = floatBitsToUint(l.domeRotRow1.w);
        bool treatAsPoint = (lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u;
        float areaFactor = (l.extra.x > 0.5) ? (treatAsPoint ? 1.0 : 0.25) : (OPENPBR_PI * r * r);
        geom = areaFactor / max(d2, r * r + 0.01);
    } else if (lType == LIGHT_TYPE_DISK) {
        float r = max(l.colorParam.w, 1e-3);
        float cosL = clamp(dot(safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0)), -L) + sinHorizon * 0.35, 0.0, 1.0);
        if (cosL <= 1e-4) return 0.0;
        float area = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
        geom = (cosL * area) / max(d2, 0.04);
    }

    return openpbrLuminance(l.colorParam.rgb) * effInt * geom * NdotL;
}

// Sample a single local light (Rect / true 360-deg Cylinder / Sphere / Disk) with explicit 2D sample `xi`.
bool sampleLocalLightUnshadowedXi(GpuLight l,
                                  vec3 worldPos,
                                  vec3 shadeN,
                                  float bias,
                                  vec2 xi,
                                  out vec3 outL,
                                  out float outShadowMaxT,
                                  out vec3 outIncidentIrrad)
{
    outL = vec3(0.0, 1.0, 0.0);
    outShadowMaxT = 0.0;
    outIncidentIrrad = vec3(0.0);

    uint lType = uint(l.positionType.w + 0.5);
    float effInt = l.directionIntensity.w;
    if (effInt <= 0.0 || lType == LIGHT_TYPE_DOME || lType == LIGHT_TYPE_DISTANT) {
        return false;
    }

    vec3 lightColor = l.colorParam.rgb;
    float tMin = max(bias * 0.5, 1e-5);

    if (lType == LIGHT_TYPE_RECT) {
        vec2 rectUV = clamp(xi, vec2(0.0), vec2(1.0));
        vec2 centered = rectUV - vec2(0.5);
        vec3 lightPos = l.positionType.xyz +
                        l.tangentUWidth.xyz * (centered.x * l.tangentUWidth.w) +
                        l.tangentVHeight.xyz * (centered.y * l.tangentVHeight.w);
        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        if (NdotL <= 1e-4) {
            return false;
        }
        vec3 lightEmitDir = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        bool twoSided = (l.extra.w > 0.5);
        float cosLight = twoSided ? max(abs(dot(lightEmitDir, -L)), 0.35)
                                  : dot(lightEmitDir, -L);
        if (cosLight <= 1e-4) {
            return false;
        }
        // Sample optional UsdLuxRectLight texture:file (gl.extra.y) (P0-6)
        int rectTexSlot = int(floor(l.extra.y + 0.5));
        if (rectTexSlot >= 0 && rectTexSlot < MAX_BINDLESS_TEXTURES) {
            lightColor *= sanitizeColor(textureLod(bindlessTextures[nonuniformEXT(rectTexSlot)], rectUV, 0.0).rgb);
        }
        float area = max(l.extra.z, 1e-4);
        float normFactor = (l.extra.x > 0.5) ? 1.0 : area;
        float geom = (cosLight * normFactor) / max(d2, 0.04);
        outL = L;
        outShadowMaxT = max(dist - bias * 2.5, tMin + 1e-5);
        outIncidentIrrad = lightColor * effInt * geom * NdotL;
        return true;
    } else if (lType == LIGHT_TYPE_CYLINDER) {
        // True 360-degree radial UsdLuxCylinderLight sampling (axis=tangentU, length=width, radius=param, area=2*PI*r*L)
        float radius = max(l.colorParam.w, 1e-3);
        float len    = max(l.tangentUWidth.w, 1e-3);
        vec3 axisU   = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
        uint lFlags  = floatBitsToUint(l.domeRotRow1.w);
        bool treatAsLine = (lFlags & GPU_LIGHT_FLAG_TREAT_AS_LINE) != 0u;

        // Build radial basis facing worldPos to importance-sample the visible front half-cylinder (area = PI*r*L)
        vec3 toP  = worldPos - l.positionType.xyz;
        vec3 perp = toP - axisU * dot(toP, axisU);
        float perpLen = length(perp);
        vec3 radDir = (perpLen > 1e-5) ? (perp / perpLen) : safeNormalize(l.tangentVHeight.xyz, vec3(0.0, 1.0, 0.0));
        vec3 radTan = safeNormalize(cross(axisU, radDir), vec3(0.0, 0.0, 1.0));

        float axialOffset = (xi.x - 0.5) * len;
        float phi         = (xi.y - 0.5) * OPENPBR_PI; // Front half-cylinder [-PI/2, +PI/2]
        vec3 cylN         = safeNormalize(cos(phi) * radDir + sin(phi) * radTan, radDir);
        vec3 lightPos     = l.positionType.xyz + axisU * axialOffset + (treatAsLine ? vec3(0.0) : (cylN * radius));

        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        if (NdotL <= 1e-4) {
            return false;
        }
        float cosLight = treatAsLine ? 1.0 : max(dot(cylN, -L), 0.0);
        if (cosLight <= 1e-4) {
            return false;
        }
        // Sampled area is half the cylinder (PI*r*L). When normalize=true, divide by full area (2*PI*r*L) -> 0.5!
        float sampledAreaFactor = (l.extra.x > 0.5) ? 0.5 : (OPENPBR_PI * radius * len);
        float geom = (cosLight * sampledAreaFactor) / max(d2, radius * radius + 0.01);
        outL = L;
        outShadowMaxT = max(dist - bias * 2.5, tMin + 1e-5);
        outIncidentIrrad = lightColor * effInt * geom * NdotL;
        return true;
    } else if (lType == LIGHT_TYPE_SPHERE) {
        float radius = max(l.colorParam.w, 1e-3);
        uint lFlags  = floatBitsToUint(l.domeRotRow1.w);
        bool treatAsPoint = (lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u;

        vec3 lightPos = l.positionType.xyz;
        if (!treatAsPoint) {
            vec3 toCenter = l.positionType.xyz - worldPos;
            float distC = length(toCenter);
            vec3 cDir = toCenter / max(distC, 1e-5);
            vec3 lt, lb;
            openpbrBuildONB(cDir, lt, lb);
            float r = radius * sqrt(clamp(xi.x, 0.0, 1.0));
            float phi = OPENPBR_TWO_PI * xi.y;
            lightPos = l.positionType.xyz + (lt * cos(phi) + lb * sin(phi)) * r;
        }

        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        if (NdotL <= 1e-4) {
            return false;
        }
        // P0-6: Normalized SphereLight divides projected disk (PI*r^2) by surface area (4*PI*r^2) = 0.25 / d^2!
        float areaFactor = (l.extra.x > 0.5)
                               ? (treatAsPoint ? 1.0 : 0.25)
                               : (OPENPBR_PI * radius * radius);
        float geom = areaFactor / max(d2, radius * radius + 0.01);
        outL = L;
        outShadowMaxT = max(dist - bias * 2.5, tMin + 1e-5);
        outIncidentIrrad = lightColor * effInt * geom * NdotL;
        return true;
    } else if (lType == LIGHT_TYPE_DISK) {
        float radius = max(l.colorParam.w, 1e-3);
        float r = radius * sqrt(clamp(xi.x, 0.0, 1.0));
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 lightPos = l.positionType.xyz +
                        l.tangentUWidth.xyz * (r * cos(phi)) +
                        l.tangentVHeight.xyz * (r * sin(phi));
        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        float cosLight = dot(safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0)), -L);
        if (NdotL <= 1e-4 || cosLight <= 1e-4) {
            return false;
        }
        float area = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
        float geom = (cosLight * area) / max(d2, 0.04);
        outL = L;
        outShadowMaxT = max(dist - bias * 2.5, tMin + 1e-5);
        outIncidentIrrad = lightColor * effInt * geom * NdotL;
        return true;
    }
    return false;
}

bool sampleLocalLightUnshadowed(GpuLight l,
                                vec3 worldPos,
                                vec3 shadeN,
                                float bias,
                                inout uint rng,
                                out vec3 outL,
                                out float outShadowMaxT,
                                out vec3 outIncidentIrrad)
{
    return sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, nextFloat2(rng),
                                        outL, outShadowMaxT, outIncidentIrrad);
}

// ============================================================================
// Direct UsdLux Lighting Evaluation (Zero Candidate-Miss Full-Sweep RIS, Single-Site RT!)
// ============================================================================

bool evalDistantLightSample(const GpuLight l, vec3 N, vec2 xi, bool jitterDisk,
                            out vec3 outL, out float outMaxT, out vec3 outIrrad)
{
    float dEffInt = distantLightEffectiveIntensity(l);
    if (dEffInt <= 0.0) {
        return false;
    }
    vec3 baseL = safeNormalize(-l.directionIntensity.xyz, vec3(0.0, 1.0, 0.0));
    vec3 L = baseL;
    if (jitterDisk) {
        float halfAngle = l.colorParam.w * 0.5;
        if (halfAngle > 1e-4) {
            vec3 lt, lb;
            openpbrBuildONB(baseL, lt, lb);
            float r = sqrt(xi.x) * sin(halfAngle);
            float phi = OPENPBR_TWO_PI * xi.y;
            L = normalize(baseL + lt * (r * cos(phi)) + lb * (r * sin(phi)));
        }
    }
    float NdotL = dot(N, L);
    if (NdotL <= 1e-4) {
        return false;
    }
    outL     = L;
    outMaxT  = ubo.giParams0.y;
    outIrrad = l.colorParam.rgb * dEffInt * NdotL;
    return true;
}

// Evaluates diffuse-only direct irradiance E (for Surface Cache & secondary RT bounces)
// Uses a single consolidated shadow-ray site so NVVM compiles fast with minimal register pressure.
// When deterministicOnly == true (e.g. secondary curve hits in glossy reflections), evaluates ONLY
// deterministic lights (Distant + Top-2 local key lights at light center, zero stochastic RIS roulette!).
vec3 evalDirectDiffuseIrradianceEx(vec3 worldPos, vec3 rayOrig, vec3 shadeN,
                                   float tMinShadow, bool deterministicOnly, inout uint rng) {
    vec3 irrad = vec3(0.0);
    uint lightCount = ubo.counts.x;
    if (lightCount == 0u) {
        return irrad;
    }

    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(tMinShadow, 1e-5);

    bool smallScene = (lightCount <= 6u);
    uint distIdx0   = 0xFFFFFFFFu;
    uint distIdx1   = 0xFFFFFFFFu;
    uint topIdx0    = 0xFFFFFFFFu;
    uint topIdx1    = 0xFFFFFFFFu;

    if (!smallScene) {
        float topW0 = 0.0;
        float topW1 = 0.0;
        [[dont_unroll]]
        for (uint i = 0u; i < lightCount; ++i) {
            GpuLight l = lights[i];
            uint lType = uint(l.positionType.w + 0.5);
            if (lType == LIGHT_TYPE_DOME) {
                continue;
            }
            if (lType == LIGHT_TYPE_DISTANT) {
                if (distIdx0 == 0xFFFFFFFFu) {
                    distIdx0 = i;
                } else if (distIdx1 == 0xFFFFFFFFu) {
                    distIdx1 = i;
                }
            } else if (lightCount <= 128u) {
                float estW = estimateLocalLightWeight(l, worldPos, shadeN);
                if (estW > topW0) {
                    topW1   = topW0;
                    topIdx1 = topIdx0;
                    topW0   = estW;
                    topIdx0 = i;
                } else if (estW > topW1) {
                    topW1   = estW;
                    topIdx1 = i;
                }
            }
        }
    }

    uint totalSlots = smallScene ? lightCount : 4u;
    [[dont_unroll]]
    for (uint slot = 0u; slot < totalSlots; ++slot) {
        bool  hasSample = false;
        vec3  selL      = vec3(0.0, 1.0, 0.0);
        float selMaxT   = 0.0;
        vec3  selIrrad  = vec3(0.0);
        uint  selExMask = 0u;

        if (smallScene || slot < 3u || deterministicOnly) {
            uint li = smallScene ? slot
                                 : ((slot == 0u) ? distIdx0
                                    : ((slot == 1u) ? distIdx1
                                       : ((slot == 2u) ? topIdx0 : topIdx1)));
            if (li != 0xFFFFFFFFu) {
                GpuLight l = lights[li];
                uint lType = uint(l.positionType.w + 0.5);
                if (lType == LIGHT_TYPE_DISTANT) {
                    hasSample = evalDistantLightSample(l, shadeN, vec2(0.5), false, selL, selMaxT, selIrrad);
                } else if (lType != LIGHT_TYPE_DOME) {
                    vec2 xi = deterministicOnly ? vec2(0.5) : nextFloat2(rng);
                    hasSample = sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, xi, selL, selMaxT, selIrrad);
                }
                selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
            }
        } else {
            // Slot 3: Full-sweep unbiased RIS over ALL remaining local lights (lightCount <= 128 -> 0% miss!)
            //         or 24-candidate RIS fallback for massive (> 128 light) scenes.
            bool fullSweep = (lightCount <= 128u);
            uint numSteps  = fullSweep ? lightCount : 24u;
            float wSum     = 0.0;
            float selPHat  = 0.0;

            [[dont_unroll]]
            for (uint s = 0u; s < numSteps; ++s) {
                uint idx = s;
                if (!fullSweep) {
                    rng = pcgHash(rng);
                    idx = rng % lightCount;
                } else if (idx == topIdx0 || idx == distIdx0 || idx == distIdx1) {
                    continue;
                }
                GpuLight l = lights[idx];
                vec3 L; float maxT; vec3 incIrrad;
                if (!sampleLocalLightUnshadowed(l, worldPos, shadeN, bias, rng, L, maxT, incIrrad)) {
                    continue;
                }
                float pHat = openpbrLuminance(incIrrad);
                if (pHat <= 1e-7) {
                    continue;
                }
                float w = fullSweep ? pHat : (pHat * float(lightCount));
                wSum += w;
                if (nextFloat(rng) * wSum < w) {
                    selPHat   = pHat;
                    selL      = L;
                    selMaxT   = maxT;
                    selIrrad  = incIrrad;
                    selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
                }
            }

            if (wSum > 0.0 && selPHat > 1e-7) {
                float risScale = fullSweep ? (wSum / selPHat) : (wSum / (float(numSteps) * selPHat));
                selIrrad *= risScale;
                hasSample = true;
            }
        }

        if (hasSample) {
            vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
            vis = traceShadowTransmittance(rayOrig, selL, tMin, selMaxT, selExMask);
#endif
            irrad += selIrrad * vis;
        }
    }

    return sanitizeColor(irrad);
}

vec3 evalDirectDiffuseIrradiance(vec3 worldPos, vec3 geoN, vec3 shadeN, inout uint rng) {
    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    return evalDirectDiffuseIrradianceEx(worldPos, worldPos + geoN * bias, shadeN, tMin, false, rng);
}

// Evaluates full 8-lobe OpenPBR v1.1.2 direct lighting for primary G-Buffer surface.
// Uses a single consolidated shadow-ray + OpenPBR BRDF evaluation site for fast NVVM compilation.
vec3 evalDirectOpenPBR(const GpuOpenPBRMaterial mat,
                       vec3 worldPos, vec3 geoN, vec3 N, vec3 T, vec3 B, vec3 V,
                       bool useShadows, bool isCurve, inout uint rng)
{
    vec3 Lo = vec3(0.0);
    uint lightCount = ubo.counts.x;
    if (lightCount == 0u) {
        return Lo;
    }

    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    vec3  rayOrig;
    float tMinShadow;
    vec3  shadeN = N;
    vec3  shadeT = T;
    vec3  shadeB = B;

    if (isCurve) {
        // View-aligned micro-offset + 2.5cm tuft self-shadow skip kills sub-mm ribbon-on-ribbon
        // binary shadow lottery inside fluffy tail tufts while preserving all macro body/goggles/room shadows!
        float curveBias = min(bias * 0.25, 0.0008);
        vec3 offSum = geoN + V * 0.5;
        vec3 offDir = (length(offSum) > 1e-5) ? normalize(offSum) : V;
        rayOrig    = worldPos + offDir * curveBias;
        tMinShadow = max(tMin, 0.025);

        // Smooth grazing clamp (NdotV >= 0.12) prevents Zeltner LTC fuzz / GGX spikes on end-on strands
        float rawNdotV = dot(shadeN, V);
        if (rawNdotV < 0.12) {
            shadeN = normalize(shadeN + V * (1.05 * (0.12 - max(rawNdotV, 0.0))));
            openpbrBuildONB(shadeN, shadeT, shadeB);
        }
    } else {
        rayOrig    = worldPos + geoN * bias;
        tMinShadow = tMin;
    }

    bool smallScene     = (lightCount <= 6u);
    bool unshadowedAll  = (!useShadows && !smallScene);
    uint detIndices[4]  = uint[4](0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);

    if (!smallScene && useShadows) {
        float topW0 = 0.0;
        float topW1 = 0.0;
        [[dont_unroll]]
        for (uint i = 0u; i < lightCount; ++i) {
            GpuLight l = lights[i];
            uint lType = uint(l.positionType.w + 0.5);
            if (lType == LIGHT_TYPE_DOME) {
                continue;
            }
            if (lType == LIGHT_TYPE_DISTANT) {
                if (detIndices[0] == 0xFFFFFFFFu) {
                    detIndices[0] = i;
                } else if (detIndices[1] == 0xFFFFFFFFu) {
                    detIndices[1] = i;
                }
            } else if (lightCount <= 128u) {
                float estW = estimateLocalLightWeight(l, worldPos, shadeN);
                if (estW > topW0) {
                    topW1         = topW0;
                    detIndices[3] = detIndices[2];
                    topW0         = estW;
                    detIndices[2] = i;
                } else if (estW > topW1) {
                    topW1         = estW;
                    detIndices[3] = i;
                }
            }
        }
    }

    float diffAlbProxy = max(openpbrLuminance(mat.baseColorWeight.rgb) * (1.0 - mat.baseRoughMetalSpecWeightIor.y), 0.05) * OPENPBR_INV_PI;
    float rough        = clamp(mat.specularColorRoughness.a, 0.04, 1.0);
    float specExp      = mix(96.0, 3.0, rough * rough);
    float specBoost    = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0) * (0.25 + 0.75 * mat.baseRoughMetalSpecWeightIor.y);

    // Unified slot budget:
    //  - smallScene (<= 6 lights): 4 stratified strata for RectLights, 1 sample for others
    //  - unshadowed fallback: 1 sample per light
    //  - RT multi-light (> 6): 2 distant + 2 deterministic top-key local + 2 full-sweep RIS = 6 slots (<= 5 shadow rays/px on ALab!)
    uint totalSlots = smallScene ? (lightCount * 4u) : (unshadowedAll ? lightCount : 6u);

    [[dont_unroll]]
    for (uint slot = 0u; slot < totalSlots; ++slot) {
        bool  hasSample = false;
        vec3  selL      = vec3(0.0, 1.0, 0.0);
        float selMaxT   = 0.0;
        vec3  selIrrad  = vec3(0.0);
        uint  selExMask = 0u;

        if (smallScene || unshadowedAll || slot < 4u) {
            uint li = 0xFFFFFFFFu;
            uint sub = 0u;
            if (smallScene) {
                li  = slot >> 2u;
                sub = slot & 3u;
            } else if (unshadowedAll) {
                li = slot;
            } else {
                li = detIndices[slot];
            }

            if (li != 0xFFFFFFFFu) {
                GpuLight l = lights[li];
                uint lType = uint(l.positionType.w + 0.5);
                if (smallScene && lType != LIGHT_TYPE_RECT && sub != 0u) {
                    continue;
                }
                if (lType == LIGHT_TYPE_DISTANT) {
                    vec2 xi = lowDiscrepancyXi(19u + li);
                    hasSample = evalDistantLightSample(l, shadeN, xi, true, selL, selMaxT, selIrrad);
                } else if (lType != LIGHT_TYPE_DOME) {
                    vec2 xi;
                    if (smallScene && lType == LIGHT_TYPE_RECT) {
                        xi = (vec2(float(sub & 1u), float(sub >> 1u)) + nextFloat2(rng)) * 0.5;
                    } else if (!smallScene && !unshadowedAll) {
                        xi = lowDiscrepancyXi(41u + slot * 7u);
                    } else {
                        xi = nextFloat2(rng);
                    }
                    hasSample = sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, xi, selL, selMaxT, selIrrad);
                    if (hasSample && smallScene && lType == LIGHT_TYPE_RECT) {
                        selIrrad *= 0.25;
                    }
                }
                selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
            }
        } else {
            // Slots 4..5: K=2 independent full-sweep RIS reservoirs over ALL remaining local lights (0% miss for <= 128 lights!)
            bool fullSweep = (lightCount <= 128u);
            uint numSteps  = fullSweep ? lightCount : 32u;
            float wSum     = 0.0;
            float selPHat  = 0.0;

            [[dont_unroll]]
            for (uint s = 0u; s < numSteps; ++s) {
                uint idx = s;
                if (!fullSweep) {
                    rng = pcgHash(rng);
                    idx = rng % lightCount;
                } else if (idx == detIndices[0] || idx == detIndices[1] ||
                           idx == detIndices[2] || idx == detIndices[3]) {
                    continue;
                }
                GpuLight l = lights[idx];
                vec3 L; float maxT; vec3 incIrrad;
                if (!sampleLocalLightUnshadowed(l, worldPos, shadeN, bias, rng, L, maxT, incIrrad)) {
                    continue;
                }
                vec3 H = safeNormalize(V + L, shadeN);
                float NdotH = max(dot(shadeN, H), 0.0);
                float brdfProxy = diffAlbProxy + specBoost * pow(NdotH, specExp) * 0.25;
                float pHat = openpbrLuminance(incIrrad) * max(brdfProxy, 0.02);
                if (pHat <= 1e-7) {
                    continue;
                }
                float w = fullSweep ? pHat : (pHat * float(lightCount));
                wSum += w;
                if (nextFloat(rng) * wSum < w) {
                    selPHat   = pHat;
                    selL      = L;
                    selMaxT   = maxT;
                    selIrrad  = incIrrad;
                    selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
                }
            }

            if (wSum > 0.0 && selPHat > 1e-7) {
                float risScale = fullSweep ? (wSum / (selPHat * 2.0)) : (wSum / (float(numSteps) * selPHat * 2.0));
                selIrrad *= risScale;
                hasSample = true;
            }
        }

        if (hasSample) {
            vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
            if (useShadows) {
                vis = traceShadowTransmittance(rayOrig, selL, tMinShadow, selMaxT, selExMask);
            }
#endif
            if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
                OpenPBREvalResult brdf = evalOpenPBR(mat, shadeN, shadeT, shadeB, V, selL);
                Lo += brdf.bsdf * selIrrad * vis;
            }
        }
    }

    return sanitizeColor(Lo);
}

vec3 evalDirectOpenPBR(const GpuOpenPBRMaterial mat,
                       vec3 worldPos, vec3 geoN, vec3 N, vec3 T, vec3 B, vec3 V,
                       bool useShadows, inout uint rng)
{
    return evalDirectOpenPBR(mat, worldPos, geoN, N, T, B, V, useShadows, false, rng);
}

#endif // USD_VK_GI_RT_HELPERS_GLSL
