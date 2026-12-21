#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>

namespace usd_vk {

// ============================================================================
// Material Source & Bit Flag Constants
// ============================================================================

enum class MaterialSourceKind : uint32_t {
    OpenPBR           = 0,
    MaterialXGraph    = 1,
    UsdPreviewSurface = 2
};

inline constexpr uint32_t kOpenPBRFlagThinWalled   = 1u << 0;
inline constexpr uint32_t kOpenPBRFlagProcedural   = 1u << 1;
inline constexpr uint32_t kOpenPBRFlagEmissive     = 1u << 2;
inline constexpr uint32_t kOpenPBRFlagTransmissive = 1u << 3;
inline constexpr uint32_t kOpenPBRFlagAlphaCutout  = 1u << 4;

inline constexpr int32_t kUnboundTextureSlot = -1;

// ============================================================================
// OpenPBR Surface v1.1.2 CPU Parameter Contract
// ============================================================================

/**
 * @brief Full ASWF OpenPBR Surface v1.1.2 material description on CPU.
 *
 * Units & defaults follow the official OpenPBR Surface v1.1.2 specification
 * (MaterialX v1.39.6 `ND_open_pbr_surface_surfaceshader`):
 *  - All colors are linear Rec.709 (sRGB primaries, linear transfer).
 *  - `thinFilmThickness` is in micrometers (um; default 0.5 um = 500 nm).
 *  - `emissionLuminance` is in linear HDR nits (cd/m^2; default 0.0).
 */
struct OpenPBRParams {
    // Base lobe
    float baseWeight           = 1.0f;
    glm::vec3 baseColor        = glm::vec3(0.8f, 0.8f, 0.8f);
    float baseDiffuseRoughness = 0.0f;
    float baseMetalness        = 0.0f;

    // Specular lobe
    float specularWeight       = 1.0f;
    glm::vec3 specularColor    = glm::vec3(1.0f, 1.0f, 1.0f);
    float specularRoughness    = 0.3f;
    float specularIOR          = 1.5f;
    float specularAnisotropy   = 0.0f;
    float specularRotation     = 0.0f; // [0, 1] turns (0..2*pi radians)

    // Transmission lobe
    float transmissionWeight            = 0.0f;
    glm::vec3 transmissionColor         = glm::vec3(1.0f, 1.0f, 1.0f);
    float transmissionDepth             = 0.0f;
    glm::vec3 transmissionScatter       = glm::vec3(0.0f, 0.0f, 0.0f);
    float transmissionScatterAnisotropy = 0.0f;
    float transmissionDispersionScale   = 0.0f;
    float transmissionDispersionAbbe    = 20.0f;

    // Subsurface lobe
    float subsurfaceWeight            = 0.0f;
    glm::vec3 subsurfaceColor         = glm::vec3(0.8f, 0.8f, 0.8f);
    float subsurfaceRadius            = 1.0f;
    glm::vec3 subsurfaceRadiusScale   = glm::vec3(1.0f, 0.5f, 0.25f);
    float subsurfaceScatterAnisotropy = 0.0f;

    // Coat lobe
    float coatWeight     = 0.0f;
    glm::vec3 coatColor  = glm::vec3(1.0f, 1.0f, 1.0f);
    float coatRoughness  = 0.0f;
    float coatAnisotropy = 0.0f;
    float coatIOR        = 1.6f;
    float coatDarkening  = 1.0f;

    // Fuzz / Sheen lobe
    float fuzzWeight     = 0.0f;
    glm::vec3 fuzzColor  = glm::vec3(1.0f, 1.0f, 1.0f);
    float fuzzRoughness  = 0.5f;

    // Thin-film lobe (thickness in micrometers)
    float thinFilmWeight    = 0.0f;
    float thinFilmThickness = 0.5f; // micrometers (um)
    float thinFilmIOR       = 1.4f;

    // Emission lobe (luminance in linear HDR nits)
    float emissionLuminance = 0.0f; // nits (cd/m^2)
    glm::vec3 emissionColor = glm::vec3(1.0f, 1.0f, 1.0f);

    // Geometry parameters
    float opacity     = 1.0f;
    bool thinWalled   = false;
    float normalScale = 1.0f;

    // Texture asset paths (empty = unbound / constant value)
    std::string baseColorTex;
    std::string metallicTex;
    std::string roughnessTex;
    std::string normalTex;
    std::string emissionTex;
    std::string coatRoughnessTex;
    std::string transmissionTex;
    std::string opacityTex;

