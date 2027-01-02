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

// Cranley-Patterson rotated 2D R2 low-discrepancy sequence across frames for an explicit 2D seed
vec2 lowDiscrepancyXiKey(uvec2 id, uint salt) {
    uint h1 = pcgHash(id.x * 1973u + id.y * 9277u + salt * 26699u);
    uint h2 = pcgHash(h1 ^ 0x9E3779B9u);
    vec2 base = vec2(float(h1 & 0x00FFFFFFu), float(h2 & 0x00FFFFFFu)) * (1.0 / 16777216.0);
    return fract(base + vec2(0.7548776662, 0.5698402910) * float(ubo.counts.w & 4095u));
}

// Cranley-Patterson rotated 2D R2 low-discrepancy sequence across frames per compute invocation
vec2 lowDiscrepancyXi(uint salt) {
    return lowDiscrepancyXiKey(gl_GlobalInvocationID.xy, salt);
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
    bool hasMetalTex = hasSceneTexture(outMat.texIndices0.y);
    float opTexVal    = 1.0;
    float transTexVal = 1.0;
    float roughTexVal = 1.0;
    float metalTexVal = 1.0;
    bool opacityDerivedGlass = outIsGlass && !hasTransTex && (clamp(outMat.specularAnisoTransWeightDepth.z, 0.0, 1.0) <= 0.02);
    bool needRoughForGuard   = opacityDerivedGlass && hasRoughTex;
    bool needMetalForGuard   = outIsGlass && hasMetalTex;
    bool needUv = hasOpTex || hasTransTex || needRoughForGuard || needMetalForGuard;

    if (needUv) {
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
        if (needMetalForGuard) {
            metalTexVal = clamp(extractTexChannel(sampleSceneTexture(outMat.texIndices0.y, uv),
                                                  outMat.flags.x, GI_MAT_CHAN_SHIFT_METALLIC), 0.0, 1.0);
        }
    }

    outEffAlpha = opTexVal * clamp(outMat.transmissionColorOpacity.a, 0.0, 1.0);
    float baseTransW = clamp(outMat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    if (hasTransTex) {
        baseTransW = clamp(((baseTransW > 1e-4) ? baseTransW : 1.0) * transTexVal, 0.0, 1.0);
    }

    if (outIsGlass) {
        float candMetal = clamp(clamp(outMat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0) * metalTexVal, 0.0, 1.0);
        float candRough = clamp(outMat.specularColorRoughness.a * roughTexVal, 0.02, 1.0);
        bool roughMatteTexel = opacityDerivedGlass && (candRough >= 0.45) && (outEffAlpha >= 0.45);
        if (candMetal >= 0.1 || roughMatteTexel) {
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
    if ((hit.mat.flags.x & GI_MAT_FLAG_OPAQUE_FABRIC) != 0u && metal < 0.1) {
        rough = max(rough, clamp(hit.mat.dispersionCoatRotFabric.z, 0.45, 1.0));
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

// Analytic closest point on a local area light to reflection ray (worldPos + R * t, t >= 0)
// Used strictly for deterministic top-K specular light ranking (zero RNG, zero bias).
vec3 closestPointOnLocalLight(GpuLight l, vec3 worldPos, vec3 R) {
    uint lType = uint(l.positionType.w + 0.5);
    vec3 C = l.positionType.xyz;

    if (lType == LIGHT_TYPE_RECT) {
        vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        float denom = dot(R, emitN);
        vec3 hitP;
        if (abs(denom) > 1e-4) {
            float t = dot(C - worldPos, emitN) / denom;
            if (t > 0.0) {
                hitP = worldPos + R * t;
            } else {
                float tRay = max(dot(C - worldPos, R), 0.0);
                hitP = worldPos + R * tRay;
            }
        } else {
            float tRay = max(dot(C - worldPos, R), 0.0);
            hitP = worldPos + R * tRay;
        }
        vec3 d = hitP - C;
        float halfW = 0.5 * max(l.tangentUWidth.w, 0.0);
        float halfH = 0.5 * max(l.tangentVHeight.w, 0.0);
        float u = clamp(dot(d, l.tangentUWidth.xyz), -halfW, halfW);
        float v = clamp(dot(d, l.tangentVHeight.xyz), -halfH, halfH);
        return C + l.tangentUWidth.xyz * u + l.tangentVHeight.xyz * v;
    } else if (lType == LIGHT_TYPE_CYLINDER) {
        vec3 axisU = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
        float halfLen = 0.5 * max(l.tangentUWidth.w, 1e-3);
        float radius  = max(l.colorParam.w, 1e-3);
        uint lFlags   = floatBitsToUint(l.domeRotRow1.w);
        bool treatAsLine = (lFlags & GPU_LIGHT_FLAG_TREAT_AS_LINE) != 0u;

        vec3 w0 = worldPos - C;
        float b = dot(R, axisU);
        float d = dot(R, w0);
        float e = dot(axisU, w0);
        float denom = max(1.0 - b * b, 1e-5);
        float s = clamp((e - b * d) / denom, -halfLen, halfLen);
        float t = s * b - d;
        if (t < 0.0) {
            s = clamp(e, -halfLen, halfLen);
            t = 0.0;
        }
        vec3 segP = C + axisU * s;
        if (treatAsLine) {
            return segP;
        }
        vec3 rayP = worldPos + R * t;
        vec3 delta = rayP - segP;
        delta -= axisU * dot(delta, axisU);
        float dLen = length(delta);
        return (dLen > 1e-5) ? (segP + delta * min(radius / dLen, 1.0)) : segP;
    } else if (lType == LIGHT_TYPE_SPHERE) {
        uint lFlags = floatBitsToUint(l.domeRotRow1.w);
        bool treatAsPoint = (lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u;
        if (treatAsPoint) {
            return C;
        }
        float radius = max(l.colorParam.w, 1e-3);
        float tRay = max(dot(C - worldPos, R), 0.0);
        vec3 rayP = worldPos + R * tRay;
        vec3 delta = rayP - C;
        float dLen = length(delta);
        return (dLen > 1e-5) ? (C + delta * min(radius / dLen, 1.0)) : C;
    } else if (lType == LIGHT_TYPE_DISK) {
        vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        float denom = dot(R, emitN);
        vec3 hitP;
        if (abs(denom) > 1e-4) {
            float t = dot(C - worldPos, emitN) / denom;
            if (t > 0.0) {
                hitP = worldPos + R * t;
            } else {
                float tRay = max(dot(C - worldPos, R), 0.0);
                hitP = worldPos + R * tRay;
            }
        } else {
            float tRay = max(dot(C - worldPos, R), 0.0);
            hitP = worldPos + R * tRay;
        }
        vec3 d = hitP - C;
        vec2 uv = vec2(dot(d, l.tangentUWidth.xyz), dot(d, l.tangentVHeight.xyz));
        float uvLen = length(uv);
        float radius = max(l.colorParam.w, 1e-3);
        if (uvLen > radius) {
            uv *= radius / uvLen;
        }
        return C + l.tangentUWidth.xyz * uv.x + l.tangentVHeight.xyz * uv.y;
    }
    return C;
}

// Bounded multi-lobe GGX + Clearcoat + Fresnel + Diffuse BRDF proxy for RIS & specular light ranking.
// Uses roughness floor (>= 0.12) so narrow highlights attract proper sampling mass without starving fill lights.
float evalDirectBrdfProxy(const GpuOpenPBRMaterial mat, vec3 shadeN, vec3 V, vec3 L,
                          float effSpecRough, float coatRough)
{
    float NdotV = max(dot(shadeN, V), 0.08);
    float NdotL = max(dot(shadeN, L), 0.05);
    vec3  H     = safeNormalize(V + L, shadeN);
    float NdotH = max(dot(shadeN, H), 0.0);
    float VdotH = clamp(dot(V, H), 0.0, 1.0);

    float baseW  = clamp(mat.baseColorWeight.a, 0.0, 1.0);
    float metal  = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    float specW  = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0);
    float specIor = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    float coatW  = clamp(mat.coatColorWeight.a, 0.0, 1.0);
    float coatIor = max(mat.coatRoughIorDarkAniso.y, 1.0);

    float baseLum = openpbrLuminance(max(mat.baseColorWeight.rgb, vec3(0.0))) * baseW;
    float diffProxy = (1.0 - metal) * max(baseLum, 0.04) * OPENPBR_INV_PI;

    float f5 = openpbrPow5(1.0 - VdotH);
    float specProxy = 0.0;
    if (specW > 1e-3) {
        float rP = max(effSpecRough, 0.12);
        float a  = rP * rP;
        float a2 = a * a;
        float d  = NdotH * NdotH * (a2 - 1.0) + 1.0;
        float D  = a2 / max(OPENPBR_PI * d * d, 1e-5);
        float f0Diel = openpbrIorToF0(specIor);
        float f0Met  = clamp(baseLum, 0.04, 1.0);
        float F = mix(mix(f0Diel, 1.0, f5), mix(f0Met, 1.0, f5), metal);
        specProxy = specW * F * D / max(4.0 * max(NdotV, 0.12) * max(NdotL, 0.12), 0.08);
    }

    float coatProxy = 0.0;
    if (coatW > 1e-3) {
        float crP = max(coatRough, 0.12);
        float ca  = crP * crP;
        float ca2 = ca * ca;
        float cd  = NdotH * NdotH * (ca2 - 1.0) + 1.0;
        float Dc  = ca2 / max(OPENPBR_PI * cd * cd, 1e-5);
        float Fc  = mix(openpbrIorToF0(coatIor), 1.0, f5);
        coatProxy = coatW * Fc * Dc / max(4.0 * max(NdotV, 0.12) * max(NdotL, 0.12), 0.08);
    }

    return max(diffProxy + specProxy + coatProxy, 0.015);
}

// Zero-RNG specular light weight using closest point on light shape to reflection ray R
float estimateLocalLightSpecWeight(GpuLight l, const GpuOpenPBRMaterial mat,
                                   vec3 worldPos, vec3 shadeN, vec3 V, vec3 R,
                                   float effSpecRough, float coatRough)
{
    uint lType = uint(l.positionType.w + 0.5);
    float effInt = l.directionIntensity.w;
    if (effInt <= 0.0 || lType == LIGHT_TYPE_DOME || lType == LIGHT_TYPE_DISTANT) {
        return 0.0;
    }

    vec3 pClosest = closestPointOnLocalLight(l, worldPos, R);
    vec3 toL = pClosest - worldPos;
    float d2 = dot(toL, toL);
    float dist = sqrt(max(d2, 1e-6));
    vec3 L = toL / dist;
    float NdotL = dot(shadeN, L);
    if (NdotL <= 1e-4) {
        return 0.0;
    }

    float geom = 0.0;
    if (lType == LIGHT_TYPE_RECT) {
        vec3 emitDir = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        bool twoSided = (l.extra.w > 0.5);
        float cosL = twoSided ? max(abs(dot(emitDir, -L)), 0.35) : dot(emitDir, -L);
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
        float cosL = dot(safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0)), -L);
        if (cosL <= 1e-4) return 0.0;
        float area = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
        geom = (cosL * area) / max(d2, 0.04);
    }

    float brdfProxy = evalDirectBrdfProxy(mat, shadeN, V, L, effSpecRough, coatRough);
    return openpbrLuminance(l.colorParam.rgb) * effInt * geom * NdotL * brdfProxy;
}

// Exact solid-angle PDF of sampleLocalLightUnshadowedXi for unbiased Veach balance-heuristic VNDF-MIS.
// Returns 0.0 if the light is a point/line singularity or viewer is inside its bounding primitive (disables MIS cleanly).
float localLightAreaPdfOmega(GpuLight l, vec3 worldPos, vec3 L, float hitDist, vec3 hitNormalOrDiskDir) {
    uint lType = uint(l.positionType.w + 0.5);
    float d2 = hitDist * hitDist;
    if (lType == LIGHT_TYPE_RECT) {
        float area = max(l.extra.z, 1e-4);
        bool twoSided = (l.extra.w > 0.5);
        float geomCos = twoSided ? abs(dot(hitNormalOrDiskDir, -L)) : dot(hitNormalOrDiskDir, -L);
        if (geomCos <= 1e-4) return 0.0;
        return d2 / max(area * geomCos, 1e-6);
    } else if (lType == LIGHT_TYPE_DISK) {
        float r = max(l.colorParam.w, 1e-3);
        float geomArea = OPENPBR_PI * r * r;
        float geomCos = dot(hitNormalOrDiskDir, -L);
        if (geomCos <= 1e-4) return 0.0;
        return d2 / max(geomArea * geomCos, 1e-6);
    } else if (lType == LIGHT_TYPE_SPHERE) {
        uint lFlags = floatBitsToUint(l.domeRotRow1.w);
        if ((lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u) return 0.0;
        float r = max(l.colorParam.w, 1e-3);
        float distC = length(l.positionType.xyz - worldPos);
        if (distC <= r * 1.05) return 0.0;
        float cosDisk = dot(hitNormalOrDiskDir, L);
        if (cosDisk <= 1e-3) return 0.0;
        return d2 / max(OPENPBR_PI * r * r * cosDisk, 1e-6);
    } else if (lType == LIGHT_TYPE_CYLINDER) {
        uint lFlags = floatBitsToUint(l.domeRotRow1.w);
        if ((lFlags & GPU_LIGHT_FLAG_TREAT_AS_LINE) != 0u) return 0.0;
        float r = max(l.colorParam.w, 1e-3);
        float len = max(l.tangentUWidth.w, 1e-3);
        vec3 axisU = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
        vec3 toP = worldPos - l.positionType.xyz;
        vec3 perp = toP - axisU * dot(toP, axisU);
        if (dot(perp, perp) <= r * r * 1.05) return 0.0;
        float cosLight = dot(hitNormalOrDiskDir, -L);
        if (cosLight <= 1e-4) return 0.0;
        return d2 / max(OPENPBR_PI * r * len * cosLight, 1e-6);
    }
    return 0.0;
}

// Analytical ray intersection against a single local area light matching sampleLocalLightUnshadowedXi 1-to-1!
bool intersectLocalLightForMIS(GpuLight l, vec3 worldPos, vec3 L, float bias,
                               out float outHitDist, out float outShadowMaxT,
                               out vec3 outIncidentRadiance, out float outAreaPdfOmega)
{
    outHitDist = 0.0;
    outShadowMaxT = 0.0;
    outIncidentRadiance = vec3(0.0);
    outAreaPdfOmega = 0.0;

    uint lType = uint(l.positionType.w + 0.5);
    float effInt = l.directionIntensity.w;
    if (effInt <= 0.0 || lType == LIGHT_TYPE_DOME || lType == LIGHT_TYPE_DISTANT) {
        return false;
    }

    float tMin = max(bias * 0.5, 1e-5);
    vec3 lightColor = l.colorParam.rgb;

    if (lType == LIGHT_TYPE_RECT) {
        vec3 emitDir = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        bool twoSided = (l.extra.w > 0.5);
        float rawDot = dot(emitDir, -L);
        float geomCos = twoSided ? abs(rawDot) : rawDot;
        if (geomCos <= 1e-4) return false;
        float denom = dot(L, emitDir);
        if (abs(denom) <= 1e-5) return false;
        float t = dot(l.positionType.xyz - worldPos, emitDir) / denom;
        if (t <= tMin) return false;

        vec3 hitP = worldPos + L * t;
        vec3 d = hitP - l.positionType.xyz;
        float w = max(l.tangentUWidth.w, 1e-5);
        float h = max(l.tangentVHeight.w, 1e-5);
        float u = dot(d, l.tangentUWidth.xyz) / w + 0.5;
        float v = dot(d, l.tangentVHeight.xyz) / h + 0.5;
        if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) return false;

        int rectTexSlot = int(floor(l.extra.y + 0.5));
        if (rectTexSlot >= 0 && rectTexSlot < MAX_BINDLESS_TEXTURES) {
            lightColor *= sanitizeColor(textureLod(bindlessTextures[nonuniformEXT(rectTexSlot)], vec2(u, v), 0.0).rgb);
        }
        float cosLight = twoSided ? max(geomCos, 0.35) : geomCos;
        float area = max(l.extra.z, 1e-4);
        float normFactor = (l.extra.x > 0.5) ? 1.0 : area;
        float d2 = t * t;
        outHitDist = t;
        outShadowMaxT = max(t - bias * 2.5, tMin + 1e-5);
        outAreaPdfOmega = d2 / max(area * geomCos, 1e-6);
        outIncidentRadiance = lightColor * effInt * (normFactor / area) * (cosLight / geomCos) * (d2 / max(d2, 0.04));
        return true;
    } else if (lType == LIGHT_TYPE_DISK) {
        vec3 emitDir = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        float geomCos = dot(emitDir, -L);
        if (geomCos <= 1e-4) return false;
        float denom = dot(L, emitDir);
        if (abs(denom) <= 1e-5) return false;
        float t = dot(l.positionType.xyz - worldPos, emitDir) / denom;
        if (t <= tMin) return false;

        vec3 hitP = worldPos + L * t;
        vec3 d = hitP - l.positionType.xyz;
        float u = dot(d, l.tangentUWidth.xyz);
        float v = dot(d, l.tangentVHeight.xyz);
        float radius = max(l.colorParam.w, 1e-3);
        if (u * u + v * v > radius * radius) return false;

        float geomArea = OPENPBR_PI * radius * radius;
        float areaFactor = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
        float d2 = t * t;
        outHitDist = t;
        outShadowMaxT = max(t - bias * 2.5, tMin + 1e-5);
        outAreaPdfOmega = d2 / max(geomArea * geomCos, 1e-6);
        outIncidentRadiance = lightColor * effInt * (areaFactor / geomArea) * (d2 / max(d2, 0.04));
        return true;
    } else if (lType == LIGHT_TYPE_SPHERE) {
        uint lFlags = floatBitsToUint(l.domeRotRow1.w);
        if ((lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u) return false;
        float radius = max(l.colorParam.w, 1e-3);
        vec3 toCenter = l.positionType.xyz - worldPos;
        float distC = length(toCenter);
        if (distC <= radius * 1.05) return false;
        vec3 cDir = toCenter / distC;
        float cosDisk = dot(cDir, L);
        if (cosDisk <= 1e-3) return false;
        float t = distC / cosDisk;
        if (t <= tMin) return false;

        vec3 hitP = worldPos + L * t;
        vec3 delta = hitP - l.positionType.xyz;
        if (dot(delta, delta) > radius * radius) return false;

        float geomArea = OPENPBR_PI * radius * radius;
        float areaFactor = (l.extra.x > 0.5) ? 0.25 : geomArea;
        float d2 = t * t;
        outHitDist = t;
        outShadowMaxT = max(t - bias * 2.5, tMin + 1e-5);
        outAreaPdfOmega = d2 / max(geomArea * cosDisk, 1e-6);
        outIncidentRadiance = lightColor * effInt * (areaFactor / max(geomArea * cosDisk, 1e-6)) *
                              (d2 / max(d2, radius * radius + 0.01));
        return true;
    } else if (lType == LIGHT_TYPE_CYLINDER) {
        uint lFlags = floatBitsToUint(l.domeRotRow1.w);
        if ((lFlags & GPU_LIGHT_FLAG_TREAT_AS_LINE) != 0u) return false;
        float radius = max(l.colorParam.w, 1e-3);
        float len    = max(l.tangentUWidth.w, 1e-3);
        vec3 axisU   = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
        vec3 toP     = worldPos - l.positionType.xyz;
        vec3 oPerp   = toP - axisU * dot(toP, axisU);
        float oPerp2 = dot(oPerp, oPerp);
        if (oPerp2 <= radius * radius * 1.05) return false;

        vec3 dPerp = L - axisU * dot(L, axisU);
        float a = dot(dPerp, dPerp);
        if (a <= 1e-7) return false;
        float b = dot(oPerp, dPerp);
        float c = oPerp2 - radius * radius;
        float disc = b * b - a * c;
        if (disc <= 0.0) return false;
        float t = (-b - sqrt(disc)) / a;
        if (t <= tMin) return false;

        vec3 hitP = worldPos + L * t;
        vec3 rel = hitP - l.positionType.xyz;
        float axial = dot(rel, axisU);
        if (abs(axial) > 0.5 * len) return false;

        vec3 radDir = oPerp * inversesqrt(oPerp2);
        vec3 cylN   = safeNormalize(rel - axisU * axial, radDir);
        if (dot(cylN, radDir) < 0.0) return false; // Must match front half-cylinder sampled by sampleLocalLightUnshadowedXi
        float cosLight = dot(cylN, -L);
        if (cosLight <= 1e-4) return false;

        float halfArea = OPENPBR_PI * radius * len;
        float sampledAreaFactor = (l.extra.x > 0.5) ? 0.5 : halfArea;
        float d2 = t * t;
        outHitDist = t;
        outShadowMaxT = max(t - bias * 2.5, tMin + 1e-5);
        outAreaPdfOmega = d2 / max(halfArea * cosLight, 1e-6);
        outIncidentRadiance = lightColor * effInt * (sampledAreaFactor / halfArea) *
                              (d2 / max(d2, radius * radius + 0.01));
        return true;
    }
    return false;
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
// Packs up to 4 deterministic top-K lights (distant + top local) into slots 0..3, and runs
// unbiased 2-stratum antithetic QMC systematic CDF sampling over all remaining local lights
// in slots 4..5 when !deterministicOnly (cuts Surface Cache & bounce RIS variance ~5x!).
vec3 evalDirectDiffuseIrradianceKeyed(vec3 worldPos, vec3 rayOrig, vec3 shadeN,
                                      float tMinShadow, bool deterministicOnly, uvec2 qmcId, inout uint rng) {
    vec3 irrad = vec3(0.0);
    uint lightCount = ubo.counts.x;
    if (lightCount == 0u) {
        return irrad;
    }

    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(tMinShadow, 1e-5);

    bool smallScene = (lightCount <= 6u);
    bool fullSweep  = (lightCount <= 128u);
    uint detSlots[4] = uint[4](0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);

    uint  risIdx[2] = uint[2](0xFFFFFFFFu, 0xFFFFFFFFu);
    float risW[2]   = float[2](0.0, 0.0);
    float wRemSum   = 0.0;

    if (!smallScene) {
        uint distIdx0 = 0xFFFFFFFFu;
        uint distIdx1 = 0xFFFFFFFFu;
        uint topIdx0  = 0xFFFFFFFFu;
        uint topIdx1  = 0xFFFFFFFFu;
        uint topIdx2  = 0xFFFFFFFFu;
        uint topIdx3  = 0xFFFFFFFFu;
        float topW0 = 0.0, topW1 = 0.0, topW2 = 0.0, topW3 = 0.0;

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
            } else if (fullSweep) {
                float estW = estimateLocalLightWeight(l, worldPos, shadeN);
                if (estW > topW0) {
                    topW3 = topW2; topIdx3 = topIdx2;
                    topW2 = topW1; topIdx2 = topIdx1;
                    topW1 = topW0; topIdx1 = topIdx0;
                    topW0 = estW;  topIdx0 = i;
                } else if (estW > topW1) {
                    topW3 = topW2; topIdx3 = topIdx2;
                    topW2 = topW1; topIdx2 = topIdx1;
                    topW1 = estW;  topIdx1 = i;
                } else if (estW > topW2) {
                    topW3 = topW2; topIdx3 = topIdx2;
                    topW2 = estW;  topIdx2 = i;
                } else if (estW > topW3) {
                    topW3 = estW;  topIdx3 = i;
                }
            }
        }

        // Pack up to 4 unique deterministic slots without leaving empty distant slots
        uint dCount = 0u;
        uint cand[6] = uint[6](distIdx0, distIdx1, topIdx0, topIdx1, topIdx2, topIdx3);
        for (uint c = 0u; c < 6u && dCount < 4u; ++c) {
            uint ci = cand[c];
            if (ci != 0xFFFFFFFFu) {
                detSlots[dCount++] = ci;
            }
        }

        // Unbiased 2-stratum antithetic QMC systematic CDF over ALL remaining local lights
        if (!deterministicOnly && fullSweep) {
            [[dont_unroll]]
            for (uint i = 0u; i < lightCount; ++i) {
                if (i == detSlots[0] || i == detSlots[1] || i == detSlots[2] || i == detSlots[3]) {
                    continue;
                }
                wRemSum += estimateLocalLightWeight(lights[i], worldPos, shadeN);
            }

            if (wRemSum > 1e-7) {
                float uBase = lowDiscrepancyXiKey(qmcId, 149u).x;
                float t0 = (uBase * 0.5) * wRemSum;
                float t1 = (uBase * 0.5 + 0.5) * wRemSum;
                float cdf = 0.0;
                [[dont_unroll]]
                for (uint i = 0u; i < lightCount; ++i) {
                    if (i == detSlots[0] || i == detSlots[1] || i == detSlots[2] || i == detSlots[3]) {
                        continue;
                    }
                    float estW = estimateLocalLightWeight(lights[i], worldPos, shadeN);
                    if (estW <= 1e-7) {
                        continue;
                    }
                    cdf += estW;
                    if (risIdx[0] == 0xFFFFFFFFu && cdf >= t0) {
                        risIdx[0] = i;
                        risW[0]   = estW;
                    }
                    if (risIdx[1] == 0xFFFFFFFFu && cdf >= t1) {
                        risIdx[1] = i;
                        risW[1]   = estW;
                        if (risIdx[0] != 0xFFFFFFFFu) {
                            break;
                        }
                    }
                }
            }
        }
    }

    uint totalSlots = smallScene ? lightCount : (deterministicOnly ? 4u : (fullSweep ? 6u : 5u));
    [[dont_unroll]]
    for (uint slot = 0u; slot < totalSlots; ++slot) {
        bool  hasSample = false;
        vec3  selL      = vec3(0.0, 1.0, 0.0);
        float selMaxT   = 0.0;
        vec3  selIrrad  = vec3(0.0);
        uint  selExMask = 0u;

        if (smallScene || slot < 4u) {
            uint li = smallScene ? slot : detSlots[slot];
            if (li != 0xFFFFFFFFu) {
                GpuLight l = lights[li];
                uint lType = uint(l.positionType.w + 0.5);
                if (lType == LIGHT_TYPE_DISTANT) {
                    hasSample = evalDistantLightSample(l, shadeN, vec2(0.5), false, selL, selMaxT, selIrrad);
                } else if (lType != LIGHT_TYPE_DOME) {
                    vec2 xi = deterministicOnly ? vec2(0.5) : lowDiscrepancyXiKey(qmcId, 163u + slot * 7u);
                    hasSample = sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, xi, selL, selMaxT, selIrrad);
                }
                selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
            }
        } else if (fullSweep) {
            // Slots 4..5: Antithetic 2-stratum QMC CDF samples (exact Horvitz-Thompson weight 0.5 * wRemSum / risW)
            uint k = slot - 4u;
            uint li = risIdx[k];
            if (li != 0xFFFFFFFFu && risW[k] > 1e-7 && wRemSum > 1e-7) {
                GpuLight l = lights[li];
                vec2 xi = lowDiscrepancyXiKey(qmcId, 191u + k * 13u);
                if (sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, xi, selL, selMaxT, selIrrad)) {
                    selIrrad *= (0.5 * wRemSum) / risW[k];
                    selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
                    hasSample = true;
                }
            }
        } else {
            // > 128 light fallback: 24-candidate RIS reservoir
            float wSum    = 0.0;
            float selPHat = 0.0;
            [[dont_unroll]]
            for (uint s = 0u; s < 24u; ++s) {
                rng = pcgHash(rng);
                uint idx = rng % lightCount;
                GpuLight l = lights[idx];
                vec3 L; float maxT; vec3 incIrrad;
                if (!sampleLocalLightUnshadowed(l, worldPos, shadeN, bias, rng, L, maxT, incIrrad)) {
                    continue;
                }
                float pHat = openpbrLuminance(incIrrad);
                if (pHat <= 1e-7) {
                    continue;
                }
                float w = pHat * float(lightCount);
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
                selIrrad *= wSum / (24.0 * selPHat);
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

vec3 evalDirectDiffuseIrradianceEx(vec3 worldPos, vec3 rayOrig, vec3 shadeN,
                                   float tMinShadow, bool deterministicOnly, inout uint rng) {
    return evalDirectDiffuseIrradianceKeyed(worldPos, rayOrig, shadeN, tMinShadow, deterministicOnly,
                                            gl_GlobalInvocationID.xy, rng);
}

vec3 evalDirectDiffuseIrradiance(vec3 worldPos, vec3 geoN, vec3 shadeN, inout uint rng) {
    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    return evalDirectDiffuseIrradianceEx(worldPos, worldPos + geoN * bias, shadeN, tMin, false, rng);
}

// Helper: combined GGX Specular + Clearcoat VNDF reflection PDF for unbiased balance-heuristic MIS
float evalSpecCoatVndfPdf(vec3 shadeN, vec3 shadeT, vec3 shadeB,
                          vec3 specT, vec3 specB, vec3 V, vec3 L,
                          vec2 specAlpha, vec2 coatAlpha, float pCoat)
{
    float NdotV = dot(shadeN, V);
    float NdotL = dot(shadeN, L);
    if (NdotV <= OPENPBR_EPS || NdotL <= OPENPBR_EPS) {
        return 0.0;
    }
    vec3 H = safeNormalize(V + L, shadeN);
    float specPdf = 0.0;
    if (pCoat < 0.9999) {
        vec3 Vspec = openpbrToLocal(V, specT, specB, shadeN);
        vec3 Hspec = openpbrToLocal(H, specT, specB, shadeN);
        float Dspec = openpbrGgxD(Hspec, specAlpha);
        float G1V   = openpbrGgxG1(Vspec, specAlpha);
        specPdf = Dspec * G1V / max(4.0 * NdotV, 1e-4);
    }
    float coatPdf = 0.0;
    if (pCoat > 0.0001) {
        vec3 Vcoat = openpbrToLocal(V, shadeT, shadeB, shadeN);
        vec3 Hcoat = openpbrToLocal(H, shadeT, shadeB, shadeN);
        float Dcoat = openpbrGgxD(Hcoat, coatAlpha);
        float G1Vc  = openpbrGgxG1(Vcoat, coatAlpha);
        coatPdf = Dcoat * G1Vc / max(4.0 * NdotV, 1e-4);
    }
    return mix(specPdf, coatPdf, pCoat);
}

// Evaluates full 8-lobe OpenPBR v1.1.2 direct lighting for primary G-Buffer surface.
// Features specular+diffuse top-K deduplicated deterministic partitioning, single-sweep fused K=2
// multi-lobe GGX+Coat+Fresnel RIS, and unbiased Veach balance-heuristic VNDF-MIS for glossy/coated
// surfaces — all sharing ONE shadow-ray + ONE OpenPBR BRDF evaluation site for fast NVVM compile!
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

    float metalness     = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    float specWeight    = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0);
    float specIor       = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    float specRough     = clamp(mat.specularColorRoughness.a, 0.02, 1.0);
    float specAniso     = clamp(mat.specularAnisoTransWeightDepth.x, 0.0, 1.0);
    float specRot       = mat.specularAnisoTransWeightDepth.y;
    float coatWeight    = clamp(mat.coatColorWeight.a, 0.0, 1.0);
    float coatRough     = clamp(mat.coatRoughIorDarkAniso.x, 0.02, 1.0);
    float coatIor       = max(mat.coatRoughIorDarkAniso.y, 1.0);
    float coatAniso     = clamp(mat.coatRoughIorDarkAniso.w, 0.0, 1.0);
    float effSpecRough  = openpbrCoatEffectiveRoughness(specRough, coatRough, coatWeight);

    bool smallScene    = (lightCount <= 6u);
    bool unshadowedAll = (!useShadows && !smallScene);
    bool fullSweep     = (lightCount <= 128u);

    // Precompute VNDF-MIS parameters for glossy / coated non-curve surfaces on multi-light RT scenes
    vec3 specT = shadeT;
    vec3 specB = shadeB;
    openpbrRotateTangentFrame(shadeN, specT, specB, specRot);
    vec2 specAlpha = openpbrAnisotropyAlpha(effSpecRough, specAniso);
    vec2 coatAlpha = openpbrAnisotropyAlpha(coatRough, coatAniso);
    float etaS     = openpbrComputeEffectiveEtaS(specIor, coatIor, coatWeight, specWeight);
    float wSpecMis = specWeight * mix(openpbrIorToF0(etaS), 1.0, metalness);
    float wCoatMis = coatWeight * openpbrIorToF0(coatIor) * 2.0;
    float wMisSum  = wSpecMis + wCoatMis;
    float pCoatMis = (wMisSum > 1e-5) ? (wCoatMis / wMisSum) : 0.0;
    bool enableVndfMis = useShadows && !smallScene && fullSweep && !isCurve &&
                         (wMisSum > 1e-4) && (effSpecRough < 0.35 || (coatWeight > 0.15 && coatRough < 0.30));

    // Deterministic top-4 partitioning (distant + top specular + top diffuse, deduplicated)
    uint detIndices[4] = uint[4](0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);

    // Unbiased 2-stratum antithetic QMC systematic CDF over ALL remaining local lights (fullSweep)
    // or single-reservoir 32-candidate fallback (> 128 lights)
    uint  cdfIdx[2] = uint[2](0xFFFFFFFFu, 0xFFFFFFFFu);
    float cdfW[2]   = float[2](0.0, 0.0);
    float wRemSum   = 0.0;

    vec3  risL      = vec3(0.0, 1.0, 0.0);
    float risMaxT   = 0.0;
    vec3  risIrrad  = vec3(0.0);
    uint  risExMask = 0u;
    bool  risValid  = false;

    if (!smallScene && useShadows) {
        uint distIdx0 = 0xFFFFFFFFu;
        uint distIdx1 = 0xFFFFFFFFu;
        uint diffIdx0 = 0xFFFFFFFFu;
        uint diffIdx1 = 0xFFFFFFFFu;
        uint diffIdx2 = 0xFFFFFFFFu;
        uint specIdx0 = 0xFFFFFFFFu;
        uint specIdx1 = 0xFFFFFFFFu;
        uint specIdx2 = 0xFFFFFFFFu;
        float diffW0 = 0.0, diffW1 = 0.0, diffW2 = 0.0;
        float specW0 = 0.0, specW1 = 0.0, specW2 = 0.0;

        bool rankSpec = fullSweep && !isCurve && (effSpecRough < 0.50 || coatWeight > 0.10);
        vec3 reflR    = reflect(-V, shadeN);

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
            } else if (fullSweep) {
                float dW = estimateLocalLightWeight(l, worldPos, shadeN);
                if (dW > diffW0) {
                    diffW2 = diffW1; diffIdx2 = diffIdx1;
                    diffW1 = diffW0; diffIdx1 = diffIdx0;
                    diffW0 = dW;     diffIdx0 = i;
                } else if (dW > diffW1) {
                    diffW2 = diffW1; diffIdx2 = diffIdx1;
                    diffW1 = dW;     diffIdx1 = i;
                } else if (dW > diffW2) {
                    diffW2 = dW;     diffIdx2 = i;
                }
                if (rankSpec) {
                    float sW = estimateLocalLightSpecWeight(l, mat, worldPos, shadeN, V, reflR,
                                                            effSpecRough, coatRough);
                    if (sW > specW0) {
                        specW2 = specW1; specIdx2 = specIdx1;
                        specW1 = specW0; specIdx1 = specIdx0;
                        specW0 = sW;     specIdx0 = i;
                    } else if (sW > specW1) {
                        specW2 = specW1; specIdx2 = specIdx1;
                        specW1 = sW;     specIdx1 = i;
                    } else if (sW > specW2) {
                        specW2 = sW;     specIdx2 = i;
                    }
                }
            }
        }

        // Pack up to 4 unique deterministic slots: Distant(s) -> Top Specular -> Top Diffuse
        uint dCnt = 0u;
        uint cand[8] = uint[8](distIdx0, distIdx1, specIdx0, diffIdx0, specIdx1, diffIdx1, specIdx2, diffIdx2);
        for (uint c = 0u; c < 8u && dCnt < 4u; ++c) {
            uint ci = cand[c];
            if (ci == 0xFFFFFFFFu) continue;
            bool dup = false;
            for (uint k = 0u; k < dCnt; ++k) {
                if (detIndices[k] == ci) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                detIndices[dCnt++] = ci;
            }
        }

        if (fullSweep) {
            // Exact unbiased 2-stratum antithetic QMC systematic CDF over ALL remaining local lights:
            // eliminates white-noise RIS variance while keeping real-time RTX 3080 ray budgets tight!
            [[dont_unroll]]
            for (uint i = 0u; i < lightCount; ++i) {
                if (i == detIndices[0] || i == detIndices[1] || i == detIndices[2] || i == detIndices[3]) {
                    continue;
                }
                GpuLight l = lights[i];
                float dW = estimateLocalLightWeight(l, worldPos, shadeN);
                float sW = (rankSpec && dW > 1e-7)
                               ? estimateLocalLightSpecWeight(l, mat, worldPos, shadeN, V, reflR,
                                                              effSpecRough, coatRough)
                               : 0.0;
                float w = rankSpec ? (dW * 0.25 + sW) : dW;
                wRemSum += w;
            }

            if (wRemSum > 1e-7) {
                float uBase = lowDiscrepancyXi(211u).x * 0.5;
                float t0 = uBase * wRemSum;
                float t1 = (uBase + 0.5) * wRemSum;
                float cdf = 0.0;
                [[dont_unroll]]
                for (uint i = 0u; i < lightCount; ++i) {
                    if (i == detIndices[0] || i == detIndices[1] || i == detIndices[2] || i == detIndices[3]) {
                        continue;
                    }
                    GpuLight l = lights[i];
                    float dW = estimateLocalLightWeight(l, worldPos, shadeN);
                    if (dW <= 1e-7) {
                        continue;
                    }
                    float sW = rankSpec
                                   ? estimateLocalLightSpecWeight(l, mat, worldPos, shadeN, V, reflR,
                                                                  effSpecRough, coatRough)
                                   : 0.0;
                    float w = rankSpec ? (dW * 0.25 + sW) : dW;
                    if (w <= 1e-7) {
                        continue;
                    }
                    cdf += w;
                    if (cdfIdx[0] == 0xFFFFFFFFu && cdf >= t0) {
                        cdfIdx[0] = i; cdfW[0] = w;
                    }
                    if (cdfIdx[1] == 0xFFFFFFFFu && cdf >= t1) {
                        cdfIdx[1] = i; cdfW[1] = w;
                        break;
                    }
                }
            }
        } else {
            // > 128 light fallback: 32-candidate multi-lobe RIS reservoir
            float wSum    = 0.0;
            float selPHat = 0.0;
            [[dont_unroll]]
            for (uint s = 0u; s < 32u; ++s) {
                rng = pcgHash(rng);
                uint idx = rng % lightCount;
                GpuLight l = lights[idx];
                vec3 L; float maxT; vec3 incIrrad;
                if (!sampleLocalLightUnshadowed(l, worldPos, shadeN, bias, rng, L, maxT, incIrrad)) {
                    continue;
                }
                float brdfProxy = evalDirectBrdfProxy(mat, shadeN, V, L, effSpecRough, coatRough);
                float pHat = openpbrLuminance(incIrrad) * brdfProxy;
                if (pHat <= 1e-7) {
                    continue;
                }
                float w = pHat * float(lightCount);
                wSum += w;
                if (nextFloat(rng) * wSum < w) {
                    selPHat   = pHat;
                    risL      = L;
                    risMaxT   = maxT;
                    risIrrad  = incIrrad;
                    risExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
                    risValid  = true;
                }
            }
            if (wSum > 0.0 && risValid && selPHat > 1e-7) {
                risIrrad *= (wSum / (32.0 * selPHat));
            } else {
                risValid = false;
            }
        }
    }

    // Unified slot budget:
    //  - smallScene (<= 6 lights): 4 stratified strata for RectLights, 1 sample for others
    //  - unshadowed fallback (--no-rt): 1 QMC sample per light
    //  - RT multi-light (> 6, <= 128): 4 deterministic top-K + 2 antithetic QMC CDF + optional slot 6 VNDF-MIS
    //  - RT huge (> 128): 4 det + 1 RIS
    uint totalSlots = smallScene ? (lightCount * 4u)
                                 : (unshadowedAll ? lightCount
                                                  : (fullSweep ? (enableVndfMis ? 7u : 6u) : 5u));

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
                        xi = (vec2(float(sub & 1u), float(sub >> 1u)) + lowDiscrepancyXi(31u + sub * 7u)) * 0.5;
                    } else if (!smallScene && !unshadowedAll) {
                        xi = lowDiscrepancyXi(41u + slot * 7u);
                    } else {
                        // Unshadowed --no-rt fallback: deterministic QMC sample per light (zero white-noise boil!)
                        xi = lowDiscrepancyXi(41u + (slot & 15u) * 7u);
                    }
                    hasSample = sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, xi, selL, selMaxT, selIrrad);
                    if (hasSample && smallScene && lType == LIGHT_TYPE_RECT) {
                        selIrrad *= 0.25;
                    } else if (hasSample && enableVndfMis && !smallScene && !unshadowedAll) {
                        // Balance-heuristic MIS weight for deterministic local area light against Slot 10 VNDF-MIS
                        float hitDist = selMaxT + bias * 2.5;
                        vec3 hitRefDir = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
                        if (lType == LIGHT_TYPE_SPHERE) {
                            hitRefDir = safeNormalize(l.positionType.xyz - worldPos, selL);
                        } else if (lType == LIGHT_TYPE_CYLINDER) {
                            vec3 axisU = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
                            vec3 hitRel = (worldPos + selL * hitDist) - l.positionType.xyz;
                            hitRefDir = safeNormalize(hitRel - axisU * dot(hitRel, axisU), -selL);
                        }
                        float pArea = localLightAreaPdfOmega(l, worldPos, selL, hitDist, hitRefDir);
                        if (pArea > 1e-6) {
                            float pVndf = evalSpecCoatVndfPdf(shadeN, shadeT, shadeB, specT, specB,
                                                              V, selL, specAlpha, coatAlpha, pCoatMis);
                            float misW = pArea / max(pArea + pVndf, 1e-6);
                            selIrrad *= misW;
                        }
                    }
                }
                selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
            }
        } else if (fullSweep && (slot == 4u || slot == 5u)) {
            // Slots 4..5: Antithetic 2-stratum QMC CDF samples over remaining local lights
            uint k = slot - 4u;
            uint li = cdfIdx[k];
            if (li != 0xFFFFFFFFu && cdfW[k] > 1e-7 && wRemSum > 1e-7) {
                GpuLight l = lights[li];
                vec2 xi = lowDiscrepancyXi(227u + k * 17u);
                if (sampleLocalLightUnshadowedXi(l, worldPos, shadeN, bias, xi, selL, selMaxT, selIrrad)) {
                    selIrrad *= (0.5 * wRemSum) / cdfW[k];
                    selExMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
                    hasSample = true;
                }
            }
        } else if (!fullSweep && slot == 4u) {
            if (risValid) {
                selL      = risL;
                selMaxT   = risMaxT;
                selIrrad  = risIrrad;
                selExMask = risExMask;
                hasSample = true;
            }
        } else {
            // Slot 6: Unbiased Veach Balance-Heuristic VNDF-MIS against ALL 4 deterministic local lights detIndices[0..3]!
            vec2 xiV = lowDiscrepancyXi(61u);
            float xiSel = lowDiscrepancyXi(67u).x;
            vec3 Lvndf;
            if (xiSel < pCoatMis) {
                vec3 Vloc = openpbrToLocal(V, shadeT, shadeB, shadeN);
                vec3 Hloc = openpbrSampleGgxVNDF(xiV, Vloc, coatAlpha);
                Lvndf = openpbrToWorld(reflect(-Vloc, Hloc), shadeT, shadeB, shadeN);
            } else {
                vec3 Vloc = openpbrToLocal(V, specT, specB, shadeN);
                vec3 Hloc = openpbrSampleGgxVNDF(xiV, Vloc, specAlpha);
                Lvndf = openpbrToWorld(reflect(-Vloc, Hloc), specT, specB, shadeN);
            }
            float NdotLv = dot(shadeN, Lvndf);
            if (NdotLv > 1e-4) {
                float pVndf = evalSpecCoatVndfPdf(shadeN, shadeT, shadeB, specT, specB,
                                                  V, Lvndf, specAlpha, coatAlpha, pCoatMis);
                if (pVndf > 1e-6) {
                    float bestDist = 1e30;
                    for (uint d = 0u; d < 4u; ++d) {
                        uint li = detIndices[d];
                        if (li == 0xFFFFFFFFu) continue;
                        float hDist, hMaxT, pArea;
                        vec3 incRad;
                        if (intersectLocalLightForMIS(lights[li], worldPos, Lvndf, bias,
                                                      hDist, hMaxT, incRad, pArea)) {
                            if (hDist < bestDist && pArea > 1e-6) {
                                bestDist  = hDist;
                                float misW = pVndf / max(pVndf + pArea, 1e-6);
                                selL      = Lvndf;
                                selMaxT   = hMaxT;
                                selIrrad  = incRad * (NdotLv * misW / pVndf);
                                selExMask = floatBitsToUint(lights[li].domeRotRow0.w) & 0xFFu;
                                hasSample = true;
                            }
                        }
                    }
                }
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
