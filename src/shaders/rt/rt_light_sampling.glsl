// ============================================================================
// Unbiased UsdLux Light Sampling, 2D HDRI DomeLight CDF, Emissive-Triangle
// Vose Alias Table & Veach Balance-Heuristic MIS (Shared by RayTracer & PathTracer)
// ============================================================================
// Requires caller shader to declare BEFORE including this file:
//   - Set 0 bindings 0..6 + Set 1 binding 0 (topLevelAS) + rt/rt_hit_eval.glsl
//   - Set 0 bindings 7..12:
//       binding 7:  EnvCdfHeaderBuffer  { GpuEnvCdfHeader envCdfHeader; }
//       binding 8:  EnvMarginalCdfBuffer { float envMarginalCdf[]; }
//       binding 9:  EnvCondCdfBuffer    { float envCondCdf[]; }
//       binding 10: EnvPdfTableBuffer   { float envPdfTable[]; }
//       binding 11: EmissiveTriBuffer   { GpuEmissiveTri emissiveTris[]; }
//       binding 12: EmissiveAliasBuffer { GpuAliasEntry emissiveAlias[]; }
// ============================================================================
#ifndef USD_VK_RT_LIGHT_SAMPLING_GLSL
#define USD_VK_RT_LIGHT_SAMPLING_GLSL

#include "gi/gi_common.glsl"

// GpuEnvCdfHeader, GpuEmissiveTri, GpuAliasEntry are defined in gi/gi_common.glsl

// ============================================================================
// Veach Balance & Power Heuristic (beta = 2) MIS Weights
// ============================================================================

float rtMisBalanceWeight(float pdfA, float pdfB) {
    float denom = pdfA + pdfB;
    return (denom > 1e-12) ? clamp(pdfA / denom, 0.0, 1.0) : 0.0;
}

// Overflow-safe Veach Power Heuristic (beta = 2): strictly unbiased (w(a,b) + w(b,a) == 1)
// with quadratic suppression of dominated-strategy firefly variance.
float rtMisPowerWeight(float pdfA, float pdfB) {
    float a = max(pdfA, 0.0);
    float b = max(pdfB, 0.0);
    float m = max(a, b);
    if (m <= 1e-12) {
        return 0.0;
    }
    a /= m;
    b /= m;
    float a2 = a * a;
    float b2 = b * b;
    return clamp(a2 / (a2 + b2), 0.0, 1.0);
}

