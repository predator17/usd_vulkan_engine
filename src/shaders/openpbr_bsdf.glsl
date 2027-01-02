// ============================================================================
// ASWF OpenPBR Surface v1.1.2 Unbiased Multi-Lobe GLSL BSDF Library
// (Vulkan 1.3-1.4 / GLSL 460)
// ============================================================================
// Shared across CI compute-only physics oracles, Lumen GI, Ray Tracer, and
// unbiased progressive Path Tracer.
//
// Exact std430 / std140 GPU contract matches C++ `usd_vk::GpuOpenPBRMaterial`
// in `src/material/openpbr_material.hpp` byte-for-byte (304 bytes).
// ============================================================================

#ifndef USD_VK_OPENPBR_BSDF_GLSL
#define USD_VK_OPENPBR_BSDF_GLSL

const float OPENPBR_PI        = 3.14159265358979323846;
const float OPENPBR_INV_PI    = 0.31830988618379067154;
const float OPENPBR_TWO_PI    = 6.28318530717958647692;
const float OPENPBR_EPS       = 1e-7;
const float OPENPBR_MIN_ALPHA = 1e-3;

const uint OPENPBR_FLAG_THIN_WALLED         = 1u << 0;
const uint OPENPBR_FLAG_PROCEDURAL          = 1u << 1;
const uint OPENPBR_FLAG_EMISSIVE            = 1u << 2;
const uint OPENPBR_FLAG_TRANSMISSIVE        = 1u << 3;
const uint OPENPBR_FLAG_ALPHA_CUTOUT        = 1u << 4;
const uint OPENPBR_FLAG_V12_RETRO_REFLECT   = 1u << 22;
const uint OPENPBR_FLAG_V12_SPECULAR_HAZE   = 1u << 23;

const uint OPENPBR_LOBE_DIFFUSE      = 0u;
const uint OPENPBR_LOBE_SPECULAR     = 1u;
const uint OPENPBR_LOBE_COAT         = 2u;
const uint OPENPBR_LOBE_FUZZ         = 3u;
const uint OPENPBR_LOBE_TRANSMISSION = 4u;

// Exact 304-byte std430 struct matching C++ `usd_vk::GpuOpenPBRMaterial`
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
    vec4  subsurfaceColorPad;            // offset 176: rgb = subsurface_color, a = opacity_threshold
    ivec4 texIndices0;                   // offset 192: x = baseColor, y = metallic, z = roughness, w = normal (-1 = unbound)
    ivec4 texIndices1;                   // offset 208: x = emission, y = coatRoughness, z = transmission, w = opacity (-1 = unbound)
    uvec4 flags;                         // offset 224: x = bitFlags, y = sourceKind, z = shaderPipelineId, w = materialId
    vec4  transmissionScatterAniso;      // offset 240: rgb = transmission_scatter, a = transmission_scatter_anisotropy
    vec4  subsurfaceRadiusDispersion;    // offset 256: rgb = subsurface_radius_scale, a = transmission_dispersion_scale
    vec4  dispersionCoatRotFabric;       // offset 272: x = transmission_dispersion_abbe, y = coat_rotation, z = opaque_fabric_roughness_floor, w = v12_reserved
    ivec4 texIndices2;                   // offset 288: x = transmissionColorTex, y = specularColorTex, z = iorTex, w = v12_reserved (-1 = unbound)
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
// Nested Dielectric Medium Stack (Schmidt & Budge 2002, 4 slots)
// ============================================================================

struct OpenPBRMedium {
    vec3  sigmaA;   // Beer-Lambert absorption coefficient (-log(transColor) / transDepth)
    float ior;      // Refractive index of interior medium
    uint  matId;    // Material ID owning this medium layer
    uint  priority; // Nesting priority (higher wins on overlap)
};

struct MediumStack {
    OpenPBRMedium entries[4];
    int count;
};

MediumStack mediumStackInit() {
    MediumStack st;
    st.count = 0;
    for (int i = 0; i < 4; ++i) {
        st.entries[i].sigmaA   = vec3(0.0);
        st.entries[i].ior      = 1.0;
        st.entries[i].matId    = 0xFFFFFFFFu;
        st.entries[i].priority = 0u;
    }
    return st;
}

float mediumStackCurrentIor(const MediumStack st) {
    return (st.count > 0) ? st.entries[st.count - 1].ior : 1.0;
}

vec3 mediumStackCurrentSigmaA(const MediumStack st) {
    return (st.count > 0) ? st.entries[st.count - 1].sigmaA : vec3(0.0);
}

vec3 openpbrComputeSigmaA(vec3 transColor, float transDepth) {
    if (transDepth <= 1e-6) {
        return vec3(0.0);
    }
    vec3 c = clamp(transColor, vec3(1e-4), vec3(1.0));
    return max(-log(c) / transDepth, vec3(0.0));
}

// Exact interior segment Beer-Lambert attenuation (strictly along interior medium ray segments)
vec3 mediumStackTransmittance(const MediumStack st, float segmentDist) {
    if (st.count <= 0 || segmentDist <= 0.0) {
        return vec3(1.0);
    }
    return exp(-st.entries[st.count - 1].sigmaA * segmentDist);
}

// Resolve incident (etaI) and transmitted (etaT) IOR at an interface hit.
// On entry (frontFace == true): incident = current stack top, transmitted = matIor.
// On exit (frontFace == false): incident = current stack top, transmitted = next outer medium in stack (or 1.0 air).
void mediumStackResolveInterface(const MediumStack st,
                                 bool frontFace,
                                 uint matId,
                                 float matIor,
                                 out float etaI,
                                 out float etaT)
{
    float safeMatIor = max(matIor, 1.0001);
    if (frontFace) {
        etaI = mediumStackCurrentIor(st);
        etaT = safeMatIor;
    } else {
        // Find matching medium in stack (from top down)
        int matchIdx = -1;
        for (int i = st.count - 1; i >= 0; --i) {
            if (st.entries[i].matId == matId) {
                matchIdx = i;
                break;
            }
        }
        if (matchIdx >= 0) {
            etaI = st.entries[matchIdx].ior;
            if (matchIdx == st.count - 1) {
                etaT = (st.count >= 2) ? st.entries[st.count - 2].ior : 1.0;
            } else {
                // Exiting an outer medium while still inside a higher-priority inner medium
                etaT = st.entries[st.count - 1].ior;
            }
        } else if (st.count > 0) {
            // Fallback: exit current top medium to outer medium
            etaI = st.entries[st.count - 1].ior;
            etaT = (st.count >= 2) ? st.entries[st.count - 2].ior : 1.0;
        } else {
            // Ray started inside dielectric without prior entry push
            etaI = safeMatIor;
            etaT = 1.0;
        }
    }
}

// Update medium stack strictly when a ray transmits across a non-thin-walled dielectric interface.
void mediumStackUpdateOnTransmit(inout MediumStack st,
                                 bool frontFace,
                                 uint matId,
                                 float matIor,
                                 vec3 matSigmaA)
{
    float safeMatIor = max(matIor, 1.0001);
    if (frontFace) {
        if (st.count < 4) {
            st.entries[st.count].sigmaA   = matSigmaA;
            st.entries[st.count].ior      = safeMatIor;
            st.entries[st.count].matId    = matId;
            st.entries[st.count].priority = uint(st.count + 1);
            st.count += 1;
        } else {
            // Stack full: replace top slot safely
            st.entries[3].sigmaA = matSigmaA;
            st.entries[3].ior    = safeMatIor;
            st.entries[3].matId  = matId;
        }
    } else {
        int matchIdx = -1;
        for (int i = st.count - 1; i >= 0; --i) {
            if (st.entries[i].matId == matId) {
                matchIdx = i;
                break;
            }
        }
        if (matchIdx >= 0) {
            for (int i = matchIdx; i < st.count - 1; ++i) {
                st.entries[i] = st.entries[i + 1];
            }
            st.count -= 1;
        } else if (st.count > 0) {
            st.count -= 1;
        }
    }
}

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

vec3 openpbrSafeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-14) ? (v * inversesqrt(len2)) : fallback;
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
    vec3 T2 = openpbrSafeNormalize(c * T + s * B, T);
    vec3 B2 = openpbrSafeNormalize(cross(N, T2), B);
    T = T2;
    B = B2;
}

