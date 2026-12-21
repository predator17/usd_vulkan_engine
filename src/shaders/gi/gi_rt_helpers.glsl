// ============================================================================
// Shared Hardware-RT BDA Geometry Fetch, Light Evaluation & Surface Cache Helpers
// ============================================================================
// Requires caller shader to have declared:
//   - Set 0 bindings 0..5: FrameUBO, MaterialBuffer, LightBuffer, InstanceBuffer,
//                          SubMeshRefBuffer, bindlessTextures[256]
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
    uint  materialIndex;
    float hitT;
    bool  frontFace;
    GpuOpenPBRMaterial mat;
};

bool traceShadowRay(vec3 origin, vec3 dir, float tMin, float tMax) {
    if (tMax <= tMin) {
        return true;
    }
    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        topLevelAS,
        gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT,
        0xFFu,
        origin,
        tMin,
        dir,
        tMax);
    while (rayQueryProceedEXT(rq)) {}
    return rayQueryGetIntersectionTypeEXT(rq, true) == gl_RayQueryCommittedIntersectionNoneEXT;
}

bool traceClosestHit(vec3 origin, vec3 dir, float tMin, float tMax, bool flipBackface, out HitSurface hit) {
    rayQueryEXT rq;
    rayQueryInitializeEXT(
        rq,
        topLevelAS,
        gl_RayFlagsOpaqueEXT,
        0xFFu,
        origin,
        tMin,
        dir,
        tMax);
    while (rayQueryProceedEXT(rq)) {}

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

    // Evaluate bindless textures on hit surface (albedo, metallic, roughness, emission)
    vec3 baseColor = max(hit.mat.baseColorWeight.rgb, vec3(0.0)) * max(vColor, vec3(0.0));
    if (hit.mat.texIndices0.x >= 0 && hit.mat.texIndices0.x < 256) {
        baseColor *= textureLod(bindlessTextures[nonuniformEXT(hit.mat.texIndices0.x)], uv, 0.0).rgb;
    }
    hit.mat.baseColorWeight.rgb = baseColor;
    hit.albedo = baseColor * clamp(hit.mat.baseColorWeight.a, 0.0, 1.0);

    float metal = clamp(hit.mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    if (hit.mat.texIndices0.y >= 0 && hit.mat.texIndices0.y < 256) {
        metal *= textureLod(bindlessTextures[nonuniformEXT(hit.mat.texIndices0.y)], uv, 0.0).r;
    }
    hit.mat.baseRoughMetalSpecWeightIor.y = metal;
    hit.metalness = metal;

    float rough = clamp(hit.mat.specularColorRoughness.a, 0.02, 1.0);
    if (hit.mat.texIndices0.z >= 0 && hit.mat.texIndices0.z < 256) {
        rough = clamp(rough * textureLod(bindlessTextures[nonuniformEXT(hit.mat.texIndices0.z)], uv, 0.0).r, 0.02, 1.0);
    }
    hit.mat.specularColorRoughness.a = rough;
    hit.roughness = rough;

    if (hit.mat.texIndices1.x >= 0 && hit.mat.texIndices1.x < 256) {
        hit.mat.emissionColorLuminance.rgb *=
            textureLod(bindlessTextures[nonuniformEXT(hit.mat.texIndices1.x)], uv, 0.0).rgb;
    }
    hit.emissive = sanitizeColor(evalOpenPBREmission(hit.mat, hit.shadingNormal, -dir) * OPENPBR_NIT_TO_RADIANCE);
    return true;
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
        if (envSlot >= 0 && envSlot < 256) {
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
// Direct UsdLux Lighting Evaluation (All 5 Types, Soft Area Sampling + RT Shadows)
// ============================================================================

// Evaluates diffuse-only direct irradiance E (for Surface Cache & secondary bounces)
vec3 evalDirectDiffuseIrradiance(vec3 worldPos, vec3 geoN, vec3 shadeN, inout uint rng) {
    vec3 irrad = vec3(0.0);
    uint lightCount = ubo.counts.x;
    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    vec3 rayOrig = worldPos + geoN * bias;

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
            vec3 L = normalize(-l.directionIntensity.xyz);
            float NdotL = dot(shadeN, L);
            if (NdotL <= 1e-4) {
                continue;
            }
            bool visible = true;
#if GI_USE_RAY_QUERY
            visible = traceShadowRay(rayOrig, L, tMin, ubo.giParams0.y);
#endif
            if (visible) {
                irrad += lightColor * effInt * NdotL;
            }
        } else if (lType == LIGHT_TYPE_RECT) {
            vec2 xi = nextFloat2(rng) - vec2(0.5);
            vec3 lightPos = l.positionType.xyz +
                            l.tangentUWidth.xyz * (xi.x * l.tangentUWidth.w) +
                            l.tangentVHeight.xyz * (xi.y * l.tangentVHeight.w);
            vec3 toL  = lightPos - worldPos;
            float d2  = dot(toL, toL);
            float dist = sqrt(max(d2, 1e-6));
            vec3 L    = toL / dist;
            float NdotL = dot(shadeN, L);
            float cosLight = dot(normalize(l.directionIntensity.xyz), -L);
            if (NdotL <= 1e-4 || cosLight <= 1e-4) {
                continue;
            }
            bool visible = true;
#if GI_USE_RAY_QUERY
            visible = traceShadowRay(rayOrig, L, tMin, max(dist - bias * 2.5, tMin + 1e-5));
#endif
            if (visible) {
                float area = max(l.extra.z, 1e-4);
                float normFactor = (l.extra.x > 0.5) ? 1.0 : area;
                float geom = (cosLight * normFactor) / max(d2, 0.04);
                irrad += lightColor * effInt * geom * NdotL;
            }
        } else if (lType == LIGHT_TYPE_SPHERE) {
            float radius = max(l.colorParam.w, 1e-3);
            vec3 toCenter = l.positionType.xyz - worldPos;
            float distC = length(toCenter);
            vec3 L = toCenter / max(distC, 1e-5);
            float NdotL = dot(shadeN, L);
            if (NdotL <= 1e-4) {
                continue;
            }
            bool visible = true;
#if GI_USE_RAY_QUERY
            visible = traceShadowRay(rayOrig, L, tMin, max(distC - radius - bias * 1.5, tMin + 1e-5));
#endif
            if (visible) {
                float area = (l.extra.x > 0.5) ? 1.0 : (OPENPBR_PI * radius * radius);
                float geom = area / max(distC * distC, radius * radius + 0.01);
                irrad += lightColor * effInt * geom * NdotL;
            }
        } else if (lType == LIGHT_TYPE_DISK) {
            float radius = max(l.colorParam.w, 1e-3);
            vec2 xi = nextFloat2(rng);
            float rr = radius * sqrt(xi.x);
            float phi = OPENPBR_TWO_PI * xi.y;
            vec3 lightPos = l.positionType.xyz +
                            l.tangentUWidth.xyz * (rr * cos(phi)) +
                            l.tangentVHeight.xyz * (rr * sin(phi));
            vec3 toL = lightPos - worldPos;
            float d2 = dot(toL, toL);
            float dist = sqrt(max(d2, 1e-6));
            vec3 L = toL / dist;
            float NdotL = dot(shadeN, L);
            float cosLight = dot(normalize(l.directionIntensity.xyz), -L);
            if (NdotL <= 1e-4 || cosLight <= 1e-4) {
                continue;
            }
            bool visible = true;
#if GI_USE_RAY_QUERY
            visible = traceShadowRay(rayOrig, L, tMin, max(dist - bias * 2.5, tMin + 1e-5));
#endif
            if (visible) {
                float area = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
                float geom = (cosLight * area) / max(d2, 0.04);
                irrad += lightColor * effInt * geom * NdotL;
            }
        }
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
    float bias = max(ubo.giParams0.w, 1e-5);
    float tMin = max(bias * 0.5, 1e-5);
    vec3 rayOrig = worldPos + geoN * bias;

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
            bool visible = true;
#if GI_USE_RAY_QUERY
            if (useShadows) {
                visible = traceShadowRay(rayOrig, L, tMin, ubo.giParams0.y);
            }
#endif
            if (visible) {
                OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                Lo += brdf.bsdf * lightColor * effInt * NdotL;
            }
        } else if (lType == LIGHT_TYPE_RECT) {
            // 4 stratified area samples for smooth soft area shadows & crisp specular area highlights
            const int kRectSamples = 4;
            vec3 rectSum = vec3(0.0);
            float area = max(l.extra.z, 1e-4);
            float normFactor = (l.extra.x > 0.5) ? 1.0 : area;
            vec3 lightEmitDir = normalize(l.directionIntensity.xyz);

            for (int s = 0; s < kRectSamples; ++s) {
                vec2 jitter = nextFloat2(rng);
                vec2 strata = vec2(float(s & 1), float(s >> 1));
                vec2 uv = (strata + jitter) * 0.5 - vec2(0.5);
                vec3 lightPos = l.positionType.xyz +
                                l.tangentUWidth.xyz * (uv.x * l.tangentUWidth.w) +
                                l.tangentVHeight.xyz * (uv.y * l.tangentVHeight.w);

                vec3 toL = lightPos - worldPos;
                float d2 = dot(toL, toL);
                float dist = sqrt(max(d2, 1e-6));
                vec3 L = toL / dist;

                float NdotL = dot(N, L);
                float cosLight = dot(lightEmitDir, -L);
                if (NdotL <= 1e-4 || cosLight <= 1e-4) {
                    continue;
                }
                bool visible = true;
#if GI_USE_RAY_QUERY
                if (useShadows) {
                    visible = traceShadowRay(rayOrig, L, tMin, max(dist - bias * 2.5, tMin + 1e-5));
                }
#endif
                if (visible) {
                    OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                    float geom = (cosLight * normFactor) / max(d2, 0.04);
                    rectSum += brdf.bsdf * lightColor * effInt * geom * NdotL;
                }
            }
            Lo += rectSum / float(kRectSamples);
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
            float NdotL = dot(N, L);
            if (NdotL <= 1e-4) {
                continue;
            }
            bool visible = true;
#if GI_USE_RAY_QUERY
            if (useShadows) {
                visible = traceShadowRay(rayOrig, L, tMin, max(dist - bias * 2.5, tMin + 1e-5));
            }
#endif
            if (visible) {
                OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                float area = (l.extra.x > 0.5) ? 1.0 : (OPENPBR_PI * radius * radius);
                float geom = area / max(d2, radius * radius + 0.01);
                Lo += brdf.bsdf * lightColor * effInt * geom * NdotL;
            }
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
            float NdotL = dot(N, L);
            float cosLight = dot(normalize(l.directionIntensity.xyz), -L);
            if (NdotL <= 1e-4 || cosLight <= 1e-4) {
                continue;
            }
            bool visible = true;
#if GI_USE_RAY_QUERY
            if (useShadows) {
                visible = traceShadowRay(rayOrig, L, tMin, max(dist - bias * 2.5, tMin + 1e-5));
            }
#endif
            if (visible) {
                OpenPBREvalResult brdf = evalOpenPBR(mat, N, T, B, V, L);
                float area = (l.extra.x > 0.5) ? 1.0 : max(l.extra.z, 1e-4);
                float geom = (cosLight * area) / max(d2, 0.04);
                Lo += brdf.bsdf * lightColor * effInt * geom * NdotL;
            }
        }
    }
    return sanitizeColor(Lo);
}

#endif // USD_VK_GI_RT_HELPERS_GLSL
