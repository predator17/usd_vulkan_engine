// ============================================================================
// Shared Hardware-RT BDA Geometry Fetch, Transparent Glass/Cutout Traversal,
// Weighted RIS Multi-Light Evaluation & Surface Cache Helpers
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
    GpuOpenPBRMaterial mat;
};

// Lightweight candidate evaluation invoked ONLY for non-opaque BLAS geometries (glass & alpha-cutout)
void evaluateCandidateSurface(uint instId,
                              uint geomId,
                              uint primId,
                              vec2 bary,
                              out GpuOpenPBRMaterial outMat,
                              out bool outIsGlass,
                              out float outEffAlpha,
                              out float outEffTrans)
{
    uint instCount = max(ubo.counts.z, 1u);
    instId = min(instId, instCount - 1u);
    GpuInstanceData inst = instances[instId];
    uint subIdx = inst.meta.y + min(geomId, max(inst.meta.z, 1u) - 1u);
    GpuSubMeshRef sub = subMeshRefs[subIdx];

    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(sub.materialIndex, matCount - 1u);
    outMat = materials[matIdx];

    outIsGlass = ((outMat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                 (outMat.specularAnisoTransWeightDepth.z > 0.05);

    float opTexVal = 1.0;
    bool hasOpTex = hasSceneTexture(outMat.texIndices1.w);
    if (hasOpTex) {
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
        opTexVal = clamp(sampleSceneTexture(outMat.texIndices1.w, uv).r, 0.0, 1.0);
    }

    outEffAlpha = opTexVal * clamp(outMat.transmissionColorOpacity.a, 0.0, 1.0);
    outEffTrans = outIsGlass
                      ? clamp(max(outMat.specularAnisoTransWeightDepth.z,
                                  hasOpTex ? (1.0 - outEffAlpha) : (1.0 - clamp(outMat.transmissionColorOpacity.a, 0.0, 1.0))),
                              0.0, 1.0)
                      : 0.0;
}

// Hardware-RT shadow transmittance query:
//   - Opaque BLAS geometries commit automatically in hardware (0 candidate shader overhead)
//   - Alpha-cutout geometries test opacity texture against cutoff threshold
//   - Dielectric glass/windowpanes/skylights transmit attenuated sunlight while solid frames/mullions block!
vec3 traceShadowTransmittance(vec3 origin, vec3 dir, float tMin, float tMax) {
    if (tMax <= tMin) {
        return vec3(1.0);
    }
    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        topLevelAS,
        gl_RayFlagsNoneEXT,
        0xFFu,
        origin,
        tMin,
        dir,
        tMax);

    vec3 transmittance = vec3(1.0);
    int glassHits = 0;

    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint geomId = rayQueryGetIntersectionGeometryIndexEXT(rq, false);
            uint primId = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
            vec2 bary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            GpuOpenPBRMaterial mat;
            bool isGlass;
            float effAlpha;
            float effTrans;
            evaluateCandidateSurface(instId, geomId, primId, bary, mat, isGlass, effAlpha, effTrans);

            if (isGlass) {
                if (effTrans < 0.15) {
                    // Opaque mullion, window frame, or painted glass label blocks light
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                } else {
                    vec3 glassTint = mix(vec3(1.0), clamp(mat.transmissionColorOpacity.rgb, vec3(0.15), vec3(1.0)), 0.45);
                    float passFrac = clamp(0.15 + 0.80 * effTrans, 0.0, 0.95);
                    transmittance *= glassTint * passFrac;
                    ++glassHits;
                    if (glassHits >= 8 || max(transmittance.r, max(transmittance.g, transmittance.b)) < 0.02) {
                        rayQueryConfirmIntersectionEXT(rq);
                        rayQueryTerminateEXT(rq);
                    }
                }
            } else {
                float cutoff = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
                if (effAlpha >= cutoff) {
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                }
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
        return vec3(0.0);
    }
    return transmittance;
}

bool traceShadowRay(vec3 origin, vec3 dir, float tMin, float tMax) {
    vec3 tr = traceShadowTransmittance(origin, dir, tMin, tMax);
    return max(tr.r, max(tr.g, tr.b)) > 0.02;
}

bool traceClosestHit(vec3 origin,
                     vec3 dir,
                     float tMin,
                     float tMax,
                     bool flipBackface,
                     bool skipTransparentGlass,
                     out HitSurface hit)
{
    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        topLevelAS,
        gl_RayFlagsNoneEXT,
        0xFFu,
        origin,
        tMin,
        dir,
        tMax);

    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint instId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint geomId = rayQueryGetIntersectionGeometryIndexEXT(rq, false);
            uint primId = rayQueryGetIntersectionPrimitiveIndexEXT(rq, false);
            vec2 bary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            GpuOpenPBRMaterial mat;
            bool isGlass;
            float effAlpha;
            float effTrans;
            evaluateCandidateSurface(instId, geomId, primId, bary, mat, isGlass, effAlpha, effTrans);

            if (isGlass) {
                if (!(skipTransparentGlass && effTrans >= 0.35)) {
                    rayQueryConfirmIntersectionEXT(rq);
                }
            } else {
                float cutoff = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
                if (effAlpha >= cutoff) {
                    rayQueryConfirmIntersectionEXT(rq);
                }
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

    uint instCount = max(ubo.counts.z, 1u);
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
    mat3 normalMat = transpose(inverse(mat3(inst.model)));

    hit.worldPos = (inst.model * vec4(localPos, 1.0)).xyz;
    vec3 gN = normalMat * localTriN;
    float gLen = length(gN);
    hit.geoNormal = (gLen > 1e-6) ? (gN / gLen) : normalize(normalMat * localN);

    vec3 sN = normalMat * localN;
    float sLen = length(sN);
    hit.shadingNormal = (sLen > 1e-6) ? (sN / sLen) : hit.geoNormal;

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

    // Evaluate bindless / multi-UDIM textures on hit surface (albedo, metallic, roughness, emission)
    vec3 hitVColMod = ((hit.mat.flags.x & GI_MAT_FLAG_USE_VERTEX_COLOR) != 0u) ? max(vColor, vec3(0.0)) : vec3(1.0);
    vec3 baseColor = max(hit.mat.baseColorWeight.rgb, vec3(0.0)) * hitVColMod;
    if (hasSceneTexture(hit.mat.texIndices0.x)) {
        baseColor *= max(sampleSceneTexture(hit.mat.texIndices0.x, uv).rgb, vec3(0.0));
    }
    hit.mat.baseColorWeight.rgb = baseColor;
    hit.albedo = baseColor * clamp(hit.mat.baseColorWeight.a, 0.0, 1.0);

    float metal = clamp(hit.mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    if (hasSceneTexture(hit.mat.texIndices0.y)) {
        metal = clamp(metal * clamp(sampleSceneTexture(hit.mat.texIndices0.y, uv).r, 0.0, 1.0), 0.0, 1.0);
    }
    hit.mat.baseRoughMetalSpecWeightIor.y = metal;
    hit.metalness = metal;

    float rough = clamp(hit.mat.specularColorRoughness.a, 0.02, 1.0);
    if (hasSceneTexture(hit.mat.texIndices0.z)) {
        rough = clamp(rough * clamp(sampleSceneTexture(hit.mat.texIndices0.z, uv).r, 0.0, 1.0), 0.02, 1.0);
    }
    hit.mat.specularColorRoughness.a = rough;
    hit.roughness = rough;

    hit.transWeight = clamp(hit.mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);

    if (hasSceneTexture(hit.mat.texIndices1.x)) {
        hit.mat.emissionColorLuminance.rgb *= max(sampleSceneTexture(hit.mat.texIndices1.x, uv).rgb, vec3(0.0));
    }
    hit.emissive = sanitizeColor(evalOpenPBREmission(hit.mat, hit.shadingNormal, -dir) * OPENPBR_NIT_TO_RADIANCE);
    return true;
}

bool traceClosestHit(vec3 origin, vec3 dir, float tMin, float tMax, bool flipBackface, out HitSurface hit) {
    return traceClosestHit(origin, dir, tMin, tMax, flipBackface, false, hit);
}
#endif // GI_USE_RAY_QUERY

// ============================================================================
// Environment / DomeLight Evaluation (All DomeLights in Scene)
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
        int envSlot = int(floor(l.extra.y + 0.5));
        if (envSlot >= 0 && envSlot < MAX_BINDLESS_TEXTURES) {
            vec2 uv = dirToEquirectUV(dir);
            vec3 texVal = textureLod(bindlessTextures[nonuniformEXT(envSlot)], uv, 0.0).rgb;
            total += sanitizeColor(texVal) * l.colorParam.rgb * l.directionIntensity.w;
        } else {
            total += evalStudioDomeRadiance(dir, l.colorParam.rgb, l.directionIntensity.w);
        }
    }
    return sanitizeColor(total);
}