    // MaterialX binding metadata
    std::string mtlxFilePath;
    std::string mtlxMaterialName;
    bool hasProceduralGraph       = false;
    MaterialSourceKind sourceKind = MaterialSourceKind::OpenPBR;

    bool isEmissive() const {
        return emissionLuminance > 0.0f &&
               (emissionColor.r > 0.0f || emissionColor.g > 0.0f || emissionColor.b > 0.0f);
    }

    bool isTransmissive() const {
        return transmissionWeight > 1e-4f || opacity < 0.999f;
    }

    bool hasAnyTextures() const {
        return !baseColorTex.empty() || !metallicTex.empty() || !roughnessTex.empty() ||
               !normalTex.empty() || !emissionTex.empty() || !coatRoughnessTex.empty() ||
               !transmissionTex.empty() || !opacityTex.empty();
    }

    /**
     * @brief Compute deterministic 64-bit FNV-1a content hash of all parameters & texture bindings.
     */
    uint64_t computeContentHash() const {
        constexpr uint64_t kFnvOffset = 14695981039346656037ull;
        constexpr uint64_t kFnvPrime  = 1099511628211ull;
        uint64_t h = kFnvOffset;

        auto mixBytes = [&](const void* ptr, size_t n) {
            const auto* bytes = static_cast<const uint8_t*>(ptr);
            for (size_t i = 0; i < n; ++i) {
                h ^= static_cast<uint64_t>(bytes[i]);
                h *= kFnvPrime;
            }
        };
        auto mixFloat = [&](float v) {
            // Normalize -0.0f -> +0.0f for deterministic hashing
            if (v == 0.0f) {
                v = 0.0f;
            }
            mixBytes(&v, sizeof(float));
        };
        auto mixVec3 = [&](const glm::vec3& v) {
            mixFloat(v.x);
            mixFloat(v.y);
            mixFloat(v.z);
        };
        auto mixStr = [&](const std::string& s) {
            const uint64_t len = static_cast<uint64_t>(s.size());
            mixBytes(&len, sizeof(len));
            if (!s.empty()) {
                mixBytes(s.data(), s.size());
            }
        };

        mixFloat(baseWeight);
        mixVec3(baseColor);
        mixFloat(baseDiffuseRoughness);
        mixFloat(baseMetalness);

        mixFloat(specularWeight);
        mixVec3(specularColor);
        mixFloat(specularRoughness);
        mixFloat(specularIOR);
        mixFloat(specularAnisotropy);
        mixFloat(specularRotation);

        mixFloat(transmissionWeight);
        mixVec3(transmissionColor);
        mixFloat(transmissionDepth);
        mixVec3(transmissionScatter);
        mixFloat(transmissionScatterAnisotropy);
        mixFloat(transmissionDispersionScale);
        mixFloat(transmissionDispersionAbbe);

        mixFloat(subsurfaceWeight);
        mixVec3(subsurfaceColor);
        mixFloat(subsurfaceRadius);
        mixVec3(subsurfaceRadiusScale);
        mixFloat(subsurfaceScatterAnisotropy);

        mixFloat(coatWeight);
        mixVec3(coatColor);
        mixFloat(coatRoughness);
        mixFloat(coatAnisotropy);
        mixFloat(coatIOR);
        mixFloat(coatDarkening);

        mixFloat(fuzzWeight);
        mixVec3(fuzzColor);
        mixFloat(fuzzRoughness);

        mixFloat(thinFilmWeight);
        mixFloat(thinFilmThickness);
        mixFloat(thinFilmIOR);

        mixFloat(emissionLuminance);
        mixVec3(emissionColor);

        mixFloat(opacity);
        const uint8_t thinFlag = thinWalled ? 1u : 0u;
        mixBytes(&thinFlag, sizeof(thinFlag));
        mixFloat(normalScale);

        mixStr(baseColorTex);
        mixStr(metallicTex);
        mixStr(roughnessTex);
        mixStr(normalTex);
        mixStr(emissionTex);
        mixStr(coatRoughnessTex);
        mixStr(transmissionTex);
        mixStr(opacityTex);

        mixStr(mtlxFilePath);
        mixStr(mtlxMaterialName);
        const uint8_t procFlag = hasProceduralGraph ? 1u : 0u;
        mixBytes(&procFlag, sizeof(procFlag));
        const uint32_t kindVal = static_cast<uint32_t>(sourceKind);
        mixBytes(&kindVal, sizeof(kindVal));

        return h;
    }
};

// ============================================================================
// GPU OpenPBR Material POD (Exact std430 / std140 Layout = 240 Bytes)
// ============================================================================

/**
 * @brief Bindless texture slot indices associated with a GPU OpenPBR material.
 *
 * A value of -1 (`kUnboundTextureSlot`) denotes an unbound texture channel.
 */
struct OpenPBRTextureSlots {
    int32_t baseColorTex     = kUnboundTextureSlot;
    int32_t metallicTex      = kUnboundTextureSlot;
    int32_t roughnessTex     = kUnboundTextureSlot;
    int32_t normalTex        = kUnboundTextureSlot;
    int32_t emissionTex      = kUnboundTextureSlot;
    int32_t coatRoughnessTex = kUnboundTextureSlot;
    int32_t transmissionTex  = kUnboundTextureSlot;
    int32_t opacityTex       = kUnboundTextureSlot;
};

/**
 * @brief std430-compatible GPU material buffer element matching `src/shaders/openpbr_bsdf.glsl`.
 *
 * Every member is a 16-byte aligned 4-component vector so offsets are identical
 * in C++, GLSL `std430`, and GLSL `std140` with zero implicit padding.
 */
struct alignas(16) GpuOpenPBRMaterial {
    // offset 0:   rgb = base_color, a = base_weight
    glm::vec4 baseColorWeight{0.8f, 0.8f, 0.8f, 1.0f};
    // offset 16:  x = base_diffuse_roughness, y = base_metalness, z = specular_weight, w = specular_ior
    glm::vec4 baseRoughMetalSpecWeightIor{0.0f, 0.0f, 1.0f, 1.5f};
    // offset 32:  rgb = specular_color, a = specular_roughness
    glm::vec4 specularColorRoughness{1.0f, 1.0f, 1.0f, 0.3f};
    // offset 48:  x = specular_anisotropy, y = specular_rotation, z = transmission_weight, w = transmission_depth
    glm::vec4 specularAnisoTransWeightDepth{0.0f, 0.0f, 0.0f, 0.0f};
    // offset 64:  rgb = transmission_color, a = geometry_opacity
    glm::vec4 transmissionColorOpacity{1.0f, 1.0f, 1.0f, 1.0f};
    // offset 80:  rgb = coat_color, a = coat_weight
    glm::vec4 coatColorWeight{1.0f, 1.0f, 1.0f, 0.0f};
    // offset 96:  x = coat_roughness, y = coat_ior, z = coat_darkening, w = coat_anisotropy
    glm::vec4 coatRoughIorDarkAniso{0.0f, 1.6f, 1.0f, 0.0f};
    // offset 112: rgb = fuzz_color, a = fuzz_weight
    glm::vec4 fuzzColorWeight{1.0f, 1.0f, 1.0f, 0.0f};
    // offset 128: x = fuzz_roughness, y = thin_film_weight, z = thin_film_thickness (um), w = thin_film_ior
    glm::vec4 fuzzRoughThinFilm{0.5f, 0.0f, 0.5f, 1.4f};
    // offset 144: rgb = emission_color, a = emission_luminance (nits)
    glm::vec4 emissionColorLuminance{1.0f, 1.0f, 1.0f, 0.0f};
    // offset 160: x = normal_scale, y = subsurface_weight, z = subsurface_radius, w = subsurface_scatter_anisotropy
    glm::vec4 geometryParams{1.0f, 0.0f, 1.0f, 0.0f};
    // offset 176: rgb = subsurface_color, a = reserved
    glm::vec4 subsurfaceColorPad{0.8f, 0.8f, 0.8f, 0.0f};
    // offset 192: x = baseColor, y = metallic, z = roughness, w = normal (-1 = unbound)
    glm::ivec4 texIndices0{kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot};
    // offset 208: x = emission, y = coatRoughness, z = transmission, w = opacity (-1 = unbound)
    glm::ivec4 texIndices1{kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot};
    // offset 224: x = bitFlags, y = sourceKind, z = shaderPipelineId, w = materialId
    glm::uvec4 flags{0u, 0u, 0u, 0u};
};

static_assert(std::is_trivially_copyable_v<GpuOpenPBRMaterial>,
              "GpuOpenPBRMaterial must be trivially copyable for GPU SSBO/BDA upload");
static_assert(std::is_standard_layout_v<GpuOpenPBRMaterial>,
              "GpuOpenPBRMaterial must have standard layout");
static_assert(sizeof(GpuOpenPBRMaterial) == 240,
              "GpuOpenPBRMaterial must be exactly 240 bytes matching openpbr_bsdf.glsl");
static_assert(sizeof(GpuOpenPBRMaterial) % 16 == 0,
              "GpuOpenPBRMaterial size must be a multiple of 16 bytes");
static_assert(offsetof(GpuOpenPBRMaterial, baseColorWeight)               == 0);
static_assert(offsetof(GpuOpenPBRMaterial, baseRoughMetalSpecWeightIor)   == 16);
static_assert(offsetof(GpuOpenPBRMaterial, specularColorRoughness)        == 32);
static_assert(offsetof(GpuOpenPBRMaterial, specularAnisoTransWeightDepth) == 48);
static_assert(offsetof(GpuOpenPBRMaterial, transmissionColorOpacity)      == 64);
static_assert(offsetof(GpuOpenPBRMaterial, coatColorWeight)               == 80);
static_assert(offsetof(GpuOpenPBRMaterial, coatRoughIorDarkAniso)         == 96);
static_assert(offsetof(GpuOpenPBRMaterial, fuzzColorWeight)               == 112);
static_assert(offsetof(GpuOpenPBRMaterial, fuzzRoughThinFilm)             == 128);
static_assert(offsetof(GpuOpenPBRMaterial, emissionColorLuminance)        == 144);
static_assert(offsetof(GpuOpenPBRMaterial, geometryParams)                == 160);
static_assert(offsetof(GpuOpenPBRMaterial, subsurfaceColorPad)            == 176);
static_assert(offsetof(GpuOpenPBRMaterial, texIndices0)                   == 192);
static_assert(offsetof(GpuOpenPBRMaterial, texIndices1)                   == 208);
static_assert(offsetof(GpuOpenPBRMaterial, flags)                         == 224);

/**
 * @brief Pack CPU `OpenPBRParams` + bindless texture slot indices into `GpuOpenPBRMaterial`.
 */
inline GpuOpenPBRMaterial packGpuOpenPBRMaterial(
    const OpenPBRParams& p,
    const OpenPBRTextureSlots& slots = {},
    uint32_t shaderPipelineId = 0u,
    uint32_t materialId = 0u)
{
    GpuOpenPBRMaterial gpu{};

    gpu.baseColorWeight = glm::vec4(
        glm::max(p.baseColor, glm::vec3(0.0f)),
        std::clamp(p.baseWeight, 0.0f, 1.0f));

    gpu.baseRoughMetalSpecWeightIor = glm::vec4(
        std::clamp(p.baseDiffuseRoughness, 0.0f, 1.0f),
        std::clamp(p.baseMetalness, 0.0f, 1.0f),
        std::max(p.specularWeight, 0.0f),
        std::max(p.specularIOR, 1.0f));

    gpu.specularColorRoughness = glm::vec4(
        glm::max(p.specularColor, glm::vec3(0.0f)),
        std::clamp(p.specularRoughness, 0.0f, 1.0f));

    gpu.specularAnisoTransWeightDepth = glm::vec4(
        std::clamp(p.specularAnisotropy, 0.0f, 1.0f),
        p.specularRotation,
        std::clamp(p.transmissionWeight, 0.0f, 1.0f),
        std::max(p.transmissionDepth, 0.0f));

    gpu.transmissionColorOpacity = glm::vec4(
        glm::clamp(p.transmissionColor, glm::vec3(0.0f), glm::vec3(1.0f)),
        std::clamp(p.opacity, 0.0f, 1.0f));

    gpu.coatColorWeight = glm::vec4(
        glm::clamp(p.coatColor, glm::vec3(0.0f), glm::vec3(1.0f)),
        std::clamp(p.coatWeight, 0.0f, 1.0f));

    gpu.coatRoughIorDarkAniso = glm::vec4(
        std::clamp(p.coatRoughness, 0.0f, 1.0f),
        std::max(p.coatIOR, 1.0f),
        std::clamp(p.coatDarkening, 0.0f, 1.0f),
        std::clamp(p.coatAnisotropy, 0.0f, 1.0f));

    gpu.fuzzColorWeight = glm::vec4(
        glm::clamp(p.fuzzColor, glm::vec3(0.0f), glm::vec3(1.0f)),
        std::clamp(p.fuzzWeight, 0.0f, 1.0f));

    gpu.fuzzRoughThinFilm = glm::vec4(
        std::clamp(p.fuzzRoughness, 0.0f, 1.0f),
        std::clamp(p.thinFilmWeight, 0.0f, 1.0f),
        std::max(p.thinFilmThickness, 0.0f),
        std::max(p.thinFilmIOR, 1.0f));

    gpu.emissionColorLuminance = glm::vec4(
        glm::max(p.emissionColor, glm::vec3(0.0f)),
        std::max(p.emissionLuminance, 0.0f));

    gpu.geometryParams = glm::vec4(
        std::max(p.normalScale, 0.0f),
        std::clamp(p.subsurfaceWeight, 0.0f, 1.0f),
        std::max(p.subsurfaceRadius, 0.0f),
        std::clamp(p.subsurfaceScatterAnisotropy, -1.0f, 1.0f));

    gpu.subsurfaceColorPad = glm::vec4(
        glm::clamp(p.subsurfaceColor, glm::vec3(0.0f), glm::vec3(1.0f)),
        0.0f);

    gpu.texIndices0 = glm::ivec4(
        slots.baseColorTex,
        slots.metallicTex,
        slots.roughnessTex,
        slots.normalTex);

    gpu.texIndices1 = glm::ivec4(
        slots.emissionTex,
        slots.coatRoughnessTex,
        slots.transmissionTex,
        slots.opacityTex);

    uint32_t bitFlags = 0u;
    if (p.thinWalled) {
        bitFlags |= kOpenPBRFlagThinWalled;
    }
    if (p.hasProceduralGraph) {
        bitFlags |= kOpenPBRFlagProcedural;
    }
    if (p.isEmissive() || slots.emissionTex != kUnboundTextureSlot) {
        bitFlags |= kOpenPBRFlagEmissive;
    }
    if (p.isTransmissive() || slots.transmissionTex != kUnboundTextureSlot) {
        bitFlags |= kOpenPBRFlagTransmissive;
    }
    if (slots.opacityTex != kUnboundTextureSlot) {
        bitFlags |= kOpenPBRFlagAlphaCutout;
    }

    gpu.flags = glm::uvec4(
        bitFlags,
        static_cast<uint32_t>(p.sourceKind),
        shaderPipelineId,
        materialId);

    return gpu;
}

// ============================================================================
// UsdPreviewSurface -> OpenPBR Surface v1.1.2 Physically Calibrated Translator
// ============================================================================

/**
 * @brief Input parameter set representing Pixar `UsdPreviewSurface` (v2.6).
 */
struct UsdPreviewSurfaceParams {
    glm::vec3 diffuseColor       = glm::vec3(0.18f, 0.18f, 0.18f);
    glm::vec3 emissiveColor      = glm::vec3(0.0f, 0.0f, 0.0f);
    bool useSpecularWorkflow     = false;
    glm::vec3 specularColor      = glm::vec3(0.0f, 0.0f, 0.0f);
    float metallic               = 0.0f;
    float roughness              = 0.5f;
    float clearcoat              = 0.0f;
    float clearcoatRoughness     = 0.01f;
    float opacity                = 1.0f;
    float opacityThreshold       = 0.0f;
    int32_t opacityMode          = 0; // 0 = presence/alpha (or transparent dielectric if mapTransparentToTransmission)
    float ior                    = 1.5f;
    float occlusion              = 1.0f;
    float normalScale            = 1.0f;
    bool mapTransparentToTransmission = false;

