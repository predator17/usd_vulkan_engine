#pragma once

#include <glm/glm.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace usd_vk {

/**
 * @brief Material binding purpose preference for UsdShadeMaterialBindingAPI queries.
 */
enum class MaterialPurposeMode : uint32_t {
    Full = 0,       ///< Try "full", fallback to "preview", fallback to allPurpose
    Preview = 1,    ///< Try "preview", fallback to allPurpose
    AllPurpose = 2  ///< Query allPurpose only
};

/**
 * @brief Color space hint for an extracted USD texture map.
 */
enum class UsdTextureColorSpace : uint32_t {
    Auto = 0,       ///< Authored as "auto" or unspecified; infer from file format / channel semantics
    Raw = 1,        ///< Explicitly linear / raw data ("raw", or non-color data maps)
    SRGB = 2,       ///< Explicitly sRGB encoded ("sRGB")
    LinearHDR = 3,  ///< Floating-point linear HDR / EXR (candidate for ACEScg -> Linear Rec.709 conversion on color maps)
    ACEScg = 4      ///< Explicitly authored ACEScg / lin_ap1 color space
};

/**
 * @brief Output channel / swizzle connected from a UsdUVTexture or MaterialX image node.
 */
enum class UsdTextureChannel : uint32_t {
    RGB = 0,
    R = 1,
    G = 2,
    B = 3,
    A = 4,
    RGBA = 5
};

/**
 * @brief Per-texture binding metadata (path, color space, channel, UDIM & EXR flags).
 */
struct UsdTextureInfo {
    std::string path;
    std::string sourceColorSpace; ///< Raw authored token/string ("raw", "sRGB", "auto", "acescg", or empty)
    std::string uvPrimvarName;    ///< UV primvar requested by this texture's UsdPrimvarReader (e.g. "st", "perfuv")
    UsdTextureColorSpace colorSpace = UsdTextureColorSpace::Auto;
    UsdTextureChannel channel = UsdTextureChannel::RGB;
    glm::vec4 scale{1.0f, 1.0f, 1.0f, 1.0f}; ///< UsdUVTexture inputs:scale (default 1,1,1,1)
    glm::vec4 bias{0.0f, 0.0f, 0.0f, 0.0f};  ///< UsdUVTexture inputs:bias (default 0,0,0,0)
    bool isUdim = false;
    bool isExr = false;
    bool isAcesCgCandidate = false; ///< True for color-semantic EXR maps (baseColor/emission) unless marked raw/linear/sRGB/Rec.709

    bool isValid() const { return !path.empty(); }
    bool hasScaleOrBias() const {
        return scale.x != 1.0f || scale.y != 1.0f || scale.z != 1.0f || scale.w != 1.0f ||
               bias.x != 0.0f || bias.y != 0.0f || bias.z != 0.0f || bias.w != 0.0f;
    }
};

/**
 * @brief Provenance / authoring mode of an extracted USD material.
 */
enum class UsdMaterialSourceType {
    Default = 0,       ///< Fallback default material (no shader bound)
    OpenPBR,           ///< Inline OpenPBR Surface v1.1.2 (ND_open_pbr_surface_surfaceshader)
    MaterialXFile,     ///< External MaterialX .mtlx reference / UsdMtlx sourceAsset
    UsdPreviewSurface  ///< UsdPreviewSurface fallback translated into OpenPBR parameters
};

/**
 * @brief Structured material representation extracted from USD (OpenPBR v1.1.2 superset).
 *
 * Pure C++ / GLM data container with zero OpenUSD header dependencies so downstream
 * Scene, MaterialX compiler (Phase 3B), and Renderer (Phase 3C) modules can consume it cleanly.
 * Default values match ASWF OpenPBR Surface v1.1.2 (MaterialX v1.39.6).
 */
struct UsdMaterialData {
    // Identification & provenance
    std::string name;
    std::string primPath;
    std::string shaderPrimPath;
    std::string nodeGraphPrimPath;
    UsdMaterialSourceType sourceType = UsdMaterialSourceType::Default;

    // External MaterialX binding metadata
    std::string mtlxFilePath;      ///< Resolved filesystem path to .mtlx document (if referenced)
    std::string mtlxMaterialName;  ///< Material name inside the .mtlx document
    std::string mtlxConfigVersion; ///< Value of config:mtlx:version from MaterialXConfigAPI
    bool hasMaterialXConfig = false;
    bool hasProceduralGraph = false;
    std::vector<std::string> connectedInputs;

    // -------------------------------------------------------------------------
    // OpenPBR Surface v1.1.2 Parameters (exact ASWF defaults)
    // -------------------------------------------------------------------------

    // Base lobe
    float baseWeight = 1.0f;
    glm::vec3 baseColor{0.8f, 0.8f, 0.8f};
    float baseDiffuseRoughness = 0.0f;
    float baseMetalness = 0.0f;

    // Specular lobe
    float specularWeight = 1.0f;
    glm::vec3 specularColor{1.0f, 1.0f, 1.0f};
    float specularRoughness = 0.3f;
    float specularIOR = 1.5f;
    float specularAnisotropy = 0.0f; ///< OpenPBR specular_roughness_anisotropy