// ============================================================================
// Physical Shadow Ray Tracer (RayTracer: glass transmittance; PathTracer: opaque glass)
// ============================================================================
#if defined(RT_ENABLE_LIGHT_SHADOWS) && RT_ENABLE_LIGHT_SHADOWS
vec3 traceShadowPhysical(vec3 origin, vec3 dir, float tMin, float tMax,
                         uint excludeMask, bool allowGlassPassThrough) {
    if (tMax <= tMin) {
        return vec3(1.0);
    }

    uint cullMask = (excludeMask == 0u) ? 0xFFu : (0x80u | ((~excludeMask) & 0x7Fu));
    rayQueryEXT rq;
    rayQueryInitializeEXT(rq, topLevelAS, gl_RayFlagsNoneEXT, cullMask, origin, tMin, dir, tMax);

    vec3 transmittance = vec3(1.0);
    int glassHits = 0;

    while (rayQueryProceedEXT(rq)) {
        if (rayQueryGetIntersectionTypeEXT(rq, false) == gl_RayQueryCandidateIntersectionTriangleEXT) {
            uint cInstId = rayQueryGetIntersectionInstanceCustomIndexEXT(rq, false);
            uint cGeomId = uint(rayQueryGetIntersectionGeometryIndexEXT(rq, false));
            uint cPrimId = uint(rayQueryGetIntersectionPrimitiveIndexEXT(rq, false));
            vec2 cBary   = rayQueryGetIntersectionBarycentricsEXT(rq, false);

            uint instCount = max(ubo.counts.z, 1u);
            uint clampedInst = min(cInstId, instCount - 1u);
            GpuInstanceData inst = instances[clampedInst];
            uint instExMask = (inst.meta.w >> 8u) & 0xFFu;
            if ((excludeMask != 0u) && ((instExMask & excludeMask) != 0u)) {
                continue;
            }

            uint subIdx = inst.meta.y + min(cGeomId, max(inst.meta.z, 1u) - 1u);
            GpuSubMeshRef sub = subMeshRefs[subIdx];
            uint matCount = max(ubo.counts.y, 1u);
            GpuOpenPBRMaterial mat = materials[min(sub.materialIndex, matCount - 1u)];

            bool isBacklit = (mat.flags.x & GI_MAT_FLAG_BACKLIT_TRANSLUCENT) != 0u;
            bool isGlass   = !isBacklit && (
                                 ((mat.flags.x & OPENPBR_FLAG_TRANSMISSIVE) != 0u) ||
                                 (mat.specularAnisoTransWeightDepth.z > 0.05) ||
                                 hasSceneTexture(mat.texIndices1.z));

            // PathTracer disables fake glass shadow pass-through (100% unbiased transport!)
            if (!allowGlassPassThrough && (isGlass || isBacklit)) {
                rayQueryConfirmIntersectionEXT(rq);
                rayQueryTerminateEXT(rq);
                return vec3(0.0);
            }

            bool hasOpTex    = hasSceneTexture(mat.texIndices1.w);
            bool hasTransTex = hasSceneTexture(mat.texIndices1.z);
            vec2 uv = vec2(0.0);
            if (hasOpTex || hasTransTex) {
                RtVertexBufferBDA vBuf = RtVertexBufferBDA(sub.vertexBDA);
                RtIndexBufferBDA  iBuf = RtIndexBufferBDA(sub.indexBDA);
                uint i0 = iBuf.indices[sub.indexOffset + cPrimId * 3u + 0u];
                uint i1 = iBuf.indices[sub.indexOffset + cPrimId * 3u + 1u];
                uint i2 = iBuf.indices[sub.indexOffset + cPrimId * 3u + 2u];
                GpuVertex v0 = vBuf.vertices[i0];
                GpuVertex v1 = vBuf.vertices[i1];
                GpuVertex v2 = vBuf.vertices[i2];
                float b0 = 1.0 - cBary.x - cBary.y;
                uv = vec2(v0.posU.w, v0.normalV.w) * b0 +
                     vec2(v1.posU.w, v1.normalV.w) * cBary.x +
                     vec2(v2.posU.w, v2.normalV.w) * cBary.y;
            }

            float opVal = hasOpTex
                              ? clamp(extractTexChannel(sampleSceneTexture(mat.texIndices1.w, uv),
                                                        mat.flags.x, GI_MAT_CHAN_SHIFT_OPACITY), 0.0, 1.0)
                              : 1.0;
            float effAlpha = opVal * clamp(mat.transmissionColorOpacity.a, 0.0, 1.0);

            if (isBacklit || isGlass) {
                float transW = clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
                if (hasTransTex) {
                    float tS = clamp(extractTexChannel(sampleSceneTexture(mat.texIndices1.z, uv),
                                                       mat.flags.x, GI_MAT_CHAN_SHIFT_TRANSMISSION), 0.0, 1.0);
                    transW = clamp(((transW > 1e-4) ? transW : 1.0) * tS, 0.0, 1.0);
                }
                float effTrans = max(transW, 1.0 - effAlpha);
                if (effTrans < 0.08) {
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                    return vec3(0.0);
                }
                vec3 tint = clamp(mat.transmissionColorOpacity.rgb, vec3(0.15), vec3(1.0));
                transmittance *= mix(vec3(1.0), tint, 0.45) * clamp(effTrans, 0.0, 0.96);
                ++glassHits;
                if (glassHits >= 6 || max(transmittance.r, max(transmittance.g, transmittance.b)) < 0.02) {
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                    return vec3(0.0);
                }
            } else if ((mat.flags.x & OPENPBR_FLAG_ALPHA_CUTOUT) != 0u || hasOpTex ||
                       mat.transmissionColorOpacity.a < 0.99) {
                float cutoff = (mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25;
                if (effAlpha >= cutoff) {
                    rayQueryConfirmIntersectionEXT(rq);
                    rayQueryTerminateEXT(rq);
                    return vec3(0.0);
                }
            } else {
                rayQueryConfirmIntersectionEXT(rq);
                rayQueryTerminateEXT(rq);
                return vec3(0.0);
            }
        }
    }

    if (rayQueryGetIntersectionTypeEXT(rq, true) != gl_RayQueryCommittedIntersectionNoneEXT) {
        return vec3(0.0);
    }
    return transmittance;
}
#endif

// ============================================================================
// 2D Equirectangular HDRI Environment Evaluation & CDF Importance Sampling
// ============================================================================

vec3 rtEquirectUvToDir(vec2 uv) {
    float phi   = (uv.x - 0.5) * OPENPBR_TWO_PI;
    float theta = clamp(uv.y, 0.0, 1.0) * OPENPBR_PI;
    float sinT  = sin(theta);
    return vec3(sinT * cos(phi), cos(theta), sinT * sin(phi));
}

vec3 rtEvalDomeRadiance(vec3 worldDir) {
    vec3 total = vec3(0.0);
    uint lightCount = ubo.counts.x;
    for (uint i = 0u; i < lightCount; ++i) {
        GpuLight l = lights[i];
        if (uint(l.positionType.w + 0.5) != LIGHT_TYPE_DOME) {
            continue;
        }
        vec3 localDir = vec3(dot(l.domeRotRow0.xyz, worldDir),
                             dot(l.domeRotRow1.xyz, worldDir),
                             dot(l.domeRotRow2.xyz, worldDir));
        localDir = safeNormalize(localDir, worldDir);

        int envSlot = int(floor(l.extra.y + 0.5));
#if !defined(RT_ORACLE_NO_BINDLESS)
        if (envSlot >= 0 && envSlot < MAX_BINDLESS_TEXTURES) {
            vec2 uv = dirToEquirectUV(localDir);
            vec3 texVal = textureLod(bindlessTextures[nonuniformEXT(envSlot)], uv, 0.0).rgb;
            total += sanitizeColor(texVal) * l.colorParam.rgb * l.directionIntensity.w;
        } else {
            total += evalStudioDomeRadiance(localDir, l.colorParam.rgb, l.directionIntensity.w);
        }
#else
        total += evalStudioDomeRadiance(localDir, l.colorParam.rgb, l.directionIntensity.w);
#endif
    }
    return sanitizeColor(total);
}

uint rtGetDomeExcludeMask() {
    uint mask = 0u;
    uint lightCount = ubo.counts.x;
    for (uint i = 0u; i < lightCount; ++i) {
        if (uint(lights[i].positionType.w + 0.5) == LIGHT_TYPE_DOME) {
            mask |= (floatBitsToUint(lights[i].domeRotRow0.w) & 0xFFu);
        }
    }
    return mask;
}

bool rtHasActiveEnvCdf() {
    return envCdfHeader.domeLightIndex >= 0 &&
           envCdfHeader.width > 0u &&
           envCdfHeader.height > 0u &&
           uint(envCdfHeader.domeLightIndex) < ubo.counts.x;
}

float rtEvalEnvCdfPdfOmega(vec3 worldDir) {
    if (!rtHasActiveEnvCdf()) {
        return 0.0;
    }
    GpuLight l = lights[uint(envCdfHeader.domeLightIndex)];
    vec3 localDir = vec3(dot(l.domeRotRow0.xyz, worldDir),
                         dot(l.domeRotRow1.xyz, worldDir),
                         dot(l.domeRotRow2.xyz, worldDir));
    localDir = safeNormalize(localDir, worldDir);

    vec2 uv = dirToEquirectUV(localDir);
    uint w = envCdfHeader.width;
    uint h = envCdfHeader.height;
    uint x = min(uint(floor(clamp(uv.x, 0.0, 0.999999) * float(w))), w - 1u);
    uint y = min(uint(floor(clamp(uv.y, 0.0, 0.999999) * float(h))), h - 1u);

    float pdfUV = envPdfTable[y * w + x];
    float sinTheta = max(length(localDir.xz), 1e-6);
    return pdfUV / (2.0 * OPENPBR_PI * OPENPBR_PI * sinTheta);
}

bool rtSampleEnvCdf(vec2 xi, out vec3 outWorldDir, out vec3 outRadiance,
                    out float outPdfOmega, out uint outExcludeMask) {
    outWorldDir = vec3(0.0, 1.0, 0.0);
    outRadiance = vec3(0.0);
    outPdfOmega = 0.0;
    outExcludeMask = 0u;
    if (!rtHasActiveEnvCdf()) {
        return false;
    }

    uint w = envCdfHeader.width;
    uint h = envCdfHeader.height;

    // Binary search marginal CDF for row y
    float uV = clamp(xi.y, 0.0, 0.999999);
    uint lo = 0u;
    uint hi = h - 1u;
    while (lo < hi) {
        uint mid = (lo + hi) >> 1u;
        if (envMarginalCdf[mid] <= uV) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    uint y = lo;
    float prevMarg = (y > 0u) ? envMarginalCdf[y - 1u] : 0.0;
    float curMarg  = envMarginalCdf[y];
    float fracY    = (curMarg > prevMarg + 1e-12) ? clamp((uV - prevMarg) / (curMarg - prevMarg), 1e-3, 1.0 - 1e-3) : 0.5;

    // Binary search conditional CDF in row y for column x
    float uU = clamp(xi.x, 0.0, 0.999999);
    uint rowBase = y * w;
    lo = 0u;
    hi = w - 1u;
    while (lo < hi) {
        uint mid = (lo + hi) >> 1u;
        if (envCondCdf[rowBase + mid] <= uU) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    uint x = lo;
    float prevCond = (x > 0u) ? envCondCdf[rowBase + x - 1u] : 0.0;
    float curCond  = envCondCdf[rowBase + x];
    float fracX    = (curCond > prevCond + 1e-12) ? clamp((uU - prevCond) / (curCond - prevCond), 1e-3, 1.0 - 1e-3) : 0.5;

    vec2 uv = vec2((float(x) + fracX) / float(w), (float(y) + fracY) / float(h));
    vec3 localDir = rtEquirectUvToDir(uv);
    float sinTheta = max(length(localDir.xz), 1e-6);

    float pdfUV = envPdfTable[rowBase + x];
    outPdfOmega = pdfUV / (2.0 * OPENPBR_PI * OPENPBR_PI * sinTheta);
    if (outPdfOmega <= 1e-10) {
        return false;
    }

    // Transform local dome direction back to world space using transpose(domeWorldToLocal)
    GpuLight l = lights[uint(envCdfHeader.domeLightIndex)];
    mat3 localToWorld = mat3(l.domeRotRow0.xyz, l.domeRotRow1.xyz, l.domeRotRow2.xyz);
    outWorldDir = safeNormalize(localToWorld * localDir, localDir);
    outExcludeMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
    outRadiance = rtEvalDomeRadiance(outWorldDir);
    return true;
}

// ============================================================================
// Emissive-Triangle O(1) Vose Alias Table Sampling & Exact Solid-Angle MIS PDF
// ============================================================================

bool rtSampleEmissiveTri(vec3 shadePos, vec3 xi3, uint emissiveTriCount,
                         out vec3 outDir, out float outDist, out vec3 outRadiance,
                         out float outPdfOmega) {
    outDir = vec3(0.0, 1.0, 0.0);
    outDist = 0.0;
    outRadiance = vec3(0.0);
    outPdfOmega = 0.0;
    if (emissiveTriCount == 0u) {
        return false;
    }

    // O(1) Vose Alias draw
    float scaled = clamp(xi3.x, 0.0, 0.999999) * float(emissiveTriCount);
    uint idx = min(uint(floor(scaled)), emissiveTriCount - 1u);
    float uRem = fract(scaled);
    GpuAliasEntry aliasEntry = emissiveAlias[idx];
    if (uRem >= aliasEntry.prob) {
        idx = min(aliasEntry.alias, emissiveTriCount - 1u);
        aliasEntry = emissiveAlias[idx];
    }

    GpuEmissiveTri tri = emissiveTris[idx];
    vec3 p0 = tri.v0Area.xyz;
    vec3 p1 = tri.v1Inst.xyz;
    vec3 p2 = tri.v2Sub.xyz;

    // Uniform triangle barycentric mapping
    float su0 = sqrt(clamp(xi3.y, 0.0, 1.0));
    float b0  = 1.0 - su0;
    float b1  = clamp(xi3.z, 0.0, 1.0) * su0;
    float b2  = max(1.0 - b0 - b1, 0.0);
    vec3 lightPos = p0 * b0 + p1 * b1 + p2 * b2;

    vec3 toL = lightPos - shadePos;
    float d2 = dot(toL, toL);
    if (d2 <= 1e-10) {
        return false;
    }
    float dist = sqrt(d2);
    vec3 dir = toL / dist;

    vec3 triN = safeNormalize(cross(p1 - p0, p2 - p0), -dir);
    float cosLight = abs(dot(triN, -dir));
    if (cosLight <= 1e-5 || aliasEntry.pdfArea <= 1e-12) {
        return false;
    }

    outDir      = dir;
    outDist     = dist;
    outRadiance = sanitizeColor(tri.radiancePrim.rgb);
    outPdfOmega = aliasEntry.pdfArea * d2 / cosLight;
    return true;
}

// Exact analytical O(1) solid-angle PDF matching buildEmissiveAliasTable():
//   pdfArea = selectionProb / area = (area * PI * lum / totalPower) / area = PI * lum / totalPower
float rtEvalEmissiveTriPdfOmega(float hitDist, vec3 hitGeoN, vec3 rayDir,
                                vec3 emissiveRad, uint emissiveTriCount, float emissiveTotalPower) {
    if (emissiveTriCount == 0u || emissiveTotalPower <= 1e-8) {
        return 0.0;
    }
    float lum = openpbrLuminance(emissiveRad);
    if (lum <= 1e-4) {
        return 0.0;
    }
    float cosLight = abs(dot(hitGeoN, -rayDir));
    if (cosLight <= 1e-5) {
        return 0.0;
    }
    float pdfArea = (OPENPBR_PI * lum) / emissiveTotalPower;
    return pdfArea * (hitDist * hitDist) / cosLight;
}

// ============================================================================
// Unbiased Analytic UsdLux Light Sampling (Zero Clamps, Spherical-Cap SphereLight,
// Shaping Cone Cutoff, Exact MIS Intersection)
// ============================================================================

bool rtSampleAnalyticUsdLuxLight(uint lightIdx, vec3 shadePos, vec2 xi,
                                 out vec3 outDir, out float outDist, out vec3 outRadiance,
                                 out float outPdfOmega, out uint outExcludeMask, out bool outIsDelta) {
    outDir = vec3(0.0, 1.0, 0.0);
    outDist = 1e6;
    outRadiance = vec3(0.0);
    outPdfOmega = 0.0;
    outExcludeMask = 0u;
    outIsDelta = false;

    GpuLight l = lights[lightIdx];
    uint lType = uint(l.positionType.w + 0.5);
    float effInt = l.directionIntensity.w;
    if (effInt <= 0.0 || lType == LIGHT_TYPE_DOME) {
        return false;
    }

    outExcludeMask = floatBitsToUint(l.domeRotRow0.w) & 0xFFu;
    uint lFlags    = floatBitsToUint(l.domeRotRow1.w);
    float coneCos  = l.domeRotRow2.w;
    vec3 lightColor = max(l.colorParam.rgb, vec3(0.0));

    if (lType == LIGHT_TYPE_DISTANT) {
        vec3 toSun = safeNormalize(-l.directionIntensity.xyz, vec3(0.0, 1.0, 0.0));
        float halfAngle = clamp(l.colorParam.w * 0.5, 1e-4, 1.5);
        float cosMax = cos(halfAngle);
        float solidAngle = max(OPENPBR_TWO_PI * (1.0 - cosMax), 1e-8);
        if (halfAngle < 0.002) {
            outDir = toSun;
            outDist = 1e6;
            // normalize==true: intensity is irradiance; normalize==false: intensity is radiance * solidAngle
            float irrad = (l.extra.x > 0.5) ? effInt : (effInt * solidAngle);
            outRadiance = lightColor * irrad;
            outPdfOmega = 1.0;
            outIsDelta = true;
            return true;
        }
        float cosT = mix(cosMax, 1.0, clamp(xi.x, 0.0, 1.0));
        float sinT = sqrt(max(1.0 - cosT * cosT, 0.0));
        float phi  = OPENPBR_TWO_PI * xi.y;
        vec3 T, B;
        openpbrBuildONB(toSun, T, B);
        outDir = safeNormalize(T * (sinT * cos(phi)) + B * (sinT * sin(phi)) + toSun * cosT, toSun);
        outDist = 1e6;
        outPdfOmega = 1.0 / solidAngle;
        // Radiance L_e: if normalize==true, irradiance = L_e * solidAngle => L_e = effInt / solidAngle
        float radianceScalar = (l.extra.x > 0.5) ? (effInt / solidAngle) : effInt;
        outRadiance = lightColor * radianceScalar;
        outIsDelta = false;
        return true;
    }

    if (lType == LIGHT_TYPE_RECT) {
        float w = max(l.tangentUWidth.w, 1e-4);
        float h = max(l.tangentVHeight.w, 1e-4);
        float area = max(w * h, 1e-6);
        vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        vec3 lightPos = l.positionType.xyz +
                        l.tangentUWidth.xyz * ((xi.x - 0.5) * w) +
                        l.tangentVHeight.xyz * ((xi.y - 0.5) * h);
        vec3 toL = lightPos - shadePos;
        float d2 = dot(toL, toL);
        if (d2 <= 1e-10) {
            return false;
        }
        float dist = sqrt(d2);
        vec3 dir = toL / dist;

        bool twoSided = (l.extra.w > 0.5);
        float rawDot = dot(emitN, -dir);
        float cosL = twoSided ? abs(rawDot) : rawDot;
        if (cosL <= 1e-5) {
            return false;
        }
        if (coneCos > -0.99 && rawDot < coneCos) {
            return false;
        }

#if !defined(RT_ORACLE_NO_BINDLESS)
        int rectTexSlot = int(floor(l.extra.y + 0.5));
        if (rectTexSlot >= 0 && rectTexSlot < MAX_BINDLESS_TEXTURES) {
            lightColor *= sanitizeColor(textureLod(bindlessTextures[nonuniformEXT(rectTexSlot)], xi, 0.0).rgb);
        }
#endif

        // Exact UsdLux RectLight radiance (NO 0.35 floor, NO max(d2, 0.04) clamp!)
        float radScale = (l.extra.x > 0.5) ? (effInt / area) : effInt;
        outDir      = dir;
        outDist     = dist;
        outRadiance = lightColor * radScale;
        outPdfOmega = d2 / (area * cosL);
        outIsDelta  = false;
        return true;
    }

    if (lType == LIGHT_TYPE_DISK) {
        float radius = max(l.colorParam.w, 1e-4);
        float area = max(OPENPBR_PI * radius * radius, 1e-6);
        vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
        float r = radius * sqrt(clamp(xi.x, 0.0, 1.0));
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 lightPos = l.positionType.xyz +
                        l.tangentUWidth.xyz * (r * cos(phi)) +
                        l.tangentVHeight.xyz * (r * sin(phi));
        vec3 toL = lightPos - shadePos;
        float d2 = dot(toL, toL);
        if (d2 <= 1e-10) {
            return false;
        }
        float dist = sqrt(d2);
        vec3 dir = toL / dist;

        bool twoSided = (l.extra.w > 0.5);
        float rawDot = dot(emitN, -dir);
        float cosL = twoSided ? abs(rawDot) : rawDot;
        if (cosL <= 1e-5) {
            return false;
        }
        if (coneCos > -0.99 && rawDot < coneCos) {
            return false;
        }

        float radScale = (l.extra.x > 0.5) ? (effInt / area) : effInt;
        outDir      = dir;
        outDist     = dist;
        outRadiance = lightColor * radScale;
        outPdfOmega = d2 / (area * cosL);
        outIsDelta  = false;
        return true;
    }

    if (lType == LIGHT_TYPE_SPHERE) {
        bool treatAsPoint = (lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u;
        vec3 toCenter = l.positionType.xyz - shadePos;
        float d2 = dot(toCenter, toCenter);
        if (d2 <= 1e-10) {
            return false;
        }
        float distC = sqrt(d2);
        vec3 cDir = toCenter / distC;
        float radius = max(l.colorParam.w, 1e-4);

        if (treatAsPoint || distC <= radius * 1.001) {
            outDir = cDir;
            outDist = distC;
            float intensity = (l.extra.x > 0.5) ? effInt : (effInt * OPENPBR_PI * radius * radius);
            outRadiance = lightColor * (intensity / d2);
            outPdfOmega = 1.0;
            outIsDelta = true;
            return true;
        }

        // Exact solid-angle spherical-cap sampling (zero max(d2, 0.04) clamp!)
        float sinThetaMax2 = clamp((radius * radius) / d2, 0.0, 0.999999);
        float cosThetaMax  = sqrt(max(1.0 - sinThetaMax2, 0.0));
        float solidAngle   = max(OPENPBR_TWO_PI * (1.0 - cosThetaMax), 1e-8);

        float cosTheta = mix(cosThetaMax, 1.0, clamp(xi.x, 0.0, 1.0));
        float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
        float phi = OPENPBR_TWO_PI * xi.y;

        vec3 T, B;
        openpbrBuildONB(cDir, T, B);
        vec3 dir = safeNormalize(T * (sinTheta * cos(phi)) + B * (sinTheta * sin(phi)) + cDir * cosTheta, cDir);
        float dc2 = distC * distC;
        float disc = max(radius * radius - dc2 * sinTheta * sinTheta, 0.0);
        float hitDist = max(distC * cosTheta - sqrt(disc), 1e-4);

        if (coneCos > -0.99) {
            vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
            if (dot(emitN, -dir) < coneCos) {
                return false;
            }
        }

        // UsdLux SphereLight: normalize==true divides radiance by surface area (4*PI*r^2)
        float radScale = (l.extra.x > 0.5) ? (effInt / max(4.0 * OPENPBR_PI * radius * radius, 1e-6)) : effInt;
        outDir      = dir;
        outDist     = hitDist;
        outRadiance = lightColor * radScale;
        outPdfOmega = 1.0 / solidAngle;
        outIsDelta  = false;
        return true;
    }

    if (lType == LIGHT_TYPE_CYLINDER) {
        float radius = max(l.colorParam.w, 1e-4);
        float len    = max(l.tangentUWidth.w, 1e-4);
        vec3 axisU   = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
        vec3 T, B;
        openpbrBuildONB(axisU, T, B);
        float s = (xi.x - 0.5) * len;
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 cylN = safeNormalize(T * cos(phi) + B * sin(phi), T);
        vec3 lightPos = l.positionType.xyz + axisU * s + cylN * radius;
        vec3 toL = lightPos - shadePos;
        float d2 = dot(toL, toL);
        if (d2 <= 1e-10) {
            return false;
        }
        float dist = sqrt(d2);
        vec3 dir = toL / dist;
        float cosL = dot(cylN, -dir);
        if (cosL <= 1e-5) {
            return false;
        }
        float area = max(OPENPBR_TWO_PI * radius * len, 1e-6);
        float radScale = (l.extra.x > 0.5) ? (effInt / area) : effInt;
        outDir      = dir;
        outDist     = dist;
        outRadiance = lightColor * radScale;
        outPdfOmega = d2 / (area * cosL);
        outIsDelta  = false;
        return true;
    }

    return false;
}

// Analytical intersection of a ray (origin, dir) against all finite UsdLux area lights
// (matching rtSampleAnalyticUsdLuxLight 1-to-1 for unbiased BSDF MIS!)
bool rtIntersectAnalyticUsdLuxLights(vec3 origin, vec3 dir, float maxDist,
                                     out float outDist, out vec3 outRadiance, out float outLightPdfOmega) {
    outDist = maxDist;
    outRadiance = vec3(0.0);
    outLightPdfOmega = 0.0;
    bool hitAny = false;

    uint lightCount = ubo.counts.x;
    uint analyticCount = 0u;
    for (uint i = 0u; i < lightCount; ++i) {
        if (uint(lights[i].positionType.w + 0.5) != LIGHT_TYPE_DOME && lights[i].directionIntensity.w > 0.0) {
            ++analyticCount;
        }
    }
    if (analyticCount == 0u) {
        return false;
    }

    for (uint i = 0u; i < lightCount; ++i) {
        GpuLight l = lights[i];
        uint lType = uint(l.positionType.w + 0.5);
        float effInt = l.directionIntensity.w;
        if (effInt <= 0.0 || lType == LIGHT_TYPE_DOME) {
            continue;
        }
        vec3 lightColor = max(l.colorParam.rgb, vec3(0.0));
        float coneCos = l.domeRotRow2.w;

        if (lType == LIGHT_TYPE_RECT) {
            vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
            bool twoSided = (l.extra.w > 0.5);
            float rawDot = dot(emitN, -dir);
            float cosL = twoSided ? abs(rawDot) : rawDot;
            if (cosL <= 1e-5 || (coneCos > -0.99 && rawDot < coneCos)) {
                continue;
            }
            float denom = dot(dir, emitN);
            if (abs(denom) <= 1e-6) continue;
            float t = dot(l.positionType.xyz - origin, emitN) / denom;
            if (t <= 1e-4 || t >= outDist) continue;

            vec3 hitP = origin + dir * t;
            vec3 d = hitP - l.positionType.xyz;
            float w = max(l.tangentUWidth.w, 1e-4);
            float h = max(l.tangentVHeight.w, 1e-4);
            float u = dot(d, l.tangentUWidth.xyz) / w + 0.5;
            float v = dot(d, l.tangentVHeight.xyz) / h + 0.5;
            if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) continue;

#if !defined(RT_ORACLE_NO_BINDLESS)
            int rectTexSlot = int(floor(l.extra.y + 0.5));
            if (rectTexSlot >= 0 && rectTexSlot < MAX_BINDLESS_TEXTURES) {
                lightColor *= sanitizeColor(textureLod(bindlessTextures[nonuniformEXT(rectTexSlot)], vec2(u, v), 0.0).rgb);
            }
#endif
            float area = max(w * h, 1e-6);
            float radScale = (l.extra.x > 0.5) ? (effInt / area) : effInt;
            outDist = t;
            outRadiance = lightColor * radScale;
            outLightPdfOmega = (t * t) / (area * cosL * float(analyticCount));
            hitAny = true;
        } else if (lType == LIGHT_TYPE_DISK) {
            vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
            bool twoSided = (l.extra.w > 0.5);
            float rawDot = dot(emitN, -dir);
            float cosL = twoSided ? abs(rawDot) : rawDot;
            if (cosL <= 1e-5 || (coneCos > -0.99 && rawDot < coneCos)) {
                continue;
            }
            float denom = dot(dir, emitN);
            if (abs(denom) <= 1e-6) continue;
            float t = dot(l.positionType.xyz - origin, emitN) / denom;
            if (t <= 1e-4 || t >= outDist) continue;

            vec3 hitP = origin + dir * t;
            vec3 d = hitP - l.positionType.xyz;
            float u = dot(d, l.tangentUWidth.xyz);
            float v = dot(d, l.tangentVHeight.xyz);
            float radius = max(l.colorParam.w, 1e-4);
            if (u * u + v * v > radius * radius) continue;

            float area = max(OPENPBR_PI * radius * radius, 1e-6);
            float radScale = (l.extra.x > 0.5) ? (effInt / area) : effInt;
            outDist = t;
            outRadiance = lightColor * radScale;
            outLightPdfOmega = (t * t) / (area * cosL * float(analyticCount));
            hitAny = true;
        } else if (lType == LIGHT_TYPE_SPHERE) {
            uint lFlags = floatBitsToUint(l.domeRotRow1.w);
            if ((lFlags & GPU_LIGHT_FLAG_TREAT_AS_POINT) != 0u) continue;
            float radius = max(l.colorParam.w, 1e-4);
            vec3 oc = origin - l.positionType.xyz;
            float distC2 = dot(oc, oc);
            if (distC2 <= radius * radius * 1.002) continue;
            float b = dot(oc, dir);
            float c = distC2 - radius * radius;
            float disc = b * b - c;
            if (disc < 0.0) continue;
            float t = -b - sqrt(disc);
            if (t <= 1e-4 || t >= outDist) continue;
            if (coneCos > -0.99) {
                vec3 emitN = safeNormalize(l.directionIntensity.xyz, vec3(0.0, -1.0, 0.0));
                if (dot(emitN, -dir) < coneCos) continue;
            }
            float sinThetaMax2 = clamp((radius * radius) / distC2, 0.0, 0.999999);
            float cosThetaMax  = sqrt(max(1.0 - sinThetaMax2, 0.0));
            float solidAngle   = max(OPENPBR_TWO_PI * (1.0 - cosThetaMax), 1e-8);
            float radScale = (l.extra.x > 0.5) ? (effInt / max(4.0 * OPENPBR_PI * radius * radius, 1e-6)) : effInt;
            outDist = t;
            outRadiance = lightColor * radScale;
            outLightPdfOmega = 1.0 / (solidAngle * float(analyticCount));
            hitAny = true;
        } else if (lType == LIGHT_TYPE_CYLINDER) {
            float radius = max(l.colorParam.w, 1e-4);
            float len    = max(l.tangentUWidth.w, 1e-4);
            vec3  axisU  = safeNormalize(l.tangentUWidth.xyz, vec3(1.0, 0.0, 0.0));
            vec3  oc     = origin - l.positionType.xyz;
            vec3  dPerp  = dir - axisU * dot(dir, axisU);
            vec3  ocPerp = oc  - axisU * dot(oc,  axisU);
            float a = dot(dPerp, dPerp);
            if (a <= 1e-10) continue;
            float b = dot(ocPerp, dPerp);
            float c = dot(ocPerp, ocPerp) - radius * radius;
            float disc = b * b - a * c;
            if (disc < 0.0) continue;
            float t = (-b - sqrt(disc)) / a;
            if (t <= 1e-4 || t >= outDist) continue;
            vec3  hitP = origin + dir * t;
            vec3  rel  = hitP - l.positionType.xyz;
            float sAxis = dot(rel, axisU);
            if (abs(sAxis) > 0.5 * len) continue;
            vec3  cylN = safeNormalize(rel - axisU * sAxis, vec3(0.0, 1.0, 0.0));
            float cosL = dot(cylN, -dir);
            if (cosL <= 1e-5) continue;
            float area = max(OPENPBR_TWO_PI * radius * len, 1e-6);
            float radScale = (l.extra.x > 0.5) ? (effInt / area) : effInt;
            outDist = t;
            outRadiance = lightColor * radScale;
            outLightPdfOmega = (t * t) / (area * cosL * float(analyticCount));
            hitAny = true;
        }
    }

    return hitAny;
}

// Evaluate all non-delta DistantLights on escaped sky rays (separate from finite area-light intersection
// so infinite suns never overwrite closer Rect/Disk/Sphere/Cylinder lights or drop DomeLight radiance!).
// misMode: 0 = NEE+MIS, 1 = BSDF-only, 2 = NEE-only.
vec3 rtEvalDistantLightsMis(vec3 dir, float prevBsdfPdf, float pAnalytic, uint analyticCount,
                            bool prevWasDelta, uint misMode) {
    if (analyticCount == 0u) {
        return vec3(0.0);
    }
    vec3 total = vec3(0.0);
    uint lightCount = ubo.counts.x;
    for (uint i = 0u; i < lightCount; ++i) {
        GpuLight l = lights[i];
        uint lType = uint(l.positionType.w + 0.5);
        float effInt = l.directionIntensity.w;
        if (effInt <= 0.0 || lType != LIGHT_TYPE_DISTANT) {
            continue;
        }
        float halfAngle = clamp(l.colorParam.w * 0.5, 1e-4, 1.5);
        if (halfAngle < 0.002) {
            continue; // Delta directional sun cannot be hit by non-delta BSDF ray
        }
        vec3 toSun = safeNormalize(-l.directionIntensity.xyz, vec3(0.0, 1.0, 0.0));
        float cosMax = cos(halfAngle);
        if (dot(dir, toSun) < cosMax) {
            continue;
        }
        float solidAngle = max(OPENPBR_TWO_PI * (1.0 - cosMax), 1e-8);
        float radScale = (l.extra.x > 0.5) ? (effInt / solidAngle) : effInt;
        float wMis = 1.0;
        if (!prevWasDelta) {
            if (misMode == 2u) {
                wMis = 0.0;
            } else if (misMode == 0u) {
                float lightPdf = pAnalytic / (solidAngle * float(analyticCount));
                wMis = rtMisPowerWeight(prevBsdfPdf, lightPdf);
            }
        }
        total += max(l.colorParam.rgb, vec3(0.0)) * radScale * wMis;
    }
    return sanitizeColor(total);
}

// Compute unified NEE category selection probabilities (summing strictly to 1.0)
void rtComputeNeeCategoryProbs(uint emissiveTriCount,
                               out uint outAnalyticCount,
                               out float outPAnalytic, out float outPDome, out float outPEmissive) {
    uint lightCount = ubo.counts.x;
    outAnalyticCount = 0u;
    for (uint i = 0u; i < lightCount; ++i) {
        if (uint(lights[i].positionType.w + 0.5) != LIGHT_TYPE_DOME && lights[i].directionIntensity.w > 0.0) {
            ++outAnalyticCount;
        }
    }

    bool hasAnalytic = (outAnalyticCount > 0u);
    bool hasDome     = rtHasActiveEnvCdf();
    bool hasEmissive = (emissiveTriCount > 0u);

    float wA = hasAnalytic ? 0.50 : 0.0;
    float wD = hasDome     ? 0.25 : 0.0;
    float wE = hasEmissive ? 0.25 : 0.0;
    float wSum = wA + wD + wE;
    if (wSum <= 1e-6) {
        outPAnalytic = 0.0;
        outPDome     = 0.0;
        outPEmissive = 0.0;
        return;
    }
    float inv = 1.0 / wSum;
    outPAnalytic = wA * inv;
    outPDome     = wD * inv;
    outPEmissive = wE * inv;
}

// Unified single-sample NEE across UsdLux Analytic Lights + 2D HDRI Dome CDF + Emissive Alias Table
bool rtSampleUnifiedNEE(vec3 shadePos, vec4 xi4, uint emissiveTriCount,
                        out vec3 outDir, out float outDist, out vec3 outRadiance,
                        out float outPdfOmega, out uint outExcludeMask, out bool outIsDelta) {
    outDir = vec3(0.0, 1.0, 0.0);
    outDist = 0.0;
    outRadiance = vec3(0.0);
    outPdfOmega = 0.0;
    outExcludeMask = 0u;
    outIsDelta = false;

    uint analyticCount = 0u;
    float pAnalytic = 0.0, pDome = 0.0, pEmissive = 0.0;
    rtComputeNeeCategoryProbs(emissiveTriCount, analyticCount, pAnalytic, pDome, pEmissive);
    if (pAnalytic + pDome + pEmissive <= 1e-6) {
        return false;
    }

    float uCat = xi4.w;
    if (uCat < pAnalytic && analyticCount > 0u) {
        float uSel = clamp(uCat / max(pAnalytic, 1e-6), 0.0, 0.999999);
        uint targetOrdinal = min(uint(floor(uSel * float(analyticCount))), analyticCount - 1u);
        uint lightCount = ubo.counts.x;
        uint chosenLightIdx = 0u;
        uint seen = 0u;
        for (uint i = 0u; i < lightCount; ++i) {
            if (uint(lights[i].positionType.w + 0.5) != LIGHT_TYPE_DOME && lights[i].directionIntensity.w > 0.0) {
                if (seen == targetOrdinal) {
                    chosenLightIdx = i;
                    break;
                }
                ++seen;
            }
        }
        float pdfL = 0.0;
        if (!rtSampleAnalyticUsdLuxLight(chosenLightIdx, shadePos, xi4.xy,
                                         outDir, outDist, outRadiance, pdfL, outExcludeMask, outIsDelta)) {
            return false;
        }
        outPdfOmega = pdfL * pAnalytic / float(analyticCount);
        return outPdfOmega > 1e-12;
    } else if (uCat < pAnalytic + pDome && pDome > 0.0) {
        float pdfE = 0.0;
        if (!rtSampleEnvCdf(xi4.xy, outDir, outRadiance, pdfE, outExcludeMask)) {
            return false;
        }
        outDist = 1e6;
        outPdfOmega = pdfE * pDome;
        outIsDelta = false;
        return outPdfOmega > 1e-12;
    } else if (pEmissive > 0.0) {
        float pdfT = 0.0;
        if (!rtSampleEmissiveTri(shadePos, xi4.xyz, emissiveTriCount,
                                 outDir, outDist, outRadiance, pdfT)) {
            return false;
        }
        outPdfOmega = pdfT * pEmissive;
        outExcludeMask = 0u;
        outIsDelta = false;
        return outPdfOmega > 1e-12;
    }

    return false;
}

#endif // USD_VK_RT_LIGHT_SAMPLING_GLSL
