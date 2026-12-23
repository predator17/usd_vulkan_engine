// ============================================================================
// ASWF OpenPBR Surface v1.1.2 Multi-Lobe GLSL BSDF Library (Vulkan 1.3 / GLSL 460)
// ============================================================================
// Shared between Phase 3B verification tests and Phase 3C deferred + hardware-RT
// Lumen-style GI shaders.
//
// Exact std430 / std140 GPU contract matches C++ `usd_vk::GpuOpenPBRMaterial`
// in `src/material/openpbr_material.hpp` byte-for-byte (240 bytes).
// ============================================================================

#ifndef USD_VK_OPENPBR_BSDF_GLSL
#define USD_VK_OPENPBR_BSDF_GLSL

const float OPENPBR_PI      = 3.14159265358979323846;
const float OPENPBR_INV_PI  = 0.31830988618379067154;
const float OPENPBR_TWO_PI  = 6.28318530717958647692;
const float OPENPBR_EPS     = 1e-6;
const float OPENPBR_MIN_ALPHA = 1e-3;

const uint OPENPBR_FLAG_THIN_WALLED   = 1u << 0;
const uint OPENPBR_FLAG_PROCEDURAL    = 1u << 1;
const uint OPENPBR_FLAG_EMISSIVE      = 1u << 2;
const uint OPENPBR_FLAG_TRANSMISSIVE  = 1u << 3;
const uint OPENPBR_FLAG_ALPHA_CUTOUT  = 1u << 4;

const uint OPENPBR_LOBE_DIFFUSE      = 0u;
const uint OPENPBR_LOBE_SPECULAR     = 1u;
const uint OPENPBR_LOBE_COAT         = 2u;
const uint OPENPBR_LOBE_FUZZ         = 3u;
const uint OPENPBR_LOBE_TRANSMISSION = 4u;

// Exact 240-byte std430 struct matching C++ `usd_vk::GpuOpenPBRMaterial`
struct GpuOpenPBRMaterial {
    vec4  baseColorWeight;               // offset 0:   rgb = base_color, a = base_weight
    vec4  baseRoughMetalSpecWeightIor;   // offset 16:  x = base_diffuse_roughness, y = base_metalness, z = specular_weight, w = specular_ior
    vec4  specularColorRoughness;        // offset 32:  rgb = specular_color, a = specular_roughness
    vec4  specularAnisoTransWeightDepth; // offset 48:  x = specular_anisotropy, y = specular_rotation, z = transmission_weight, w = transmission_depth
    vec4  transmissionColorOpacity;      // offset 64:  rgb = transmission_color, a = geometry_opacity
    vec4  coatColorWeight;               // offset 80:  rgb = coat_color, a = coat_weight
    vec4  coatRoughIorDarkAniso;         // offset 96:  x = coat_roughness, y = coat_ior, z = coat_darkening, w = coat_anisotropy
    vec4  fuzzColorWeight;               // offset 112: rgb = fuzz_color, a = fuzz_weight
    vec4  fuzzRoughThinFilm;             // offset 128: x = fuzz_roughness, y = thin_film_weight, z = thin_film_thickness (um), w = thin_film_ior
    vec4  emissionColorLuminance;        // offset 144: rgb = emission_color, a = emission_luminance (nits)
    vec4  geometryParams;                // offset 160: x = normal_scale, y = subsurface_weight, z = subsurface_radius, w = subsurface_scatter_anisotropy
    vec4  subsurfaceColorPad;            // offset 176: rgb = subsurface_color, a = reserved
    ivec4 texIndices0;                   // offset 192: x = baseColor, y = metallic, z = roughness, w = normal (-1 = unbound)
    ivec4 texIndices1;                   // offset 208: x = emission, y = coatRoughness, z = transmission, w = opacity (-1 = unbound)
    uvec4 flags;                         // offset 224: x = bitFlags, y = sourceKind, z = shaderPipelineId, w = materialId
};

struct OpenPBREvalResult {
    vec3  bsdf;
    vec3  diffuse;
    vec3  specular;
    vec3  coat;
    vec3  fuzz;
    vec3  transmission;
    float pdf;
};

struct OpenPBRSample {
    vec3  L;
    vec3  weight;
    vec3  bsdf;
    float pdf;
    uint  lobe;
};

// ============================================================================
// Math & Orthonormal Basis Helpers
// ============================================================================

float openpbrSqr(float x) { return x * x; }
vec3  openpbrSqr(vec3 x)  { return x * x; }

float openpbrPow5(float x) {
    float x2 = x * x;
    return x2 * x2 * x;
}

float openpbrPow6(float x) {
    float x2 = x * x;
    return x2 * x2 * x2;
}