// ============================================================================
// Shared Light Sample Geometry & Physical Attenuation Helpers
// ============================================================================

// Effective DistantLight irradiance factor:
// Preserves synthetic narrow-angle DistantLight conventions (angle <= ~8.6 deg) while
// applying exact UsdLux solid-angle integration (2*PI*(1-cos(halfAngle))) on wide-cone
// non-normalized production sun lights (e.g. ALab lgt_sun_distant: angle=20 deg, I=256.48).
float distantLightEffectiveIntensity(GpuLight l) {
    float effInt = l.directionIntensity.w;
    if (l.extra.x < 0.5 && l.colorParam.w > 0.15) {
        float halfAngle = min(l.colorParam.w * 0.5, 1.5);
        float solidAngle = OPENPBR_TWO_PI * (1.0 - cos(halfAngle));
        effInt *= solidAngle;
    }
    return effInt;
}

// Sample a single local light (Rect / 2-sided Cylinder / Sphere / Disk) without tracing shadows.
// Returns true if the sampled point illuminates the front hemisphere of `shadeN`.
bool sampleLocalLightUnshadowed(GpuLight l,
                                vec3 worldPos,
                                vec3 shadeN,
                                float bias,
                                inout uint rng,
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
        vec2 xi = nextFloat2(rng) - vec2(0.5);
        vec3 lightPos = l.positionType.xyz +
                        l.tangentUWidth.xyz * (xi.x * l.tangentUWidth.w) +
                        l.tangentVHeight.xyz * (xi.y * l.tangentVHeight.w);
        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        if (NdotL <= 1e-4) {
            return false;
        }
        vec3 lightEmitDir = normalize(l.directionIntensity.xyz);
        bool twoSided = (l.extra.w > 0.5);
        float cosLight = twoSided ? max(abs(dot(lightEmitDir, -L)), 0.35)
                                  : dot(lightEmitDir, -L);
        if (cosLight <= 1e-4) {
            return false;
        }
        float area = max(l.extra.z, 1e-4);
        float normFactor = (l.extra.x > 0.5) ? 1.0 : area;
        float geom = (cosLight * normFactor) / max(d2, 0.04);
        outL = L;
        outShadowMaxT = max(dist - bias * 2.5, tMin + 1e-5);
        outIncidentIrrad = lightColor * effInt * geom * NdotL;
        return true;
    } else if (lType == LIGHT_TYPE_SPHERE) {
        float radius = max(l.colorParam.w, 1e-3);
        vec3 toCenter = l.positionType.xyz - worldPos;
        float distC = length(toCenter);
        vec3 cDir = toCenter / max(distC, 1e-5);
        vec3 lt, lb;
        openpbrBuildONB(cDir, lt, lb);
        vec2 xi = nextFloat2(rng);
        float r = radius * sqrt(xi.x);
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 lightPos = l.positionType.xyz + (lt * cos(phi) + lb * sin(phi)) * r;

        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        if (NdotL <= 1e-4) {
            return false;
        }
        float area = (l.extra.x > 0.5) ? 1.0 : (OPENPBR_PI * radius * radius);
        float geom = area / max(d2, radius * radius + 0.01);
        outL = L;
        outShadowMaxT = max(dist - bias * 2.5, tMin + 1e-5);
        outIncidentIrrad = lightColor * effInt * geom * NdotL;
        return true;
    } else if (lType == LIGHT_TYPE_DISK) {
        float radius = max(l.colorParam.w, 1e-3);
        vec2 xi = nextFloat2(rng);
        float r = radius * sqrt(xi.x);
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 lightPos = l.positionType.xyz +
                        l.tangentUWidth.xyz * (r * cos(phi)) +
                        l.tangentVHeight.xyz * (r * sin(phi));
        vec3 toL = lightPos - worldPos;
        float d2 = dot(toL, toL);
        float dist = sqrt(max(d2, 1e-6));
        vec3 L = toL / dist;
        float NdotL = dot(shadeN, L);
        float cosLight = dot(normalize(l.directionIntensity.xyz), -L);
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

// ============================================================================
// Direct UsdLux Lighting Evaluation (All 5 Types + Hybrid Exact / Weighted RIS)
// ============================================================================

// Evaluates diffuse-only direct irradiance E (for Surface Cache & secondary RT bounces)
vec3 evalDirectDiffuseIrradiance(vec3 worldPos, vec3 geoN, vec3 shadeN, inout uint rng) {
    vec3 irrad = vec3(0.0);
    uint lightCount = ubo.counts.x;
    if (lightCount == 0u) {
        return irrad;
    }

    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    vec3 rayOrig = worldPos + geoN * bias;

    // Small scenes (<= 6 lights): evaluate all lights directly for exact low-variance unit tests
    if (lightCount <= 6u) {
        for (uint i = 0u; i < lightCount; ++i) {
            GpuLight l = lights[i];
            uint lType = uint(l.positionType.w + 0.5);
            if (lType == LIGHT_TYPE_DOME) {
                continue;
            }
            if (lType == LIGHT_TYPE_DISTANT) {
                float effInt = distantLightEffectiveIntensity(l);
                if (effInt <= 0.0) continue;
                vec3 L = normalize(-l.directionIntensity.xyz);
                float NdotL = dot(shadeN, L);
                if (NdotL <= 1e-4) continue;
                vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
                vis = traceShadowTransmittance(rayOrig, L, tMin, ubo.giParams0.y);
#endif
                irrad += l.colorParam.rgb * effInt * NdotL * vis;
            } else {
                vec3 L; float maxT; vec3 incIrrad;
                if (sampleLocalLightUnshadowed(l, worldPos, shadeN, bias, rng, L, maxT, incIrrad)) {
                    vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
                    vis = traceShadowTransmittance(rayOrig, L, tMin, maxT);
#endif
                    irrad += incIrrad * vis;
                }
            }
        }
        return sanitizeColor(irrad);
    }

    // Production multi-light scenes (> 6 lights, e.g. ALab 53 lights):
    // 1. Evaluate DistantLight(s) deterministically
    for (uint i = 0u; i < lightCount; ++i) {
        GpuLight l = lights[i];
        uint lType = uint(l.positionType.w + 0.5);
        if (lType != LIGHT_TYPE_DISTANT) {
            continue;
        }
        float effInt = distantLightEffectiveIntensity(l);
        if (effInt <= 0.0) continue;
        vec3 L = normalize(-l.directionIntensity.xyz);
        float NdotL = dot(shadeN, L);
        if (NdotL <= 1e-4) continue;
        vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
        vis = traceShadowTransmittance(rayOrig, L, tMin, ubo.giParams0.y);
#endif
        irrad += l.colorParam.rgb * effInt * NdotL * vis;
    }

    // 2. Unbiased Resampled Importance Sampling (RIS) over all local lights -> 1 shadow ray/hit!
    const uint kCandidates = min(lightCount, 12u);
    float wSum = 0.0;
    float selPHat = 0.0;
    vec3  selL = vec3(0.0, 1.0, 0.0);
    float selMaxT = 0.0;
    vec3  selIrrad = vec3(0.0);

    for (uint c = 0u; c < kCandidates; ++c) {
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
            selPHat  = pHat;
            selL     = L;
            selMaxT  = maxT;
            selIrrad = incIrrad;
        }
    }

    if (wSum > 0.0 && selPHat > 1e-7) {
        vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
        vis = traceShadowTransmittance(rayOrig, selL, tMin, selMaxT);
#endif
        float risWeight = wSum / (float(kCandidates) * selPHat);
        irrad += selIrrad * vis * risWeight;
    }

    return sanitizeColor(irrad);
}

