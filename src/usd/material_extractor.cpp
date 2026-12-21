#include "material_extractor.hpp"

#include "core/logger.hpp"

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/reference.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdMtlx/materialXConfigAPI.h>
#include <pxr/usd/usdShade/connectableAPI.h>
#include <pxr/usd/usdShade/input.h>
#include <pxr/usd/usdShade/nodeGraph.h>
#include <pxr/usd/usdShade/shader.h>
#include <pxr/usd/usdShade/tokens.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <unordered_set>

namespace usd_vk {

namespace {

bool endsWithIgnoreCase(const std::string& str, const std::string& suffix) {
    if (suffix.size() > str.size()) {
        return false;
    }
    const size_t offset = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(str[offset + i]);
        const unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

std::string resolveAssetPath(const pxr::SdfAssetPath& assetPath, const pxr::UsdAttribute& attr) {
    if (!assetPath.GetResolvedPath().empty()) {
        return assetPath.GetResolvedPath();
    }

    const std::string& raw = assetPath.GetAssetPath();
    if (raw.empty()) {
        return {};
    }

    if (std::filesystem::path(raw).is_absolute()) {
        return raw;
    }

    // Try resolving relative to the authoring layer of the attribute
    if (attr.IsValid()) {
        const pxr::SdfPropertySpecHandleVector propStack = attr.GetPropertyStack();
        for (const auto& spec : propStack) {
            if (spec && spec->GetLayer()) {
                const std::string absPath = spec->GetLayer()->ComputeAbsolutePath(raw);
                if (!absPath.empty()) {
                    std::error_code ec;
                    const std::filesystem::path normalized = std::filesystem::weakly_canonical(absPath, ec);
                    return ec ? absPath : normalized.string();
                }
            }
        }

        // Fallback: resolve relative to stage root layer
        if (pxr::UsdPrim prim = attr.GetPrim()) {
            if (pxr::UsdStagePtr stage = prim.GetStage()) {
                if (pxr::SdfLayerHandle rootLayer = stage->GetRootLayer()) {
                    const std::string absPath = rootLayer->ComputeAbsolutePath(raw);
                    if (!absPath.empty()) {
                        std::error_code ec;
                        const std::filesystem::path normalized = std::filesystem::weakly_canonical(absPath, ec);
                        return ec ? absPath : normalized.string();
                    }
                }
            }
        }
    }

    return raw;
}

std::string normalizePathString(const std::string& pathStr) {
    if (pathStr.empty()) {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::weakly_canonical(pathStr, ec);
    return ec ? pathStr : p.string();
}

bool readFloatInput(const pxr::UsdShadeShader& shader,
                    const char* inputName,
                    pxr::UsdTimeCode timeCode,
                    float& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid() || input.HasConnectedSource()) {
        return false;
    }

    float fVal = 0.0f;
    if (input.Get(&fVal, timeCode)) {
        outValue = fVal;
        return true;
    }

    double dVal = 0.0;
    if (input.Get(&dVal, timeCode)) {
        outValue = static_cast<float>(dVal);
        return true;
    }

    int iVal = 0;
    if (input.Get(&iVal, timeCode)) {
        outValue = static_cast<float>(iVal);
        return true;
    }

    return false;
}

bool readBoolInput(const pxr::UsdShadeShader& shader,
                   const char* inputName,
                   pxr::UsdTimeCode timeCode,
                   bool& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid() || input.HasConnectedSource()) {
        return false;
    }

    bool bVal = false;
    if (input.Get(&bVal, timeCode)) {
        outValue = bVal;
        return true;
    }

    int iVal = 0;
    if (input.Get(&iVal, timeCode)) {
        outValue = (iVal != 0);
        return true;
    }

    return false;
}

bool readColor3Input(const pxr::UsdShadeShader& shader,
                     const char* inputName,
                     pxr::UsdTimeCode timeCode,
                     glm::vec3& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid() || input.HasConnectedSource()) {
        return false;
    }

    pxr::GfVec3f v3f(0.0f);
    if (input.Get(&v3f, timeCode)) {
        outValue = glm::vec3(v3f[0], v3f[1], v3f[2]);
        return true;
    }