    // Transmission lobe
    float transmissionWeight = 0.0f;
    glm::vec3 transmissionColor{1.0f, 1.0f, 1.0f};
    float transmissionDepth = 0.0f;
    glm::vec3 transmissionScatter{0.0f, 0.0f, 0.0f};
    float transmissionScatterAnisotropy = 0.0f;
    float transmissionDispersionScale = 0.0f;
    float transmissionDispersionAbbeNumber = 20.0f;

    // Subsurface lobe
    float subsurfaceWeight = 0.0f;
    glm::vec3 subsurfaceColor{0.8f, 0.8f, 0.8f};
    float subsurfaceRadius = 1.0f;
    glm::vec3 subsurfaceRadiusScale{1.0f, 0.5f, 0.25f};
    float subsurfaceScatterAnisotropy = 0.0f;

    // Coat lobe
    float coatWeight = 0.0f;
    glm::vec3 coatColor{1.0f, 1.0f, 1.0f};
    float coatRoughness = 0.0f;
    float coatRoughnessAnisotropy = 0.0f;
    float coatIOR = 1.6f;
    float coatDarkening = 1.0f;

    // Fuzz / sheen lobe
    float fuzzWeight = 0.0f;
    glm::vec3 fuzzColor{1.0f, 1.0f, 1.0f};
    float fuzzRoughness = 0.5f;

    // Thin-film iridescence lobe
    float thinFilmWeight = 0.0f;
    float thinFilmThickness = 0.5f; ///< Micrometers (um), OpenPBR v1.1.2 default 0.5
    float thinFilmIOR = 1.4f;

    // Emission lobe
    float emissionLuminance = 0.0f; ///< Nits (cd/m^2)
    glm::vec3 emissionColor{1.0f, 1.0f, 1.0f};

    // Geometry controls & transparency classification
    float geometryOpacity = 1.0f;
    bool geometryThinWalled = false;
    float opacityThreshold = 0.0f;      ///< From UsdPreviewSurface alpha cutoff (0 = disabled)
    bool isDielectricGlass = false;     ///< True for refractive/thin-walled dielectric glass (not binary cutout)
    bool isAlphaCutout = false;         ///< True for binary alpha-cutout surfaces (opacityThreshold > 0 or OpenPBR presence)
    bool isBacklitTranslucent = false;  ///< True for matte/satin thin-walled backlit translucent panels (e.g. skylights)
    bool useVertexColor = false;        ///< True when mesh primvars:displayColor should modulate baseColor

    // -------------------------------------------------------------------------
    // Resolved Texture File Paths (empty if unbound) & Detailed Metadata
    // -------------------------------------------------------------------------
    std::string uvPrimvarName; ///< Preferred UV primvar name from UsdPrimvarReader (e.g. "st", "perfuv", "UVMap")

    std::string baseColorTexture;
    std::string metallicTexture;
    std::string roughnessTexture;
    std::string normalTexture;
    std::string emissionTexture;
    std::string coatRoughnessTexture;
    std::string transmissionTexture;
    std::string transmissionColorTexture;
    std::string specularColorTexture;
    std::string iorTexture;
    std::string opacityTexture;
    std::string occlusionTexture;

    UsdTextureInfo baseColorTextureInfo;
    UsdTextureInfo metallicTextureInfo;
    UsdTextureInfo roughnessTextureInfo;
    UsdTextureInfo normalTextureInfo;
    UsdTextureInfo emissionTextureInfo;
    UsdTextureInfo coatRoughnessTextureInfo;
    UsdTextureInfo transmissionTextureInfo;
    UsdTextureInfo transmissionColorTextureInfo;
    UsdTextureInfo specularColorTextureInfo;
    UsdTextureInfo iorTextureInfo;
    UsdTextureInfo opacityTextureInfo;
    UsdTextureInfo occlusionTextureInfo;

    /**
     * @brief Returns true if any bound texture on this material uses a <UDIM> tile pattern.
     */
    bool hasAnyUdimTexture() const {
        return baseColorTextureInfo.isUdim ||
               metallicTextureInfo.isUdim ||
               roughnessTextureInfo.isUdim ||
               normalTextureInfo.isUdim ||
               emissionTextureInfo.isUdim ||
               coatRoughnessTextureInfo.isUdim ||
               transmissionTextureInfo.isUdim ||
               transmissionColorTextureInfo.isUdim ||
               specularColorTextureInfo.isUdim ||
               iorTextureInfo.isUdim ||
               opacityTextureInfo.isUdim ||
               occlusionTextureInfo.isUdim;
    }

    /**
     * @brief Returns true if this material emits non-zero light energy.
     */
    bool isEmissive() const {
        if (emissionLuminance <= 0.0f) {
            return false;
        }
        if (!emissionTexture.empty()) {
            return true;
        }
        return emissionColor.r > 0.0f || emissionColor.g > 0.0f || emissionColor.b > 0.0f;
    }

    /**
     * @brief Convenience check for whether an input name is driven by a connected shader/nodegraph.
     */
    bool isInputConnected(const std::string& inputName) const {
        for (const auto& nameStr : connectedInputs) {
            if (nameStr == inputName) {
                return true;
            }
        }
        return false;
    }
};

} // namespace usd_vk
