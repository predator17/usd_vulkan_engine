// ============================================================================
// Chiang et al. (2016) / Marschner Hair & Fur BCSDF (R / TT / TRT / TRRT+)
// Unbiased cylindrical fiber scattering function S(wo, wi) integrated over dOmega
// (No extra cos(N, wi) factor: Lo = integral_{S^2} S(wo, wi) * Li(wi) dOmega)
// ============================================================================
#ifndef USD_VK_RT_HAIR_BCSDF_GLSL
#define USD_VK_RT_HAIR_BCSDF_GLSL

#include "openpbr_bsdf.glsl"

// Numerically stable modified Bessel function I0(x) and log(I0(x)) for Chiang M_p
float hairBesselI0(float x) {
    float val = 0.0;
    float x2i = 1.0;
    float ifact = 1.0;
    float i4 = 1.0;
    // 10 terms give < 1e-6 relative error for x <= 12
    for (int i = 0; i < 10; ++i) {
        if (i > 1) {
            ifact *= float(i);
        }
        val += x2i / (i4 * ifact * ifact);
        x2i *= x * x;
        i4 *= 4.0;
    }
    return val;
}

float hairLogBesselI0(float x) {
    if (x > 12.0) {
        return x + 0.5 * (-log(OPENPBR_TWO_PI) + log(1.0 / x) + 1.0 / (8.0 * x));
    }
    return log(max(hairBesselI0(x), 1e-30));
}

// Chiang Eq. (8): Longitudinal scattering distribution M_p integrating to 1 over sin(theta_i) in [-1, 1]
float hairMp(float cosThetaI, float cosThetaO, float sinThetaI, float sinThetaO, float v) {
    v = max(v, 1e-4);
    float a = cosThetaI * cosThetaO / v;
    float b = sinThetaI * sinThetaO / v;
    if (v <= 0.1) {
        float exponent = hairLogBesselI0(a) - b - (1.0 / v) + 0.69314718 + log(1.0 / (2.0 * v));
        return exp(clamp(exponent, -80.0, 40.0));
    }
    float invV = 1.0 / v;
    float sinhInvV = 0.5 * (exp(min(invV, 40.0)) - exp(-min(invV, 40.0)));
    return (exp(clamp(-b, -80.0, 40.0)) * hairBesselI0(min(a, 12.0))) / max(2.0 * v * sinhInvV, 1e-20);
}

// Logistic distribution & CDF for Chiang azimuthal scattering N_p
float hairLogistic(float x, float s) {
    float ax = abs(x);
    float e = exp(-min(ax / max(s, 1e-4), 80.0));
    float d = 1.0 + e;
    return e / max(s * d * d, 1e-20);
}

float hairLogisticCdf(float x, float s) {
    return 1.0 / (1.0 + exp(clamp(-x / max(s, 1e-4), -80.0, 80.0)));
}

float hairTrimmedLogistic(float x, float s, float a, float b) {
    float denom = max(hairLogisticCdf(b, s) - hairLogisticCdf(a, s), 1e-12);
    return hairLogistic(x, s) / denom;
}

float hairSampleTrimmedLogistic(float u, float s, float a, float b) {
    float cdfA = hairLogisticCdf(a, s);
    float cdfB = hairLogisticCdf(b, s);
    float k = max(cdfB - cdfA, 1e-12);
    float t = clamp(u * k + cdfA, 1e-6, 1.0 - 1e-6);
    float x = -s * log(max(1.0 / t - 1.0, 1e-12));
    return clamp(x, a, b);
}

float hairPhi(int p, float gammaO, float gammaT) {
    return 2.0 * float(p) * gammaT - 2.0 * gammaO + float(p) * OPENPBR_PI;
}

float hairWrapPi(float angle) {
    angle = mod(angle + OPENPBR_PI, OPENPBR_TWO_PI);
    if (angle < 0.0) {
        angle += OPENPBR_TWO_PI;
    }
    return angle - OPENPBR_PI;
}