// Evaluates full 8-lobe OpenPBR v1.1.2 direct lighting for primary G-Buffer surface
vec3 evalDirectOpenPBR(const GpuOpenPBRMaterial mat,
                       vec3 worldPos, vec3 geoN, vec3 N, vec3 T, vec3 B, vec3 V,
                       bool useShadows, inout uint rng)
{
    vec3 Lo = vec3(0.0);
    uint lightCount = ubo.counts.x;
    if (lightCount == 0u) {
        return Lo;
    }

    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    vec3 rayOrig = worldPos + geoN * bias;

    // Small scenes (<= 6 lights) OR unshadowed fallback: exact evaluation of all lights
    if (lightCount <= 6u || !useShadows) {
        for (uint i = 0u; i < lightCount; ++i) {
            GpuLight l = lights[i];
            uint lType = uint(l.positionType.w + 0.5);
            if (lType == LIGHT_TYPE_DOME) {
                continue;
            }

            vec3 lightColor = l.colorParam.rgb;
            float effInt    = l.directionIntensity.w;
            if (effInt <= 0.0) {
                continue;
            }

            if (lType == LIGHT_TYPE_DISTANT) {
                float dEffInt = distantLightEffectiveIntensity(l);
                vec3 baseL = normalize(-l.directionIntensity.xyz);
                float halfAngle = l.colorParam.w * 0.5;
                vec3 L = baseL;
                if (halfAngle > 1e-4) {
                    vec3 lt, lb;
                    openpbrBuildONB(baseL, lt, lb);
                    vec2 xi = nextFloat2(rng);
                    float r = sqrt(xi.x) * sin(halfAngle);
                    float phi = OPENPBR_TWO_PI * xi.y;
                    L = normalize(baseL + lt * (r * cos(phi)) + lb * (r * sin(phi)));
                }
                float NdotL = dot(N, L);
                if (NdotL <= 1e-4) {
                    continue;
                }
                vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
                if (useShadows) {
                    vis = traceShadowTransmittance(rayOrig, L, tMin, ubo.giParams0.y);
                }
#endif
                if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
                    OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                    Lo += brdf.bsdf * lightColor * dEffInt * NdotL * vis;
                }
            } else if (lType == LIGHT_TYPE_RECT) {
                // 4 stratified area samples on small scenes (1 sample when unshadowed multi-light fallback)
                int kRectSamples = (lightCount <= 6u) ? 4 : 1;
                vec3 rectSum = vec3(0.0);
                float area = max(l.extra.z, 1e-4);
                float normFactor = (l.extra.x > 0.5) ? 1.0 : area;
                vec3 lightEmitDir = normalize(l.directionIntensity.xyz);
                bool twoSided = (l.extra.w > 0.5);

                for (int s = 0; s < kRectSamples; ++s) {
                    vec2 jitter = nextFloat2(rng);
                    vec2 uv = (kRectSamples == 4)
                                  ? ((vec2(float(s & 1), float(s >> 1)) + jitter) * 0.5 - vec2(0.5))
                                  : (jitter - vec2(0.5));
                    vec3 lightPos = l.positionType.xyz +
                                    l.tangentUWidth.xyz * (uv.x * l.tangentUWidth.w) +
                                    l.tangentVHeight.xyz * (uv.y * l.tangentVHeight.w);

                    vec3 toL = lightPos - worldPos;
                    float d2 = dot(toL, toL);
                    float dist = sqrt(max(d2, 1e-6));
                    vec3 L = toL / dist;

                    float NdotL = dot(N, L);
                    float cosLight = twoSided ? max(abs(dot(lightEmitDir, -L)), 0.35)
                                              : dot(lightEmitDir, -L);
                    if (NdotL <= 1e-4 || cosLight <= 1e-4) {
                        continue;
                    }
                    vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
                    if (useShadows) {
                        vis = traceShadowTransmittance(rayOrig, L, tMin, max(dist - bias * 2.5, tMin + 1e-5));
                    }
#endif
                    if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
                        OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                        float geom = (cosLight * normFactor) / max(d2, 0.04);
                        rectSum += brdf.bsdf * lightColor * effInt * geom * NdotL * vis;
                    }
                }
                Lo += rectSum / float(kRectSamples);
            } else {
                vec3 L; float maxT; vec3 incIrrad;
                if (sampleLocalLightUnshadowed(l, worldPos, N, bias, rng, L, maxT, incIrrad)) {
                    vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
                    if (useShadows) {
                        vis = traceShadowTransmittance(rayOrig, L, tMin, maxT);
                    }
#endif
                    if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
                        OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                        Lo += brdf.bsdf * incIrrad * vis;
                    }
                }
            }
        }
        return sanitizeColor(Lo);
    }

    // Production multi-light scenes (> 6 lights with RT shadows, e.g. ALab 53 lights):
    // 1. Deterministically sample DistantLight(s) (sun/moon) cleanly
    for (uint i = 0u; i < lightCount; ++i) {
        GpuLight l = lights[i];
        uint lType = uint(l.positionType.w + 0.5);
        if (lType != LIGHT_TYPE_DISTANT) {
            continue;
        }
        float dEffInt = distantLightEffectiveIntensity(l);
        if (dEffInt <= 0.0) continue;

        vec3 baseL = normalize(-l.directionIntensity.xyz);
        float halfAngle = l.colorParam.w * 0.5;
        vec3 L = baseL;
        if (halfAngle > 1e-4) {
            vec3 lt, lb;
            openpbrBuildONB(baseL, lt, lb);
            vec2 xi = nextFloat2(rng);
            float r = sqrt(xi.x) * sin(halfAngle);
            float phi = OPENPBR_TWO_PI * xi.y;
            L = normalize(baseL + lt * (r * cos(phi)) + lb * (r * sin(phi)));
        }
        float NdotL = dot(N, L);
        if (NdotL <= 1e-4) continue;

        vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
        vis = traceShadowTransmittance(rayOrig, L, tMin, ubo.giParams0.y);
#endif
        if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
            OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
            Lo += brdf.bsdf * l.colorParam.rgb * dEffInt * NdotL * vis;
        }
    }

    // 2. Power/Distance/BRDF-weighted Resampled Importance Sampling (RIS) across all local lights:
    //    K = 2 independent reservoirs x M = 16 cheap ALU candidates -> ONLY 2 shadow rays/px (vs 121!)
    //    and ONLY 2 full 8-lobe OpenPBR BSDF evaluations/px (100% unbiased estimator!)
    const int  kReservoirs = 2;
    const uint kCandidates = min(lightCount, 16u);

    float diffAlbProxy = max(openpbrLuminance(mat.baseColorWeight.rgb) * (1.0 - mat.baseRoughMetalSpecWeightIor.y), 0.05) * OPENPBR_INV_PI;
    float rough        = clamp(mat.specularColorRoughness.a, 0.04, 1.0);
    float specExp      = mix(96.0, 3.0, rough * rough);
    float specBoost    = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0) * (0.25 + 0.75 * mat.baseRoughMetalSpecWeightIor.y);

    for (int resIdx = 0; resIdx < kReservoirs; ++resIdx) {
        float wSum     = 0.0;
        float selPHat  = 0.0;
        vec3  selL     = vec3(0.0, 1.0, 0.0);
        float selMaxT  = 0.0;
        vec3  selIrrad = vec3(0.0);

        for (uint c = 0u; c < kCandidates; ++c) {
            rng = pcgHash(rng);
            uint idx = rng % lightCount;
            GpuLight l = lights[idx];

            vec3 L; float maxT; vec3 incIrrad;
            if (!sampleLocalLightUnshadowed(l, worldPos, N, bias, rng, L, maxT, incIrrad)) {
                continue;
            }

            // Cheap diffuse + Blinn-Phong specular proxy keeps RIS unbiased while tracking glossy highlights
            vec3 H = normalize(V + L);
            float NdotH = max(dot(N, H), 0.0);
            float brdfProxy = diffAlbProxy + specBoost * pow(NdotH, specExp) * 0.25;
            float pHat = openpbrLuminance(incIrrad) * max(brdfProxy, 0.02);
            if (pHat <= 1e-7) {
                continue;
            }

            float w = pHat * float(lightCount);
            wSum += w;
            if (nextFloat(rng) * wSum < w) {
                selPHat  = pHat;
                selL     = L;
                selMaxT  = maxT;
                selIrrad = incIrrad;
            }
        }

        if (wSum > 0.0 && selPHat > 1e-7) {
            vec3 vis = vec3(1.0);
#if GI_USE_RAY_QUERY
            vis = traceShadowTransmittance(rayOrig, selL, tMin, selMaxT);
#endif
            if (max(vis.r, max(vis.g, vis.b)) > 1e-4) {
                OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, selL);
                float risWeight = wSum / (float(kCandidates) * selPHat);
                Lo += (brdf.bsdf * selIrrad * vis * risWeight) / float(kReservoirs);
            }
        }
    }

    return sanitizeColor(Lo);
}

#endif // USD_VK_GI_RT_HELPERS_GLSL