float openpbrLuminance(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

void openpbrBuildONB(vec3 N, out vec3 T, out vec3 B) {
    // Duff et al. (JCGT 2017) branchless orthonormal basis
    float s = (N.z >= 0.0) ? 1.0 : -1.0;
    float a = -1.0 / (s + N.z);
    float b = N.x * N.y * a;
    T = vec3(1.0 + s * N.x * N.x * a, s * b, -s * N.x);
    B = vec3(b, s + N.y * N.y * a, -N.y);
}

void openpbrRotateTangentFrame(vec3 N, inout vec3 T, inout vec3 B, float rotationTurns) {
    if (abs(rotationTurns) < 1e-5) {
        return;
    }
    float angle = rotationTurns * OPENPBR_TWO_PI;
    float c = cos(angle);
    float s = sin(angle);
    vec3 T2 = normalize(c * T + s * B);
    vec3 B2 = normalize(cross(N, T2));
    T = T2;
    B = B2;
}

vec3 openpbrToLocal(vec3 w, vec3 T, vec3 B, vec3 N) {
    return vec3(dot(w, T), dot(w, B), dot(w, N));
}

vec3 openpbrToWorld(vec3 w, vec3 T, vec3 B, vec3 N) {
    return normalize(w.x * T + w.y * B + w.z * N);
}

// ============================================================================
// OpenPBR Anisotropy & Coat Roughening
// ============================================================================

vec2 openpbrAnisotropyAlpha(float roughness, float anisotropy) {
    float r2 = roughness * roughness;
    float invA = 1.0 - clamp(anisotropy, 0.0, 0.99);
    float ax = r2 * sqrt(2.0 / (1.0 + invA * invA));
    float ay = invA * ax;
    return max(vec2(ax, ay), vec2(OPENPBR_MIN_ALPHA));
}

float openpbrCoatEffectiveRoughness(float specRoughness, float coatRoughness, float coatWeight) {
    float rSpec4 = openpbrSqr(openpbrSqr(specRoughness));
    float rCoat4 = openpbrSqr(openpbrSqr(coatRoughness));
    float roughened = pow(min(1.0, rSpec4 + 2.0 * rCoat4), 0.25);
    return mix(specRoughness, roughened, coatWeight);
}

// ============================================================================
// Fresnel Models: Dielectric, Hoffman-Schlick F82 Conductor, Airy Thin-Film
// ============================================================================

float openpbrIorToF0(float ior) {
    return openpbrSqr((ior - 1.0) / max(ior + 1.0, OPENPBR_EPS));
}

vec3 openpbrF0ToIor(vec3 F0) {
    vec3 s = sqrt(clamp(F0, vec3(0.01), vec3(0.99)));
    return (vec3(1.0) + s) / max(vec3(1.0) - s, vec3(1e-4));
}

// Exact unpolarized dielectric Fresnel (Lagarde 2013)
float openpbrFresnelDielectric(float cosTheta, float eta) {
    float c = clamp(cosTheta, 0.0, 1.0);
    float g2 = eta * eta + c * c - 1.0;
    if (g2 <= 0.0) {
        return 1.0; // Total internal reflection
    }
    float g = sqrt(g2);
    float a = (g - c) / max(g + c, OPENPBR_EPS);
    float b = ((g + c) * c - 1.0) / max((g - c) * c + 1.0, OPENPBR_EPS);
    return 0.5 * a * a * (1.0 + b * b);
}

vec2 openpbrFresnelDielectricPolarized(float cosTheta, float eta) {
    float c = clamp(cosTheta, 0.0, 1.0);
    float cos2 = c * c;
    float sin2 = max(1.0 - cos2, 0.0);
    float t0 = max(eta * eta - sin2, 0.0);
    float t1 = t0 + cos2;
    float t2 = 2.0 * sqrt(t0) * c;
    float Rs = (t1 - t2) / max(t1 + t2, OPENPBR_EPS);

    float t3 = cos2 * t0 + sin2 * sin2;
    float t4 = t2 * sin2;
    float Rp = Rs * (t3 - t4) / max(t3 + t4, OPENPBR_EPS);
    return vec2(Rp, Rs);
}

// OpenPBR F82-tint conductor Fresnel (Hoffman 2019 / OpenPBR v1.1.2 spec)
vec3 openpbrFresnelConductorF82(float cosTheta, vec3 F0, vec3 F82) {
    const float kCosMax = 1.0 / 7.0;
    const float kFactor = 1.0 / (kCosMax * openpbrPow6(1.0 - kCosMax));
    float x = clamp(cosTheta, 0.0, 1.0);
    vec3 schlickMax = mix(F0, vec3(1.0), openpbrPow5(1.0 - kCosMax));
    vec3 a = schlickMax * (vec3(1.0) - F82) * kFactor;
    vec3 f = mix(F0, vec3(1.0), openpbrPow5(1.0 - x)) - a * x * openpbrPow6(1.0 - x);
    return clamp(f, vec3(0.0), vec3(1.0));
}

// Spectral antialiasing sensitivity curve (Belcour & Barla, SIGGRAPH 2017)
vec3 openpbrEvalSensitivity(float opdMeters, vec3 phaseShift) {
    float phase = OPENPBR_TWO_PI * opdMeters;
    const vec3 val = vec3(5.4856e-13, 4.4201e-13, 5.2481e-13);
    const vec3 pos = vec3(1.6810e+06, 1.7953e+06, 2.2084e+06);
    const vec3 var = vec3(4.3278e+09, 9.3046e+09, 6.6121e+09);
    vec3 xyz = val * sqrt(OPENPBR_TWO_PI * var) * cos(pos * phase + phaseShift) * exp(-var * phase * phase);
    xyz.x   += 9.7470e-14 * sqrt(OPENPBR_TWO_PI * 4.5282e+09) *
               cos(2.2399e+06 * phase + phaseShift.x) * exp(-4.5282e+09 * phase * phase);
    return xyz / 1.0685e-7;
}

// Belcour/Airy thin-film interference Fresnel (thicknessUm in micrometers per OpenPBR v1.1.2)
vec3 openpbrFresnelAiry(float cosTheta,
                        float thinFilmThicknessUm,
                        float thinFilmIor,
                        float substrateIor,
                        bool isMetal,
                        vec3 metalF0,
                        vec3 metalF82)
{
    const mat3 kXyzToRgb = mat3(
         2.3706743, -0.5138850,  0.0052982,
        -0.9000405,  1.4253036, -0.0146949,
        -0.4706338,  0.0885814,  1.0093968
    );

    float c = clamp(cosTheta, 0.0, 1.0);
    float eta1 = 1.0;
    float eta2 = max(thinFilmIor, 1.0001);
    float sin2T = (1.0 - c * c) * openpbrSqr(eta1 / eta2);
    float cosThetaT = sqrt(max(1.0 - sin2T, 0.0));

    // Interface 1->2 (air to thin film)
    vec2 R12 = (cosThetaT <= 0.0) ? vec2(1.0) : openpbrFresnelDielectricPolarized(c, eta2 / eta1);
    vec2 T121 = max(vec2(1.0) - R12, vec2(0.0));

    // Interface 2->3 (thin film to substrate)
    vec3 R23p;
    vec3 R23s;
    vec3 eta3 = isMetal ? openpbrF0ToIor(metalF0) : vec3(max(substrateIor, 1.0001));
    if (isMetal) {
        vec3 f = openpbrFresnelConductorF82(cosThetaT, metalF0, metalF82);
        R23p = f;
        R23s = f;
    } else {
        vec2 r23 = openpbrFresnelDielectricPolarized(cosThetaT, eta3.x / eta2);
        R23p = vec3(r23.x);
        R23s = vec3(r23.y);
    }

    // Reflection phase shifts
    float cosBrewster = cos(atan(eta2 / eta1));
    vec2 phi21 = vec2((c < cosBrewster) ? 0.0 : OPENPBR_PI, OPENPBR_PI);
    vec3 phi23 = vec3(
        (eta3.x < eta2) ? OPENPBR_PI : 0.0,
        (eta3.y < eta2) ? OPENPBR_PI : 0.0,
        (eta3.z < eta2) ? OPENPBR_PI : 0.0
    );

    vec3 r123p = sqrt(max(R12.x * R23p, vec3(0.0)));
    vec3 r123s = sqrt(max(R12.y * R23s, vec3(0.0)));

    // Optical path difference in meters (1 um = 1e-6 m)
    float opdMeters = 2.0 * eta2 * cosThetaT * max(thinFilmThicknessUm, 0.0) * 1.0e-6;

    // Parallel polarization Airy series (m = 0..2)
    vec3 Rp0 = (T121.x * T121.x * R23p) / max(vec3(1.0) - R12.x * R23p, vec3(1e-5));
    vec3 I = vec3(R12.x) + Rp0;
    vec3 Cm = Rp0 - vec3(T121.x);
    for (int m = 1; m <= 2; ++m) {
        Cm *= r123p;
        vec3 Sm = 2.0 * openpbrEvalSensitivity(float(m) * opdMeters, float(m) * (phi23 + vec3(phi21.x)));
        I += Cm * Sm;
    }

    // Perpendicular polarization Airy series (m = 0..2)
    vec3 Rs0 = (T121.y * T121.y * R23s) / max(vec3(1.0) - R12.y * R23s, vec3(1e-5));
    I += vec3(R12.y) + Rs0;
    Cm = Rs0 - vec3(T121.y);
    for (int m = 1; m <= 2; ++m) {
        Cm *= r123s;
        vec3 Sm = 2.0 * openpbrEvalSensitivity(float(m) * opdMeters, float(m) * (phi23 + vec3(phi21.y)));
        I += Cm * Sm;
    }

    I *= 0.5;
    return clamp(kXyzToRgb * I, vec3(0.0), vec3(1.0));
}

// ============================================================================
// GGX Microfacet NDF, Anisotropic Smith G1/G2 & Multi-Scattering Compensation
// ============================================================================

float openpbrGgxD(vec3 H, vec2 alpha) {
    vec2 He = H.xy / alpha;
    float denom = dot(He, He) + H.z * H.z;
    return 1.0 / max(OPENPBR_PI * alpha.x * alpha.y * denom * denom, OPENPBR_EPS);
}

float openpbrGgxLambda(vec3 W, vec2 alpha) {
    float wz = max(abs(W.z), OPENPBR_EPS);
    vec2 aW = alpha * W.xy;
    return 0.5 * (-1.0 + sqrt(1.0 + dot(aW, aW) / (wz * wz)));
}

float openpbrGgxG1(vec3 W, vec2 alpha) {
    return 1.0 / (1.0 + openpbrGgxLambda(W, alpha));
}

// Height-correlated anisotropic Smith masking-shadowing G2 (Heitz 2014)
float openpbrGgxG2(vec3 V, vec3 L, vec2 alpha) {
    return 1.0 / (1.0 + openpbrGgxLambda(V, alpha) + openpbrGgxLambda(L, alpha));
}

// Analytic GGX directional albedo (MaterialX rational quadratic fit)
vec2 openpbrGgxDirAlbedoAB(float NdotV, float avgAlpha) {
    float x  = clamp(NdotV, 0.0, 1.0);
    float y  = clamp(avgAlpha, 0.0, 1.0);
    float x2 = x * x;
    float y2 = y * y;
    vec4 r = vec4(0.1003, 0.9345, 1.0, 1.0) +
             vec4(-0.6303, -2.323, -1.765, 0.2281) * x +
             vec4(9.748, 2.229, 8.263, 15.94) * y +
             vec4(-2.038, -3.748, 11.53, -55.83) * x * y +
             vec4(29.34, 1.424, 28.96, 13.08) * x2 +
             vec4(-8.245, -0.7684, -7.507, 41.26) * y2 +
             vec4(-26.44, 1.436, -36.11, 54.9) * x2 * y +
             vec4(19.99, 0.2913, 15.86, 300.2) * x * y2 +
             vec4(-5.448, 0.6286, 33.37, -285.1) * x2 * y2;
    return clamp(r.xy / max(r.zw, vec2(OPENPBR_EPS)), vec2(0.0), vec2(1.0));
}

vec3 openpbrGgxDirAlbedo(float NdotV, float avgAlpha, vec3 F0, vec3 F90) {
    vec2 ab = openpbrGgxDirAlbedoAB(NdotV, avgAlpha);
    return F0 * ab.x + F90 * ab.y;
}

// Turquin multi-scattering energy compensation factor
vec3 openpbrGgxMultiScatter(float NdotV, float avgAlpha, vec3 F0) {
    vec2 ab = openpbrGgxDirAlbedoAB(NdotV, avgAlpha);
    float Ess = clamp(ab.x + ab.y, 1e-4, 1.0);
    vec3 Favg = F0 + (vec3(1.0) - F0) * (1.0 / 21.0);
    return vec3(1.0) + Favg * ((1.0 - Ess) / Ess);
}

// VNDF Importance Sampling (Dupuy & Benyoub 2023)
vec3 openpbrSampleGgxVNDF(vec2 xi, vec3 Vlocal, vec2 alpha) {
    vec3 Vh = normalize(vec3(Vlocal.xy * alpha, max(Vlocal.z, OPENPBR_EPS)));
    float phi = OPENPBR_TWO_PI * xi.x;
    float z = (1.0 - xi.y) * (1.0 + Vh.z) - Vh.z;
    float sinTheta = sqrt(clamp(1.0 - z * z, 0.0, 1.0));
    vec3 c = vec3(sinTheta * cos(phi), sinTheta * sin(phi), z);
    vec3 Hh = c + Vh;
    return normalize(vec3(Hh.xy * alpha, max(Hh.z, 0.0)));
}

// ============================================================================
// Energy-Compensated Oren-Nayar (EON) Diffuse (OpenPBR v1.1.2 Spec)
// ============================================================================

const float OPENPBR_FUJII_C1 = 0.5 - 2.0 / (3.0 * OPENPBR_PI);
const float OPENPBR_FUJII_C2 = 2.0 / 3.0 - 28.0 / (15.0 * OPENPBR_PI);

float openpbrEonFujiiDirAlbedo(float cosTheta, float roughness) {
    float c = clamp(cosTheta, OPENPBR_EPS, 1.0);
    float A = 1.0 / (1.0 + OPENPBR_FUJII_C1 * roughness);
    float B = roughness * A;
    float Si = sqrt(max(0.0, 1.0 - c * c));
    float G = Si * (acos(c) - Si * c) + 2.0 * ((Si / c) * (1.0 - Si * Si * Si) - Si) / 3.0;
    return clamp(A + B * G * OPENPBR_INV_PI, 0.0, 1.0);
}

float openpbrEonFujiiAvgAlbedo(float roughness) {
    float A = 1.0 / (1.0 + OPENPBR_FUJII_C1 * roughness);
    return A * (1.0 + OPENPBR_FUJII_C2 * roughness);
}

// Returns BRDF value (already divided by PI)
vec3 openpbrEvalDiffuseEON(float NdotV, float NdotL, float LdotV, float roughness, vec3 albedo) {
    float s = LdotV - NdotL * NdotV;
    float stinv = (s > 0.0) ? (s / max(max(NdotL, NdotV), OPENPBR_EPS)) : s;

    float A = 1.0 / (1.0 + OPENPBR_FUJII_C1 * roughness);
    vec3 singleScatter = albedo * A * (1.0 + roughness * stinv);

    float eV = openpbrEonFujiiDirAlbedo(NdotV, roughness);
    float eL = openpbrEonFujiiDirAlbedo(NdotL, roughness);
    float eAvg = openpbrEonFujiiAvgAlbedo(roughness);

    vec3 rhoMS = (albedo * albedo * eAvg) / max(vec3(1.0) - albedo * max(0.0, 1.0 - eAvg), vec3(1e-4));
    vec3 multiScatter = rhoMS * max(OPENPBR_EPS, 1.0 - eV) * max(OPENPBR_EPS, 1.0 - eL) /
                        max(OPENPBR_EPS, 1.0 - eAvg);

    return (singleScatter + multiScatter) * OPENPBR_INV_PI;
}

// ============================================================================
// Zeltner LTC Microfiber Fuzz / Sheen (OpenPBR v1.1.2 Spec)
// ============================================================================

float openpbrZeltnerSheenDirAlbedo(float NdotV, float roughness) {
    float x = clamp(NdotV, 0.0, 1.0);
    float y = clamp(roughness, 0.01, 1.0);
    float s = y * (0.0206607 + 1.58491 * y) / (0.0379424 + y * (1.32227 + y));
    float m = y * (-0.193854 + y * (-1.14885 + y * (1.7932 - 0.95943 * y * y))) / (0.046391 + y);
    float o = y * (0.000654023 + (-0.0207818 + 0.119681 * y) * y) / (1.26264 + y * (-1.92021 + y));
    float val = exp(-0.5 * openpbrSqr((x - m) / max(s, 1e-4))) / max(s * sqrt(OPENPBR_TWO_PI), 1e-4) + o;
    return clamp(val, 0.0, 1.0);
}

float openpbrZeltnerLtcAInv(float NdotV, float roughness) {
    float x = clamp(NdotV, 0.0, 1.0);
    float y = clamp(roughness, 0.01, 1.0);
    return (2.58126 * x + 0.813703 * y) * y / max(1.0 + 0.310327 * x * x + 2.60994 * x * y, 1e-4);
}

float openpbrZeltnerLtcBInv(float NdotV, float roughness) {
    float x = clamp(NdotV, 0.0, 1.0);
    float y = clamp(roughness, 0.01, 1.0);
    return sqrt(max(1.0 - x, 0.0)) * (y - 1.0) * y * y * y /
           max(0.0000254053 + 1.71228 * x - 1.71506 * x * y + 1.34174 * y * y, 1e-5);
}

// Returns sheen BRDF value (cosine-weighted LTC divided by NdotL for BRDF convention)
float openpbrEvalZeltnerSheen(vec3 L, vec3 V, vec3 N, float NdotV, float NdotL, float roughness, out float dirAlbedoV) {
    dirAlbedoV = openpbrZeltnerSheenDirAlbedo(NdotV, roughness);
    if (NdotL <= OPENPBR_EPS) {
        return 0.0;
    }

    vec3 X = V - N * NdotV;
    float len2 = dot(X, X);
    vec3 Y;
    if (len2 > 1e-8) {
        X *= inversesqrt(len2);
        Y = cross(N, X);
    } else {
        openpbrBuildONB(N, X, Y);
    }

    vec3 w = vec3(dot(L, X), dot(L, Y), NdotL);
    float aInv = openpbrZeltnerLtcAInv(NdotV, roughness);
    float bInv = openpbrZeltnerLtcBInv(NdotV, roughness);
    vec3 wo = vec3(aInv * w.x + bInv * w.z, aInv * w.y, w.z);
    float woLen2 = max(dot(wo, wo), OPENPBR_EPS);
    float ltcPdf = max(wo.z, 0.0) * OPENPBR_INV_PI * openpbrSqr(aInv / woLen2);
    return (dirAlbedoV * ltcPdf) / max(NdotL, OPENPBR_EPS);
}

// ============================================================================
// Linear HDR Emission (in nits, modulated by coat Fresnel)
// ============================================================================

vec3 evalOpenPBREmission(const GpuOpenPBRMaterial mat, vec3 N, vec3 V) {
    float lum = max(mat.emissionColorLuminance.a, 0.0);
    if (lum <= 0.0) {
        return vec3(0.0);
    }
    vec3 rad = max(mat.emissionColorLuminance.rgb, vec3(0.0)) * lum;
    float coatWeight = clamp(mat.coatColorWeight.a, 0.0, 1.0);
    if (coatWeight > 0.0) {
        float NdotV = clamp(dot(N, V), 0.0, 1.0);
        float coatIor = max(mat.coatRoughIorDarkAniso.y, 1.0);
        float f0Coat = openpbrIorToF0(coatIor);
        float transmit = (1.0 - f0Coat) * (1.0 - openpbrPow5(1.0 - NdotV));
        vec3 coatedRad = rad * mat.coatColorWeight.rgb * transmit;
        rad = mix(rad, coatedRad, coatWeight);
    }
    return rad;
}

// ============================================================================
// Effective Dielectric IOR Under Coat & Specular Weight Modulation
// ============================================================================

float openpbrComputeEffectiveEtaS(float specIor, float coatIor, float coatWeight, float specWeight) {
    float ratio = specIor / max(coatIor, 1.0);
    float invRatio = coatIor / max(specIor, 1.0);
    float ratioTirFix = (ratio > 1.0) ? ratio : invRatio;
    float etaS = mix(specIor, ratioTirFix, coatWeight);
    float f0 = openpbrIorToF0(etaS);
    float scaledF0 = clamp(specWeight * f0, 0.0, 0.99999);
    float eps = sign(etaS - 1.0) * sqrt(scaledF0);
    return (1.0 + eps) / max(1.0 - eps, 1e-4);
}

// ============================================================================
// Full Multi-Lobe OpenPBR v1.1.2 BSDF Evaluation
vec3 openpbrSafeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-12) ? (v * inversesqrt(len2)) : fallback;
}