float hairNp(float phi, int p, float s, float gammaO, float gammaT) {
    if (p >= 3) {
        return 0.5 * OPENPBR_INV_PI;
    }
    float dphi = hairWrapPi(phi - hairPhi(p, gammaO, gammaT));
    return hairTrimmedLogistic(dphi, s, -OPENPBR_PI, OPENPBR_PI);
}

// Chiang Eq. (5): Exact absorption coefficient sigma_a from perceptual hair color & azimuthal roughness beta_n
vec3 hairSigmaAFromReflectance(vec3 baseColor, float betaN) {
    vec3 c = clamp(baseColor, vec3(1e-4), vec3(0.999));
    float bn = clamp(betaN, 0.05, 1.0);
    float bn2 = bn * bn;
    float bn3 = bn2 * bn;
    float bn4 = bn2 * bn2;
    float bn5 = bn4 * bn;
    float denom = 5.969 - 0.215 * bn + 2.532 * bn2 - 10.73 * bn3 + 5.574 * bn4 + 0.245 * bn5;
    vec3 s = log(c) / max(denom, 0.25);
    return s * s;
}

void hairComputeAttenuation(float cosThetaO, float ior, float h, vec3 T, out vec3 Ap[4]) {
    float cosGammaO = sqrt(max(1.0 - h * h, 0.0));
    float cosTheta = cosThetaO * cosGammaO;
    float f = openpbrFresnelDielectric(max(cosTheta, 1e-5), ior);
    Ap[0] = vec3(f);
    Ap[1] = (1.0 - f) * (1.0 - f) * T;
    Ap[2] = Ap[1] * T * f;
    // Geometric sum of remaining internal bounces p >= 3 (exact energy conservation!)
    Ap[3] = (Ap[2] * f * T) / max(vec3(1.0) - T * f, vec3(1e-4));
}

void hairBuildFrame(vec3 tangent, out vec3 T, out vec3 U, out vec3 V) {
    T = openpbrSafeNormalize(tangent, vec3(0.0, 1.0, 0.0));
    openpbrBuildONB(T, U, V);
}

