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

enum class MaterialSourceKind : uint32_t { OpenPBR = 0, MaterialXGraph = 1, UsdPreviewSurface = 2 };

inline constexpr uint32_t kOpenPBRFlagThinWalled = 1u << 0;
inline constexpr uint32_t kOpenPBRFlagProcedural = 1u << 1;
inline constexpr uint32_t kOpenPBRFlagEmissive = 1u << 2;
inline constexpr uint32_t kOpenPBRFlagTransmissive = 1u << 3;
inline constexpr uint32_t kOpenPBRFlagAlphaCutout = 1u << 4;
// Note: bit 5 (1u << 5) is reserved for kGiMatFlagUseVertexColor in gi_types.hpp / gi_common.glsl
inline constexpr uint32_t kOpenPBRFlagBacklitTranslucent = 1u << 6;
// Clean flag headroom reserved for emerging OpenPBR v1.2 extensions (retro-reflectivity / specular haze)
inline constexpr uint32_t kOpenPBRFlagV12RetroReflective = 1u << 22;
inline constexpr uint32_t kOpenPBRFlagV12SpecularHaze = 1u << 23;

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
    float baseWeight = 1.0f;
    glm::vec3 baseColor = glm::vec3(0.8f, 0.8f, 0.8f);
    float baseDiffuseRoughness = 0.0f;
    float baseMetalness = 0.0f;

    // Specular lobe
    float specularWeight = 1.0f;
    glm::vec3 specularColor = glm::vec3(1.0f, 1.0f, 1.0f);
    float specularRoughness = 0.3f;
    float specularIOR = 1.5f;
    float specularAnisotropy = 0.0f;
    float specularRotation = 0.0f; // [0, 1] turns (0..2*pi radians)

    // Transmission lobe
    float transmissionWeight = 0.0f;
    glm::vec3 transmissionColor = glm::vec3(1.0f, 1.0f, 1.0f);
    float transmissionDepth = 0.0f;
    glm::vec3 transmissionScatter = glm::vec3(0.0f, 0.0f, 0.0f);
    float transmissionScatterAnisotropy = 0.0f;
    float transmissionDispersionScale = 0.0f;
    float transmissionDispersionAbbe = 20.0f;

    // Subsurface lobe
    float subsurfaceWeight = 0.0f;
    glm::vec3 subsurfaceColor = glm::vec3(0.8f, 0.8f, 0.8f);
    float subsurfaceRadius = 1.0f;
    glm::vec3 subsurfaceRadiusScale = glm::vec3(1.0f, 0.5f, 0.25f);
    float subsurfaceScatterAnisotropy = 0.0f;

    // Coat lobe
    float coatWeight = 0.0f;
    glm::vec3 coatColor = glm::vec3(1.0f, 1.0f, 1.0f);
    float coatRoughness = 0.0f;
    float coatAnisotropy = 0.0f;
    float coatRotation = 0.0f; // [0, 1] turns (0..2*pi radians)
    float coatIOR = 1.6f;
    float coatDarkening = 1.0f;

    // Fuzz / Sheen lobe
    float fuzzWeight = 0.0f;
    glm::vec3 fuzzColor = glm::vec3(1.0f, 1.0f, 1.0f);
    float fuzzRoughness = 0.5f;

    // Thin-film lobe (thickness in micrometers)
    float thinFilmWeight = 0.0f;
    float thinFilmThickness = 0.5f; // micrometers (um)
    float thinFilmIOR = 1.4f;

    // Emission lobe (luminance in linear HDR nits)
    float emissionLuminance = 0.0f; // nits (cd/m^2)
    glm::vec3 emissionColor = glm::vec3(1.0f, 1.0f, 1.0f);

    // Geometry parameters
    float opacity = 1.0f;
    float opacityThreshold = 0.0f;
    bool thinWalled = false;
    bool isAlphaCutout = false;
    bool isBacklitTranslucent = false;
    float normalScale = 1.0f;

    // Texture asset paths (empty = unbound / constant value)
    std::string baseColorTex;
    std::string metallicTex;
    std::string roughnessTex;
    std::string normalTex;
    std::string emissionTex;
    std::string coatRoughnessTex;
    std::string transmissionTex;
    std::string transmissionColorTex;
    std::string specularColorTex;
    std::string iorTex;
    std::string opacityTex;

    // MaterialX binding metadata
    std::string mtlxFilePath;
    std::string mtlxMaterialName;
    bool hasProceduralGraph = false;
    MaterialSourceKind sourceKind = MaterialSourceKind::OpenPBR;

    bool isEmissive() const {
        if (emissionLuminance <= 0.0f) {
            return false;
        }
        if (!emissionTex.empty()) {
            return true;
        }
        return emissionColor.r > 0.0f || emissionColor.g > 0.0f || emissionColor.b > 0.0f;
    }

    bool isTransmissive() const { return transmissionWeight > 1e-4f || isBacklitTranslucent; }

    bool hasAnyTextures() const {
        return !baseColorTex.empty() || !metallicTex.empty() || !roughnessTex.empty() || !normalTex.empty() ||
               !emissionTex.empty() || !coatRoughnessTex.empty() || !transmissionTex.empty() ||
               !transmissionColorTex.empty() || !specularColorTex.empty() || !iorTex.empty() || !opacityTex.empty();
    }

    /**
     * @brief Compute deterministic 64-bit FNV-1a content hash of all parameters & texture bindings.
     */
    uint64_t computeContentHash() const {
        constexpr uint64_t kFnvOffset = 14695981039346656037ull;
        constexpr uint64_t kFnvPrime = 1099511628211ull;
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
        mixFloat(coatRotation);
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
        mixFloat(opacityThreshold);
        const uint8_t thinFlag = thinWalled ? 1u : 0u;
        mixBytes(&thinFlag, sizeof(thinFlag));
        const uint8_t cutoutFlag = isAlphaCutout ? 1u : 0u;
        mixBytes(&cutoutFlag, sizeof(cutoutFlag));
        const uint8_t backlitFlag = isBacklitTranslucent ? 1u : 0u;
        mixBytes(&backlitFlag, sizeof(backlitFlag));
        mixFloat(normalScale);

        mixStr(baseColorTex);
        mixStr(metallicTex);
        mixStr(roughnessTex);
        mixStr(normalTex);
        mixStr(emissionTex);
        mixStr(coatRoughnessTex);
        mixStr(transmissionTex);
        mixStr(transmissionColorTex);
        mixStr(specularColorTex);
        mixStr(iorTex);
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
// GPU OpenPBR Material POD (Exact std430 / std140 Layout = 304 Bytes)
// ============================================================================

/**
 * @brief Bindless texture slot indices associated with a GPU OpenPBR material.
 *
 * A value of -1 (`kUnboundTextureSlot`) denotes an unbound texture channel.
 */
struct OpenPBRTextureSlots {
    int32_t baseColorTex = kUnboundTextureSlot;
    int32_t metallicTex = kUnboundTextureSlot;
    int32_t roughnessTex = kUnboundTextureSlot;
    int32_t normalTex = kUnboundTextureSlot;
    int32_t emissionTex = kUnboundTextureSlot;
    int32_t coatRoughnessTex = kUnboundTextureSlot;
    int32_t transmissionTex = kUnboundTextureSlot;
    int32_t opacityTex = kUnboundTextureSlot;
    int32_t transmissionColorTex = kUnboundTextureSlot;
    int32_t specularColorTex = kUnboundTextureSlot;
    int32_t iorTex = kUnboundTextureSlot;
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
    // offset 176: rgb = subsurface_color, a = opacity_threshold (untangled from OpaqueFabric roughness floor)
    glm::vec4 subsurfaceColorPad{0.8f, 0.8f, 0.8f, 0.0f};
    // offset 192: x = baseColor, y = metallic, z = roughness, w = normal (-1 = unbound)
    glm::ivec4 texIndices0{kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot};
    // offset 208: x = emission, y = coatRoughness, z = transmission, w = opacity (-1 = unbound)
    glm::ivec4 texIndices1{kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot};
    // offset 224: x = bitFlags, y = sourceKind, z = shaderPipelineId, w = materialId
    glm::uvec4 flags{0u, 0u, 0u, 0u};
    // offset 240: rgb = transmission_scatter, a = transmission_scatter_anisotropy
    glm::vec4 transmissionScatterAniso{0.0f, 0.0f, 0.0f, 0.0f};
    // offset 256: rgb = subsurface_radius_scale, a = transmission_dispersion_scale
    glm::vec4 subsurfaceRadiusDispersion{1.0f, 0.5f, 0.25f, 0.0f};
    // offset 272: x = transmission_dispersion_abbe, y = coat_rotation, z = opaque_fabric_roughness_floor, w = v12_reserved
    glm::vec4 dispersionCoatRotFabric{20.0f, 0.0f, 0.0f, 0.0f};
    // offset 288: x = transmissionColorTex, y = specularColorTex, z = iorTex, w = v12_reserved (-1 = unbound)
    glm::ivec4 texIndices2{kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot, kUnboundTextureSlot};
};

static_assert(std::is_trivially_copyable_v<GpuOpenPBRMaterial>,
              "GpuOpenPBRMaterial must be trivially copyable for GPU SSBO/BDA upload");
static_assert(std::is_standard_layout_v<GpuOpenPBRMaterial>, "GpuOpenPBRMaterial must have standard layout");
static_assert(sizeof(GpuOpenPBRMaterial) == 304,
              "GpuOpenPBRMaterial must be exactly 304 bytes matching openpbr_bsdf.glsl");
static_assert(sizeof(GpuOpenPBRMaterial) % 16 == 0, "GpuOpenPBRMaterial size must be a multiple of 16 bytes");
static_assert(offsetof(GpuOpenPBRMaterial, baseColorWeight) == 0);
static_assert(offsetof(GpuOpenPBRMaterial, baseRoughMetalSpecWeightIor) == 16);
static_assert(offsetof(GpuOpenPBRMaterial, specularColorRoughness) == 32);
static_assert(offsetof(GpuOpenPBRMaterial, specularAnisoTransWeightDepth) == 48);
static_assert(offsetof(GpuOpenPBRMaterial, transmissionColorOpacity) == 64);
static_assert(offsetof(GpuOpenPBRMaterial, coatColorWeight) == 80);
static_assert(offsetof(GpuOpenPBRMaterial, coatRoughIorDarkAniso) == 96);
static_assert(offsetof(GpuOpenPBRMaterial, fuzzColorWeight) == 112);
static_assert(offsetof(GpuOpenPBRMaterial, fuzzRoughThinFilm) == 128);
static_assert(offsetof(GpuOpenPBRMaterial, emissionColorLuminance) == 144);
static_assert(offsetof(GpuOpenPBRMaterial, geometryParams) == 160);
static_assert(offsetof(GpuOpenPBRMaterial, subsurfaceColorPad) == 176);
static_assert(offsetof(GpuOpenPBRMaterial, texIndices0) == 192);
static_assert(offsetof(GpuOpenPBRMaterial, texIndices1) == 208);
static_assert(offsetof(GpuOpenPBRMaterial, flags) == 224);
static_assert(offsetof(GpuOpenPBRMaterial, transmissionScatterAniso) == 240);
static_assert(offsetof(GpuOpenPBRMaterial, subsurfaceRadiusDispersion) == 256);
static_assert(offsetof(GpuOpenPBRMaterial, dispersionCoatRotFabric) == 272);
static_assert(offsetof(GpuOpenPBRMaterial, texIndices2) == 288);

/**
 * @brief Pack CPU `OpenPBRParams` + bindless texture slot indices into `GpuOpenPBRMaterial`.
 */
inline GpuOpenPBRMaterial packGpuOpenPBRMaterial(const OpenPBRParams& p, const OpenPBRTextureSlots& slots = {},
                                                 uint32_t shaderPipelineId = 0u, uint32_t materialId = 0u) {
    GpuOpenPBRMaterial gpu{};

    gpu.baseColorWeight = glm::vec4(glm::max(p.baseColor, glm::vec3(0.0f)), std::clamp(p.baseWeight, 0.0f, 1.0f));

    gpu.baseRoughMetalSpecWeightIor =
        glm::vec4(std::clamp(p.baseDiffuseRoughness, 0.0f, 1.0f), std::clamp(p.baseMetalness, 0.0f, 1.0f),
                  std::max(p.specularWeight, 0.0f), std::max(p.specularIOR, 1.0f));

    gpu.specularColorRoughness =
        glm::vec4(glm::max(p.specularColor, glm::vec3(0.0f)), std::clamp(p.specularRoughness, 0.0f, 1.0f));

    gpu.specularAnisoTransWeightDepth =
        glm::vec4(std::clamp(p.specularAnisotropy, 0.0f, 1.0f), p.specularRotation,
                  std::clamp(p.transmissionWeight, 0.0f, 1.0f), std::max(p.transmissionDepth, 0.0f));

    gpu.transmissionColorOpacity =
        glm::vec4(glm::clamp(p.transmissionColor, glm::vec3(0.0f), glm::vec3(1.0f)), std::clamp(p.opacity, 0.0f, 1.0f));

    gpu.coatColorWeight =
        glm::vec4(glm::clamp(p.coatColor, glm::vec3(0.0f), glm::vec3(1.0f)), std::clamp(p.coatWeight, 0.0f, 1.0f));

    gpu.coatRoughIorDarkAniso =
        glm::vec4(std::clamp(p.coatRoughness, 0.0f, 1.0f), std::max(p.coatIOR, 1.0f),
                  std::clamp(p.coatDarkening, 0.0f, 1.0f), std::clamp(p.coatAnisotropy, 0.0f, 1.0f));

    gpu.fuzzColorWeight =
        glm::vec4(glm::clamp(p.fuzzColor, glm::vec3(0.0f), glm::vec3(1.0f)), std::clamp(p.fuzzWeight, 0.0f, 1.0f));

    gpu.fuzzRoughThinFilm = glm::vec4(std::clamp(p.fuzzRoughness, 0.0f, 1.0f), std::clamp(p.thinFilmWeight, 0.0f, 1.0f),
                                      std::max(p.thinFilmThickness, 0.0f), std::max(p.thinFilmIOR, 1.0f));

    gpu.emissionColorLuminance =
        glm::vec4(glm::max(p.emissionColor, glm::vec3(0.0f)), std::max(p.emissionLuminance, 0.0f));

    gpu.geometryParams =
        glm::vec4(std::max(p.normalScale, 0.0f), std::clamp(p.subsurfaceWeight, 0.0f, 1.0f),
                  std::max(p.subsurfaceRadius, 0.0f), std::clamp(p.subsurfaceScatterAnisotropy, -1.0f, 1.0f));

    gpu.subsurfaceColorPad =
        glm::vec4(glm::clamp(p.subsurfaceColor, glm::vec3(0.0f), glm::vec3(1.0f)),
                  (p.isAlphaCutout || p.opacityThreshold > 0.0f) ? std::clamp(p.opacityThreshold, 0.0f, 1.0f) : 0.0f);

    gpu.texIndices0 = glm::ivec4(slots.baseColorTex, slots.metallicTex, slots.roughnessTex, slots.normalTex);

    gpu.texIndices1 = glm::ivec4(slots.emissionTex, slots.coatRoughnessTex, slots.transmissionTex, slots.opacityTex);

    gpu.transmissionScatterAniso = glm::vec4(glm::clamp(p.transmissionScatter, glm::vec3(0.0f), glm::vec3(1.0f)),
                                             std::clamp(p.transmissionScatterAnisotropy, -1.0f, 1.0f));
    gpu.subsurfaceRadiusDispersion = glm::vec4(glm::max(p.subsurfaceRadiusScale, glm::vec3(0.0f)),
                                               std::clamp(p.transmissionDispersionScale, 0.0f, 1.0f));
    gpu.dispersionCoatRotFabric = glm::vec4(std::max(p.transmissionDispersionAbbe, 1.0f), p.coatRotation, 0.0f, 0.0f);
    gpu.texIndices2 = glm::ivec4(slots.transmissionColorTex, slots.specularColorTex, slots.iorTex, kUnboundTextureSlot);

    uint32_t bitFlags = 0u;
    if (p.thinWalled || p.isBacklitTranslucent) {
        bitFlags |= kOpenPBRFlagThinWalled;
    }
    if (p.hasProceduralGraph) {
        bitFlags |= kOpenPBRFlagProcedural;
    }
    if (p.isEmissive() || (slots.emissionTex != kUnboundTextureSlot && p.emissionLuminance > 0.0f)) {
        bitFlags |= kOpenPBRFlagEmissive;
    }
    const bool hasTrans = p.isTransmissive() || slots.transmissionTex != kUnboundTextureSlot;
    if (hasTrans) {
        bitFlags |= kOpenPBRFlagTransmissive;
    }
    if (p.isBacklitTranslucent) {
        bitFlags |= kOpenPBRFlagBacklitTranslucent;
    }
    if (p.isAlphaCutout || p.opacityThreshold > 0.0f || slots.opacityTex != kUnboundTextureSlot ||
        (!hasTrans && p.opacity < 0.999f)) {
        bitFlags |= kOpenPBRFlagAlphaCutout;
    }

    gpu.flags = glm::uvec4(bitFlags, static_cast<uint32_t>(p.sourceKind), shaderPipelineId, materialId);

    return gpu;
}

// ============================================================================
// UsdPreviewSurface -> OpenPBR Surface v1.1.2 Physically Calibrated Translator
// ============================================================================

/**
 * @brief Input parameter set representing Pixar `UsdPreviewSurface` (v2.6).
 */
struct UsdPreviewSurfaceParams {
    glm::vec3 diffuseColor = glm::vec3(0.18f, 0.18f, 0.18f);
    glm::vec3 emissiveColor = glm::vec3(0.0f, 0.0f, 0.0f);
    bool useSpecularWorkflow = false;
    glm::vec3 specularColor = glm::vec3(0.0f, 0.0f, 0.0f);
    float metallic = 0.0f;
    float roughness = 0.5f;
    float clearcoat = 0.0f;
    float clearcoatRoughness = 0.01f;
    float opacity = 1.0f;
    float opacityThreshold = 0.0f;
    int32_t opacityMode = 0; // 0 = presence/alpha (or transparent dielectric if mapTransparentToTransmission)
    float ior = 1.5f;
    float occlusion = 1.0f;
    float normalScale = 1.0f;
    bool mapTransparentToTransmission = false;

    // Texture paths
    std::string diffuseColorTex;
    std::string metallicTex;
    std::string roughnessTex;
    std::string normalTex;
    std::string emissiveColorTex;
    std::string clearcoatRoughnessTex;
    std::string specularColorTex;
    std::string iorTex;
    std::string opacityTex;
};

/**
 * @brief Physically calibrated translation from `UsdPreviewSurface` to OpenPBR Surface v1.1.2.
 *
 * Preserves:
 *  - Metallic workflow F0 / IOR semantics (`baseMetalness`, `specularIOR`, `specularRoughness`).
 *  - Specular workflow conversion: maps dielectric F0 (<= 0.16) into OpenPBR IOR + normalized tint,
 *    and smoothly blends high-F0 (> 0.16) specular colors into conductor `baseMetalness` / `baseColor`.
 *  - Clearcoat lobe (`coatWeight`, `coatRoughness`, `coatIOR`, `coatDarkening`).
 *  - Linear HDR emissive conversion into OpenPBR nits (`1.0 linear scene radiance == 100.0 nits`).
 *  - Opacity, alpha-cutout threshold, backlit translucent panels, & dielectric transmission mode.
 */
inline OpenPBRParams translateUsdPreviewSurfaceToOpenPBR(const UsdPreviewSurfaceParams& src) {
    OpenPBRParams out{};
    out.sourceKind = MaterialSourceKind::UsdPreviewSurface;

    // Base & diffuse
    out.baseWeight = 1.0f;
    out.baseColor = glm::max(src.diffuseColor, glm::vec3(0.0f));
    out.baseDiffuseRoughness = 0.0f; // UsdPreviewSurface diffuse is Lambertian

    // Specular roughness & IOR
    out.specularRoughness = std::clamp(src.roughness, 0.0f, 1.0f);
    out.specularIOR = std::max(src.ior, 1.0f);
    out.specularAnisotropy = 0.0f;
    out.specularRotation = 0.0f;

    if (!src.useSpecularWorkflow) {
        // Metallic workflow: direct physical correspondence
        out.baseMetalness = std::clamp(src.metallic, 0.0f, 1.0f);
        out.specularWeight = 1.0f;
        out.specularColor = glm::vec3(1.0f);
    } else {
        // Specular workflow: dielectric F0 <= 0.16 -> IOR + normalized tint;
        // high-F0 > 0.16 -> smooth conductor metalness blend so metals don't collapse to plastic.
        const glm::vec3 specClamped = glm::clamp(src.specularColor, glm::vec3(0.0f), glm::vec3(1.0f));
        const float maxSpec = std::max({specClamped.r, specClamped.g, specClamped.b});
        if (maxSpec <= 1e-5f) {
            out.baseMetalness = 0.0f;
            out.specularWeight = 0.0f;
            out.specularColor = glm::vec3(1.0f);
        } else if (maxSpec <= 0.16f) {
            // Dielectric F0 = ((n - 1) / (n + 1))^2  =>  n = (1 + sqrt(F0)) / (1 - sqrt(F0))
            const float sqrtF0 = std::sqrt(maxSpec);
            const float derivedIOR = (1.0f + sqrtF0) / std::max(1.0f - sqrtF0, 1e-3f);
            out.baseMetalness = 0.0f;
            out.specularWeight = 1.0f;
            out.specularIOR = std::clamp(derivedIOR, 1.0f, 3.0f);
            out.specularColor = specClamped / maxSpec;
        } else {
            // Conductor transition: blend smoothly from high-IOR dielectric (0.16) to full conductor (>= 0.45)
            const float metalness = std::clamp((maxSpec - 0.16f) / (0.45f - 0.16f), 0.0f, 1.0f);
            const float dielectricF0 = std::min(maxSpec, 0.16f);
            const float sqrtF0 = std::sqrt(dielectricF0);
            const float derivedIOR = (1.0f + sqrtF0) / std::max(1.0f - sqrtF0, 1e-3f);
            out.baseMetalness = metalness;
            out.baseColor = glm::mix(out.baseColor, specClamped, metalness);
            out.specularWeight = 1.0f;
            out.specularIOR = std::clamp(glm::mix(derivedIOR, 1.5f, metalness), 1.0f, 3.0f);
            out.specularColor = glm::mix(specClamped / maxSpec, glm::vec3(1.0f), metalness);
        }
    }

    // Clearcoat lobe
    out.coatWeight = std::clamp(src.clearcoat, 0.0f, 1.0f);
    out.coatColor = glm::vec3(1.0f);
    out.coatRoughness = std::clamp(src.clearcoatRoughness, 0.0f, 1.0f);
    out.coatIOR = std::max(src.ior, 1.0f);
    out.coatDarkening = 1.0f;

    // Fuzz & thin-film are absent in UsdPreviewSurface
    out.fuzzWeight = 0.0f;
    out.thinFilmWeight = 0.0f;

    // Linear HDR emission decomposition converted to OpenPBR nits (1.0 scene radiance == 100.0 nits)
    const glm::vec3 emissivePos = glm::max(src.emissiveColor, glm::vec3(0.0f));
    const float maxEmissive = std::max({emissivePos.r, emissivePos.g, emissivePos.b});
    if (maxEmissive > 0.0f) {
        out.emissionLuminance = maxEmissive * 100.0f;
        out.emissionColor = emissivePos / maxEmissive;
    } else if (!src.emissiveColorTex.empty()) {
        out.emissionLuminance = 100.0f;
        out.emissionColor = glm::vec3(1.0f);
    } else {
        out.emissionLuminance = 0.0f;
        out.emissionColor = glm::vec3(1.0f);
    }

    // Opacity, alpha-cutout, backlit translucent panel, & transmission classification
    const float clampedOpacity = std::clamp(src.opacity, 0.0f, 1.0f);
    out.opacityThreshold = std::clamp(src.opacityThreshold, 0.0f, 1.0f);
    out.isAlphaCutout = (out.opacityThreshold > 0.0f);
    out.thinWalled = false;
    out.isBacklitTranslucent = false;

    if (src.mapTransparentToTransmission && !out.isAlphaCutout && clampedOpacity < 0.999f) {
        out.transmissionWeight = 1.0f - clampedOpacity;
        out.transmissionColor = glm::vec3(1.0f);
        out.transmissionDepth = 0.0f;
        out.opacity = 1.0f;
        if (out.specularRoughness >= 0.30f && clampedOpacity >= 0.50f && clampedOpacity <= 0.98f &&
            out.baseMetalness < 0.2f) {
            out.isBacklitTranslucent = true;
            out.thinWalled = true;
        } else {
            out.thinWalled = (out.specularRoughness >= 0.25f);
        }
    } else {
        out.transmissionWeight = 0.0f;
        out.opacity = clampedOpacity;
    }

    out.normalScale = std::max(src.normalScale, 0.0f);

    // Texture paths
    out.baseColorTex = src.diffuseColorTex;
    out.metallicTex = src.metallicTex;
    out.roughnessTex = src.roughnessTex;
    out.normalTex = src.normalTex;
    out.emissionTex = src.emissiveColorTex;
    out.coatRoughnessTex = src.clearcoatRoughnessTex;
    out.specularColorTex = src.specularColorTex;
    out.iorTex = src.iorTex;
    out.opacityTex = src.opacityTex;

    return out;
}

} // namespace usd_vk