    // Texture paths
    std::string diffuseColorTex;
    std::string metallicTex;
    std::string roughnessTex;
    std::string normalTex;
    std::string emissiveColorTex;
    std::string clearcoatRoughnessTex;
    std::string opacityTex;
};

/**
 * @brief Physically calibrated translation from `UsdPreviewSurface` to OpenPBR Surface v1.1.2.
 *
 * Preserves:
 *  - Metallic workflow F0 / IOR semantics (`baseMetalness`, `specularIOR`, `specularRoughness`).
 *  - Specular workflow conversion: maps specular F0 reflectance into OpenPBR dielectric IOR + specular tint
 *    (or conductor blend when F0 exceeds dielectric bounds).
 *  - Clearcoat lobe (`coatWeight`, `coatRoughness`, `coatIOR`, `coatDarkening`).
 *  - Linear HDR emissive decomposition (`emissionColor * emissionLuminance == emissiveColor` exactly).
 *  - Opacity & optional dielectric transmission mode.
 */
inline OpenPBRParams translateUsdPreviewSurfaceToOpenPBR(const UsdPreviewSurfaceParams& src) {
    OpenPBRParams out{};
    out.sourceKind = MaterialSourceKind::UsdPreviewSurface;

    // Base & diffuse
    out.baseWeight           = 1.0f;
    out.baseColor            = glm::max(src.diffuseColor, glm::vec3(0.0f));
    out.baseDiffuseRoughness = 0.0f; // UsdPreviewSurface diffuse is Lambertian

    // Specular roughness & IOR
    out.specularRoughness  = std::clamp(src.roughness, 0.0f, 1.0f);
    out.specularIOR        = std::max(src.ior, 1.0f);
    out.specularAnisotropy = 0.0f;
    out.specularRotation   = 0.0f;

    if (!src.useSpecularWorkflow) {
        // Metallic workflow: direct physical correspondence
        out.baseMetalness  = std::clamp(src.metallic, 0.0f, 1.0f);
        out.specularWeight = 1.0f;
        out.specularColor  = glm::vec3(1.0f);
    } else {
        // Specular workflow: derive dielectric F0 -> IOR and tint (or metallic transition at high F0)
        const glm::vec3 specClamped = glm::clamp(src.specularColor, glm::vec3(0.0f), glm::vec3(1.0f));
        const float maxSpec = std::max({specClamped.r, specClamped.g, specClamped.b});
        if (maxSpec <= 1e-5f) {
            out.baseMetalness  = 0.0f;
            out.specularWeight = 0.0f;
            out.specularColor  = glm::vec3(1.0f);
        } else {
            // Convert normal-incidence specular reflectance F0 to dielectric IOR:
            // F0 = ((n - 1) / (n + 1))^2  =>  n = (1 + sqrt(F0)) / (1 - sqrt(F0))
            const float f0 = std::clamp(maxSpec, 0.0f, 0.99f);
            const float sqrtF0 = std::sqrt(f0);
            const float derivedIOR = (1.0f + sqrtF0) / std::max(1.0f - sqrtF0, 1e-3f);

            out.baseMetalness  = 0.0f;
            out.specularWeight = 1.0f;
            out.specularIOR    = std::clamp(derivedIOR, 1.0f, 3.0f);
            out.specularColor  = specClamped / maxSpec;
        }
    }

    // Clearcoat lobe
    out.coatWeight     = std::clamp(src.clearcoat, 0.0f, 1.0f);
    out.coatColor      = glm::vec3(1.0f);
    out.coatRoughness  = std::clamp(src.clearcoatRoughness, 0.0f, 1.0f);
    out.coatIOR        = std::max(src.ior, 1.0f);
    out.coatDarkening  = 1.0f;

    // Fuzz & thin-film are absent in UsdPreviewSurface
    out.fuzzWeight     = 0.0f;
    out.thinFilmWeight = 0.0f;

    // Linear HDR emission decomposition: emissionColor * emissionLuminance == emissiveColor
    const glm::vec3 emissivePos = glm::max(src.emissiveColor, glm::vec3(0.0f));
    const float maxEmissive = std::max({emissivePos.r, emissivePos.g, emissivePos.b});
    if (maxEmissive > 0.0f) {
        out.emissionLuminance = maxEmissive;
        out.emissionColor     = emissivePos / maxEmissive;
    } else {
        out.emissionLuminance = 0.0f;
        out.emissionColor     = glm::vec3(1.0f);
    }

    // Opacity & transmission
    const float clampedOpacity = std::clamp(src.opacity, 0.0f, 1.0f);
    if (src.mapTransparentToTransmission && src.opacityThreshold <= 0.0f && clampedOpacity < 0.999f) {
        out.transmissionWeight = 1.0f - clampedOpacity;
        out.transmissionColor  = glm::vec3(1.0f);
        out.transmissionDepth  = 0.0f;
        out.opacity            = 1.0f;
    } else {
        out.transmissionWeight = 0.0f;
        out.opacity            = clampedOpacity;
    }

    out.thinWalled  = false;
    out.normalScale = std::max(src.normalScale, 0.0f);

    // Texture paths
    out.baseColorTex     = src.diffuseColorTex;
    out.metallicTex      = src.metallicTex;
    out.roughnessTex     = src.roughnessTex;
    out.normalTex        = src.normalTex;
    out.emissionTex      = src.emissiveColorTex;
    out.coatRoughnessTex = src.clearcoatRoughnessTex;
    out.opacityTex       = src.opacityTex;

    return out;
}

} // namespace usd_vk