vec3 openpbrBeerLambertTransmittance(vec3 transColor, float transDepth, float pathLength) {
    vec3 c = clamp(transColor, vec3(0.0), vec3(1.0));
    if (transDepth <= 1e-6) {
        return c;
    }
    vec3 sigmaA = max(-log(max(c, vec3(1e-4))) / transDepth, vec3(0.0));
    return exp(-sigmaA * max(pathLength, 0.0));
}

// ============================================================================
// Main 8-Lobe OpenPBR v1.1.2 BSDF Evaluation
// ============================================================================

OpenPBREvalResult evalOpenPBR(const GpuOpenPBRMaterial mat,
                              vec3 N, vec3 T, vec3 B,
                              vec3 V, vec3 L)
{
    OpenPBREvalResult res;
    res.bsdf         = vec3(0.0);
    res.diffuse      = vec3(0.0);
    res.specular     = vec3(0.0);
    res.coat         = vec3(0.0);
    res.fuzz         = vec3(0.0);
    res.transmission = vec3(0.0);
    res.pdf          = 0.0;

    float NdotV = dot(N, V);
    if (NdotV <= OPENPBR_EPS) {
        return res;
    }
    float NdotL = dot(N, L);

    // Unpack parameters
    vec3  baseColor            = max(mat.baseColorWeight.rgb, vec3(0.0));
    float baseWeight           = clamp(mat.baseColorWeight.a, 0.0, 1.0);
    float baseDiffuseRoughness = clamp(mat.baseRoughMetalSpecWeightIor.x, 0.0, 1.0);
    float metalness            = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    float specWeight           = max(mat.baseRoughMetalSpecWeightIor.z, 0.0);
    float specIor              = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    vec3  specColor            = max(mat.specularColorRoughness.rgb, vec3(0.0));
    float specRoughness        = clamp(mat.specularColorRoughness.a, 0.0, 1.0);
    float specAniso            = clamp(mat.specularAnisoTransWeightDepth.x, 0.0, 1.0);
    float specRotation         = mat.specularAnisoTransWeightDepth.y;
    float transWeight          = clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    float transDepth           = max(mat.specularAnisoTransWeightDepth.w, 0.0);
    vec3  transColor           = clamp(mat.transmissionColorOpacity.rgb, vec3(0.0), vec3(1.0));

    vec3  coatColor            = clamp(mat.coatColorWeight.rgb, vec3(0.0), vec3(1.0));
    float coatWeight           = clamp(mat.coatColorWeight.a, 0.0, 1.0);
    float coatRoughness        = clamp(mat.coatRoughIorDarkAniso.x, 0.0, 1.0);
    float coatIor              = max(mat.coatRoughIorDarkAniso.y, 1.0);
    float coatDarkening        = clamp(mat.coatRoughIorDarkAniso.z, 0.0, 1.0);
    float coatAniso            = clamp(mat.coatRoughIorDarkAniso.w, 0.0, 1.0);

    vec3  fuzzColor            = clamp(mat.fuzzColorWeight.rgb, vec3(0.0), vec3(1.0));
    float fuzzWeight           = clamp(mat.fuzzColorWeight.a, 0.0, 1.0);
    float fuzzRoughness        = clamp(mat.fuzzRoughThinFilm.x, 0.0, 1.0);
    float thinFilmWeight       = clamp(mat.fuzzRoughThinFilm.y, 0.0, 1.0);
    float thinFilmThicknessUm  = max(mat.fuzzRoughThinFilm.z, 0.0);
    float thinFilmIor          = max(mat.fuzzRoughThinFilm.w, 1.0);

    float sssWeight            = clamp(mat.geometryParams.y, 0.0, 1.0);
    vec3  sssColor             = clamp(mat.subsurfaceColorPad.rgb, vec3(0.0), vec3(1.0));
    bool  thinWalled           = (mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;

    // Tangent rotation for anisotropic specular
    vec3 specT = T;
    vec3 specB = B;
    openpbrRotateTangentFrame(N, specT, specB, specRotation);

    vec3 Vlocal = openpbrToLocal(V, specT, specB, N);
    vec3 Llocal = openpbrToLocal(L, specT, specB, N);

    // Coat-modulated effective specular roughness & dielectric IOR
    float effSpecRough = openpbrCoatEffectiveRoughness(specRoughness, coatRoughness, coatWeight);
    vec2  specAlpha    = openpbrAnisotropyAlpha(effSpecRough, specAniso);
    float avgSpecAlpha = sqrt(specAlpha.x * specAlpha.y);
    float etaS         = openpbrComputeEffectiveEtaS(specIor, coatIor, coatWeight, specWeight);
    float specF0Scalar = openpbrIorToF0(etaS);

    vec2  coatAlpha    = openpbrAnisotropyAlpha(coatRoughness, coatAniso);
    float avgCoatAlpha = sqrt(coatAlpha.x * coatAlpha.y);
    float coatF0       = openpbrIorToF0(coatIor);

    // Coat darkening (OpenPBR v1.1.2 exact internal reflection formula)
    float kCoat = 1.0 - (1.0 - coatF0) / max(coatIor * coatIor, 1.0);
    vec3 eMetal = baseColor * clamp(specWeight, 0.0, 1.0);
    vec3 eDiel  = mix(baseColor, sssColor, sssWeight);
    vec3 eBase  = mix(eDiel, eMetal, metalness);
    vec3 baseDarkening = (1.0 - kCoat) / max(vec3(1.0) - eBase * kCoat, vec3(1e-4));
    vec3 coatDarkMod   = mix(vec3(1.0), baseDarkening, coatWeight * coatDarkening);
    vec3 coatTintMod   = mix(vec3(1.0), coatColor, coatWeight);

    // Fuzz directional albedo & substrate transmission
    float fuzzDirAlbedo = (fuzzWeight > 0.0) ? openpbrZeltnerSheenDirAlbedo(NdotV, fuzzRoughness) : 0.0;
    float belowFuzz = max(1.0 - fuzzWeight * fuzzDirAlbedo, 0.0);

    // Coat directional albedo & substrate transmission
    float coatDirAlbedo = (coatWeight > 0.0)
        ? openpbrGgxDirAlbedo(NdotV, avgCoatAlpha, vec3(coatF0), vec3(1.0)).x
        : 0.0;
    vec3 belowCoat = max(vec3(1.0) - coatWeight * coatDirAlbedo, vec3(0.0)) * coatTintMod * coatDarkMod;

    // ------------------------------------------------------------------------
    // Case A: Transmission Hemisphere (NdotL < 0)
    // ------------------------------------------------------------------------
    if (NdotL < -OPENPBR_EPS) {
        if (transWeight <= 1e-4 || metalness >= 0.999) {
            return res;
        }
        float absNdotL = -NdotL;
        // OpenPBR v1.1.2 §3.6: thin-walled surfaces ignore transmission_depth and tint directly by
        // transColor; solid dielectrics with transDepth > 0 apply Beer-Lambert extinction sigma_a
        // over the oblique unit-slab path length (1 / cosTheta_t), avoiding algebraic cancellation.
        vec3 transTint = (thinWalled || transDepth <= 1e-6)
            ? transColor
            : openpbrBeerLambertTransmittance(transColor, transDepth, min(1.0 / max(absNdotL, 0.25), 4.0));

        if (thinWalled) {
            // Thin-walled slab transmission (symmetric GGX mirrored lobe)
            vec3 Lmirrored = openpbrSafeNormalize(L + 2.0 * absNdotL * N, N);
            vec3 H = openpbrSafeNormalize(V + Lmirrored, N);
            vec3 Hlocal = openpbrToLocal(H, specT, specB, N);
            float VdotH = clamp(dot(V, H), 0.0, 1.0);
            float D = openpbrGgxD(Hlocal, specAlpha);
            float G = openpbrGgxG2(Vlocal, openpbrToLocal(Lmirrored, specT, specB, N), specAlpha);
            float F = openpbrFresnelDielectric(VdotH, etaS);
            vec3 btdf = transTint * (1.0 - F) * D * G / max(4.0 * NdotV * absNdotL, 1e-4);
            res.transmission = belowFuzz * belowCoat * (1.0 - metalness) * transWeight * btdf;
            res.bsdf = res.transmission;
            float G1V = openpbrGgxG1(Vlocal, specAlpha);
            res.pdf = transWeight * (1.0 - metalness) * (D * G1V / max(4.0 * NdotV, 1e-4));
        } else {
            // Solid dielectric microfacet refraction (Walter et al. EGSR 2007)
            float eta = max(etaS, 1.001);
            vec3 Ht = -(V + eta * L);
            float htLen = length(Ht);
            if (htLen > OPENPBR_EPS) {
                Ht /= htLen;
                if (dot(Ht, N) < 0.0) {
                    Ht = -Ht;
                }
                vec3 HtLocal = openpbrToLocal(Ht, specT, specB, N);
                float VdotH = dot(V, Ht);
                float LdotH = dot(L, Ht);
                if (VdotH > 0.0 && LdotH < 0.0) {
                    float D = openpbrGgxD(HtLocal, specAlpha);
                    float G = openpbrGgxG2(Vlocal, vec3(Llocal.xy, abs(Llocal.z)), specAlpha);
                    float F = openpbrFresnelDielectric(VdotH, eta);
                    float denom = openpbrSqr(VdotH + eta * LdotH);
                    float jacobian = (eta * eta * abs(LdotH)) / max(denom, 1e-5);
                    vec3 btdf = transTint * (1.0 - F) * D * G * abs(VdotH) * jacobian /
                                max(NdotV * absNdotL, 1e-4);
                    res.transmission = belowFuzz * belowCoat * (1.0 - metalness) * transWeight * btdf;
                    res.bsdf = res.transmission;
                    float G1V = openpbrGgxG1(Vlocal, specAlpha);
                    res.pdf = transWeight * (1.0 - metalness) * D * G1V * abs(VdotH) * jacobian /
                              max(NdotV, 1e-4);
                }
            }
        }
        return res;
    }

    if (NdotL <= OPENPBR_EPS) {
        return res;
    }

    // ------------------------------------------------------------------------
    // Case B: Reflection Hemisphere (NdotL > 0)
    // ------------------------------------------------------------------------
    vec3 H = openpbrSafeNormalize(V + L, N);
    float VdotH = clamp(dot(V, H), 0.0, 1.0);
    float LdotV = clamp(dot(L, V), -1.0, 1.0);
    vec3 Hlocal = openpbrToLocal(H, specT, specB, N);

    // 1) Base Dielectric Diffuse (EON)
    vec3 diffuseBrdf = openpbrEvalDiffuseEON(NdotV, NdotL, LdotV, baseDiffuseRoughness,
                                             baseWeight * baseColor);

    // 2) Base Dielectric Specular (with optional Airy thin-film + multi-scatter)
    float Dspec = openpbrGgxD(Hlocal, specAlpha);
    float Gspec = openpbrGgxG2(Vlocal, Llocal, specAlpha);
    float G1Vspec = openpbrGgxG1(Vlocal, specAlpha);

    vec3 Fdielectric = vec3(openpbrFresnelDielectric(VdotH, etaS));
    if (thinFilmWeight > 0.0 && thinFilmThicknessUm > 0.0) {
        vec3 FairyDiel = openpbrFresnelAiry(VdotH, thinFilmThicknessUm, thinFilmIor,
                                            etaS, false, vec3(0.0), vec3(0.0));
        Fdielectric = mix(Fdielectric, FairyDiel, thinFilmWeight);
    }
    vec3 msDiel = openpbrGgxMultiScatter(NdotV, avgSpecAlpha, vec3(specF0Scalar));
    vec3 dielSpecBrdf = specColor * Fdielectric * msDiel * (Dspec * Gspec / max(4.0 * NdotV * NdotL, 1e-4));

    vec3 dielSpecAlbedo = openpbrGgxDirAlbedo(NdotV, avgSpecAlpha, vec3(specF0Scalar), vec3(1.0));
    vec3 belowDielSpec  = max(vec3(1.0) - dielSpecAlbedo, vec3(0.0));

    // Opaque vs transmissive dielectric substrate
    vec3 dielectricBaseDiff = belowDielSpec * (1.0 - transWeight) * diffuseBrdf;
    vec3 dielectricBaseSpec = dielSpecBrdf;

    // 3) Base Conductor / Metal (F82 edge-tint + optional Airy thin-film + multi-scatter)
    vec3 metalF0  = clamp(baseWeight * baseColor, vec3(0.0), vec3(1.0));
    vec3 metalF82 = clamp(specColor, vec3(0.0), vec3(1.0));
    vec3 Fmetal   = openpbrFresnelConductorF82(VdotH, metalF0, metalF82);
    if (thinFilmWeight > 0.0 && thinFilmThicknessUm > 0.0) {
        vec3 FairyMetal = openpbrFresnelAiry(VdotH, thinFilmThicknessUm, thinFilmIor,
                                             1.0, true, metalF0, metalF82);
        Fmetal = mix(Fmetal, FairyMetal, thinFilmWeight);
    }
    vec3 msMetal = openpbrGgxMultiScatter(NdotV, avgSpecAlpha, metalF0);
    vec3 metalBrdf = clamp(specWeight, 0.0, 1.0) * Fmetal * msMetal *
                     (Dspec * Gspec / max(4.0 * NdotV * NdotL, 1e-4));

    // Combine dielectric & conductor base
    vec3 baseDiffuse  = (1.0 - metalness) * dielectricBaseDiff;
    vec3 baseSpecular = mix(dielectricBaseSpec, metalBrdf, metalness);

    // 4) Clearcoat GGX Layer
    vec3 coatBrdf = vec3(0.0);
    float coatPdf = 0.0;
    if (coatWeight > 0.0) {
        vec3 Vcoat = openpbrToLocal(V, T, B, N);
        vec3 Lcoat = openpbrToLocal(L, T, B, N);
        vec3 Hcoat = openpbrToLocal(H, T, B, N);
        float Dcoat = openpbrGgxD(Hcoat, coatAlpha);
        float Gcoat = openpbrGgxG2(Vcoat, Lcoat, coatAlpha);
        float G1Vcoat = openpbrGgxG1(Vcoat, coatAlpha);
        float Fcoat = openpbrFresnelDielectric(VdotH, coatIor);
        vec3 msCoat = openpbrGgxMultiScatter(NdotV, avgCoatAlpha, vec3(coatF0));
        coatBrdf = coatWeight * Fcoat * msCoat * (Dcoat * Gcoat / max(4.0 * NdotV * NdotL, 1e-4));
        coatPdf  = Dcoat * G1Vcoat / max(4.0 * NdotV, 1e-4);
    }

    // 5) Fuzz / Sheen Layer (Zeltner LTC)
    vec3 fuzzBrdf = vec3(0.0);
    if (fuzzWeight > 0.0) {
        float dummyDirAlbedo = 0.0;
        float sheenVal = openpbrEvalZeltnerSheen(L, V, N, NdotV, NdotL, fuzzRoughness, dummyDirAlbedo);
        fuzzBrdf = fuzzWeight * fuzzColor * sheenVal;
    }

    // Energy-conserving vertical layering: Fuzz over Coat over Base
    res.diffuse  = belowFuzz * belowCoat * baseDiffuse;
    res.specular = belowFuzz * belowCoat * baseSpecular;
    res.coat     = belowFuzz * coatBrdf;
    res.fuzz     = fuzzBrdf;
    res.bsdf     = res.diffuse + res.specular + res.coat + res.fuzz;

    // Combined MIS sampling PDF matching sampleOpenPBR
    float wCoat = coatWeight * coatF0 * 2.0;
    float wSpec = mix(specF0Scalar, 1.0, metalness) * clamp(specWeight, 0.0, 1.0);
    float wDiff = (1.0 - metalness) * (1.0 - transWeight) * baseWeight;
    float wFuzz = fuzzWeight * 0.25;
    float wSum  = max(wCoat + wSpec + wDiff + wFuzz, OPENPBR_EPS);

    float specPdf = Dspec * G1Vspec / max(4.0 * NdotV, 1e-4);
    float diffPdf = NdotL * OPENPBR_INV_PI;
    res.pdf = (wCoat * coatPdf + wSpec * specPdf + (wDiff + wFuzz) * diffPdf) / wSum;
    return res;
}

vec3 evalOpenPBRSimple(const GpuOpenPBRMaterial mat, vec3 N, vec3 V, vec3 L) {
    vec3 T, B;
    openpbrBuildONB(N, T, B);
    return evalOpenPBR(mat, N, T, B, V, L).bsdf;
}

// ============================================================================
// Multi-Lobe Importance Sampling (For Phase 3C Hardware-RT Lumen GI Gather)
// ============================================================================

OpenPBRSample sampleOpenPBR(const GpuOpenPBRMaterial mat,
                            vec3 N, vec3 T, vec3 B,
                            vec3 V, vec3 xi)
{
    OpenPBRSample s;
    s.L      = N;
    s.weight = vec3(0.0);
    s.bsdf   = vec3(0.0);
    s.pdf    = 0.0;
    s.lobe   = OPENPBR_LOBE_DIFFUSE;

    float NdotV = dot(N, V);
    if (NdotV <= OPENPBR_EPS) {
        return s;
    }

    float baseWeight    = clamp(mat.baseColorWeight.a, 0.0, 1.0);
    float metalness     = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    float specWeight    = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0);
    float specIor       = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    float specRoughness = clamp(mat.specularColorRoughness.a, 0.0, 1.0);
    float specAniso     = clamp(mat.specularAnisoTransWeightDepth.x, 0.0, 1.0);
    float specRotation  = mat.specularAnisoTransWeightDepth.y;
    float transWeight   = clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);

    float coatWeight    = clamp(mat.coatColorWeight.a, 0.0, 1.0);
    float coatRoughness = clamp(mat.coatRoughIorDarkAniso.x, 0.0, 1.0);
    float coatIor       = max(mat.coatRoughIorDarkAniso.y, 1.0);
    float coatAniso     = clamp(mat.coatRoughIorDarkAniso.w, 0.0, 1.0);
    float fuzzWeight    = clamp(mat.fuzzColorWeight.a, 0.0, 1.0);
    bool  thinWalled    = (mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;

    vec3 specT = T;
    vec3 specB = B;
    openpbrRotateTangentFrame(N, specT, specB, specRotation);

    float effSpecRough = openpbrCoatEffectiveRoughness(specRoughness, coatRoughness, coatWeight);
    vec2  specAlpha    = openpbrAnisotropyAlpha(effSpecRough, specAniso);
    vec2  coatAlpha    = openpbrAnisotropyAlpha(coatRoughness, coatAniso);
    float etaS         = openpbrComputeEffectiveEtaS(specIor, coatIor, coatWeight, specWeight);
    float specF0       = openpbrIorToF0(etaS);
    float coatF0       = openpbrIorToF0(coatIor);

    float wCoat  = coatWeight * coatF0 * 2.0;
    float wSpec  = mix(specF0, 1.0, metalness) * specWeight;
    float wTrans = (1.0 - metalness) * transWeight;
    float wDiff  = (1.0 - metalness) * (1.0 - transWeight) * baseWeight + fuzzWeight * 0.25;
    float wSum   = max(wCoat + wSpec + wTrans + wDiff, OPENPBR_EPS);

    float pCoat  = wCoat / wSum;
    float pSpec  = wSpec / wSum;
    float pTrans = wTrans / wSum;

    float u = xi.z;
    if (u < pCoat && coatWeight > 0.0) {
        s.lobe = OPENPBR_LOBE_COAT;
        vec3 Vloc = openpbrToLocal(V, T, B, N);
        vec3 Hloc = openpbrSampleGgxVNDF(xi.xy, Vloc, coatAlpha);
        vec3 Lloc = reflect(-Vloc, Hloc);
        s.L = openpbrToWorld(Lloc, T, B, N);
    } else if (u < pCoat + pSpec) {
        s.lobe = OPENPBR_LOBE_SPECULAR;
        vec3 Vloc = openpbrToLocal(V, specT, specB, N);
        vec3 Hloc = openpbrSampleGgxVNDF(xi.xy, Vloc, specAlpha);
        vec3 Lloc = reflect(-Vloc, Hloc);
        s.L = openpbrToWorld(Lloc, specT, specB, N);
    } else if (u < pCoat + pSpec + pTrans && transWeight > 1e-4) {
        s.lobe = OPENPBR_LOBE_TRANSMISSION;
        vec3 Vloc = openpbrToLocal(V, specT, specB, N);
        vec3 Hloc = openpbrSampleGgxVNDF(xi.xy, Vloc, specAlpha);
        vec3 H = openpbrToWorld(Hloc, specT, specB, N);
        if (thinWalled) {
            vec3 R = reflect(-V, H);
            s.L = normalize(R - 2.0 * dot(R, N) * N);
        } else {
            s.L = refract(-V, H, 1.0 / max(etaS, 1.001));
            if (dot(s.L, s.L) < 1e-6) {
                // Total internal reflection fallback
                s.L = reflect(-V, H);
                s.lobe = OPENPBR_LOBE_SPECULAR;
            } else {
                s.L = normalize(s.L);
            }
        }
    } else {
        s.lobe = (fuzzWeight > 0.5 && baseWeight < 0.1) ? OPENPBR_LOBE_FUZZ : OPENPBR_LOBE_DIFFUSE;
        // Cosine-weighted hemisphere sampling
        float r = sqrt(clamp(xi.x, 0.0, 1.0));
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 Lloc = vec3(r * cos(phi), r * sin(phi), sqrt(max(0.0, 1.0 - xi.x)));
        s.L = openpbrToWorld(Lloc, T, B, N);
    }

    OpenPBREvalResult evalRes = evalOpenPBR(mat, N, T, B, V, s.L);
    s.bsdf = evalRes.bsdf;
    s.pdf  = evalRes.pdf;
    float absCos = abs(dot(N, s.L));
    if (s.pdf > OPENPBR_EPS && absCos > OPENPBR_EPS) {
        s.weight = (s.bsdf * absCos) / s.pdf;
    }
    return s;
}

#endif // USD_VK_OPENPBR_BSDF_GLSL