// Prepare Chiang hair parameters for a given offset h in [-1, 1]
void hairSetupParams(float roughM, float roughN, float ior, vec3 baseColor,
                     float sinThetaO, float cosThetaO, float h,
                     out float v[4], out float s, out float gammaO, out float gammaT,
                     out float sinThetaOp[4], out float cosThetaOp[4], out vec3 Ap[4]) {
    float bm = clamp(roughM, 0.06, 1.0);
    float bn = clamp(roughN, 0.08, 1.0);
    float bm2 = bm * bm;
    float bm20 = pow(bm, 20.0);
    float v0 = (0.726 * bm + 0.812 * bm2 + 3.7 * bm20);
    v0 *= v0;
    v[0] = max(v0, 1e-4);
    v[1] = max(0.25 * v0, 1e-4);
    v[2] = max(4.0 * v0, 1e-4);
    v[3] = max(4.0 * v0, 1e-4);

    float bn2 = bn * bn;
    s = 0.62665707 * (0.265 * bn + 1.194 * bn2 + 5.372 * pow(bn, 22.0));
    s = max(s, 1e-3);

    // Cuticle scale tilt alpha = 2 degrees
    const float alpha = 0.034906585;
    float sin2kAlpha0 = sin(alpha);
    float cos2kAlpha0 = cos(alpha);
    float sin2kAlpha1 = 2.0 * cos2kAlpha0 * sin2kAlpha0;
    float cos2kAlpha1 = cos2kAlpha0 * cos2kAlpha0 - sin2kAlpha0 * sin2kAlpha0;
    float sin2kAlpha2 = 2.0 * cos2kAlpha1 * sin2kAlpha1;
    float cos2kAlpha2 = cos2kAlpha1 * cos2kAlpha1 - sin2kAlpha1 * sin2kAlpha1;

    // p=0 (R): -2*alpha, p=1 (TT): +alpha, p=2 (TRT): +4*alpha, p=3: 0
    sinThetaOp[0] = clamp(sinThetaO * cos2kAlpha1 - cosThetaO * sin2kAlpha1, -0.9999, 0.9999);
    cosThetaOp[0] = sqrt(max(1.0 - sinThetaOp[0] * sinThetaOp[0], 1e-6));
    sinThetaOp[1] = clamp(sinThetaO * cos2kAlpha0 + cosThetaO * sin2kAlpha0, -0.9999, 0.9999);
    cosThetaOp[1] = sqrt(max(1.0 - sinThetaOp[1] * sinThetaOp[1], 1e-6));
    sinThetaOp[2] = clamp(sinThetaO * cos2kAlpha2 + cosThetaO * sin2kAlpha2, -0.9999, 0.9999);
    cosThetaOp[2] = sqrt(max(1.0 - sinThetaOp[2] * sinThetaOp[2], 1e-6));
    sinThetaOp[3] = sinThetaO;
    cosThetaOp[3] = max(cosThetaO, 1e-4);

    float eta = max(ior, 1.05);
    float etap = sqrt(max(eta * eta - sinThetaO * sinThetaO, 1e-4)) / max(cosThetaO, 1e-4);
    float sinGammaT = clamp(h / max(etap, 1e-4), -0.999, 0.999);
    float cosGammaT = sqrt(max(1.0 - sinGammaT * sinGammaT, 0.0));
    gammaO = asin(clamp(h, -0.999, 0.999));
    gammaT = asin(sinGammaT);

    float cosThetaT = sqrt(max(1.0 - (sinThetaO * sinThetaO) / (eta * eta), 1e-4));
    vec3 sigmaA = hairSigmaAFromReflectance(baseColor, bn);
    vec3 T = exp(-sigmaA * (2.0 * cosGammaT / max(cosThetaT, 1e-4)));
    hairComputeAttenuation(cosThetaO, eta, h, T, Ap);
}

// Evaluate Chiang Hair BCSDF S(wo, wi) and matching spherical PDF p(wi) for fiber offset h in [-1, 1]
vec3 evalHairBCSDF(vec3 tangent, vec3 wo, vec3 wi, vec3 baseColor, float roughM, float roughN, float ior,
                   float h, out float outPdf) {
    vec3 T, U, V;
    hairBuildFrame(tangent, T, U, V);

    float sinThetaO = clamp(dot(wo, T), -0.9999, 0.9999);
    float cosThetaO = sqrt(max(1.0 - sinThetaO * sinThetaO, 1e-6));
    float sinThetaI = clamp(dot(wi, T), -0.9999, 0.9999);
    float cosThetaI = sqrt(max(1.0 - sinThetaI * sinThetaI, 1e-6));

    float phiO = atan(dot(wo, V), dot(wo, U));
    float phiI = atan(dot(wi, V), dot(wi, U));
    float phi  = phiI - phiO;

    float v[4], s, gammaO, gammaT, sinThetaOp[4], cosThetaOp[4];
    vec3 Ap[4];
    hairSetupParams(roughM, roughN, ior, baseColor, sinThetaO, cosThetaO, h,
                    v, s, gammaO, gammaT, sinThetaOp, cosThetaOp, Ap);

    float apWeights[4];
    float sumW = 0.0;
    for (int p = 0; p < 4; ++p) {
        apWeights[p] = max(openpbrLuminance(Ap[p]), 1e-6);
        sumW += apWeights[p];
    }
    float invSumW = 1.0 / max(sumW, 1e-6);

    vec3 S = vec3(0.0);
    float pdf = 0.0;
    for (int p = 0; p < 4; ++p) {
        float mp = hairMp(cosThetaI, cosThetaOp[p], sinThetaI, sinThetaOp[p], v[p]);
        float np = hairNp(phi, p, s, gammaO, gammaT);
        float lobe = mp * np;
        S += Ap[p] * lobe;
        pdf += (apWeights[p] * invSumW) * lobe;
    }

    outPdf = max(pdf, 0.0);
    return max(S, vec3(0.0));
}