    pxr::GfVec3d v3d(0.0);
    if (input.Get(&v3d, timeCode)) {
        outValue = glm::vec3(static_cast<float>(v3d[0]),
                             static_cast<float>(v3d[1]),
                             static_cast<float>(v3d[2]));
        return true;
    }

    return false;
}

std::string getShaderIdString(const pxr::UsdShadeShader& shader) {
    if (!shader) {
        return {};
    }
    pxr::TfToken id;
    if (shader.GetShaderId(&id) && !id.IsEmpty()) {
        return id.GetString();
    }
    if (shader.GetIdAttr().Get(&id) && !id.IsEmpty()) {
        return id.GetString();
    }
    return {};
}

bool isOpenPBRShaderId(const std::string& shaderId) {
    return shaderId == "ND_open_pbr_surface_surfaceshader" ||
           shaderId == "open_pbr_surface" ||
           shaderId.rfind("ND_open_pbr", 0) == 0;
}

bool isImageShaderId(const std::string& shaderId) {
    return shaderId == "UsdUVTexture" ||
           shaderId.rfind("ND_image_", 0) == 0 ||
           shaderId.rfind("ND_tiledimage_", 0) == 0 ||
           shaderId == "image" ||
           shaderId == "tiledimage";
}

// Recursively search upstream connected shaders for a texture asset path (inputs:file)
std::string findUpstreamTexturePath(const pxr::UsdShadeInput& input,
                                    pxr::UsdTimeCode timeCode,
                                    std::unordered_set<std::string>& visited,
                                    int depth = 0) {
    if (!input || !input.HasConnectedSource() || depth > 8) {
        return {};
    }

    // First use OpenUSD's GetValueProducingAttributes which traverses NodeGraph boundaries
    const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
    for (const pxr::UsdAttribute& attr : attrs) {
        if (!attr.IsValid()) {
            continue;
        }
        const pxr::UsdPrim srcPrim = attr.GetPrim();
        if (!srcPrim.IsValid()) {
            continue;
        }
        const std::string primKey = srcPrim.GetPath().GetString();
        if (!visited.insert(primKey).second) {
            continue;
        }

        const pxr::UsdShadeShader srcShader(srcPrim);
        if (!srcShader) {
            continue;
        }

        const std::string shaderId = getShaderIdString(srcShader);
        if (isImageShaderId(shaderId)) {
            const pxr::UsdShadeInput fileInput = srcShader.GetInput(pxr::TfToken("file"));
            if (fileInput && fileInput.GetAttr().IsValid()) {
                pxr::SdfAssetPath assetPath;
                if (fileInput.Get(&assetPath, timeCode)) {
                    return resolveAssetPath(assetPath, fileInput.GetAttr());
                }
            }
        }

        // Look through single-step pass-through nodes (e.g., ND_normalmap, ND_separate3, ND_extract, ND_convert)
        for (const char* passInputName : {"in", "in1", "input", "color"}) {
            if (const pxr::UsdShadeInput passInput = srcShader.GetInput(pxr::TfToken(passInputName))) {
                if (passInput.HasConnectedSource()) {
                    const std::string nested = findUpstreamTexturePath(passInput, timeCode, visited, depth + 1);
                    if (!nested.empty()) {
                        return nested;
                    }
                }
            }
        }
    }

    return {};
}

// Check if a Material prim has an actual external .mtlx layer or SdfReference in its prim stack
bool detectExternalMtlxReference(const pxr::UsdPrim& prim,
                                 std::string& outFilePath,
                                 std::string& outMaterialName) {
    if (!prim.IsValid()) {
        return false;
    }

    const pxr::SdfPrimSpecHandleVector primStack = prim.GetPrimStack();
    for (const pxr::SdfPrimSpecHandle& spec : primStack) {
        if (!spec) {
            continue;
        }

        const pxr::SdfLayerHandle layer = spec->GetLayer();
        if (layer) {
            const std::string realPath = layer->GetRealPath();
            if (!realPath.empty() && endsWithIgnoreCase(realPath, ".mtlx")) {
                outFilePath = normalizePathString(realPath);
                if (outMaterialName.empty()) {
                    outMaterialName = spec->GetName();
                }
                return true;
            }
        }

        if (spec->HasReferences()) {
            std::vector<pxr::SdfReference> refs;
            spec->GetReferenceList().ApplyEditsToList(&refs);
            for (const pxr::SdfReference& ref : refs) {
                const std::string& asset = ref.GetAssetPath();
                if (!asset.empty() && endsWithIgnoreCase(asset, ".mtlx")) {
                    if (layer) {
                        outFilePath = normalizePathString(layer->ComputeAbsolutePath(asset));
                    } else {
                        outFilePath = asset;
                    }
                    if (!ref.GetPrimPath().IsEmpty()) {
                        outMaterialName = ref.GetPrimPath().GetName();
                    }
                    return true;
                }
            }
        }
    }

    return false;
}

void inspectConnectedInputs(const pxr::UsdShadeShader& shader,
                            pxr::UsdTimeCode timeCode,
                            UsdMaterialData& data) {
    if (!shader) {
        return;
    }

    for (const pxr::UsdShadeInput& input : shader.GetInputs()) {
        if (!input || !input.HasConnectedSource()) {
            continue;
        }

        const std::string baseName = input.GetBaseName().GetString();
        if (!data.isInputConnected(baseName)) {
            data.connectedInputs.push_back(baseName);
        }

        // Check if connected directly to a NodeGraph or procedural shader
        pxr::UsdShadeConnectableAPI source;
        pxr::TfToken sourceName;
        pxr::UsdShadeAttributeType sourceType;
        if (input.GetConnectedSource(&source, &sourceName, &sourceType)) {
            const pxr::UsdPrim sourcePrim = source.GetPrim();
            if (sourcePrim.IsValid()) {
                if (sourcePrim.IsA<pxr::UsdShadeNodeGraph>() &&
                    !sourcePrim.IsA<pxr::UsdShadeMaterial>()) {
                    data.hasProceduralGraph = true;
                    if (data.nodeGraphPrimPath.empty()) {
                        data.nodeGraphPrimPath = sourcePrim.GetPath().GetString();
                    }
                } else if (const pxr::UsdShadeShader srcShader(sourcePrim); srcShader) {
                    const std::string srcId = getShaderIdString(srcShader);
                    if (!isImageShaderId(srcId)) {
                        data.hasProceduralGraph = true;
                    }
                }
            }
        }

        // Check for texture paths on key inputs
        std::unordered_set<std::string> visited;
        const std::string texPath = findUpstreamTexturePath(input, timeCode, visited);
        if (!texPath.empty()) {
            if (baseName == "base_color" || baseName == "diffuseColor") {
                data.baseColorTexture = texPath;
            } else if (baseName == "base_metalness" || baseName == "metallic") {
                data.metallicTexture = texPath;
            } else if (baseName == "specular_roughness" || baseName == "roughness") {
                data.roughnessTexture = texPath;
            } else if (baseName == "geometry_normal" || baseName == "normal") {
                data.normalTexture = texPath;
            } else if (baseName == "emission_color" || baseName == "emissiveColor") {
                data.emissionTexture = texPath;
            } else if (baseName == "coat_roughness" || baseName == "clearcoatRoughness") {
                data.coatRoughnessTexture = texPath;
            } else if (baseName == "transmission_weight" || baseName == "transmission_color") {
                data.transmissionTexture = texPath;
            } else if (baseName == "geometry_opacity" || baseName == "opacity") {
                data.opacityTexture = texPath;
            } else if (baseName == "occlusion") {
                data.occlusionTexture = texPath;
            }
        }
    }
}

void extractOpenPBRInputs(const pxr::UsdShadeShader& shader,
                          pxr::UsdTimeCode timeCode,
                          UsdMaterialData& data) {
    // Base lobe
    readFloatInput(shader, "base_weight", timeCode, data.baseWeight);
    readColor3Input(shader, "base_color", timeCode, data.baseColor);
    readFloatInput(shader, "base_diffuse_roughness", timeCode, data.baseDiffuseRoughness);
    readFloatInput(shader, "base_metalness", timeCode, data.baseMetalness);

    // Specular lobe
    readFloatInput(shader, "specular_weight", timeCode, data.specularWeight);
    readColor3Input(shader, "specular_color", timeCode, data.specularColor);
    readFloatInput(shader, "specular_roughness", timeCode, data.specularRoughness);
    readFloatInput(shader, "specular_ior", timeCode, data.specularIOR);
    if (!readFloatInput(shader, "specular_roughness_anisotropy", timeCode, data.specularAnisotropy)) {
        readFloatInput(shader, "specular_anisotropy", timeCode, data.specularAnisotropy);
    }

    // Transmission lobe
    readFloatInput(shader, "transmission_weight", timeCode, data.transmissionWeight);
    readColor3Input(shader, "transmission_color", timeCode, data.transmissionColor);
    readFloatInput(shader, "transmission_depth", timeCode, data.transmissionDepth);
    readColor3Input(shader, "transmission_scatter", timeCode, data.transmissionScatter);
    readFloatInput(shader, "transmission_scatter_anisotropy", timeCode, data.transmissionScatterAnisotropy);
    readFloatInput(shader, "transmission_dispersion_scale", timeCode, data.transmissionDispersionScale);
    readFloatInput(shader, "transmission_dispersion_abbe_number", timeCode, data.transmissionDispersionAbbeNumber);

    // Subsurface lobe
    readFloatInput(shader, "subsurface_weight", timeCode, data.subsurfaceWeight);
    readColor3Input(shader, "subsurface_color", timeCode, data.subsurfaceColor);
    readFloatInput(shader, "subsurface_radius", timeCode, data.subsurfaceRadius);
    readColor3Input(shader, "subsurface_radius_scale", timeCode, data.subsurfaceRadiusScale);
    readFloatInput(shader, "subsurface_scatter_anisotropy", timeCode, data.subsurfaceScatterAnisotropy);

    // Coat lobe
    readFloatInput(shader, "coat_weight", timeCode, data.coatWeight);
    readColor3Input(shader, "coat_color", timeCode, data.coatColor);
    readFloatInput(shader, "coat_roughness", timeCode, data.coatRoughness);
    if (!readFloatInput(shader, "coat_roughness_anisotropy", timeCode, data.coatRoughnessAnisotropy)) {
        readFloatInput(shader, "coat_anisotropy", timeCode, data.coatRoughnessAnisotropy);
    }
    readFloatInput(shader, "coat_ior", timeCode, data.coatIOR);
    readFloatInput(shader, "coat_darkening", timeCode, data.coatDarkening);

    // Fuzz lobe
    readFloatInput(shader, "fuzz_weight", timeCode, data.fuzzWeight);
    readColor3Input(shader, "fuzz_color", timeCode, data.fuzzColor);
    readFloatInput(shader, "fuzz_roughness", timeCode, data.fuzzRoughness);

    // Thin-film lobe
    readFloatInput(shader, "thin_film_weight", timeCode, data.thinFilmWeight);
    readFloatInput(shader, "thin_film_thickness", timeCode, data.thinFilmThickness);
    readFloatInput(shader, "thin_film_ior", timeCode, data.thinFilmIOR);

    // Emission lobe
    readFloatInput(shader, "emission_luminance", timeCode, data.emissionLuminance);
    readColor3Input(shader, "emission_color", timeCode, data.emissionColor);

    // Geometry
    readFloatInput(shader, "geometry_opacity", timeCode, data.geometryOpacity);
    readBoolInput(shader, "geometry_thin_walled", timeCode, data.geometryThinWalled);

    inspectConnectedInputs(shader, timeCode, data);

    // When a scalar/color input is driven by a bound image texture, reset the scalar multiplier
    // to neutral 1.0 so the texture is used directly rather than attenuated by a fallback default.
    if (!data.baseColorTexture.empty() && data.isInputConnected("base_color")) {
        data.baseColor = glm::vec3(1.0f);
    }
    if (!data.metallicTexture.empty() && data.isInputConnected("base_metalness")) {
        data.baseMetalness = 1.0f;
    }
    if (!data.roughnessTexture.empty() && data.isInputConnected("specular_roughness")) {
        data.specularRoughness = 1.0f;
    }
    if (!data.emissionTexture.empty() && data.isInputConnected("emission_color")) {
        data.emissionColor = glm::vec3(1.0f);
    }
    if (!data.opacityTexture.empty() && data.isInputConnected("geometry_opacity")) {
        data.geometryOpacity = 1.0f;
    }
}

void extractUsdPreviewSurfaceFallback(const pxr::UsdShadeShader& shader,
                                      pxr::UsdTimeCode timeCode,
                                      UsdMaterialData& data,
                                      bool onlyUnauthoredConnectedSlots) {
    glm::vec3 diffuseColor(0.18f, 0.18f, 0.18f);
    const bool hasDiffuse = readColor3Input(shader, "diffuseColor", timeCode, diffuseColor);

    float metallic = 0.0f;
    const bool hasMetallic = readFloatInput(shader, "metallic", timeCode, metallic);

    float roughness = 0.5f;
    const bool hasRoughness = readFloatInput(shader, "roughness", timeCode, roughness);

    float ior = 1.5f;
    const bool hasIOR = readFloatInput(shader, "ior", timeCode, ior);

    float clearcoat = 0.0f;
    const bool hasClearcoat = readFloatInput(shader, "clearcoat", timeCode, clearcoat);

    float clearcoatRoughness = 0.01f;
    const bool hasClearcoatRough = readFloatInput(shader, "clearcoatRoughness", timeCode, clearcoatRoughness);

    float opacity = 1.0f;
    const bool hasOpacity = readFloatInput(shader, "opacity", timeCode, opacity);

    float opacityThreshold = 0.0f;
    const bool hasOpacityThresh = readFloatInput(shader, "opacityThreshold", timeCode, opacityThreshold);

    glm::vec3 emissiveColor(0.0f, 0.0f, 0.0f);
    const bool hasEmissive = readColor3Input(shader, "emissiveColor", timeCode, emissiveColor);

    int useSpecularWorkflow = 0;
    {
        const pxr::UsdShadeInput wfInput = shader.GetInput(pxr::TfToken("useSpecularWorkflow"));
        if (wfInput && wfInput.GetAttr().IsValid()) {
            wfInput.Get(&useSpecularWorkflow, timeCode);
        }
    }
    glm::vec3 previewSpecColor(1.0f, 1.0f, 1.0f);
    const bool hasSpecColor = readColor3Input(shader, "specularColor", timeCode, previewSpecColor);

    if (onlyUnauthoredConnectedSlots) {
        // Fill preview fallback ONLY for inputs that are graph-driven on the OpenPBR shader
        if (hasDiffuse && data.isInputConnected("base_color")) {
            data.baseColor = diffuseColor;
        }
        if (hasMetallic && data.isInputConnected("base_metalness")) {
            data.baseMetalness = metallic;
        }
        if (hasRoughness && data.isInputConnected("specular_roughness")) {
            data.specularRoughness = roughness;
        }
        return;
    }

    // Full UsdPreviewSurface -> OpenPBR v1.1.2 mapping
    data.baseWeight = 1.0f;
    data.baseColor = hasDiffuse ? diffuseColor : glm::vec3(0.18f, 0.18f, 0.18f);
    data.baseDiffuseRoughness = 0.0f;
    data.baseMetalness = (useSpecularWorkflow != 0) ? 0.0f : (hasMetallic ? metallic : 0.0f);

    data.specularWeight = 1.0f;
    data.specularColor = (useSpecularWorkflow != 0 && hasSpecColor)
                             ? previewSpecColor
                             : glm::vec3(1.0f, 1.0f, 1.0f);
    data.specularRoughness = hasRoughness ? roughness : 0.5f;
    data.specularIOR = hasIOR ? ior : 1.5f;

    data.coatWeight = hasClearcoat ? clearcoat : 0.0f;
    data.coatRoughness = hasClearcoatRough ? clearcoatRoughness : 0.01f;
    data.coatIOR = 1.5f;

    data.geometryOpacity = hasOpacity ? opacity : 1.0f;
    data.opacityThreshold = hasOpacityThresh ? opacityThreshold : 0.0f;

    if (hasEmissive) {
        const float maxComp = std::max({emissiveColor.r, emissiveColor.g, emissiveColor.b});
        if (maxComp > 0.0f) {
            data.emissionColor = emissiveColor / maxComp;
            data.emissionLuminance = maxComp;
        } else {
            data.emissionColor = glm::vec3(0.0f);
            data.emissionLuminance = 0.0f;
        }
    }

    inspectConnectedInputs(shader, timeCode, data);

    // Connected UsdUVTexture channels replace the fallback defaults in UsdPreviewSurface;
    // keep scalar multipliers at 1.0 so shaders sample the texture unattenuated.
    if (!data.baseColorTexture.empty() && data.isInputConnected("diffuseColor")) {
        data.baseColor = glm::vec3(1.0f);
    }
    if (!data.metallicTexture.empty() && data.isInputConnected("metallic")) {
        data.baseMetalness = 1.0f;
    }
    if (!data.roughnessTexture.empty() && data.isInputConnected("roughness")) {
        data.specularRoughness = 1.0f;
    }
    if (!data.opacityTexture.empty() && data.isInputConnected("opacity")) {
        data.geometryOpacity = 1.0f;
    }
    if (!data.emissionTexture.empty() && data.isInputConnected("emissiveColor")) {
        data.emissionColor = glm::vec3(1.0f);
        data.emissionLuminance = 1.0f;
    }
}

} // namespace