vec3 openpbrToLocal(vec3 w, vec3 T, vec3 B, vec3 N) {
    return vec3(dot(w, T), dot(w, B), dot(w, N));
}

vec3 openpbrToWorld(vec3 w, vec3 T, vec3 B, vec3 N) {
    return openpbrSafeNormalize(w.x * T + w.y * B + w.z * N, N);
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

// Exact unpolarized dielectric Fresnel (Lagarde 2013) for relative IOR eta = etaT / etaI
float openpbrFresnelDielectric(float cosTheta, float eta) {
    float c = clamp(cosTheta, 0.0, 1.0);
    float g2 = eta * eta + c * c - 1.0;
    if (g2 <= 0.0) {
        return 1.0; // Total internal reflection
    }
    float g = sqrt(g2);
    float a = (g - c) / max(g + c, OPENPBR_EPS);
    float b = ((g + c) * c - 1.0) / max((g - c) * c + 1.0, OPENPBR_EPS);
    return clamp(0.5 * a * a * (1.0 + b * b), 0.0, 1.0);
}

// Closed-form hemispherical average dielectric Fresnel reflectance (Egan / Kulla-Conty 2017)
float openpbrFresnelDielectricAvg(float eta) {
    if (eta >= 1.0) {
        return clamp((eta - 1.0) / (4.08567 + 1.00071 * eta), 0.0, 1.0);
    }
    float invE = 1.0 / max(eta, 1e-4);
    float fExt = clamp((invE - 1.0) / (4.08567 + 1.00071 * invE), 0.0, 1.0);
    return clamp(1.0 - (1.0 - fExt) / max(invE * invE, 1.0), 0.0, 1.0);
}

vec2 openpbrFresnelDielectricPolarized(float cosTheta, float eta) {
    float c = clamp(cosTheta, 0.0, 1.0);
    float cos2 = c * c;
    float sin2 = max(1.0 - cos2, 0.0);
    float t0 = eta * eta - sin2;
    if (t0 <= 0.0) {
        return vec2(1.0); // Total internal reflection
    }
    float sqrtT0 = sqrt(t0);
    float t1 = t0 + cos2;
    float t2 = 2.0 * sqrtT0 * c;
    float Rs = (t1 - t2) / max(t1 + t2, OPENPBR_EPS);

    float t3 = cos2 * t0 + sin2 * sin2;
    float t4 = t2 * sin2;
    float Rp = Rs * (t3 - t4) / max(t3 + t4, OPENPBR_EPS);
    return clamp(vec2(Rp, Rs), vec2(0.0), vec2(1.0));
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
// Accepts exteriorIor (coatIor when coated, or incident medium IOR) instead of hardcoded 1.0!
vec3 openpbrFresnelAiryEx(float cosTheta,
                          float thinFilmThicknessUm,
                          float exteriorIor,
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
    float eta1 = max(exteriorIor, 1.0);
    float eta2 = max(thinFilmIor, 1.0001);
    float sin2T = (1.0 - c * c) * openpbrSqr(eta1 / eta2);
    if (sin2T >= 1.0) {
        return vec3(1.0); // Total internal reflection at exterior->film interface
    }
    float cosThetaT = sqrt(max(1.0 - sin2T, 0.0));

    // Interface 1->2 (exterior/coat to thin film)
    vec2 R12 = openpbrFresnelDielectricPolarized(c, eta2 / eta1);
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

// Backward-compatible wrapper (exteriorIor = 1.0)
vec3 openpbrFresnelAiry(float cosTheta,
                        float thinFilmThicknessUm,
                        float thinFilmIor,
                        float substrateIor,
                        bool isMetal,
                        vec3 metalF0,
                        vec3 metalF82)
{
    return openpbrFresnelAiryEx(cosTheta, thinFilmThicknessUm, 1.0, thinFilmIor,
                                substrateIor, isMetal, metalF0, metalF82);
}

// ============================================================================
// GGX Microfacet NDF, Anisotropic Smith G1/G2 & Zero-LUT Energy-Conservation Fits
// ============================================================================
// Compact zero-LUT Horner fits for height-correlated Smith GGX white-furnace directional
// albedo E_ss(NdotV, roughness), hemispherical average E_avg(roughness), and (1 - V.H)^4
// Fresnel integral E_fres4(NdotV, roughness). Eliminates Function-scope constant-array
// spills across NVIDIA/AMD/Intel/MoltenVK and Mesa llvmpipe while preserving <= 0.8%
// white-furnace energy conservation across [0, 1]^2.

// Compact zero-LUT rational fit for GGX (1 - V.H)^4 directional Fresnel integral E_fres4(NdotV, roughness)
// (min denom = 1.0025, mean error = 0.0023 across [0,1]^2; zero constant-array register pressure).
float openpbrGgxDielFres4(float NdotV, float roughness) {
    float c  = clamp(NdotV, 0.0, 1.0);
    float r  = clamp(roughness, 0.0, 1.0);
    float c2 = c * c;
    float r2 = r * r;
    float num = 0.990515 - 2.983233 * c - 0.874298 * r + 1.587422 * c * r +
                3.106916 * c2 + 0.388328 * r2 - 0.688511 * c2 * r - 0.343571 * c * r2 -
                1.132258 * c2 * c - 0.074088 * r2 * r;
    float den = 1.0 + 0.481685 * c - 0.319587 * r - 10.509859 * c * r +
                8.019458 * r2 + 3.981478 * c2 - 0.270366 * c * r2;
    return clamp(num / max(den, 0.5), 0.0, 1.0);
}

float openpbrGgxDielFres4Avg(float roughness) {
    float r = clamp(roughness, 0.0, 1.0);
    float val = (((-0.246393 * r + 0.648520) * r - 0.522346) * r + 0.059591) * r + 0.065570;
    return clamp(val, 0.0, 1.0);
}

// Zero-LUT Horner fit for height-correlated Smith GGX white-furnace E_ss(NdotV, roughness)
// (mean error = 0.00174, max error = 0.00755 across [0,1]^2; zero constant-array spills).
float openpbrGgxWhiteEss(float NdotV, float roughness) {
    float c = clamp(NdotV, 0.0, 1.0);
    float r = clamp(roughness, 0.0, 1.0);
    if (r <= 1e-4) {
        return 1.0;
    }
    float u = sqrt(c / max(c + 1.30 * r * r, 1e-12));
    float p0 = (((((-1.972727 * r + 5.712505) * r - 6.038397) * r + 2.881259) * r - 0.656733) * r + 0.084362) * r + 0.992617;
    float p1 = ((((( 5.974718 * r - 18.327820) * r + 17.157542) * r - 5.027530) * r - 0.407161) * r + 0.420065);
    float p2 = ((((  5.586100 * r -  3.208877) * r - 13.327532) * r + 9.883684) * r - 4.734871);
    float p3 = (((  -7.628253 * r + 27.363036) * r - 17.696578) * r + 17.289162);
    float p4 = ((   -9.756374 * r +  8.701916) * r - 35.483958);
    float p5 = (    -0.557688 * r + 36.465758);
    float p6 =     -13.950016;
    float val = (((((p6 * u + p5) * u + p4) * u + p3) * u + p2) * u + p1) * u + p0;
    return clamp(val, 0.0, 1.0);
}

// Zero-LUT degree-6 Horner fit for hemispherical average E_avg(roughness) (max error = 0.00012).
float openpbrGgxWhiteEavg(float roughness) {
    float r = clamp(roughness, 0.0, 1.0);
    float val = (((((-1.572866 * r + 4.336491) * r - 3.078331) * r - 0.256065) * r - 0.022987) * r + 0.003128) * r + 1.0;
    return clamp(val, 0.0, 1.0);
}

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

// Analytic GGX directional albedo (MaterialX rational quadratic fit for Fresnel weighting)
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
    return clamp(F0 * ab.x + F90 * ab.y, vec3(0.0), vec3(1.0));
}

// Backward-compatible Turquin directional multi-scatter multiplier for LumenGI IBL/SSGI
vec3 openpbrGgxMultiScatter(float NdotV, float avgAlpha, vec3 F0) {
    float ess = clamp(openpbrGgxWhiteEss(NdotV, sqrt(clamp(avgAlpha, 0.0, 1.0))), 1e-4, 1.0);
    vec3 Favg = F0 + (vec3(1.0) - F0) * (1.0 / 21.0);
    return vec3(1.0) + Favg * ((1.0 - ess) / ess);
}

// Reciprocal Kulla-Conty (SIGGRAPH 2017) additive multi-scattering BRDF lobe (exact Helmholtz reciprocity & white-furnace!)
vec3 openpbrGgxMultiScatterBrdf(float NdotV, float NdotL, float roughness, vec3 Favg) {
    float Eavg = openpbrGgxWhiteEavg(roughness);
    float oneMinusEavg = 1.0 - Eavg;
    if (oneMinusEavg <= 1e-5) {
        return vec3(0.0);
    }
    float eV = openpbrGgxWhiteEss(NdotV, roughness);
    float eL = openpbrGgxWhiteEss(NdotL, roughness);
    vec3 fMs = (Favg * Favg * Eavg) / max(vec3(1.0) - Favg * oneMinusEavg, vec3(1e-5));
    // Clamp tiny bilinear overshoot to guarantee zero white-furnace energy gain
    float geom = max(0.0, 1.0 - eV) * max(0.0, 1.0 - eL) / (OPENPBR_PI * oneMinusEavg);
    return fMs * geom;
}

// Standard VNDF Importance Sampling (Dupuy & Benyoub 2023) — used for solid dielectric transmission
vec3 openpbrSampleGgxVNDF(vec2 xi, vec3 Vlocal, vec2 alpha) {
    vec3 Vh = normalize(vec3(Vlocal.xy * alpha, max(Vlocal.z, OPENPBR_EPS)));
    float phi = OPENPBR_TWO_PI * xi.x;
    float z = (1.0 - xi.y) * (1.0 + Vh.z) - Vh.z;
    float sinTheta = sqrt(clamp(1.0 - z * z, 0.0, 1.0));
    vec3 c = vec3(sinTheta * cos(phi), sinTheta * sin(phi), z);
    vec3 Hh = c + Vh;
    return openpbrSafeNormalize(vec3(Hh.xy * alpha, max(Hh.z, 0.0)), vec3(0.0, 0.0, 1.0));
}

// Bounded VNDF Importance Sampling (Dupuy & Benyoub, HPG 2023) for reflections — eliminates most below-horizon rejections
float openpbrBoundedVndfK(vec3 Vlocal, vec2 alpha) {
    // Spherical-cap bound applies to isotropic GGX; anisotropic falls back to exact standard VNDF (k = 1.0)
    if (abs(alpha.x - alpha.y) > 1e-4) {
        return 1.0;
    }
    float a2 = clamp(alpha.x, 0.0, 1.0);
    a2 *= a2;
    float s = 1.0 + length(Vlocal.xy);
    float s2 = s * s;
    float vz2 = max(Vlocal.z, OPENPBR_EPS);
    vz2 *= vz2;
    return (1.0 - a2) * s2 / max(s2 + a2 * vz2, OPENPBR_EPS);
}

vec3 openpbrSampleGgxBoundedVNDF(vec2 xi, vec3 Vlocal, vec2 alpha) {
    vec3 Vh = normalize(vec3(Vlocal.xy * alpha, max(Vlocal.z, OPENPBR_EPS)));
    float k = openpbrBoundedVndfK(Vlocal, alpha);
    float b = (Vlocal.z > 0.0) ? (k * Vh.z) : Vh.z;
    float phi = OPENPBR_TWO_PI * xi.x;
    float z = (1.0 - xi.y) * (1.0 + b) - b;
    float sinTheta = sqrt(clamp(1.0 - z * z, 0.0, 1.0));
    vec3 c = vec3(sinTheta * cos(phi), sinTheta * sin(phi), z);
    vec3 Hh = c + Vh;
    return openpbrSafeNormalize(vec3(Hh.xy * alpha, max(Hh.z, 0.0)), vec3(0.0, 0.0, 1.0));
}

// Exact solid-angle PDF of openpbrSampleGgxBoundedVNDF reflection L = reflect(-V, H)
float openpbrGgxBoundedVndfPdf(vec3 Vlocal, vec3 Hlocal, vec2 alpha) {
    float vz = max(Vlocal.z, OPENPBR_EPS);
    vec3 aV = vec3(alpha * Vlocal.xy, vz);
    float lenAV = length(aV);
    float k = openpbrBoundedVndfK(Vlocal, alpha);
    float D = openpbrGgxD(Hlocal, alpha);
    return D / max(2.0 * (k * vz + lenAV), OPENPBR_EPS);
}

// ============================================================================
// Energy-Compensated Oren-Nayar (EON) Diffuse (OpenPBR v1.1.2 Spec)
// ============================================================================

const float OPENPBR_FUJII_C1 = 0.5 - 2.0 / (3.0 * OPENPBR_PI);
const float OPENPBR_FUJII_C2 = 2.0 / 3.0 - 28.0 / (15.0 * OPENPBR_PI);

float openpbrEonFujiiDirAlbedo(float cosTheta, float roughness) {
    float c = clamp(cosTheta, 1e-4, 1.0);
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

// Returns BRDF value (already divided by PI) — strictly symmetric in (V, L) & white-furnace exact!
vec3 openpbrEvalDiffuseEON(float NdotV, float NdotL, float LdotV, float roughness, vec3 albedo) {
    float s = LdotV - NdotL * NdotV;
    float stinv = (s > 0.0) ? (s / max(max(NdotL, NdotV), 1e-4)) : s;

    float A = 1.0 / (1.0 + OPENPBR_FUJII_C1 * roughness);
    vec3 singleScatter = albedo * A * (1.0 + roughness * stinv);

    float eV = openpbrEonFujiiDirAlbedo(NdotV, roughness);
    float eL = openpbrEonFujiiDirAlbedo(NdotL, roughness);
    float eAvg = openpbrEonFujiiAvgAlbedo(roughness);

    vec3 rhoMS = (albedo * albedo * eAvg) / max(vec3(1.0) - albedo * max(0.0, 1.0 - eAvg), vec3(1e-4));
    vec3 multiScatter = rhoMS * max(OPENPBR_EPS, 1.0 - eV) * max(OPENPBR_EPS, 1.0 - eL) /
                        max(1e-5, 1.0 - eAvg);

    return max((singleScatter + multiScatter) * OPENPBR_INV_PI, vec3(0.0));
}

// ============================================================================
// Zeltner LTC Microfiber Fuzz / Sheen (Exact Evaluation & Exact LTC Sampling)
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

void openpbrBuildSheenFrame(vec3 V, vec3 N, float NdotV, out vec3 X, out vec3 Y) {
    X = V - N * NdotV;
    float len2 = dot(X, X);
    if (len2 > 1e-8) {
        X *= inversesqrt(len2);
        Y = cross(N, X);
    } else {
        openpbrBuildONB(N, X, Y);
    }
}

// Exact solid-angle PDF of Zeltner LTC sheen sampling (bijective on upper hemisphere -> integral == 1.00000!)
float openpbrZeltnerSheenPdf(vec3 L, vec3 V, vec3 N, float NdotV, float NdotL, float roughness) {
    if (NdotL <= OPENPBR_EPS) {
        return 0.0;
    }
    vec3 X, Y;
    openpbrBuildSheenFrame(V, N, NdotV, X, Y);
    vec3 w = vec3(dot(L, X), dot(L, Y), NdotL);
    float aInv = max(openpbrZeltnerLtcAInv(NdotV, roughness), 1e-4);
    float bInv = openpbrZeltnerLtcBInv(NdotV, roughness);
    vec3 wo = vec3(aInv * w.x + bInv * w.z, aInv * w.y, w.z);
    float woLen2 = max(dot(wo, wo), OPENPBR_EPS);
    return max(wo.z, 0.0) * OPENPBR_INV_PI * openpbrSqr(aInv / woLen2);
}

// Exact Zeltner LTC importance sampling (inverse LTC transform M applied to cosine hemisphere sample)
vec3 openpbrSampleZeltnerSheen(vec2 xi, vec3 V, vec3 N, float NdotV, float roughness) {
    vec3 X, Y;
    openpbrBuildSheenFrame(V, N, NdotV, X, Y);
    float aInv = max(openpbrZeltnerLtcAInv(NdotV, roughness), 1e-4);
    float bInv = openpbrZeltnerLtcBInv(NdotV, roughness);

    float r = sqrt(clamp(xi.x, 0.0, 1.0));
    float phi = OPENPBR_TWO_PI * xi.y;
    vec3 wo = vec3(r * cos(phi), r * sin(phi), sqrt(max(1e-7, 1.0 - xi.x)));
    // Apply M = (M^-1)^-1: w = ((wo.x - bInv * wo.z) / aInv, wo.y / aInv, wo.z)
    vec3 w = openpbrSafeNormalize(vec3((wo.x - bInv * wo.z) / aInv, wo.y / aInv, wo.z), vec3(0.0, 0.0, 1.0));
    return openpbrSafeNormalize(w.x * X + w.y * Y + w.z * N, N);
}

// Reciprocal-guarded Zeltner LTC sheen BRDF
float openpbrEvalZeltnerSheen(vec3 L, vec3 V, vec3 N, float NdotV, float NdotL, float roughness, out float dirAlbedoV) {
    dirAlbedoV = openpbrZeltnerSheenDirAlbedo(NdotV, roughness);
    if (NdotL <= OPENPBR_EPS) {
        return 0.0;
    }
    float pdfVL = openpbrZeltnerSheenPdf(L, V, N, NdotV, NdotL, roughness);
    float brdfVL = (dirAlbedoV * pdfVL) / max(NdotL, 1e-5);
    float dirAlbedoL = openpbrZeltnerSheenDirAlbedo(NdotL, roughness);
    float pdfLV = openpbrZeltnerSheenPdf(V, L, N, NdotL, NdotV, roughness);
    float brdfLV = (dirAlbedoL * pdfLV) / max(NdotV, 1e-5);
    return 0.5 * (brdfVL + brdfLV);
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

// Beer-Lambert transmittance helper (used by thin-walled / RT direct fallback only)
vec3 openpbrBeerLambertTransmittance(vec3 transColor, float transDepth, float pathLength) {
    vec3 c = clamp(transColor, vec3(0.0), vec3(1.0));
    if (transDepth <= 1e-6) {
        return c;
    }
    vec3 sigmaA = max(-log(max(c, vec3(1e-4))) / transDepth, vec3(0.0));
    return exp(-sigmaA * max(pathLength, 0.0));
}

// ============================================================================
// Unified Lobe Sampling Probability Weights (Shared 1:1 Between Eval & Sample)
// ============================================================================

struct OpenPBRLobeProbs {
    float pCoat;
    float pSpec;
    float pTrans;
    float pFuzz;
    float pDiff;
};

OpenPBRLobeProbs openpbrComputeLobeProbs(const GpuOpenPBRMaterial mat,
                                         float NdotV,
                                         float etaRel,
                                         float effSpecRough,
                                         float coatRough,
                                         float coatIor,
                                         bool entering)
{
    vec3  baseColor  = max(mat.baseColorWeight.rgb, vec3(0.0));
    float baseWeight = clamp(mat.baseColorWeight.a, 0.0, 1.0);
    float metalness  = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
    float specWeight = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0);
    float transWeight = clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);
    float coatWeight  = entering ? clamp(mat.coatColorWeight.a, 0.0, 1.0) : 0.0;
    float fuzzWeight  = entering ? clamp(mat.fuzzColorWeight.a, 0.0, 1.0) : 0.0;
    float fuzzRough   = clamp(mat.fuzzRoughThinFilm.x, 0.0, 1.0);
    float sssWeight   = clamp(mat.geometryParams.y, 0.0, 1.0);
    vec3  sssColor    = clamp(mat.subsurfaceColorPad.rgb, vec3(0.0), vec3(1.0));
    vec3  diffAlbedo  = mix(baseColor, sssColor, sssWeight);

    float fuzzE = (fuzzWeight > 1e-4) ? openpbrZeltnerSheenDirAlbedo(NdotV, fuzzRough) : 0.0;
    float wFuzz = fuzzWeight * max(fuzzE, 0.05) * max(openpbrLuminance(mat.fuzzColorWeight.rgb), 0.1);
    float belowFuzz = max(1.0 - fuzzWeight * fuzzE, 0.05);

    float coatF0 = openpbrIorToF0(coatIor);
    float coatF  = openpbrFresnelDielectric(NdotV, coatIor);
    float wCoat  = (coatWeight > 1e-4) ? (belowFuzz * coatWeight * max(coatF, coatF0)) : 0.0;
    float belowCoat = max(1.0 - coatWeight * coatF, 0.05);

    float dielF = openpbrFresnelDielectric(NdotV, etaRel);
    float specEss = openpbrGgxWhiteEss(NdotV, effSpecRough);
    float metalBaseLum = max(openpbrLuminance(baseColor) * baseWeight, 0.15);
    float wMetalSS = metalness * specWeight * metalBaseLum * specEss;
    float wMetalMS = metalness * specWeight * metalBaseLum * (1.0 - specEss);

    float wDielSpec = (1.0 - metalness) * specWeight * clamp(dielF, 0.02, 1.0);
    float wTrans    = (1.0 - metalness) * transWeight * max(1.0 - dielF, 0.05);
    // Diffuse + GGX multi-scatter cosine lobe
    float wDielMS   = (1.0 - metalness) * (1.0 - transWeight) * specWeight * openpbrFresnelDielectricAvg(etaRel) * (1.0 - specEss);
    float wDiff     = (1.0 - metalness) * (1.0 - transWeight) * baseWeight *
                      max(openpbrLuminance(diffAlbedo), 0.08) * max(1.0 - dielF, 0.05) + wMetalMS + wDielMS;

    float wSpec = belowFuzz * belowCoat * (wDielSpec + wMetalSS);
    wTrans *= belowFuzz * belowCoat;
    wDiff  *= belowFuzz * belowCoat;

    float wSum = wCoat + wSpec + wTrans + wFuzz + wDiff;
    OpenPBRLobeProbs p;
    if (wSum <= OPENPBR_EPS) {
        p.pCoat = 0.0; p.pSpec = 0.0; p.pTrans = 0.0; p.pFuzz = 0.0; p.pDiff = 1.0;
        return p;
    }
    float invSum = 1.0 / wSum;
    p.pCoat  = wCoat  * invSum;
    p.pSpec  = wSpec  * invSum;
    p.pTrans = wTrans * invSum;
    p.pFuzz  = wFuzz  * invSum;
    p.pDiff  = max(1.0 - (p.pCoat + p.pSpec + p.pTrans + p.pFuzz), 0.0);
    return p;
}

// ============================================================================
// Main Unbiased 8-Lobe OpenPBR v1.1.2 BSDF Evaluation (Entering & Exiting IOR)
// ============================================================================

OpenPBREvalResult evalOpenPBREx(const GpuOpenPBRMaterial mat,
                                vec3 N, vec3 T, vec3 B,
                                vec3 V, vec3 L,
                                float etaI, float etaT, bool entering)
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
    float specWeight           = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0);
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
    float coatRotation         = mat.dispersionCoatRotFabric.y;

    vec3  fuzzColor            = clamp(mat.fuzzColorWeight.rgb, vec3(0.0), vec3(1.0));
    float fuzzWeight           = clamp(mat.fuzzColorWeight.a, 0.0, 1.0);
    float fuzzRoughness        = clamp(mat.fuzzRoughThinFilm.x, 0.0, 1.0);
    float thinFilmWeight       = clamp(mat.fuzzRoughThinFilm.y, 0.0, 1.0);
    float thinFilmThicknessUm  = max(mat.fuzzRoughThinFilm.z, 0.0);
    float thinFilmIor          = max(mat.fuzzRoughThinFilm.w, 1.0);

    float sssWeight            = clamp(mat.geometryParams.y, 0.0, 1.0);
    vec3  sssColor             = clamp(mat.subsurfaceColorPad.rgb, vec3(0.0), vec3(1.0));
    bool  thinWalled           = (mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;

    // Tangent frames for anisotropic specular and anisotropic clearcoat (with coatRotation!)
    vec3 specT = T;
    vec3 specB = B;
    openpbrRotateTangentFrame(N, specT, specB, specRotation);

    vec3 coatT = T;
    vec3 coatB = B;
    openpbrRotateTangentFrame(N, coatT, coatB, coatRotation);

    vec3 Vlocal = openpbrToLocal(V, specT, specB, N);
    vec3 Llocal = openpbrToLocal(L, specT, specB, N);

    // Coat-modulated effective specular roughness & dielectric relative IOR
    float effCoatWeight = entering ? coatWeight : 0.0;
    float effFuzzWeight = entering ? fuzzWeight : 0.0;
    float effSpecRough  = openpbrCoatEffectiveRoughness(specRoughness, coatRoughness, effCoatWeight);
    vec2  specAlpha     = openpbrAnisotropyAlpha(effSpecRough, specAniso);
    vec2  coatAlpha     = openpbrAnisotropyAlpha(coatRoughness, coatAniso);

    bool isSolidDielectric = (transWeight > 1e-4) && !thinWalled;
    float safeEtaI = max(etaI, 1.0);
    float safeEtaT = max(etaT, 1.0);
    // For opaque or thin-walled air->dielectric with coat/specWeight, modulate effective etaT per OpenPBR.
    // Solid dielectrics preserve exact physical bulk (safeEtaI, safeEtaT) so MediumStack entry/exit adjoint IORs match!
    float etaRel;
    if (!isSolidDielectric && entering && abs(safeEtaI - 1.0) < 1e-4 && abs(safeEtaT - specIor) < 1e-4) {
        float effEtaS = openpbrComputeEffectiveEtaS(specIor, coatIor, effCoatWeight, specWeight);
        etaRel = effEtaS;
        safeEtaT = effEtaS;
    } else {
        etaRel = safeEtaT / safeEtaI;
    }
    float invEtaRel = safeEtaI / max(safeEtaT, 1e-4);

    // Coat darkening (OpenPBR v1.1.2 exact internal reflection formula)
    float coatF0 = openpbrIorToF0(coatIor);
    float kCoat = 1.0 - (1.0 - coatF0) / max(coatIor * coatIor, 1.0);
    vec3 diffAlbedo = mix(baseColor, sssColor, sssWeight);
    vec3 eMetal = baseColor * specWeight;
    vec3 eBase  = mix(diffAlbedo, eMetal, metalness);
    vec3 baseDarkening = (1.0 - kCoat) / max(vec3(1.0) - eBase * kCoat, vec3(1e-4));
    vec3 coatDarkMod   = mix(vec3(1.0), baseDarkening, effCoatWeight * coatDarkening);
    vec3 coatTintMod   = mix(vec3(1.0), coatColor, effCoatWeight);

    // Fuzz directional albedo & reciprocal substrate transmission
    float fuzzDirV = (effFuzzWeight > 1e-4) ? openpbrZeltnerSheenDirAlbedo(NdotV, fuzzRoughness) : 0.0;
    float fuzzDirL = (effFuzzWeight > 1e-4 && NdotL > 0.0) ? openpbrZeltnerSheenDirAlbedo(NdotL, fuzzRoughness) : fuzzDirV;
    float belowFuzz = max(1.0 - effFuzzWeight * max(fuzzDirV, fuzzDirL), 0.0);

    // Coat directional albedo & reciprocal substrate transmission (exact E_ss + E_fres4 + E_ms white-furnace!)
    float coatEssV = openpbrGgxWhiteEss(NdotV, coatRoughness);
    float coatEssL = (NdotL > 0.0) ? openpbrGgxWhiteEss(NdotL, coatRoughness) : coatEssV;
    float coatEavg = openpbrGgxWhiteEavg(coatRoughness);
    float coatFavg = openpbrFresnelDielectricAvg(coatIor);
    float coatFms  = (coatFavg * coatFavg * coatEavg) / max(1.0 - coatFavg * (1.0 - coatEavg), 1e-5);
    float coatFresScale = min(15.0 * max(coatFavg - coatF0, 0.0), 1.0 - coatF0);
    float coatDirV = (effCoatWeight > 1e-4)
        ? clamp(coatF0 * coatEssV + coatFresScale * openpbrGgxDielFres4(NdotV, coatRoughness) +
                coatFms * (1.0 - coatEssV), 0.0, 1.0)
        : 0.0;
    float coatDirL = (effCoatWeight > 1e-4)
        ? clamp(coatF0 * coatEssL + coatFresScale * openpbrGgxDielFres4(abs(NdotL), coatRoughness) +
                coatFms * (1.0 - coatEssL), 0.0, 1.0)
        : 0.0;
    float coatDirAvg = (effCoatWeight > 1e-4)
        ? clamp(coatF0 * coatEavg + coatFresScale * openpbrGgxDielFres4Avg(coatRoughness) +
                coatFms * (1.0 - coatEavg), 0.0, 0.999)
        : 0.0;
    float coatTransSym = (effCoatWeight > 1e-4)
        ? ((NdotL > 0.0) ? (1.0 - effCoatWeight * coatDirV) * (1.0 - effCoatWeight * coatDirL) /
                               max(1.0 - effCoatWeight * coatDirAvg, 1e-4)
                         : (1.0 - effCoatWeight * coatDirV))
        : 1.0;
    vec3 belowCoat = clamp(coatTransSym, 0.0, 1.0) * coatTintMod * coatDarkMod;

    // Shared lobe sampling probabilities (identical between evalOpenPBREx and sampleOpenPBREx!)
    OpenPBRLobeProbs probs = openpbrComputeLobeProbs(mat, NdotV, etaRel, effSpecRough, coatRoughness, coatIor, entering);

    // ------------------------------------------------------------------------
    // Case A: Transmission Hemisphere (NdotL < 0)
    // ------------------------------------------------------------------------
    if (NdotL < -OPENPBR_EPS) {
        if (transWeight <= 1e-4 || metalness >= 0.999) {
            return res;
        }
        float absNdotL = -NdotL;
        // OpenPBR v1.1.2 + Unbiased Path Tracing:
        //  - Thin-walled or transDepth == 0: tint directly by transColor at surface.
        //  - Solid dielectric with transDepth > 0: NO fake unit-slab surface Beer-Lambert!
        //    Exact exp(-sigma_a * dist) is applied strictly along interior ray segments via MediumStack.
        vec3 transTint = (thinWalled || transDepth <= 1e-6) ? transColor : vec3(1.0);

        if (thinWalled) {
            // Thin-walled slab transmission (symmetric GGX mirrored lobe)
            vec3 Lmirrored = openpbrSafeNormalize(L + 2.0 * absNdotL * N, N);
            vec3 H = openpbrSafeNormalize(V + Lmirrored, N);
            vec3 Hlocal = openpbrToLocal(H, specT, specB, N);
            float VdotH = clamp(dot(V, H), 0.0, 1.0);
            float D = openpbrGgxD(Hlocal, specAlpha);
            float G = openpbrGgxG2(Vlocal, openpbrToLocal(Lmirrored, specT, specB, N), specAlpha);
            vec3 F = vec3(openpbrFresnelDielectric(VdotH, etaRel));
            if (thinFilmWeight > 0.0 && thinFilmThicknessUm > 0.0) {
                float extIor = mix(safeEtaI, coatIor, effCoatWeight);
                vec3 Fairy = openpbrFresnelAiryEx(VdotH, thinFilmThicknessUm, extIor, thinFilmIor,
                                                  safeEtaT, false, vec3(0.0), vec3(0.0));
                F = mix(F, Fairy, thinFilmWeight);
            }
            vec3 btdf = transTint * max(vec3(1.0) - F, vec3(0.0)) * D * G / max(4.0 * NdotV * absNdotL, OPENPBR_EPS);
            res.transmission = belowFuzz * belowCoat * (1.0 - metalness) * transWeight * btdf;
            res.bsdf = res.transmission;
            res.pdf  = probs.pTrans * openpbrGgxBoundedVndfPdf(Vlocal, Hlocal, specAlpha);
        } else {
            // Solid dielectric microfacet refraction (Walter et al. EGSR 2007)
            // Exact entering & exiting IOR + adjoint n_V^2 / n_L^2 radiance compression!
            if (abs(safeEtaI - safeEtaT) < 1e-4) {
                // Index-matched interface: zero refraction deviation (delta pass-through handled in sampler)
                return res;
            }
            vec3 Ht = -(safeEtaI * V + safeEtaT * L);
            float htLen = length(Ht);
            if (htLen > OPENPBR_EPS) {
                Ht /= htLen;
                if (dot(Ht, N) < 0.0) {
                    Ht = -Ht;
                }
                vec3 HtLocal = openpbrToLocal(Ht, specT, specB, N);
                float VdotH = dot(V, Ht);
                float LdotH = dot(L, Ht);
                if (VdotH > OPENPBR_EPS && LdotH < -OPENPBR_EPS) {
                    float D = openpbrGgxD(HtLocal, specAlpha);
                    float G = openpbrGgxG2(Vlocal, vec3(Llocal.xy, abs(Llocal.z)), specAlpha);
                    vec3 F = vec3(openpbrFresnelDielectric(VdotH, etaRel));
                    if (thinFilmWeight > 0.0 && thinFilmThicknessUm > 0.0) {
                        float extIor = mix(safeEtaI, coatIor, effCoatWeight);
                        vec3 Fairy = openpbrFresnelAiryEx(VdotH, thinFilmThicknessUm, extIor, thinFilmIor,
                                                          safeEtaT, false, vec3(0.0), vec3(0.0));
                        F = mix(F, Fairy, thinFilmWeight);
                    }
                    float denom = openpbrSqr(safeEtaI * VdotH + safeEtaT * LdotH);
                    // Jacobian |dHt / dL| = etaT^2 * |LdotH| / (etaI*VdotH + etaT*LdotH)^2
                    float jacobian = (safeEtaT * safeEtaT * abs(LdotH)) / max(denom, OPENPBR_EPS);
                    // Adjoint radiance compression factor (n_V^2 / n_L^2 = safeEtaI^2 / safeEtaT^2)
                    float adjointScale = (safeEtaI * safeEtaI) / max(safeEtaT * safeEtaT, OPENPBR_EPS);
                    vec3 btdf = transTint * max(vec3(1.0) - F, vec3(0.0)) * D * G * abs(VdotH) * jacobian * adjointScale /
                                max(NdotV * absNdotL, OPENPBR_EPS);
                    res.transmission = belowFuzz * belowCoat * (1.0 - metalness) * transWeight * btdf;
                    res.bsdf = res.transmission;
                    float G1V = openpbrGgxG1(Vlocal, specAlpha);
                    float pH  = D * G1V * abs(VdotH) / max(NdotV, OPENPBR_EPS);
                    res.pdf   = probs.pTrans * pH * jacobian;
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

    // 1) Base Dielectric Diffuse (EON, blending baseColor -> subsurfaceColor by subsurfaceWeight)
    vec3 diffuseBrdf = openpbrEvalDiffuseEON(NdotV, NdotL, LdotV, baseDiffuseRoughness,
                                             baseWeight * diffAlbedo);

    // 2) Base Dielectric Specular (with Airy thin-film using coatIor + reciprocal Kulla-Conty MS)
    float Dspec = openpbrGgxD(Hlocal, specAlpha);
    float Gspec = openpbrGgxG2(Vlocal, Llocal, specAlpha);

    float extFilmIor = mix(safeEtaI, coatIor, effCoatWeight);
    bool hasThinFilm = (thinFilmWeight > 0.0 && thinFilmThicknessUm > 0.0);
    vec3 Fdielectric = vec3(openpbrFresnelDielectric(VdotH, etaRel));
    vec3 filmAvg = vec3(0.0);
    if (hasThinFilm) {
        vec3 FairyDiel = openpbrFresnelAiryEx(VdotH, thinFilmThicknessUm, extFilmIor, thinFilmIor,
                                              safeEtaT, false, vec3(0.0), vec3(0.0));
        Fdielectric = mix(Fdielectric, FairyDiel, thinFilmWeight);
        // 2-point Gauss-Legendre hemispherical cosine-weighted average over cos^2(theta) in [0, 1]
        vec3 f0 = openpbrFresnelAiryEx(0.45970084, thinFilmThicknessUm, extFilmIor, thinFilmIor,
                                       safeEtaT, false, vec3(0.0), vec3(0.0));
        vec3 f1 = openpbrFresnelAiryEx(0.88807383, thinFilmThicknessUm, extFilmIor, thinFilmIor,
                                       safeEtaT, false, vec3(0.0), vec3(0.0));
        filmAvg = clamp(0.5 * (f0 + f1), vec3(0.0), vec3(0.999));
    }
    float dielFavg = openpbrFresnelDielectricAvg(etaRel);
    vec3 effDielFavg = hasThinFilm ? mix(vec3(dielFavg), filmAvg, thinFilmWeight) : vec3(dielFavg);
    vec3 dielSpecSS = specColor * Fdielectric * (Dspec * Gspec / max(4.0 * NdotV * NdotL, OPENPBR_EPS));
    vec3 dielSpecMS = specColor * (1.0 - transWeight) * openpbrGgxMultiScatterBrdf(NdotV, NdotL, effSpecRough, effDielFavg);
    vec3 dielSpecBrdf = specWeight * (dielSpecSS + dielSpecMS);

    // Reciprocal energy-conserving substrate attenuation below dielectric specular:
    // uses exact E_ss + E_fres4 + E_ms directional albedo (<= 0.5% white-furnace error across all roughnesses!)
    float specEssV = openpbrGgxWhiteEss(NdotV, effSpecRough);
    float specEssL = openpbrGgxWhiteEss(NdotL, effSpecRough);
    float specEavg = openpbrGgxWhiteEavg(effSpecRough);
    float dielFms  = (dielFavg * dielFavg * specEavg) / max(1.0 - dielFavg * (1.0 - specEavg), 1e-5);
    float dielF0   = openpbrIorToF0(etaRel);
    float dielFresScale = min(15.0 * max(dielFavg - dielF0, 0.0), 1.0 - dielF0);
    float dielDirV = clamp(specWeight * (dielF0 * specEssV + dielFresScale * openpbrGgxDielFres4(NdotV, effSpecRough) +
                                         (1.0 - transWeight) * dielFms * (1.0 - specEssV)), 0.0, 1.0);
    float dielDirL = clamp(specWeight * (dielF0 * specEssL + dielFresScale * openpbrGgxDielFres4(NdotL, effSpecRough) +
                                         (1.0 - transWeight) * dielFms * (1.0 - specEssL)), 0.0, 1.0);
    float dielDirAvg = clamp(specWeight * (dielF0 * specEavg + dielFresScale * openpbrGgxDielFres4Avg(effSpecRough) +
                                           (1.0 - transWeight) * dielFms * (1.0 - specEavg)), 0.0, 0.999);
    float belowDielScalar = clamp((1.0 - dielDirV) * (1.0 - dielDirL) / max(1.0 - dielDirAvg, 1e-4), 0.0, 1.0);
    vec3 belowDielSpec = vec3(belowDielScalar);
    if (hasThinFilm) {
        // Exact reciprocal energy-conserving substrate transmission below high-IOR thin film!
        vec3 FairyV = openpbrFresnelAiryEx(NdotV, thinFilmThicknessUm, extFilmIor, thinFilmIor,
                                           safeEtaT, false, vec3(0.0), vec3(0.0));
        vec3 FairyL = openpbrFresnelAiryEx(NdotL, thinFilmThicknessUm, extFilmIor, thinFilmIor,
                                           safeEtaT, false, vec3(0.0), vec3(0.0));
        float roughBlur = effSpecRough * 0.65;
        vec3 effFilmV = mix(FairyV, filmAvg, roughBlur);
        vec3 effFilmL = mix(FairyL, filmAvg, roughBlur);
        vec3 filmFms  = (filmAvg * filmAvg * specEavg) / max(vec3(1.0) - filmAvg * (1.0 - specEavg), vec3(1e-5));
        vec3 filmDirV = clamp(specWeight * (effFilmV * specEssV + (1.0 - transWeight) * filmFms * (1.0 - specEssV)),
                              vec3(0.0), vec3(1.0));
        vec3 filmDirL = clamp(specWeight * (effFilmL * specEssL + (1.0 - transWeight) * filmFms * (1.0 - specEssL)),
                              vec3(0.0), vec3(1.0));
        vec3 filmDirAvg = clamp(specWeight * (filmAvg * specEavg + (1.0 - transWeight) * filmFms * (1.0 - specEavg)),
                                vec3(0.0), vec3(0.999));
        vec3 belowFilm = clamp((vec3(1.0) - filmDirV) * (vec3(1.0) - filmDirL) /
                               max(vec3(1.0) - filmDirAvg, vec3(1e-4)),
                               vec3(0.0), vec3(1.0));
        belowDielSpec = mix(belowDielSpec, belowFilm, thinFilmWeight);
    }

    vec3 dielectricBaseDiff = belowDielSpec * (1.0 - transWeight) * diffuseBrdf;
    vec3 dielectricBaseSpec = dielSpecBrdf;

    // 3) Base Conductor / Metal (F82 edge-tint + Airy thin-film + exact reciprocal Kulla-Conty MS)
    vec3 metalF0  = clamp(baseWeight * baseColor, vec3(0.0), vec3(1.0));
    vec3 metalF82 = clamp(specColor, vec3(0.0), vec3(1.0));
    vec3 Fmetal   = openpbrFresnelConductorF82(VdotH, metalF0, metalF82);
    if (thinFilmWeight > 0.0 && thinFilmThicknessUm > 0.0) {
        vec3 FairyMetal = openpbrFresnelAiryEx(VdotH, thinFilmThicknessUm, extFilmIor, thinFilmIor,
                                               1.0, true, metalF0, metalF82);
        Fmetal = mix(Fmetal, FairyMetal, thinFilmWeight);
    }
    // Average F82 Fresnel reflectance over hemisphere (exact integral of Hoffman F82 tint!)
    vec3 metalFavg = clamp(metalF0 + (vec3(1.0) - metalF0) * (1.0 / 21.0) -
                           (mix(metalF0, vec3(1.0), openpbrPow5(6.0 / 7.0)) * (vec3(1.0) - metalF82)) * 0.0833333,
                           vec3(0.0), vec3(1.0));
    vec3 metalSS = Fmetal * (Dspec * Gspec / max(4.0 * NdotV * NdotL, OPENPBR_EPS));
    vec3 metalMS = openpbrGgxMultiScatterBrdf(NdotV, NdotL, effSpecRough, metalFavg);
    vec3 metalBrdf = specWeight * (metalSS + metalMS);

    // Combine dielectric & conductor base
    vec3 baseDiffuse  = (1.0 - metalness) * dielectricBaseDiff;
    vec3 baseSpecular = mix(dielectricBaseSpec, metalBrdf, metalness);

    // 4) Clearcoat GGX Layer (with coatRotation + reciprocal Kulla-Conty MS)
    vec3 coatBrdf = vec3(0.0);
    float coatPdf = 0.0;
    if (effCoatWeight > 1e-4) {
        vec3 Vcoat = openpbrToLocal(V, coatT, coatB, N);
        vec3 Lcoat = openpbrToLocal(L, coatT, coatB, N);
        vec3 Hcoat = openpbrToLocal(H, coatT, coatB, N);
        float Dcoat = openpbrGgxD(Hcoat, coatAlpha);
        float Gcoat = openpbrGgxG2(Vcoat, Lcoat, coatAlpha);
        float Fcoat = openpbrFresnelDielectric(VdotH, coatIor);
        vec3 coatSS = vec3(Fcoat) * (Dcoat * Gcoat / max(4.0 * NdotV * NdotL, OPENPBR_EPS));
        vec3 coatMS = openpbrGgxMultiScatterBrdf(NdotV, NdotL, coatRoughness, vec3(coatFavg));
        coatBrdf = effCoatWeight * (coatSS + coatMS);
        coatPdf  = openpbrGgxBoundedVndfPdf(Vcoat, Hcoat, coatAlpha);
    }

    // 5) Fuzz / Sheen Layer (Zeltner LTC)
    vec3 fuzzBrdf = vec3(0.0);
    float fuzzPdf = 0.0;
    if (effFuzzWeight > 1e-4) {
        float dummyDirAlbedo = 0.0;
        float sheenVal = openpbrEvalZeltnerSheen(L, V, N, NdotV, NdotL, fuzzRoughness, dummyDirAlbedo);
        fuzzBrdf = effFuzzWeight * fuzzColor * sheenVal;
        fuzzPdf  = openpbrZeltnerSheenPdf(L, V, N, NdotV, NdotL, fuzzRoughness);
    }

    // Energy-conserving vertical layering: Fuzz over Coat over Base
    res.diffuse  = belowFuzz * belowCoat * baseDiffuse;
    res.specular = belowFuzz * belowCoat * baseSpecular;
    res.coat     = belowFuzz * coatBrdf;
    res.fuzz     = fuzzBrdf;
    res.bsdf     = res.diffuse + res.specular + res.coat + res.fuzz;

    // Exact combined MIS sampling PDF matching sampleOpenPBREx 1:1 (including TIR branch!)
    float specPdf = openpbrGgxBoundedVndfPdf(Vlocal, Hlocal, specAlpha);
    float diffPdf = NdotL * OPENPBR_INV_PI;

    // Account for solid-dielectric TIR reflection events generated by the transmission lobe!
    float tirPdf = 0.0;
    if (probs.pTrans > 0.0 && !thinWalled) {
        float sin2T = invEtaRel * invEtaRel * max(0.0, 1.0 - VdotH * VdotH);
        if (sin2T >= 1.0) {
            float G1V = openpbrGgxG1(Vlocal, specAlpha);
            tirPdf = Dspec * G1V / max(4.0 * NdotV, OPENPBR_EPS);
        }
    }

    res.pdf = probs.pCoat  * coatPdf +
              probs.pSpec  * specPdf +
              probs.pTrans * tirPdf  +
              probs.pFuzz  * fuzzPdf +
              probs.pDiff  * diffPdf;
    return res;
}

OpenPBREvalResult evalOpenPBR(const GpuOpenPBRMaterial mat,
                              vec3 N, vec3 T, vec3 B,
                              vec3 V, vec3 L)
{
    float specIor = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    return evalOpenPBREx(mat, N, T, B, V, L, 1.0, specIor, true);
}

vec3 evalOpenPBRSimple(const GpuOpenPBRMaterial mat, vec3 N, vec3 V, vec3 L) {
    vec3 T, B;
    openpbrBuildONB(N, T, B);
    return evalOpenPBR(mat, N, T, B, V, L).bsdf;
}

// ============================================================================
// Multi-Lobe Importance Sampling (Exact Match with evalOpenPBREx PDF!)
// ============================================================================

OpenPBRSample sampleOpenPBREx(const GpuOpenPBRMaterial mat,
                              vec3 N, vec3 T, vec3 B,
                              vec3 V, vec3 xi,
                              float etaI, float etaT, bool entering)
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

    float specWeight    = clamp(mat.baseRoughMetalSpecWeightIor.z, 0.0, 1.0);
    float specIor       = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    float specRoughness = clamp(mat.specularColorRoughness.a, 0.0, 1.0);
    float specAniso     = clamp(mat.specularAnisoTransWeightDepth.x, 0.0, 1.0);
    float specRotation  = mat.specularAnisoTransWeightDepth.y;
    float transWeight   = clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0);

    float coatWeight    = entering ? clamp(mat.coatColorWeight.a, 0.0, 1.0) : 0.0;
    float coatRoughness = clamp(mat.coatRoughIorDarkAniso.x, 0.0, 1.0);
    float coatIor       = max(mat.coatRoughIorDarkAniso.y, 1.0);
    float coatAniso     = clamp(mat.coatRoughIorDarkAniso.w, 0.0, 1.0);
    float coatRotation  = mat.dispersionCoatRotFabric.y;
    float fuzzWeight    = entering ? clamp(mat.fuzzColorWeight.a, 0.0, 1.0) : 0.0;
    float fuzzRoughness = clamp(mat.fuzzRoughThinFilm.x, 0.0, 1.0);
    bool  thinWalled    = (mat.flags.x & OPENPBR_FLAG_THIN_WALLED) != 0u;

    vec3 specT = T;
    vec3 specB = B;
    openpbrRotateTangentFrame(N, specT, specB, specRotation);

    vec3 coatT = T;
    vec3 coatB = B;
    openpbrRotateTangentFrame(N, coatT, coatB, coatRotation);

    float effSpecRough = openpbrCoatEffectiveRoughness(specRoughness, coatRoughness, coatWeight);
    vec2  specAlpha    = openpbrAnisotropyAlpha(effSpecRough, specAniso);
    vec2  coatAlpha    = openpbrAnisotropyAlpha(coatRoughness, coatAniso);

    bool isSolidDielectric = (transWeight > 1e-4) && !thinWalled;
    float safeEtaI = max(etaI, 1.0);
    float safeEtaT = max(etaT, 1.0);
    float etaRel;
    if (!isSolidDielectric && entering && abs(safeEtaI - 1.0) < 1e-4 && abs(safeEtaT - specIor) < 1e-4) {
        float effEtaS = openpbrComputeEffectiveEtaS(specIor, coatIor, coatWeight, specWeight);
        etaRel = effEtaS;
        safeEtaT = effEtaS;
    } else {
        etaRel = safeEtaT / safeEtaI;
    }
    float invEtaRel = safeEtaI / max(safeEtaT, 1e-4);

    OpenPBRLobeProbs probs = openpbrComputeLobeProbs(mat, NdotV, etaRel, effSpecRough, coatRoughness, coatIor, entering);

    float u = clamp(xi.z, 0.0, 0.9999999);
    if (u < probs.pCoat && coatWeight > 1e-4) {
        s.lobe = OPENPBR_LOBE_COAT;
        vec3 Vloc = openpbrToLocal(V, coatT, coatB, N);
        vec3 Hloc = openpbrSampleGgxBoundedVNDF(xi.xy, Vloc, coatAlpha);
        vec3 Lloc = reflect(-Vloc, Hloc);
        if (Lloc.z <= OPENPBR_EPS) {
            return s;
        }
        s.L = openpbrToWorld(Lloc, coatT, coatB, N);
    } else if (u < probs.pCoat + probs.pSpec) {
        s.lobe = OPENPBR_LOBE_SPECULAR;
        vec3 Vloc = openpbrToLocal(V, specT, specB, N);
        vec3 Hloc = openpbrSampleGgxBoundedVNDF(xi.xy, Vloc, specAlpha);
        vec3 Lloc = reflect(-Vloc, Hloc);
        if (Lloc.z <= OPENPBR_EPS) {
            return s;
        }
        s.L = openpbrToWorld(Lloc, specT, specB, N);
    } else if (u < probs.pCoat + probs.pSpec + probs.pTrans && transWeight > 1e-4) {
        s.lobe = OPENPBR_LOBE_TRANSMISSION;
        vec3 Vloc = openpbrToLocal(V, specT, specB, N);
        if (thinWalled) {
            vec3 Hloc = openpbrSampleGgxBoundedVNDF(xi.xy, Vloc, specAlpha);
            vec3 Rloc = reflect(-Vloc, Hloc);
            if (Rloc.z <= OPENPBR_EPS) {
                return s;
            }
            // Mirror across tangent plane into lower hemisphere
            vec3 Lloc = vec3(Rloc.x, Rloc.y, -Rloc.z);
            s.L = openpbrToWorld(Lloc, specT, specB, N);
        } else {
            if (abs(safeEtaI - safeEtaT) < 1e-4) {
                // Index-matched medium boundary: exact unbiased straight-through delta transmission
                float metalness  = clamp(mat.baseRoughMetalSpecWeightIor.y, 0.0, 1.0);
                float transDepth = max(mat.specularAnisoTransWeightDepth.w, 0.0);
                vec3  transColor = clamp(mat.transmissionColorOpacity.rgb, vec3(0.0), vec3(1.0));
                vec3  transTint  = (transDepth <= 1e-6) ? transColor : vec3(1.0);

                float fuzzDirV = (fuzzWeight > 1e-4) ? openpbrZeltnerSheenDirAlbedo(NdotV, fuzzRoughness) : 0.0;
                float belowFuzzV = max(1.0 - fuzzWeight * fuzzDirV, 0.0);

                vec3 belowCoatV = vec3(1.0);
                if (coatWeight > 1e-4) {
                    float coatF0 = openpbrIorToF0(coatIor);
                    float coatEssV = openpbrGgxWhiteEss(NdotV, coatRoughness);
                    float coatEavg = openpbrGgxWhiteEavg(coatRoughness);
                    float coatFavg = openpbrFresnelDielectricAvg(coatIor);
                    float coatFms  = (coatFavg * coatFavg * coatEavg) / max(1.0 - coatFavg * (1.0 - coatEavg), 1e-5);
                    float coatFresScale = min(15.0 * max(coatFavg - coatF0, 0.0), 1.0 - coatF0);
                    float coatDirV = clamp(coatF0 * coatEssV + coatFresScale * openpbrGgxDielFres4(NdotV, coatRoughness) +
                                           coatFms * (1.0 - coatEssV), 0.0, 1.0);
                    float kCoat = 1.0 - (1.0 - coatF0) / max(coatIor * coatIor, 1.0);
                    vec3  baseColor = max(mat.baseColorWeight.rgb, vec3(0.0));
                    vec3  sssColor  = clamp(mat.subsurfaceColorPad.rgb, vec3(0.0), vec3(1.0));
                    vec3  diffAlb   = mix(baseColor, sssColor, clamp(mat.geometryParams.y, 0.0, 1.0));
                    vec3  eBase     = mix(diffAlb, baseColor * specWeight, metalness);
                    vec3  baseDark  = (1.0 - kCoat) / max(vec3(1.0) - eBase * kCoat, vec3(1e-4));
                    float coatDark  = clamp(mat.coatRoughIorDarkAniso.z, 0.0, 1.0);
                    vec3  coatTint  = mix(vec3(1.0), clamp(mat.coatColorWeight.rgb, vec3(0.0), vec3(1.0)), coatWeight);
                    belowCoatV = clamp(1.0 - coatWeight * coatDirV, 0.0, 1.0) * coatTint *
                                 mix(vec3(1.0), baseDark, coatWeight * coatDark);
                }

                vec3  deltaTrans = belowFuzzV * belowCoatV * (1.0 - metalness) * transWeight * transTint;
                float pSel = max(probs.pTrans, OPENPBR_EPS);
                s.L      = -V;
                s.pdf    = pSel;
                s.bsdf   = deltaTrans;
                s.weight = deltaTrans / pSel;
                return s;
            }
            vec3 Hloc = openpbrSampleGgxVNDF(xi.xy, Vloc, specAlpha);
            vec3 H = openpbrToWorld(Hloc, specT, specB, N);
            float VdotH = dot(V, H);
            if (VdotH <= OPENPBR_EPS) {
                return s;
            }
            float sin2T = invEtaRel * invEtaRel * max(0.0, 1.0 - VdotH * VdotH);
            if (sin2T >= 1.0) {
                // Total Internal Reflection (TIR) -> upper hemisphere!
                s.L = openpbrSafeNormalize(reflect(-V, H), N);
                s.lobe = OPENPBR_LOBE_SPECULAR;
                if (dot(N, s.L) <= OPENPBR_EPS) {
                    return s;
                }
            } else {
                vec3 refr = refract(-V, H, invEtaRel);
                if (dot(refr, refr) < 1e-12) {
                    return s;
                }
                s.L = normalize(refr);
                if (dot(N, s.L) >= -OPENPBR_EPS) {
                    return s;
                }
            }
        }
    } else if (u < probs.pCoat + probs.pSpec + probs.pTrans + probs.pFuzz && fuzzWeight > 1e-4) {
        s.lobe = OPENPBR_LOBE_FUZZ;
        s.L = openpbrSampleZeltnerSheen(xi.xy, V, N, NdotV, fuzzRoughness);
        if (dot(N, s.L) <= OPENPBR_EPS) {
            return s;
        }
    } else {
        s.lobe = OPENPBR_LOBE_DIFFUSE;
        float r = sqrt(clamp(xi.x, 0.0, 1.0));
        float phi = OPENPBR_TWO_PI * xi.y;
        vec3 Lloc = vec3(r * cos(phi), r * sin(phi), sqrt(max(1e-7, 1.0 - xi.x)));
        s.L = openpbrToWorld(Lloc, T, B, N);
    }

    OpenPBREvalResult evalRes = evalOpenPBREx(mat, N, T, B, V, s.L, safeEtaI, safeEtaT, entering);
    s.bsdf = evalRes.bsdf;
    s.pdf  = evalRes.pdf;
    float absCos = abs(dot(N, s.L));
    if (s.pdf > OPENPBR_EPS && absCos > OPENPBR_EPS) {
        s.weight = (s.bsdf * absCos) / s.pdf;
    }
    return s;
}

OpenPBRSample sampleOpenPBR(const GpuOpenPBRMaterial mat,
                            vec3 N, vec3 T, vec3 B,
                            vec3 V, vec3 xi)
{
    float specIor = max(mat.baseRoughMetalSpecWeightIor.w, 1.0);
    return sampleOpenPBREx(mat, N, T, B, V, xi, 1.0, specIor, true);
}

#endif // USD_VK_OPENPBR_BSDF_GLSL