// Importance-sample Chiang Hair BCSDF: returns S(wo, wi), outWi, and exact spherical outPdf
vec3 sampleHairBCSDF(vec3 tangent, vec3 wo, vec3 baseColor, float roughM, float roughN, float ior,
                     float h, vec4 xi, out vec3 outWi, out float outPdf) {
    vec3 T, U, V;
    hairBuildFrame(tangent, T, U, V);

    float sinThetaO = clamp(dot(wo, T), -0.9999, 0.9999);
    float cosThetaO = sqrt(max(1.0 - sinThetaO * sinThetaO, 1e-6));
    float phiO = atan(dot(wo, V), dot(wo, U));

    float v[4], s, gammaO, gammaT, sinThetaOp[4], cosThetaOp[4];
    vec3 Ap[4];
    hairSetupParams(roughM, roughN, ior, baseColor, sinThetaO, cosThetaO, h,
                    v, s, gammaO, gammaT, sinThetaOp, cosThetaOp, Ap);

    float apWeights[4];
    float sumW = 0.0;
    for (int p = 0; p < 4; ++p) {
        apWeights[p] = max(openpbrLuminance(Ap[p]), 1e-6);
        sumW += apWeights[p];
    }
    float invSumW = 1.0 / max(sumW, 1e-6);

    // Pick lobe p in {0, 1, 2, 3}
    float uLobe = xi.x * sumW;
    int chosenP = 3;
    float accum = 0.0;
    for (int p = 0; p < 4; ++p) {
        accum += apWeights[p];
        if (uLobe <= accum) {
            chosenP = p;
            break;
        }
    }

    // Sample longitudinal angle theta_i from M_{chosenP}
    float u1 = max(xi.y, 1e-5);
    float u2 = xi.z;
    float vp = v[chosenP];
    float cosTheta = 1.0 + vp * log(u1 + (1.0 - u1) * exp(-2.0 / vp));
    float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
    float cosPhiLon = cos(OPENPBR_TWO_PI * u2);
    float sinThetaI = clamp(-cosTheta * sinThetaOp[chosenP] + sinTheta * cosPhiLon * cosThetaOp[chosenP], -0.9999, 0.9999);
    float cosThetaI = sqrt(max(1.0 - sinThetaI * sinThetaI, 1e-6));

    // Sample azimuthal offset dphi from N_{chosenP}
    float dphi = 0.0;
    if (chosenP < 3) {
        dphi = hairPhi(chosenP, gammaO, gammaT) + hairSampleTrimmedLogistic(xi.w, s, -OPENPBR_PI, OPENPBR_PI);
    } else {
        dphi = OPENPBR_TWO_PI * xi.w;
    }

    float phiI = phiO + dphi;
    outWi = openpbrSafeNormalize(T * sinThetaI + (U * cos(phiI) + V * sin(phiI)) * cosThetaI, wo);

    // Evaluate exact mixture S and PDF over all 4 lobes
    float phi = phiI - phiO;
    vec3 S = vec3(0.0);
    float pdf = 0.0;
    for (int p = 0; p < 4; ++p) {
        float mp = hairMp(cosThetaI, cosThetaOp[p], sinThetaI, sinThetaOp[p], v[p]);
        float np = hairNp(phi, p, s, gammaO, gammaT);
        float lobe = mp * np;
        S += Ap[p] * lobe;
        pdf += (apWeights[p] * invSumW) * lobe;
    }

    outPdf = max(pdf, 1e-7);
    return max(S, vec3(0.0));
}

#endif // USD_VK_RT_HAIR_BCSDF_GLSL