pxr::UsdShadeMaterial MaterialExtractor::computeBoundMaterial(
    const pxr::UsdPrim& prim,
    pxr::UsdShadeMaterialBindingAPI::BindingsCache* bindingsCache,
    pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache) {
    if (!prim.IsValid()) {
        return pxr::UsdShadeMaterial();
    }

    const pxr::UsdShadeMaterialBindingAPI bindingAPI(prim);
    if (bindingsCache && collectionCache) {
        return bindingAPI.ComputeBoundMaterial(bindingsCache, collectionCache);
    }
    return bindingAPI.ComputeBoundMaterial();
}

UsdMaterialData MaterialExtractor::makeDefault(const std::string& name) {
    UsdMaterialData data;
    data.name = name;
    data.sourceType = UsdMaterialSourceType::Default;
    return data;
}

UsdMaterialData MaterialExtractor::extract(const pxr::UsdShadeMaterial& material,
                                           pxr::UsdTimeCode timeCode) {
    UsdMaterialData data;
    if (!material || !material.GetPrim().IsValid()) {
        return makeDefault();
    }

    const pxr::UsdPrim matPrim = material.GetPrim();
    data.name = matPrim.GetName().GetString();
    data.primPath = matPrim.GetPath().GetString();

    // 1. Inspect MaterialXConfigAPI metadata
    if (matPrim.HasAPI<pxr::UsdMtlxMaterialXConfigAPI>()) {
        data.hasMaterialXConfig = true;
    }
    if (const pxr::UsdAttribute versionAttr = matPrim.GetAttribute(pxr::TfToken("config:mtlx:version"))) {
        std::string versionStr;
        if (versionAttr.Get(&versionStr)) {
            data.mtlxConfigVersion = versionStr;
            data.hasMaterialXConfig = true;
        }
    }

    // Companion custom attributes (e.g., mtlx:sourceDocument, mtlx:materialName)
    std::string attrMtlxDocPath;
    if (const pxr::UsdAttribute docAttr = matPrim.GetAttribute(pxr::TfToken("mtlx:sourceDocument"))) {
        pxr::SdfAssetPath assetPath;
        if (docAttr.Get(&assetPath, timeCode)) {
            attrMtlxDocPath = resolveAssetPath(assetPath, docAttr);
        }
    }
    std::string attrMtlxMatName;
    if (const pxr::UsdAttribute nameAttr = matPrim.GetAttribute(pxr::TfToken("mtlx:materialName"))) {
        nameAttr.Get(&attrMtlxMatName, timeCode);
    }

    // 2. Detect true external .mtlx layer / SdfReference composition on the material prim
    std::string refMtlxPath;
    std::string refMtlxMatName;
    bool hasExternalMtlxRef = detectExternalMtlxReference(matPrim, refMtlxPath, refMtlxMatName);

    // 3. Query surface shaders for mtlx and universal render contexts
    const pxr::UsdShadeShader mtlxSurfaceShader =
        material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::TfToken("mtlx")});
    const pxr::UsdShadeShader universalSurfaceShader =
        material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::UsdShadeTokens->universalRenderContext});

    const std::string mtlxShaderId = getShaderIdString(mtlxSurfaceShader);
    const std::string universalShaderId = getShaderIdString(universalSurfaceShader);

    // Also check if the surface shader itself uses sourceAsset pointing to .mtlx
    if (!hasExternalMtlxRef && mtlxSurfaceShader) {
        pxr::SdfAssetPath srcAsset;
        if (mtlxSurfaceShader.GetSourceAsset(&srcAsset, pxr::TfToken("mtlx")) &&
            !srcAsset.GetAssetPath().empty()) {
            pxr::UsdAttribute srcAttr =
                mtlxSurfaceShader.GetPrim().GetAttribute(pxr::TfToken("info:mtlx:sourceAsset"));
            if (!srcAttr.IsValid()) {
                srcAttr = mtlxSurfaceShader.GetPrim().GetAttribute(pxr::TfToken("info:sourceAsset"));
            }
            refMtlxPath = resolveAssetPath(srcAsset, srcAttr);
            pxr::TfToken subId;
            if (mtlxSurfaceShader.GetSourceAssetSubIdentifier(&subId, pxr::TfToken("mtlx")) && !subId.IsEmpty()) {
                refMtlxMatName = subId.GetString();
            }
            hasExternalMtlxRef = true;
        } else if (detectExternalMtlxReference(mtlxSurfaceShader.GetPrim(), refMtlxPath, refMtlxMatName)) {
            hasExternalMtlxRef = true;
        }
    }

    // Populate MaterialX document path & material name metadata
    if (hasExternalMtlxRef) {
        data.mtlxFilePath = !refMtlxPath.empty() ? refMtlxPath : attrMtlxDocPath;
        data.mtlxMaterialName = !attrMtlxMatName.empty()
                                    ? attrMtlxMatName
                                    : (!refMtlxMatName.empty() ? refMtlxMatName : data.name);
    } else if (!attrMtlxDocPath.empty()) {
        data.mtlxFilePath = attrMtlxDocPath;
        data.mtlxMaterialName = !attrMtlxMatName.empty() ? attrMtlxMatName : data.name;
    }

    // 4. Classify source mode and extract shader parameters
    const bool hasOpenPBR = mtlxSurfaceShader && isOpenPBRShaderId(mtlxShaderId);
    const bool hasPreview = universalSurfaceShader && (universalShaderId == "UsdPreviewSurface");

    if (hasExternalMtlxRef) {
        data.sourceType = UsdMaterialSourceType::MaterialXFile;
        if (hasOpenPBR) {
            data.shaderPrimPath = mtlxSurfaceShader.GetPath().GetString();
            extractOpenPBRInputs(mtlxSurfaceShader, timeCode, data);
            if (hasPreview) {
                extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, true);
            }
        } else if (hasPreview) {
            data.shaderPrimPath = universalSurfaceShader.GetPath().GetString();
            extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, false);
        }
    } else if (hasOpenPBR) {
        data.sourceType = UsdMaterialSourceType::OpenPBR;
        data.shaderPrimPath = mtlxSurfaceShader.GetPath().GetString();
        extractOpenPBRInputs(mtlxSurfaceShader, timeCode, data);
        if (hasPreview) {
            extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, true);
        }
    } else if (!attrMtlxDocPath.empty() && !hasPreview) {
        data.sourceType = UsdMaterialSourceType::MaterialXFile;
    } else if (hasPreview) {
        data.sourceType = UsdMaterialSourceType::UsdPreviewSurface;
        data.shaderPrimPath = universalSurfaceShader.GetPath().GetString();
        extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, false);
    } else if (mtlxSurfaceShader) {
        // Generic MaterialX / non-OpenPBR surface shader fallback
        data.sourceType = data.mtlxFilePath.empty() ? UsdMaterialSourceType::OpenPBR
                                                    : UsdMaterialSourceType::MaterialXFile;
        data.shaderPrimPath = mtlxSurfaceShader.GetPath().GetString();
        extractOpenPBRInputs(mtlxSurfaceShader, timeCode, data);
    } else {
        data.sourceType = UsdMaterialSourceType::Default;
    }

    return data;
}

} // namespace usd_vk
