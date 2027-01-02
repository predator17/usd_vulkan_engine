#include "material/materialx_compiler.hpp"

#include "core/path_utils.hpp"

#include <MaterialXCore/Document.h>
#include <MaterialXCore/Material.h>
#include <MaterialXCore/Node.h>
#include <MaterialXCore/Unit.h>
#include <MaterialXFormat/File.h>
#include <MaterialXFormat/Util.h>
#include <MaterialXFormat/XmlIo.h>
#include <MaterialXGenGlsl/VkResourceBindingContext.h>
#include <MaterialXGenGlsl/VkShaderGenerator.h>
#include <MaterialXGenHw/HwConstants.h>
#include <MaterialXGenHw/HwShaderGenerator.h>
#include <MaterialXGenShader/DefaultColorManagementSystem.h>
#include <MaterialXGenShader/GenContext.h>
#include <MaterialXGenShader/GenOptions.h>
#include <MaterialXGenShader/Shader.h>
#include <MaterialXGenShader/ShaderNodeImpl.h>
#include <MaterialXGenShader/ShaderStage.h>
#include <MaterialXGenShader/UnitSystem.h>
#include <MaterialXGenShader/Util.h>

#include <glm/gtc/constants.hpp>
#include <shaderc/shaderc.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace mx = MaterialX;

namespace usd_vk {

namespace {

bool isValidLibrariesDir(const std::filesystem::path& p) {
    std::error_code ec;
    return !p.empty() && std::filesystem::is_directory(p, ec) && !ec &&
           std::filesystem::exists(p / "bxdf" / "open_pbr_surface.mtlx", ec) && !ec;
}

std::string sanitizeIdentifier(const std::string& raw, const std::string& fallback) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
            out.push_back(c);
        } else {
            out.push_back('_');
        }
    }
    if (out.empty() || (out[0] >= '0' && out[0] <= '9')) {
        out = fallback + (out.empty() ? "" : "_" + out);
    }
    return out;
}

std::string formatFloatGlsl(float v) {
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(6) << v;
    return ss.str();
}

std::string formatVec3Glsl(const glm::vec3& v) {
    return "vec3(" + formatFloatGlsl(v.x) + ", " + formatFloatGlsl(v.y) + ", " + formatFloatGlsl(v.z) + ")";
}

void parseBindingMapFromGlsl(const std::string& glslCode, std::unordered_map<std::string, uint32_t>& outBlockBindings,
                             std::unordered_map<std::string, uint32_t>& outSamplerBindings) {
    // Match: layout (std140, binding=3) uniform BlockName_pixel
    static const std::regex kUboRegex(
        R"(layout\s*\([^)]*binding\s*=\s*(\d+)[^)]*\)\s*uniform\s+([A-Za-z_][A-Za-z0-9_]*)\s*(?:\{|$))");
    // Match: layout (binding=4) uniform sampler2D u_texName;
    static const std::regex kSamplerRegex(
        R"(layout\s*\([^)]*binding\s*=\s*(\d+)[^)]*\)\s*uniform\s+sampler[A-Za-z0-9_]+\s+([A-Za-z_][A-Za-z0-9_]*)\s*;)");

    std::istringstream lines(glslCode);
    std::string line;
    std::smatch match;
    while (std::getline(lines, line)) {
        if (std::regex_search(line, match, kSamplerRegex)) {
            const uint32_t binding = static_cast<uint32_t>(std::stoul(match[1].str()));
            outSamplerBindings[match[2].str()] = binding;
        } else if (std::regex_search(line, match, kUboRegex)) {
            const uint32_t binding = static_cast<uint32_t>(std::stoul(match[1].str()));
            outBlockBindings[match[2].str()] = binding;
        }
    }
}

void extractStageReflection(const mx::ShaderStage& stage, const mx::Syntax& syntax, const std::string& stageLabel,
                            MaterialCompiledArtifact& artifact, std::set<std::string>& seenTextures) {
    std::unordered_map<std::string, uint32_t> blockBindings;
    std::unordered_map<std::string, uint32_t> samplerBindings;
    parseBindingMapFromGlsl(stage.getSourceCode(), blockBindings, samplerBindings);

    // Vertex inputs
    if (stage.getName() == mx::Stage::VERTEX) {
        const auto& inputBlocks = stage.getInputBlocks();
        auto it = inputBlocks.find(mx::HW::VERTEX_INPUTS);
        if (it != inputBlocks.end() && it->second) {
            const mx::VariableBlock& vInputs = *it->second;
            for (size_t i = 0; i < vInputs.size(); ++i) {
                const mx::ShaderPort* port = vInputs[i];
                if (!port) {
                    continue;
                }
                ShaderVertexInputInfo info{};
                info.name = port->getVariable();
                info.type = syntax.getTypeName(port->getType());
                info.location = static_cast<uint32_t>(i);
                artifact.vertexInputs.push_back(std::move(info));
            }
        }
    }

    // Uniform blocks & sampler uniforms
    for (const auto& [blockKey, blockPtr] : stage.getUniformBlocks()) {
        if (!blockPtr || blockPtr->empty()) {
            continue;
        }
        const mx::VariableBlock& block = *blockPtr;
        const std::string glslBlockName = block.getName() + "_" + stage.getName();

        ShaderUniformBlockInfo blockInfo{};
        blockInfo.name = block.getName();
        blockInfo.stage = stageLabel;
        if (auto it = blockBindings.find(glslBlockName); it != blockBindings.end()) {
            blockInfo.binding = it->second;
        } else if (auto it2 = blockBindings.find(block.getName()); it2 != blockBindings.end()) {
            blockInfo.binding = it2->second;
        }

        for (const mx::ShaderPort* port : block.getVariableOrder()) {
            if (!port) {
                continue;
            }
            if (port->getType() == mx::Type::FILENAME) {
                ShaderSamplerBindingInfo sInfo{};
                sInfo.name = port->getVariable();
                sInfo.stage = stageLabel;
                sInfo.filePath = port->getValueString();
                sInfo.colorspace = port->getColorSpace();
                if (auto sit = samplerBindings.find(sInfo.name); sit != samplerBindings.end()) {
                    sInfo.binding = sit->second;
                }
                if (!sInfo.filePath.empty() && seenTextures.insert(sInfo.filePath).second) {
                    artifact.referencedTextures.push_back(sInfo.filePath);
                }
                artifact.samplerBindings.push_back(std::move(sInfo));
            } else {
                ShaderUniformMember mem{};
                mem.name = port->getVariable();
                mem.type = syntax.getTypeName(port->getType());
                mem.defaultValue = port->getValueString();
                mem.path = port->getPath();
                blockInfo.members.push_back(std::move(mem));
            }
        }

        if (!blockInfo.members.empty()) {
            artifact.uniformBlocks.push_back(std::move(blockInfo));
        }
    }
}

void inspectUpstreamForTextureOrProcedural(const mx::NodePtr& node, const std::filesystem::path& baseDir,
                                           std::string& outTexturePath, bool& outIsProcedural,
                                           std::unordered_set<const mx::Element*>& visited) {
    if (!node || !visited.insert(node.get()).second) {
        return;
    }

    const std::string& category = node->getCategory();
    if (category == "image" || category == "tiledimage" || category == "UsdUVTexture") {
        mx::InputPtr fileInput = node->getInput("file");
        if (fileInput && fileInput->hasValueString()) {
            std::string rawPath = fileInput->getValueString();
            if (!rawPath.empty()) {
                std::filesystem::path p(rawPath);
                if (p.is_relative() && !baseDir.empty()) {
                    std::filesystem::path resolved = baseDir / p;
                    std::error_code ec;
                    if (std::filesystem::exists(resolved, ec) && !ec) {
                        rawPath = resolved.lexically_normal().string();
                    }
                }
                if (outTexturePath.empty()) {
                    outTexturePath = rawPath;
                }
            }
        }
        return;
    }

    if (category == "normalmap") {
        // Walk into normalmap's `in` input to see if it's an image texture or procedural graph
        if (mx::InputPtr inPort = node->getInput("in")) {
            if (mx::NodePtr up = inPort->getConnectedNode()) {
                inspectUpstreamForTextureOrProcedural(up, baseDir, outTexturePath, outIsProcedural, visited);
                return;
            }
        }
    }

    // Any other upstream node (noise, fractal, worley, modulo, mix, heighttonormal, etc.) is procedural
    outIsProcedural = true;
    for (const mx::InputPtr& inp : node->getInputs()) {
        if (mx::NodePtr up = inp->getConnectedNode()) {
            inspectUpstreamForTextureOrProcedural(up, baseDir, outTexturePath, outIsProcedural, visited);
        }
    }
}

bool extractParamsFromSurfaceNode(const mx::NodePtr& surfaceNode, const std::string& materialName,
                                  const std::string& sourcePath, const std::filesystem::path& baseDir,
                                  OpenPBRParams& outParams) {
    if (!surfaceNode) {
        return false;
    }

    const std::string& category = surfaceNode->getCategory();
    if (category != "open_pbr_surface" && category != "UsdPreviewSurface" && category != "standard_surface") {
        return false;
    }

    outParams = OpenPBRParams{};
    outParams.mtlxFilePath = sourcePath;
    outParams.mtlxMaterialName = materialName;

    auto readFloat = [&](const mx::NodePtr& n, const char* name, float& dst) -> bool {
        if (mx::InputPtr inp = n->getInput(name)) {
            if (mx::ValuePtr val = inp->getValue(); val && val->isA<float>()) {
                dst = val->asA<float>();
                return true;
            }
        }
        return false;
    };
    auto readBool = [&](const mx::NodePtr& n, const char* name, bool& dst) -> bool {
        if (mx::InputPtr inp = n->getInput(name)) {
            if (mx::ValuePtr val = inp->getValue(); val) {
                if (val->isA<bool>()) {
                    dst = val->asA<bool>();
                    return true;
                }
                if (val->isA<int>()) {
                    dst = (val->asA<int>() != 0);
                    return true;
                }
            }
        }
        return false;
    };
    auto readColor3 = [&](const mx::NodePtr& n, const char* name, glm::vec3& dst) -> bool {
        if (mx::InputPtr inp = n->getInput(name)) {
            if (mx::ValuePtr val = inp->getValue(); val && val->isA<mx::Color3>()) {
                mx::Color3 c = val->asA<mx::Color3>();
                dst = glm::vec3(c[0], c[1], c[2]);
                return true;
            }
        }
        return false;
    };

    bool anyProcedural = false;
    auto inspectInputConnection = [&](const char* inputName, std::string* dstTexPath) -> bool {
        mx::InputPtr inp = surfaceNode->getInput(inputName);
        if (!inp) {
            return false;
        }
        mx::NodePtr connected = inp->getConnectedNode();
        if (!connected && inp->hasNodeGraphString()) {
            if (mx::OutputPtr ngOut = inp->getConnectedOutput()) {
                connected = ngOut->getConnectedNode();
            }
        }
        if (connected) {
            std::string texPath;
            bool isProc = false;
            std::unordered_set<const mx::Element*> visited;
            inspectUpstreamForTextureOrProcedural(connected, baseDir, texPath, isProc, visited);
            if (dstTexPath && !texPath.empty()) {
                *dstTexPath = texPath;
            }
            if (isProc) {
                anyProcedural = true;
            }
            return !texPath.empty();
        }
        return false;
    };

    if (category == "UsdPreviewSurface") {
        UsdPreviewSurfaceParams usd{};
        readColor3(surfaceNode, "diffuseColor", usd.diffuseColor);
        readColor3(surfaceNode, "emissiveColor", usd.emissiveColor);
        readColor3(surfaceNode, "specularColor", usd.specularColor);
        readBool(surfaceNode, "useSpecularWorkflow", usd.useSpecularWorkflow);
        readFloat(surfaceNode, "metallic", usd.metallic);
        readFloat(surfaceNode, "roughness", usd.roughness);
        readFloat(surfaceNode, "clearcoat", usd.clearcoat);
        readFloat(surfaceNode, "clearcoatRoughness", usd.clearcoatRoughness);
        readFloat(surfaceNode, "opacity", usd.opacity);
        readFloat(surfaceNode, "opacityThreshold", usd.opacityThreshold);
        readFloat(surfaceNode, "ior", usd.ior);
        readFloat(surfaceNode, "occlusion", usd.occlusion);

        const bool hasDiffTex = inspectInputConnection("diffuseColor", &usd.diffuseColorTex);
        const bool hasMetTex = inspectInputConnection("metallic", &usd.metallicTex);
        const bool hasRoughTex = inspectInputConnection("roughness", &usd.roughnessTex);
        inspectInputConnection("normal", &usd.normalTex);
        const bool hasEmTex = inspectInputConnection("emissiveColor", &usd.emissiveColorTex);
        const bool hasCoatRTex = inspectInputConnection("clearcoatRoughness", &usd.clearcoatRoughnessTex);
        const bool hasSpecTex = inspectInputConnection("specularColor", &usd.specularColorTex);
        inspectInputConnection("ior", &usd.iorTex);
        const bool hasOpacTex = inspectInputConnection("opacity", &usd.opacityTex);

        if (hasDiffTex)
            usd.diffuseColor = glm::vec3(1.0f);
        if (hasMetTex)
            usd.metallic = 1.0f;
        if (hasRoughTex)
            usd.roughness = 1.0f;
        if (hasCoatRTex)
            usd.clearcoatRoughness = 1.0f;
        if (hasSpecTex)
            usd.specularColor = glm::vec3(1.0f);
        if (hasOpacTex)
            usd.opacity = 1.0f;
        if (hasEmTex)
            usd.emissiveColor = glm::vec3(1.0f);

        outParams = translateUsdPreviewSurfaceToOpenPBR(usd);
        outParams.mtlxFilePath = sourcePath;
        outParams.mtlxMaterialName = materialName;
        outParams.hasProceduralGraph = anyProcedural;
        return true;
    }

    if (category == "standard_surface") {
        readFloat(surfaceNode, "base", outParams.baseWeight);
        readColor3(surfaceNode, "base_color", outParams.baseColor);
        readFloat(surfaceNode, "diffuse_roughness", outParams.baseDiffuseRoughness);
        readFloat(surfaceNode, "metalness", outParams.baseMetalness);

        readFloat(surfaceNode, "specular", outParams.specularWeight);
        readColor3(surfaceNode, "specular_color", outParams.specularColor);
        readFloat(surfaceNode, "specular_roughness", outParams.specularRoughness);
        readFloat(surfaceNode, "specular_IOR", outParams.specularIOR);
        readFloat(surfaceNode, "specular_anisotropy", outParams.specularAnisotropy);
        readFloat(surfaceNode, "specular_rotation", outParams.specularRotation);

        readFloat(surfaceNode, "transmission", outParams.transmissionWeight);
        readColor3(surfaceNode, "transmission_color", outParams.transmissionColor);
        readFloat(surfaceNode, "transmission_depth", outParams.transmissionDepth);
        readColor3(surfaceNode, "transmission_scatter", outParams.transmissionScatter);
        readFloat(surfaceNode, "transmission_scatter_anisotropy", outParams.transmissionScatterAnisotropy);
        readFloat(surfaceNode, "transmission_dispersion", outParams.transmissionDispersionAbbe);

        readFloat(surfaceNode, "subsurface", outParams.subsurfaceWeight);
        readColor3(surfaceNode, "subsurface_color", outParams.subsurfaceColor);
        readFloat(surfaceNode, "subsurface_scale", outParams.subsurfaceRadius);
        readColor3(surfaceNode, "subsurface_radius", outParams.subsurfaceRadiusScale);
        readFloat(surfaceNode, "subsurface_anisotropy", outParams.subsurfaceScatterAnisotropy);

        readFloat(surfaceNode, "coat", outParams.coatWeight);
        readColor3(surfaceNode, "coat_color", outParams.coatColor);
        readFloat(surfaceNode, "coat_roughness", outParams.coatRoughness);
        readFloat(surfaceNode, "coat_anisotropy", outParams.coatAnisotropy);
        readFloat(surfaceNode, "coat_IOR", outParams.coatIOR);

        readFloat(surfaceNode, "sheen", outParams.fuzzWeight);
        readColor3(surfaceNode, "sheen_color", outParams.fuzzColor);
        readFloat(surfaceNode, "sheen_roughness", outParams.fuzzRoughness);

        float tfThick = 0.0f;
        if (readFloat(surfaceNode, "thin_film_thickness", tfThick) && tfThick > 0.0f) {
            outParams.thinFilmWeight = 1.0f;
            // standard_surface thin_film_thickness is in nanometers; OpenPBR uses micrometers
            outParams.thinFilmThickness = tfThick * 0.001f;
        }
        readFloat(surfaceNode, "thin_film_IOR", outParams.thinFilmIOR);

        // standard_surface emission is dimensionless linear radiance -> OpenPBR nits (* 100.0)
        float stdEmission = 0.0f;
        if (readFloat(surfaceNode, "emission", stdEmission)) {
            outParams.emissionLuminance = stdEmission * 100.0f;
        }
        readColor3(surfaceNode, "emission_color", outParams.emissionColor);

        glm::vec3 opCol(1.0f);
        if (readColor3(surfaceNode, "opacity", opCol)) {
            outParams.opacity = (opCol.r + opCol.g + opCol.b) / 3.0f;
        } else {
            readFloat(surfaceNode, "opacity", outParams.opacity);
        }
        readBool(surfaceNode, "thin_walled", outParams.thinWalled);

        const bool hasBaseTex = inspectInputConnection("base_color", &outParams.baseColorTex);
        const bool hasMetTex = inspectInputConnection("metalness", &outParams.metallicTex);
        const bool hasRoughTex = inspectInputConnection("specular_roughness", &outParams.roughnessTex);
        inspectInputConnection("normal", &outParams.normalTex);
        const bool hasEmTex = inspectInputConnection("emission_color", &outParams.emissionTex);
        const bool hasCoatRTex = inspectInputConnection("coat_roughness", &outParams.coatRoughnessTex);
        const bool hasTransTex = inspectInputConnection("transmission", &outParams.transmissionTex);
        const bool hasTransCTex = inspectInputConnection("transmission_color", &outParams.transmissionColorTex);
        const bool hasSpecCTex = inspectInputConnection("specular_color", &outParams.specularColorTex);
        const bool hasOpacTex = inspectInputConnection("opacity", &outParams.opacityTex);

        // Reset textured multipliers to neutral 1.0 so GPU sampling does not attenuate texture maps
        if (hasBaseTex)
            outParams.baseColor = glm::vec3(1.0f);
        if (hasMetTex)
            outParams.baseMetalness = 1.0f;
        if (hasRoughTex)
            outParams.specularRoughness = 1.0f;
        if (hasCoatRTex)
            outParams.coatRoughness = 1.0f;
        if (hasTransTex)
            outParams.transmissionWeight = 1.0f;
        if (hasTransCTex)
            outParams.transmissionColor = glm::vec3(1.0f);
        if (hasSpecCTex)
            outParams.specularColor = glm::vec3(1.0f);
        if (hasEmTex)
            outParams.emissionColor = glm::vec3(1.0f);
        if (hasOpacTex)
            outParams.opacity = 1.0f;

        for (const mx::InputPtr& inp : surfaceNode->getInputs()) {
            if (inp->hasNodeName() || inp->hasNodeGraphString()) {
                inspectInputConnection(inp->getName().c_str(), nullptr);
            }
        }

        outParams.hasProceduralGraph = anyProcedural;
        outParams.sourceKind = anyProcedural ? MaterialSourceKind::MaterialXGraph : MaterialSourceKind::OpenPBR;
        return true;
    }

    // Native open_pbr_surface v1.1.2 extraction
    readFloat(surfaceNode, "base_weight", outParams.baseWeight);
    readColor3(surfaceNode, "base_color", outParams.baseColor);
    readFloat(surfaceNode, "base_diffuse_roughness", outParams.baseDiffuseRoughness);
    readFloat(surfaceNode, "base_metalness", outParams.baseMetalness);

    readFloat(surfaceNode, "specular_weight", outParams.specularWeight);
    readColor3(surfaceNode, "specular_color", outParams.specularColor);
    readFloat(surfaceNode, "specular_roughness", outParams.specularRoughness);
    readFloat(surfaceNode, "specular_ior", outParams.specularIOR);
    readFloat(surfaceNode, "specular_roughness_anisotropy", outParams.specularAnisotropy);

    readFloat(surfaceNode, "transmission_weight", outParams.transmissionWeight);
    readColor3(surfaceNode, "transmission_color", outParams.transmissionColor);
    readFloat(surfaceNode, "transmission_depth", outParams.transmissionDepth);
    readColor3(surfaceNode, "transmission_scatter", outParams.transmissionScatter);
    readFloat(surfaceNode, "transmission_scatter_anisotropy", outParams.transmissionScatterAnisotropy);
    readFloat(surfaceNode, "transmission_dispersion_scale", outParams.transmissionDispersionScale);
    readFloat(surfaceNode, "transmission_dispersion_abbe_number", outParams.transmissionDispersionAbbe);

    readFloat(surfaceNode, "subsurface_weight", outParams.subsurfaceWeight);
    readColor3(surfaceNode, "subsurface_color", outParams.subsurfaceColor);
    readFloat(surfaceNode, "subsurface_radius", outParams.subsurfaceRadius);
    readColor3(surfaceNode, "subsurface_radius_scale", outParams.subsurfaceRadiusScale);
    readFloat(surfaceNode, "subsurface_scatter_anisotropy", outParams.subsurfaceScatterAnisotropy);

    readFloat(surfaceNode, "coat_weight", outParams.coatWeight);
    readColor3(surfaceNode, "coat_color", outParams.coatColor);
    readFloat(surfaceNode, "coat_roughness", outParams.coatRoughness);
    readFloat(surfaceNode, "coat_roughness_anisotropy", outParams.coatAnisotropy);
    readFloat(surfaceNode, "coat_ior", outParams.coatIOR);
    readFloat(surfaceNode, "coat_darkening", outParams.coatDarkening);

    readFloat(surfaceNode, "fuzz_weight", outParams.fuzzWeight);
    readColor3(surfaceNode, "fuzz_color", outParams.fuzzColor);
    readFloat(surfaceNode, "fuzz_roughness", outParams.fuzzRoughness);

    readFloat(surfaceNode, "thin_film_weight", outParams.thinFilmWeight);
    readFloat(surfaceNode, "thin_film_thickness", outParams.thinFilmThickness);
    readFloat(surfaceNode, "thin_film_ior", outParams.thinFilmIOR);

    readFloat(surfaceNode, "emission_luminance", outParams.emissionLuminance);
    readColor3(surfaceNode, "emission_color", outParams.emissionColor);

    readFloat(surfaceNode, "geometry_opacity", outParams.opacity);
    readBool(surfaceNode, "geometry_thin_walled", outParams.thinWalled);

    // Inspect all inputs for texture bindings or procedural nodegraphs
    const bool hasBaseTex = inspectInputConnection("base_color", &outParams.baseColorTex);
    const bool hasMetTex = inspectInputConnection("base_metalness", &outParams.metallicTex);
    const bool hasRoughTex = inspectInputConnection("specular_roughness", &outParams.roughnessTex);
    inspectInputConnection("geometry_normal", &outParams.normalTex);
    const bool hasEmTex = inspectInputConnection("emission_color", &outParams.emissionTex);
    const bool hasCoatRTex = inspectInputConnection("coat_roughness", &outParams.coatRoughnessTex);
    const bool hasTransTex = inspectInputConnection("transmission_weight", &outParams.transmissionTex);
    const bool hasTransCTex = inspectInputConnection("transmission_color", &outParams.transmissionColorTex);
    const bool hasSpecCTex = inspectInputConnection("specular_color", &outParams.specularColorTex);
    const bool hasOpacTex = inspectInputConnection("geometry_opacity", &outParams.opacityTex);

    // Reset textured multipliers to neutral 1.0 so GPU shaders do not attenuate/zero texture maps!
    if (hasBaseTex)
        outParams.baseColor = glm::vec3(1.0f);
    if (hasMetTex)
        outParams.baseMetalness = 1.0f;
    if (hasRoughTex)
        outParams.specularRoughness = 1.0f;
    if (hasCoatRTex)
        outParams.coatRoughness = 1.0f;
    if (hasTransTex)
        outParams.transmissionWeight = 1.0f;
    if (hasTransCTex)
        outParams.transmissionColor = glm::vec3(1.0f);
    if (hasSpecCTex)
        outParams.specularColor = glm::vec3(1.0f);
    if (hasEmTex)
        outParams.emissionColor = glm::vec3(1.0f);
    if (hasOpacTex)
        outParams.opacity = 1.0f;

    // Also inspect any remaining connected inputs to detect procedural graphs on fuzz/coat/etc.
    for (const mx::InputPtr& inp : surfaceNode->getInputs()) {
        if (inp->hasNodeName() || inp->hasNodeGraphString()) {
            inspectInputConnection(inp->getName().c_str(), nullptr);
        }
    }

    outParams.hasProceduralGraph = anyProcedural;
    outParams.sourceKind = anyProcedural ? MaterialSourceKind::MaterialXGraph : MaterialSourceKind::OpenPBR;
    return true;
}

mx::NodePtr findSurfaceShaderForElement(const mx::TypedElementPtr& elem) {
    if (!elem) {
        return nullptr;
    }
    mx::NodePtr node = elem->asA<mx::Node>();
    if (!node) {
        return nullptr;
    }
    if (node->getType() == mx::MATERIAL_TYPE_STRING) {
        auto shaderNodes = mx::getShaderNodes(node, mx::SURFACE_SHADER_TYPE_STRING);
        if (!shaderNodes.empty()) {
            return shaderNodes.front();
        }
    }
    if (node->getType() == mx::SURFACE_SHADER_TYPE_STRING) {
        return node;
    }
    return nullptr;
}

// ============================================================================
// Self-Contained G-Buffer Vertex Shader (100% matching src/shaders/gbuffer.vert)
// ============================================================================

const char* getEmbeddedGBufferVertexGlsl() {
    return R"GLSL(#version 460
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

struct GpuInstanceData {
    mat4  model;
    mat4  prevModel;
    uvec4 meta;
    uvec4 prevVertMeta;
};

struct GpuSubMeshRef {
    uint64_t vertexBDA;
    uint64_t indexBDA;
    uint     indexOffset;
    uint     indexCount;
    uint     materialIndex;
    uint     flags;
};

struct GpuFrameUniforms {
    mat4  view;
    mat4  proj;
    mat4  invView;
    mat4  invProj;
    mat4  viewProj;
    mat4  prevViewProj;
    vec4  cameraPosTime;
    vec4  viewportParams;
    vec4  sceneCenterCell;
    vec4  giParams0;
    vec4  giParams1;
    uvec4 counts;
    uvec4 flags;
    vec4  jitterParams;
};

layout(location = 0) in vec4 inPosU;
layout(location = 1) in vec4 inNormalV;
layout(location = 2) in vec4 inTangent;
layout(location = 3) in vec4 inColorPad;

layout(set = 0, binding = 0) uniform FrameUBO {
    GpuFrameUniforms ubo;
};

layout(std430, set = 0, binding = 3) readonly buffer InstanceBuffer {
    GpuInstanceData instances[];
};

layout(std430, set = 0, binding = 4) readonly buffer SubMeshRefBuffer {
    GpuSubMeshRef subMeshRefs[];
};

layout(push_constant) uniform GBufferPush {
    uint instanceId;
    uint materialId;
    uint useIndirectDraw;
    uint triBase;
} push;

layout(location = 0) out vec3 outWorldPos;
layout(location = 1) out vec3 outWorldNormal;
layout(location = 2) out vec4 outWorldTangent;
layout(location = 3) out vec2 outUV;
layout(location = 4) out vec3 outVertColor;
layout(location = 5) out vec4 outCurrClip;
layout(location = 6) out vec4 outPrevClip;
layout(location = 7) out flat uint outMaterialId;
layout(location = 8) out flat float outDetSign;
layout(location = 9) out vec3 outObjectPos;
layout(location = 10) out vec3 outObjectNormal;
layout(location = 11) out flat uint outInstanceId;
layout(location = 12) out flat uint outTriBase;

void _usdVkBuildONB(vec3 N, out vec3 T, out vec3 B) {
    float s = (N.z >= 0.0) ? 1.0 : -1.0;
    float a = -1.0 / (s + N.z);
    float b = N.x * N.y * a;
    T = vec3(1.0 + s * N.x * N.x * a, s * b, -s * N.x);
    B = vec3(b, s + N.y * N.y * a, -N.y);
}

void main() {
    uint instIdx = push.instanceId;
    uint matIdx  = push.materialId;
    uint triBase = push.triBase;
    if (push.useIndirectDraw != 0u) {
        GpuSubMeshRef subRef = subMeshRefs[gl_InstanceIndex];
        instIdx = subRef.flags >> 1u;
        matIdx  = subRef.materialIndex;
        triBase = subRef.indexOffset / 3u;
    }

    GpuInstanceData inst = instances[instIdx];

    vec4 worldPos     = inst.model * vec4(inPosU.xyz, 1.0);
    vec4 prevWorldPos = inst.prevModel * vec4(inPosU.xyz, 1.0);

    mat3 model3 = mat3(inst.model);
    float det3 = determinant(model3);
    float detSign = (det3 < 0.0) ? -1.0 : 1.0;
    mat3 normalMat = (abs(det3) > 1e-12) ? transpose(inverse(model3)) : mat3(1.0);

    vec3 rawN = normalMat * inNormalV.xyz;
    float nLen = length(rawN);
    vec3 worldN = (nLen > 1e-6) ? (rawN / nLen) : vec3(0.0, 1.0, 0.0);
    vec3 worldT = model3 * inTangent.xyz;
    float tLen = length(worldT);
    if (tLen > 1e-5) {
        worldT /= tLen;
        vec3 orthoT = worldT - worldN * dot(worldN, worldT);
        float orthoLen = length(orthoT);
        if (orthoLen > 1e-5) {
            worldT = orthoT / orthoLen;
        } else {
            vec3 tmpB;
            _usdVkBuildONB(worldN, worldT, tmpB);
        }
    } else {
        vec3 tmpB;
        _usdVkBuildONB(worldN, worldT, tmpB);
    }

    vec4 currClip = ubo.viewProj * worldPos;
    vec4 unjitteredCurrClip = currClip;
    unjitteredCurrClip.xy += vec2(ubo.proj[2][0], ubo.proj[2][1]) * currClip.w;
    vec4 prevClip = ubo.prevViewProj * prevWorldPos;

    float objNLen = length(inNormalV.xyz);
    vec3 objN = (objNLen > 1e-6) ? (inNormalV.xyz / objNLen) : vec3(0.0, 1.0, 0.0);

    gl_Position     = currClip;
    outWorldPos     = worldPos.xyz;
    outWorldNormal  = worldN;
    outWorldTangent = vec4(worldT, inTangent.w);
    outUV           = vec2(inPosU.w, inNormalV.w);
    outVertColor    = inColorPad.rgb;
    outCurrClip     = unjitteredCurrClip;
    outPrevClip     = prevClip;
    outMaterialId   = matIdx;
    outDetSign      = detSign;
    outObjectPos    = inPosU.xyz;
    outObjectNormal = objN;
    outInstanceId   = instIdx;
    outTriBase      = triBase;
}
)GLSL";
}

// ============================================================================
// Official MaterialX v1.39.6 VkShaderGenerator Subclass for Deferred G-Buffer MRTs
// ============================================================================

class UsdVkGBufferPackNodeImpl : public mx::ShaderNodeImpl {
public:
    static mx::ShaderNodeImplPtr create() { return std::make_shared<UsdVkGBufferPackNodeImpl>(); }

    bool isEditable(const mx::ShaderInput&) const override { return false; }

    void emitFunctionCall(const mx::ShaderNode& node, mx::GenContext& context, mx::ShaderStage& stage) const override {
        DEFINE_SHADER_STAGE(stage, mx::Stage::PIXEL) {
            const mx::ShaderGenerator& shadergen = context.getShaderGenerator();
            const std::string baseColorExpr = shadergen.getUpstreamResult(node.getInput("base_color"), context);
            const std::string baseWeightExpr = shadergen.getUpstreamResult(node.getInput("base_weight"), context);
            const std::string metalExpr = shadergen.getUpstreamResult(node.getInput("metalness"), context);
            const std::string roughExpr = shadergen.getUpstreamResult(node.getInput("roughness"), context);
            const std::string normalExpr = shadergen.getUpstreamResult(node.getInput("normal"), context);
            const std::string emColorExpr = shadergen.getUpstreamResult(node.getInput("emission_color"), context);
            const std::string emLumExpr = shadergen.getUpstreamResult(node.getInput("emission_luminance"), context);
            const std::string opacityExpr = shadergen.getUpstreamResult(node.getInput("opacity"), context);

            // Honor GI_MAT_FLAG_USE_VERTEX_COLOR (bit 5) and glass vs alpha-cutout flags (matching gbuffer.frag)
            shadergen.emitLine(
                "vec3 _mxVColMod = ((mat.flags.x & 32u) != 0u) ? max(inVertColor, vec3(0.0)) : vec3(1.0)", stage);
            shadergen.emitLine("vec3 _mxBaseColor = max(" + baseColorExpr + ", vec3(0.0)) * clamp(" + baseWeightExpr +
                                   ", 0.0, 1.0) * _mxVColMod",
                               stage);
            shadergen.emitLine("float _mxMetalness = clamp(" + metalExpr + ", 0.0, 1.0)", stage);
            shadergen.emitLine("float _mxRoughness = clamp(" + roughExpr + ", 0.02, 1.0)", stage);
            shadergen.emitLine("vec3 _mxRawN = " + normalExpr, stage);
            shadergen.emitLine("float _mxNLen = length(_mxRawN)", stage);
            shadergen.emitLine("vec3 _mxN = (_mxNLen > 1e-5) ? (_mxRawN / _mxNLen) : geoN", stage);
            shadergen.emitLine("vec3 _mxEmissive = _usdVkSanitizeColor(max(" + emColorExpr + ", vec3(0.0)) * max(" +
                                   emLumExpr + ", 0.0) * 0.01)",
                               stage);
            shadergen.emitLine("float _mxOpacity = clamp(" + opacityExpr + ", 0.0, 1.0)", stage);
            // Honor GI_MAT_FLAG_OPAQUE_FABRIC (bit 19) using dedicated dispersionCoatRotFabric.z floor
            shadergen.emitLine(
                "if ((mat.flags.x & 524288u) != 0u && _mxMetalness < 0.1) { _mxRoughness = max(_mxRoughness, "
                "clamp(mat.dispersionCoatRotFabric.z, 0.45, 1.0)); }",
                stage, false);
            shadergen.emitLine("bool _mxIsBacklit = (mat.flags.x & 64u) != 0u", stage);
            shadergen.emitLine("bool _mxIsGlass = !_mxIsBacklit && (((mat.flags.x & 8u) != 0u) || "
                               "(mat.specularAnisoTransWeightDepth.z > 0.05) || (mat.texIndices1.z >= 0))",
                               stage);
            shadergen.emitLine("bool _mxIsCutout = !_mxIsGlass && !_mxIsBacklit && ((mat.flags.x & 16u) != 0u)", stage);
            shadergen.emitLine("if (_mxIsCutout) { float _mxCutoff = (mat.subsurfaceColorPad.a > 1e-4) ? "
                               "mat.subsurfaceColorPad.a : 0.25; if (_mxOpacity < _mxCutoff) { discard; } }",
                               stage, false);
            shadergen.emitLine("float _mxPackedMetalOrTrans = _mxMetalness", stage);
            shadergen.emitLine("if (_mxIsGlass && _mxMetalness < 0.1) { float _mxEffTrans = "
                               "max(clamp(mat.specularAnisoTransWeightDepth.z, 0.0, 1.0), 1.0 - _mxOpacity); if "
                               "(_mxEffTrans > 0.02) { _mxPackedMetalOrTrans = -clamp(_mxEffTrans, 0.0, 1.0); } } "
                               "else if (_mxIsBacklit && _mxMetalness < 0.1 && _mxOpacity < 0.99) { "
                               "_mxPackedMetalOrTrans = -clamp(max(1.0 - _mxOpacity, 0.03), 0.03, 0.99); }",
                               stage, false);
            shadergen.emitLine("uint _mxMatIdPacked = ((matIdx + 1u) & 0x007FFFFFu) | "
                               "(((mat.flags.x & 262144u) != 0u) ? 0x00800000u : 0u)",
                               stage);
            shadergen.emitLine("outWorldPosDepth = vec4(inWorldPos, linearDepth)", stage);
            shadergen.emitLine("outNormalRough   = vec4(_mxN, _mxRoughness)", stage);
            shadergen.emitLine("outAlbedoMetal   = vec4(_usdVkSanitizeColor(_mxBaseColor), _mxPackedMetalOrTrans)",
                               stage);
            shadergen.emitLine("outEmissiveMatId = vec4(_mxEmissive, uintBitsToFloat(_mxMatIdPacked))", stage);
            shadergen.emitLine("outMotionGeoNorm = vec4(motion, _usdVkOctEncodeNormal(geoN))", stage);
            shadergen.emitLine("outObjectId      = uvec2(instIdx + 1u, inTriBase + uint(gl_PrimitiveID))", stage);
            shadergen.emitLine("vec4 " + node.getOutput()->getVariable() + " = vec4(_mxBaseColor, _mxOpacity)", stage);
        }
    }
};

class UsdVkUvBakePackNodeImpl : public mx::ShaderNodeImpl {
public:
    static mx::ShaderNodeImplPtr create() { return std::make_shared<UsdVkUvBakePackNodeImpl>(); }

    bool isEditable(const mx::ShaderInput&) const override { return false; }

    void emitFunctionCall(const mx::ShaderNode& node, mx::GenContext& context, mx::ShaderStage& stage) const override {
        DEFINE_SHADER_STAGE(stage, mx::Stage::PIXEL) {
            const mx::ShaderGenerator& shadergen = context.getShaderGenerator();
            const std::string baseColorExpr = shadergen.getUpstreamResult(node.getInput("base_color"), context);
            const std::string baseWeightExpr = shadergen.getUpstreamResult(node.getInput("base_weight"), context);
            const std::string metalExpr = shadergen.getUpstreamResult(node.getInput("metalness"), context);
            const std::string roughExpr = shadergen.getUpstreamResult(node.getInput("roughness"), context);
            const std::string normalExpr = shadergen.getUpstreamResult(node.getInput("normal"), context);
            const std::string emColorExpr = shadergen.getUpstreamResult(node.getInput("emission_color"), context);
            const std::string emLumExpr = shadergen.getUpstreamResult(node.getInput("emission_luminance"), context);
            const std::string opacityExpr = shadergen.getUpstreamResult(node.getInput("opacity"), context);
            const std::string transExpr = shadergen.getUpstreamResult(node.getInput("transmission_weight"), context);
            const std::string coatRoughExpr = shadergen.getUpstreamResult(node.getInput("coat_roughness"), context);
            const std::string fuzzExpr = shadergen.getUpstreamResult(node.getInput("fuzz_weight"), context);
            const std::string coatWExpr = shadergen.getUpstreamResult(node.getInput("coat_weight"), context);

            shadergen.emitLine("vec3 _bakeAlbedo = _usdVkSanitizeColor(max(" + baseColorExpr + ", vec3(0.0)) * clamp(" +
                                   baseWeightExpr + ", 0.0, 1.0))",
                               stage);
            shadergen.emitLine("float _bakeMetal = clamp(" + metalExpr + ", 0.0, 1.0)", stage);
            shadergen.emitLine("float _bakeRough = clamp(" + roughExpr + ", 0.02, 1.0)", stage);
            shadergen.emitLine("vec3 _bakeRawN = " + normalExpr, stage);
            shadergen.emitLine("float _bakeNLen = length(_bakeRawN)", stage);
            shadergen.emitLine("vec3 _bakeN = (_bakeNLen > 1e-5) ? (_bakeRawN / _bakeNLen) : vec3(0.0, 0.0, 1.0)",
                               stage);
            shadergen.emitLine("vec3 _bakeTsN = clamp(_bakeN * 0.5 + 0.5, vec3(0.0), vec3(1.0))", stage);
            shadergen.emitLine("vec3 _bakeEm = _usdVkSanitizeColor(max(" + emColorExpr + ", vec3(0.0)) * max(" +
                                   emLumExpr + ", 0.0) * 0.01)",
                               stage);
            shadergen.emitLine("float _bakeOp = clamp(" + opacityExpr + ", 0.0, 1.0)", stage);
            shadergen.emitLine("float _bakeTrans = clamp(" + transExpr + ", 0.0, 1.0)", stage);
            shadergen.emitLine("float _bakeCoatR = clamp(" + coatRoughExpr + ", 0.02, 1.0)", stage);
            shadergen.emitLine("float _bakeFuzz = clamp(" + fuzzExpr + ", 0.0, 1.0)", stage);
            shadergen.emitLine("float _bakeCoatW = clamp(" + coatWExpr + ", 0.0, 1.0)", stage);
            shadergen.emitLine("outBakeAlbedoMetal    = vec4(_bakeAlbedo, _bakeMetal)", stage);
            shadergen.emitLine("outBakeNormalRough    = vec4(_bakeTsN, _bakeRough)", stage);
            shadergen.emitLine("outBakeEmissiveOpac   = vec4(_bakeEm, _bakeOp)", stage);
            shadergen.emitLine("outBakeTransCoatFuzz  = vec4(_bakeTrans, _bakeCoatR, _bakeFuzz, _bakeCoatW)", stage);
            shadergen.emitLine("vec4 " + node.getOutput()->getVariable() + " = vec4(_bakeAlbedo, _bakeOp)", stage);
        }
    }
};

class UsdVkGBufferShaderGenerator : public mx::VkShaderGenerator {
public:
    explicit UsdVkGBufferShaderGenerator(mx::TypeSystemPtr typeSystem, bool uvBakeMode = false)
        : mx::VkShaderGenerator(std::move(typeSystem)), m_uvBakeMode(uvBakeMode) {
        registerImplementation("IM_usd_vk_gbuffer_pack_genglsl", UsdVkGBufferPackNodeImpl::create);
        registerImplementation("IM_usd_vk_uvbake_pack_genglsl", UsdVkUvBakePackNodeImpl::create);
    }

    static mx::ShaderGeneratorPtr create(mx::TypeSystemPtr typeSystem = nullptr, bool uvBakeMode = false) {
        return std::make_shared<UsdVkGBufferShaderGenerator>(
            typeSystem ? std::move(typeSystem) : mx::TypeSystem::create(), uvBakeMode);
    }

    const std::string& getVersion() const override {
        static const std::string kVersion = "460";
        return kVersion;
    }

protected:
    bool m_uvBakeMode = false;

    void emitUvBakePixelStage(const mx::ShaderGraph& graph, mx::GenContext& context, mx::ShaderStage& stage) const {
        mx::HwResourceBindingContextPtr resourceBindingCtx = getResourceBindingContext(context);
        if (resourceBindingCtx) {
            resourceBindingCtx->initialize();
        }

        emitString("#version 460\n\n"
                   "layout(location = 0) in vec2 inUV;\n"
                   "layout(location = 0) out vec4 outBakeAlbedoMetal;\n"
                   "layout(location = 1) out vec4 outBakeNormalRough;\n"
                   "layout(location = 2) out vec4 outBakeEmissiveOpac;\n"
                   "layout(location = 3) out vec4 outBakeTransCoatFuzz;\n\n"
                   "vec3 _usdVkSanitizeColor(vec3 c) {\n"
                   "    bvec3 n = isnan(c);\n"
                   "    bvec3 inf = isinf(c);\n"
                   "    bvec3 bad = bvec3(n.x || inf.x, n.y || inf.y, n.z || inf.z);\n"
                   "    c = mix(c, vec3(0.0), bad);\n"
                   "    return max(c, vec3(0.0));\n"
                   "}\n\n",
                   stage);

        emitTypeDefinitions(context, stage);
        emitConstants(context, stage);

        std::unordered_set<std::string> emittedNames;
        auto mapBakeUniform = [](const std::string& var) -> std::string {
            if (var == mx::HW::WORLD_MATRIX || var == mx::HW::T_WORLD_MATRIX || var == mx::HW::WORLD_INVERSE_MATRIX ||
                var == mx::HW::T_WORLD_INVERSE_MATRIX || var == mx::HW::WORLD_TRANSPOSE_MATRIX ||
                var == mx::HW::T_WORLD_TRANSPOSE_MATRIX || var == mx::HW::WORLD_INVERSE_TRANSPOSE_MATRIX ||
                var == mx::HW::T_WORLD_INVERSE_TRANSPOSE_MATRIX || var == mx::HW::VIEW_MATRIX ||
                var == mx::HW::T_VIEW_MATRIX || var == mx::HW::WORLD_VIEW_MATRIX ||
                var == mx::HW::T_WORLD_VIEW_MATRIX || var == mx::HW::VIEW_INVERSE_MATRIX ||
                var == mx::HW::T_VIEW_INVERSE_MATRIX || var == mx::HW::VIEW_TRANSPOSE_MATRIX ||
                var == mx::HW::T_VIEW_TRANSPOSE_MATRIX || var == mx::HW::VIEW_INVERSE_TRANSPOSE_MATRIX ||
                var == mx::HW::T_VIEW_INVERSE_TRANSPOSE_MATRIX || var == mx::HW::PROJ_MATRIX ||
                var == mx::HW::T_PROJ_MATRIX || var == mx::HW::PROJ_INVERSE_MATRIX ||
                var == mx::HW::T_PROJ_INVERSE_MATRIX || var == mx::HW::PROJ_TRANSPOSE_MATRIX ||
                var == mx::HW::T_PROJ_TRANSPOSE_MATRIX || var == mx::HW::PROJ_INVERSE_TRANSPOSE_MATRIX ||
                var == mx::HW::T_PROJ_INVERSE_TRANSPOSE_MATRIX || var == mx::HW::VIEW_PROJECTION_MATRIX ||
                var == mx::HW::T_VIEW_PROJECTION_MATRIX || var == mx::HW::WORLD_VIEW_PROJECTION_MATRIX ||
                var == mx::HW::T_WORLD_VIEW_PROJECTION_MATRIX) {
                return "mat4(1.0)";
            }
            if (var == mx::HW::VIEW_POSITION || var == mx::HW::T_VIEW_POSITION) {
                return "vec3(0.0, 0.0, 2.0)";
            }
            if (var == mx::HW::VIEW_DIRECTION || var == mx::HW::T_VIEW_DIRECTION) {
                return "vec3(0.0, 0.0, -1.0)";
            }
            if (var == mx::HW::TIME || var == mx::HW::T_TIME || var == mx::HW::FRAME || var == mx::HW::T_FRAME) {
                return "0.0";
            }
            if (var == mx::HW::ALPHA_THRESHOLD || var == mx::HW::T_ALPHA_THRESHOLD) {
                return "0.25";
            }
            return {};
        };

        for (const auto& [blockKey, blockPtr] : stage.getUniformBlocks()) {
            if (!blockPtr || blockPtr->empty() || blockPtr->getName() == mx::HW::LIGHT_DATA) {
                continue;
            }
            for (const mx::ShaderPort* port : blockPtr->getVariableOrder()) {
                if (!port) {
                    continue;
                }
                const std::string& varName = port->getVariable();
                if (!emittedNames.insert(varName).second) {
                    continue;
                }
                if (port->getType() == mx::Type::FILENAME) {
                    // UV-bake expects pure procedural graphs; external sampler graphs fail cleanly -> CPU fallback
                    emitLine("layout(set = 0, binding = 0) uniform sampler2D " + varName, stage);
                    continue;
                }
                if (const std::string mapped = mapBakeUniform(varName); !mapped.empty()) {
                    std::string defLine = "#define ";
                    defLine.append(varName).append(" ").append(mapped);
                    emitLine(defLine, stage, false);
                    continue;
                }
                const std::string typeName = _syntax->getTypeName(port->getType());
                const std::string valStr = port->getValue()
                                               ? _syntax->getValue(port->getType(), *port->getValue(), true)
                                               : _syntax->getDefaultValue(port->getType(), true);
                std::string constLine = "const ";
                constLine.append(typeName).append(" ").append(varName).append(" = ").append(valStr);
                emitLine(constLine, stage);
            }
        }
        emitLineBreak(stage);

        const mx::VariableBlock& vertexData = stage.getInputBlock(mx::HW::VERTEX_DATA);
        if (!vertexData.empty()) {
            emitLine("struct " + vertexData.getName(), stage, false);
            emitScopeBegin(stage);
            emitVariableDeclarations(vertexData, mx::EMPTY_STRING, mx::Syntax::SEMICOLON, context, stage, false);
            emitScopeEnd(stage, true);
            emitLine(vertexData.getName() + " " + vertexData.getInstance(), stage);
            emitLineBreak(stage);
        }

        emitLibraryInclude("stdlib/genglsl/lib/mx_math.glsl", context, stage);
        emitLineBreak(stage);
        if (context.getOptions().fileTextureVerticalFlip) {
            _tokenSubstitutions[mx::ShaderGenerator::T_FILE_TRANSFORM_UV] = "mx_transform_uv_vflip.glsl";
        } else {
            _tokenSubstitutions[mx::ShaderGenerator::T_FILE_TRANSFORM_UV] = "mx_transform_uv.glsl";
        }
        emitFunctionDefinitions(graph, context, stage);

        setFunctionName("main", stage);
        emitLine("void main()", stage, false);
        emitFunctionBodyBegin(graph, context, stage);
        emitString("    vec3 bakePos = vec3(inUV * 2.0 - 1.0, 0.0);\n"
                   "    vec3 bakeN   = vec3(0.0, 0.0, 1.0);\n"
                   "    vec3 bakeT   = vec3(1.0, 0.0, 0.0);\n"
                   "    vec3 bakeB   = vec3(0.0, 1.0, 0.0);\n",
                   stage);

        if (!vertexData.empty()) {
            const std::string prefix = vertexData.getInstance() + ".";
            for (size_t i = 0; i < vertexData.size(); ++i) {
                const mx::ShaderPort* port = vertexData[i];
                if (!port) {
                    continue;
                }
                const std::string& var = port->getVariable();
                const std::string key = (!var.empty() && var[0] == '$') ? var.substr(1) : var;
                const std::string typeName = _syntax->getTypeName(port->getType());
                std::string rhs;
                if (key == mx::HW::POSITION_OBJECT || key.rfind("position", 0) == 0) {
                    rhs = "bakePos";
                } else if (key == mx::HW::NORMAL_OBJECT || key.rfind("normal", 0) == 0) {
                    rhs = "bakeN";
                } else if (key.rfind("tangent", 0) == 0) {
                    rhs = "bakeT";
                } else if (key.rfind("bitangent", 0) == 0) {
                    rhs = "bakeB";
                } else if (key.rfind("texcoord", 0) == 0) {
                    rhs = (typeName == "vec3") ? "vec3(inUV, 0.0)" : "inUV";
                } else if (key.rfind("color", 0) == 0) {
                    rhs = (typeName == "vec4") ? "vec4(1.0)" : ((typeName == "vec3") ? "vec3(1.0)" : "1.0");
                } else {
                    rhs = _syntax->getDefaultValue(port->getType(), true);
                }
                std::string assignLine = prefix;
                assignLine.append(var).append(" = ").append(rhs);
                emitLine(assignLine, stage);
            }
        }

        emitFunctionCalls(graph, context, stage);
        emitFunctionBodyEnd(graph, context, stage);
    }

    void emitPixelStage(const mx::ShaderGraph& graph, mx::GenContext& context, mx::ShaderStage& stage) const override {
        if (m_uvBakeMode) {
            emitUvBakePixelStage(graph, context, stage);
            return;
        }
        mx::HwResourceBindingContextPtr resourceBindingCtx = getResourceBindingContext(context);
        if (resourceBindingCtx) {
            resourceBindingCtx->initialize();
        }

        // 1. Vulkan 1.3 / GLSL 460 directives & engine G-Buffer interface (aligned 1:1 with LumenGIPipeline Set 0)
        emitString("#version 460\n"
                   "#extension GL_EXT_nonuniform_qualifier : require\n"
                   "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n\n",
                   stage);

        emitString(R"GLSL(// Auto-generated MaterialX v1.39.6 Specialized G-Buffer MRT Fragment Shader
const int _USD_VK_MAX_BINDLESS_TEXTURES = 8192;
const int _USD_VK_UDIM_SLOT_FLAG        = 0x40000000;
const int _USD_VK_UDIM_SLOT_INDEX_MASK  = 0x3FFFFFFF;

struct GpuFrameUniforms {
    mat4  view;
    mat4  proj;
    mat4  invView;
    mat4  invProj;
    mat4  viewProj;
    mat4  prevViewProj;
    vec4  cameraPosTime;
    vec4  viewportParams;
    vec4  sceneCenterCell;
    vec4  giParams0;
    vec4  giParams1;
    uvec4 counts;
    uvec4 flags;
    vec4  jitterParams;
};

struct GpuInstanceData {
    mat4  model;
    mat4  prevModel;
    uvec4 meta;
    uvec4 prevVertMeta;
};

struct GpuUdimTableEntry {
    int tileSlots[120];
    int fallbackSlot;
    int pad0;
    int pad1;
    int pad2;
};

struct GpuOpenPBRMaterial {
    vec4  baseColorWeight;
    vec4  baseRoughMetalSpecWeightIor;
    vec4  specularColorRoughness;
    vec4  specularAnisoTransWeightDepth;
    vec4  transmissionColorOpacity;
    vec4  coatColorWeight;
    vec4  coatRoughIorDarkAniso;
    vec4  fuzzColorWeight;
    vec4  fuzzRoughThinFilm;
    vec4  emissionColorLuminance;
    vec4  geometryParams;
    vec4  subsurfaceColorPad;
    ivec4 texIndices0;
    ivec4 texIndices1;
    uvec4 flags;
    vec4  transmissionScatterAniso;
    vec4  subsurfaceRadiusDispersion;
    vec4  dispersionCoatRotFabric;
    ivec4 texIndices2;
};

layout(location = 0) in vec3 inWorldPos;
layout(location = 1) in vec3 inWorldNormal;
layout(location = 2) in vec4 inWorldTangent;
layout(location = 3) in vec2 inUV;
layout(location = 4) in vec3 inVertColor;
layout(location = 5) in vec4 inCurrClip;
layout(location = 6) in vec4 inPrevClip;
layout(location = 7) in flat uint inMaterialId;
layout(location = 8) in flat float inDetSign;
layout(location = 9) in vec3 inObjectPos;
layout(location = 10) in vec3 inObjectNormal;
layout(location = 11) in flat uint inInstanceId;
layout(location = 12) in flat uint inTriBase;

layout(set = 0, binding = 0) uniform FrameUBO {
    GpuFrameUniforms ubo;
};

layout(std430, set = 0, binding = 1) readonly buffer MaterialBuffer {
    GpuOpenPBRMaterial materials[];
};

layout(std430, set = 0, binding = 3) readonly buffer InstanceBuffer {
    GpuInstanceData instances[];
};

layout(set = 0, binding = 5) uniform sampler2D bindlessTextures[];

layout(std430, set = 0, binding = 6) readonly buffer UdimTableBuffer {
    GpuUdimTableEntry udimSets[];
};

layout(location = 0) out vec4 outWorldPosDepth;
layout(location = 1) out vec4 outNormalRough;
layout(location = 2) out vec4 outAlbedoMetal;
layout(location = 3) out vec4 outEmissiveMatId;
layout(location = 4) out vec4 outMotionGeoNorm;
layout(location = 5) out uvec2 outObjectId;

mat4 _usdVkWorldMatrix = mat4(1.0);
mat4 _usdVkWorldInvMatrix = mat4(1.0);

int _usdVkResolveTextureSlot(int slotOrUdim, vec2 uv, int defaultSlot) {
    if (slotOrUdim < 0) {
        return defaultSlot;
    }
    if ((slotOrUdim & _USD_VK_UDIM_SLOT_FLAG) == 0) {
        return (slotOrUdim < _USD_VK_MAX_BINDLESS_TEXTURES) ? slotOrUdim : defaultSlot;
    }
    uint setIdx = uint(slotOrUdim & _USD_VK_UDIM_SLOT_INDEX_MASK);
    if (setIdx >= uint(udimSets.length())) {
        return defaultSlot;
    }
    int uTile = int(floor(uv.x));
    int vTile = int(floor(uv.y));
    int tileSlot = -1;
    if (uTile >= 0 && uTile < 10 && vTile >= 0 && vTile < 12) {
        tileSlot = udimSets[setIdx].tileSlots[vTile * 10 + uTile];
    }
    if (tileSlot < 0) {
        tileSlot = udimSets[setIdx].fallbackSlot;
    }
    return (tileSlot >= 0 && tileSlot < _USD_VK_MAX_BINDLESS_TEXTURES) ? tileSlot : defaultSlot;
}

vec3 _usdVkSanitizeColor(vec3 c) {
    bvec3 n = isnan(c);
    bvec3 inf = isinf(c);
    bvec3 bad = bvec3(n.x || inf.x, n.y || inf.y, n.z || inf.z);
    c = mix(c, vec3(0.0), bad);
    return max(c, vec3(0.0));
}

vec2 _usdVkOctEncodeNormal(vec3 n) {
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    if (n.z < 0.0) {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return n.xy;
}

void _usdVkBuildONB(vec3 N, out vec3 T, out vec3 B) {
    float s = (N.z >= 0.0) ? 1.0 : -1.0;
    float a = -1.0 / (s + N.z);
    float b = N.x * N.y * a;
    T = vec3(1.0 + s * N.x * N.x * a, s * b, -s * N.x);
    B = vec3(b, s + N.y * N.y * a, -N.y);
}

)GLSL",
                   stage);

        // 2. MaterialX type definitions & constants
        emitTypeDefinitions(context, stage);
        emitConstants(context, stage);

        // 3. Adapt MaterialX Private/Public Uniforms cleanly onto our Set 0 layout (zero binding collisions!)
        struct SamplerSlotMapping {
            std::string slotVarName;
            std::string materialSlotExpr;
        };
        std::vector<SamplerSlotMapping> samplerSlots;
        std::unordered_set<std::string> emittedNames;

        auto inferBindlessSlotExpr = [](const mx::ShaderPort* port) -> std::string {
            const std::string p = port->getName() + "|" + port->getPath() + "|" + port->getVariable();
            std::string low = p;
            std::transform(low.begin(), low.end(), low.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (low.find("normal") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices0.w, inUV, 1)";
            }
            if (low.find("metal") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices0.y, inUV, 0)";
            }
            if (low.find("coat") != std::string::npos && low.find("rough") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices1.y, inUV, 0)";
            }
            if (low.find("rough") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices0.z, inUV, 0)";
            }
            if (low.find("emiss") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices1.x, inUV, 0)";
            }
            if (low.find("trans") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices1.z, inUV, 0)";
            }
            if (low.find("opac") != std::string::npos || low.find("alpha") != std::string::npos) {
                return "_usdVkResolveTextureSlot(mat.texIndices1.w, inUV, 0)";
            }
            return "_usdVkResolveTextureSlot(mat.texIndices0.x, inUV, 0)";
        };

        auto mapKnownPrivateUniform = [](const std::string& var) -> std::string {
            if (var == mx::HW::WORLD_MATRIX || var == mx::HW::T_WORLD_MATRIX) {
                return "_usdVkWorldMatrix";
            }
            if (var == mx::HW::WORLD_INVERSE_MATRIX || var == mx::HW::T_WORLD_INVERSE_MATRIX) {
                return "_usdVkWorldInvMatrix";
            }
            if (var == mx::HW::WORLD_TRANSPOSE_MATRIX || var == mx::HW::T_WORLD_TRANSPOSE_MATRIX) {
                return "transpose(_usdVkWorldMatrix)";
            }
            if (var == mx::HW::WORLD_INVERSE_TRANSPOSE_MATRIX || var == mx::HW::T_WORLD_INVERSE_TRANSPOSE_MATRIX) {
                return "transpose(_usdVkWorldInvMatrix)";
            }
            if (var == mx::HW::VIEW_MATRIX || var == mx::HW::T_VIEW_MATRIX) {
                return "ubo.view";
            }
            if (var == mx::HW::WORLD_VIEW_MATRIX || var == mx::HW::T_WORLD_VIEW_MATRIX) {
                return "(ubo.view * _usdVkWorldMatrix)";
            }
            if (var == mx::HW::VIEW_INVERSE_MATRIX || var == mx::HW::T_VIEW_INVERSE_MATRIX) {
                return "ubo.invView";
            }
            if (var == mx::HW::VIEW_TRANSPOSE_MATRIX || var == mx::HW::T_VIEW_TRANSPOSE_MATRIX) {
                return "transpose(ubo.view)";
            }
            if (var == mx::HW::VIEW_INVERSE_TRANSPOSE_MATRIX || var == mx::HW::T_VIEW_INVERSE_TRANSPOSE_MATRIX) {
                return "transpose(ubo.invView)";
            }
            if (var == mx::HW::PROJ_MATRIX || var == mx::HW::T_PROJ_MATRIX) {
                return "ubo.proj";
            }
            if (var == mx::HW::PROJ_INVERSE_MATRIX || var == mx::HW::T_PROJ_INVERSE_MATRIX) {
                return "ubo.invProj";
            }
            if (var == mx::HW::PROJ_TRANSPOSE_MATRIX || var == mx::HW::T_PROJ_TRANSPOSE_MATRIX) {
                return "transpose(ubo.proj)";
            }
            if (var == mx::HW::PROJ_INVERSE_TRANSPOSE_MATRIX || var == mx::HW::T_PROJ_INVERSE_TRANSPOSE_MATRIX) {
                return "transpose(ubo.invProj)";
            }
            if (var == mx::HW::VIEW_PROJECTION_MATRIX || var == mx::HW::T_VIEW_PROJECTION_MATRIX) {
                return "ubo.viewProj";
            }
            if (var == mx::HW::WORLD_VIEW_PROJECTION_MATRIX || var == mx::HW::T_WORLD_VIEW_PROJECTION_MATRIX) {
                return "(ubo.viewProj * _usdVkWorldMatrix)";
            }
            if (var == mx::HW::VIEW_POSITION || var == mx::HW::T_VIEW_POSITION) {
                return "(ubo.cameraPosTime.xyz)";
            }
            if (var == mx::HW::VIEW_DIRECTION || var == mx::HW::T_VIEW_DIRECTION) {
                return "normalize(inWorldPos - ubo.cameraPosTime.xyz)";
            }
            if (var == mx::HW::TIME || var == mx::HW::T_TIME) {
                return "(ubo.cameraPosTime.w)";
            }
            if (var == mx::HW::FRAME || var == mx::HW::T_FRAME) {
                return "float(ubo.counts.w)";
            }
            if (var == mx::HW::ALPHA_THRESHOLD || var == mx::HW::T_ALPHA_THRESHOLD) {
                return "((mat.subsurfaceColorPad.a > 1e-4) ? mat.subsurfaceColorPad.a : 0.25)";
            }
            return {};
        };

        for (const auto& [blockKey, blockPtr] : stage.getUniformBlocks()) {
            if (!blockPtr || blockPtr->empty() || blockPtr->getName() == mx::HW::LIGHT_DATA) {
                continue;
            }
            for (const mx::ShaderPort* port : blockPtr->getVariableOrder()) {
                if (!port) {
                    continue;
                }
                const std::string& varName = port->getVariable();
                if (!emittedNames.insert(varName).second) {
                    continue;
                }
                if (port->getType() == mx::Type::FILENAME) {
                    const std::string slotVar = "_usdVkTexSlot_" + std::to_string(samplerSlots.size());
                    std::string declLine = "int ";
                    declLine += slotVar;
                    declLine += " = 0";
                    emitLine(declLine, stage);
                    std::string macroLine = "#define ";
                    macroLine += varName;
                    macroLine += " bindlessTextures[nonuniformEXT(";
                    macroLine += slotVar;
                    macroLine += ")]";
                    emitLine(macroLine, stage, false);
                    samplerSlots.push_back({slotVar, inferBindlessSlotExpr(port)});
                    continue;
                }
                if (const std::string mapped = mapKnownPrivateUniform(varName); !mapped.empty()) {
                    std::string macroLine = "#define ";
                    macroLine += varName;
                    macroLine += ' ';
                    macroLine += mapped;
                    emitLine(macroLine, stage, false);
                    continue;
                }
                const std::string typeName = _syntax->getTypeName(port->getType());
                const std::string valStr = port->getValue()
                                               ? _syntax->getValue(port->getType(), *port->getValue(), true)
                                               : _syntax->getDefaultValue(port->getType(), true);
                std::string constLine = "const ";
                constLine += typeName;
                constLine += ' ';
                constLine += varName;
                constLine += " = ";
                constLine += valStr;
                emitLine(constLine, stage);
            }
        }
        emitLineBreak(stage);

        // 4. File-scope MaterialX VertexData bridge populated in main() from gbuffer.vert inputs
        const mx::VariableBlock& vertexData = stage.getInputBlock(mx::HW::VERTEX_DATA);
        if (!vertexData.empty()) {
            emitLine("struct " + vertexData.getName(), stage, false);
            emitScopeBegin(stage);
            emitVariableDeclarations(vertexData, mx::EMPTY_STRING, mx::Syntax::SEMICOLON, context, stage, false);
            emitScopeEnd(stage, true);
            emitLine(vertexData.getName() + " " + vertexData.getInstance(), stage);
            emitLineBreak(stage);
        }

        // 5. MaterialX stdlib math + ALL procedural node function definitions
        emitLibraryInclude("stdlib/genglsl/lib/mx_math.glsl", context, stage);
        emitLineBreak(stage);

        if (context.getOptions().fileTextureVerticalFlip) {
            _tokenSubstitutions[mx::ShaderGenerator::T_FILE_TRANSFORM_UV] = "mx_transform_uv_vflip.glsl";
        } else {
            _tokenSubstitutions[mx::ShaderGenerator::T_FILE_TRANSFORM_UV] = "mx_transform_uv.glsl";
        }

        emitFunctionDefinitions(graph, context, stage);

        // 6. Specialized G-Buffer MRT main()
        setFunctionName("main", stage);
        emitLine("void main()", stage, false);
        emitFunctionBodyBegin(graph, context, stage);

        emitString(R"GLSL(    uint matCount = max(ubo.counts.y, 1u);
    uint matIdx   = min(inMaterialId, matCount - 1u);
    GpuOpenPBRMaterial mat = materials[matIdx];

    uint instCount = max(ubo.counts.z, 1u);
    uint instIdx   = min(inInstanceId, instCount - 1u);
    _usdVkWorldMatrix = instances[instIdx].model;
    float _usdVkDet4 = determinant(_usdVkWorldMatrix);
    _usdVkWorldInvMatrix = (abs(_usdVkDet4) > 1e-12) ? inverse(_usdVkWorldMatrix) : mat4(1.0);

    float nLen = length(inWorldNormal);
    vec3 geoN = (nLen > 1e-6) ? (inWorldNormal / nLen) : vec3(0.0, 1.0, 0.0);
    bool isFront = (inDetSign >= 0.0) ? gl_FrontFacing : !gl_FrontFacing;
    if (!isFront) {
        geoN = -geoN;
    }

    vec3 orthoT = inWorldTangent.xyz - geoN * dot(geoN, inWorldTangent.xyz);
    float orthoLen = length(orthoT);
    vec3 T;
    vec3 B;
    if (orthoLen > 1e-5) {
        T = orthoT / orthoLen;
        float handedness = ((inWorldTangent.w >= 0.0) ? 1.0 : -1.0) * inDetSign;
        B = normalize(cross(geoN, T) * handedness);
    } else {
        _usdVkBuildONB(geoN, T, B);
    }

    vec4 viewPos = ubo.view * vec4(inWorldPos, 1.0);
    float linearDepth = max(-viewPos.z, 1e-4);

    vec2 motion = vec2(0.0);
    if (inCurrClip.w > 1e-5 && inPrevClip.w > 1e-5) {
        vec2 currUV = (inCurrClip.xy / inCurrClip.w) * 0.5 + 0.5;
        vec2 prevUV = (inPrevClip.xy / inPrevClip.w) * 0.5 + 0.5;
        motion = currUV - prevUV;
    }
)GLSL",
                   stage);

        for (const auto& s : samplerSlots) {
            std::string assignLine = s.slotVarName;
            assignLine += " = ";
            assignLine += s.materialSlotExpr;
            emitLine(assignLine, stage);
        }

        if (!vertexData.empty()) {
            const std::string prefix = vertexData.getInstance() + ".";
            for (size_t i = 0; i < vertexData.size(); ++i) {
                const mx::ShaderPort* port = vertexData[i];
                if (!port) {
                    continue;
                }
                const std::string& var = port->getVariable();
                // MaterialX replaces "$positionObject"/"$texcoord" tokens AFTER emitPixelStage,
                // so strip any leading '$' when matching vertex bridge inputs.
                const std::string key = (!var.empty() && var[0] == '$') ? var.substr(1) : var;
                const std::string typeName = _syntax->getTypeName(port->getType());
                std::string rhs;
                if (key == mx::HW::POSITION_OBJECT) {
                    rhs = "inObjectPos";
                } else if (key.rfind("position", 0) == 0) {
                    rhs = "inWorldPos";
                } else if (key == mx::HW::NORMAL_OBJECT) {
                    rhs = "inObjectNormal";
                } else if (key.rfind("normal", 0) == 0) {
                    rhs = "geoN";
                } else if (key.rfind("tangent", 0) == 0) {
                    rhs = "T";
                } else if (key.rfind("bitangent", 0) == 0) {
                    rhs = "B";
                } else if (key.rfind("texcoord", 0) == 0) {
                    rhs = (typeName == "vec3") ? "vec3(inUV, 0.0)" : "inUV";
                } else if (key.rfind("color", 0) == 0) {
                    if (typeName == "vec4") {
                        rhs = "vec4(inVertColor, 1.0)";
                    } else if (typeName == "vec3") {
                        rhs = "inVertColor";
                    } else {
                        rhs = "inVertColor.r";
                    }
                } else {
                    rhs = _syntax->getDefaultValue(port->getType(), true);
                }
                std::string assignLine = prefix;
                assignLine += var;
                assignLine += " = ";
                assignLine += rhs;
                emitLine(assignLine, stage);
            }
        }

        // Emit all procedural MaterialX node calls + UsdVkGBufferPackNodeImpl MRT writes
        emitFunctionCalls(graph, context, stage);

        emitFunctionBodyEnd(graph, context, stage);
    }
};

// ============================================================================
// Deterministic CPU MaterialX Procedural DAG Evaluator (for bakeProceduralMaps)
// ============================================================================

inline uint32_t bakeHashU32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

inline uint32_t bakeHashInt3(int x, int y, int z) {
    return bakeHashU32(static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u +
                       static_cast<uint32_t>(z) * 2147483647u);
}

inline float bakeHashFloat01(int x, int y, int z) {
    return static_cast<float>(bakeHashInt3(x, y, z) & 0x00FFFFFFu) / 16777216.0f;
}

inline glm::vec3 bakeHashVec3(int x, int y, int z) {
    const uint32_t h0 = bakeHashInt3(x, y, z);
    const uint32_t h1 = bakeHashU32(h0 ^ 0x9e3779b9u);
    const uint32_t h2 = bakeHashU32(h1 ^ 0x85ebca6bu);
    return glm::vec3(static_cast<float>(h0 & 0x00FFFFFFu) / 16777216.0f,
                     static_cast<float>(h1 & 0x00FFFFFFu) / 16777216.0f,
                     static_cast<float>(h2 & 0x00FFFFFFu) / 16777216.0f);
}

inline float bakeFadeCurve(float t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

float bakePerlinNoise2D(glm::vec2 p) {
    const int x0 = static_cast<int>(std::floor(p.x));
    const int y0 = static_cast<int>(std::floor(p.y));
    const float fx = p.x - static_cast<float>(x0);
    const float fy = p.y - static_cast<float>(y0);
    const float u = bakeFadeCurve(fx);
    const float v = bakeFadeCurve(fy);

    auto grad2 = [](int ix, int iy, float dx, float dy) -> float {
        const float angle = bakeHashFloat01(ix, iy, 17) * glm::two_pi<float>();
        return std::cos(angle) * dx + std::sin(angle) * dy;
    };

    const float n00 = grad2(x0, y0, fx, fy);
    const float n10 = grad2(x0 + 1, y0, fx - 1.0f, fy);
    const float n01 = grad2(x0, y0 + 1, fx, fy - 1.0f);
    const float n11 = grad2(x0 + 1, y0 + 1, fx - 1.0f, fy - 1.0f);
    return glm::mix(glm::mix(n00, n10, u), glm::mix(n01, n11, u), v) * 1.41421356f;
}

float bakePerlinNoise3D(glm::vec3 p) {
    const int x0 = static_cast<int>(std::floor(p.x));
    const int y0 = static_cast<int>(std::floor(p.y));
    const int z0 = static_cast<int>(std::floor(p.z));
    const float fx = p.x - static_cast<float>(x0);
    const float fy = p.y - static_cast<float>(y0);
    const float fz = p.z - static_cast<float>(z0);

    const float u = bakeFadeCurve(fx);
    const float v = bakeFadeCurve(fy);
    const float w = bakeFadeCurve(fz);

    auto grad3 = [](int ix, int iy, int iz, float dx, float dy, float dz) -> float {
        glm::vec3 g = bakeHashVec3(ix, iy, iz) * 2.0f - glm::vec3(1.0f);
        const float len = glm::length(g);
        if (len > 1e-4f) {
            g /= len;
        }
        return g.x * dx + g.y * dy + g.z * dz;
    };

    const float c000 = grad3(x0, y0, z0, fx, fy, fz);
    const float c100 = grad3(x0 + 1, y0, z0, fx - 1.0f, fy, fz);
    const float c010 = grad3(x0, y0 + 1, z0, fx, fy - 1.0f, fz);
    const float c110 = grad3(x0 + 1, y0 + 1, z0, fx - 1.0f, fy - 1.0f, fz);
    const float c001 = grad3(x0, y0, z0 + 1, fx, fy, fz - 1.0f);
    const float c101 = grad3(x0 + 1, y0, z0 + 1, fx - 1.0f, fy, fz - 1.0f);
    const float c011 = grad3(x0, y0 + 1, z0 + 1, fx, fy - 1.0f, fz - 1.0f);
    const float c111 = grad3(x0 + 1, y0 + 1, z0 + 1, fx - 1.0f, fy - 1.0f, fz - 1.0f);

    const float y0v = glm::mix(glm::mix(c000, c100, u), glm::mix(c010, c110, u), v);
    const float y1v = glm::mix(glm::mix(c001, c101, u), glm::mix(c011, c111, u), v);
    return glm::mix(y0v, y1v, w) * 1.45f;
}

float bakeFractalNoise3D(glm::vec3 p, float amplitude, int octaves, float lacunarity, float diminish) {
    float sum = 0.0f;
    float amp = amplitude;
    glm::vec3 pos = p;
    const int n = std::clamp(octaves, 1, 8);
    for (int i = 0; i < n; ++i) {
        sum += amp * bakePerlinNoise3D(pos);
        pos *= lacunarity;
        amp *= diminish;
    }
    return sum;
}

float bakeWorleyNoise3D(glm::vec3 p, float jitter) {
    const int ix = static_cast<int>(std::floor(p.x));
    const int iy = static_cast<int>(std::floor(p.y));
    const int iz = static_cast<int>(std::floor(p.z));
    const float jit = std::clamp(jitter, 0.0f, 1.0f);

    float minDist2 = 10.0f;
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int cx = ix + dx;
                const int cy = iy + dy;
                const int cz = iz + dz;
                const glm::vec3 rnd = bakeHashVec3(cx, cy, cz);
                const glm::vec3 pt = glm::vec3(static_cast<float>(cx), static_cast<float>(cy), static_cast<float>(cz)) +
                                     glm::vec3(0.5f) + (rnd - glm::vec3(0.5f)) * jit;
                const glm::vec3 d = pt - p;
                minDist2 = std::min(minDist2, glm::dot(d, d));
            }
        }
    }
    return std::sqrt(minDist2);
}

struct BakeEvalValue {
    glm::vec4 v{0.0f};
    int comps = 1;
};

struct BakeEvalContext {
    glm::vec2 uv{0.0f};
    glm::vec3 objPos{0.0f};
};

BakeEvalValue parseBakeInputValue(const mx::InputPtr& inp) {
    BakeEvalValue out{};
    if (!inp) {
        return out;
    }
    mx::ValuePtr val = inp->getValue();
    if (!val) {
        return out;
    }
    if (val->isA<float>()) {
        const float f = val->asA<float>();
        out.v = glm::vec4(f);
        out.comps = 1;
    } else if (val->isA<int>()) {
        const float f = static_cast<float>(val->asA<int>());
        out.v = glm::vec4(f);
        out.comps = 1;
    } else if (val->isA<mx::Vector2>()) {
        const mx::Vector2 v2 = val->asA<mx::Vector2>();
        out.v = glm::vec4(v2[0], v2[1], 0.0f, 0.0f);
        out.comps = 2;
    } else if (val->isA<mx::Vector3>()) {
        const mx::Vector3 v3 = val->asA<mx::Vector3>();
        out.v = glm::vec4(v3[0], v3[1], v3[2], 1.0f);
        out.comps = 3;
    } else if (val->isA<mx::Color3>()) {
        const mx::Color3 c3 = val->asA<mx::Color3>();
        out.v = glm::vec4(c3[0], c3[1], c3[2], 1.0f);
        out.comps = 3;
    } else if (val->isA<mx::Color4>()) {
        const mx::Color4 c4 = val->asA<mx::Color4>();
        out.v = glm::vec4(c4[0], c4[1], c4[2], c4[3]);
        out.comps = 4;
    }
    return out;
}

BakeEvalValue evalBakeNode(const mx::NodePtr& node, const std::string& outputName, const BakeEvalContext& ctx,
                           int depth = 0);

BakeEvalValue evalBakeInput(const mx::NodePtr& node, const char* inputName, const BakeEvalValue& fallback,
                            const BakeEvalContext& ctx, int depth) {
    if (!node || depth > 24) {
        return fallback;
    }
    mx::InputPtr inp = node->getInput(inputName);
    if (!inp) {
        return fallback;
    }
    if (mx::NodePtr up = inp->getConnectedNode()) {
        return evalBakeNode(up, inp->getOutputString(), ctx, depth + 1);
    }
    if (inp->hasNodeGraphString()) {
        if (mx::OutputPtr ngOut = inp->getConnectedOutput()) {
            if (mx::NodePtr up = ngOut->getConnectedNode()) {
                return evalBakeNode(up, ngOut->getOutputString(), ctx, depth + 1);
            }
        }
    }
    if (inp->getValue()) {
        return parseBakeInputValue(inp);
    }
    return fallback;
}

BakeEvalValue evalBakeNode(const mx::NodePtr& node, const std::string& outputName, const BakeEvalContext& ctx,
                           int depth) {
    BakeEvalValue res{};
    if (!node || depth > 24) {
        return res;
    }

    const std::string& cat = node->getCategory();
    const BakeEvalValue zero{glm::vec4(0.0f), 1};
    const BakeEvalValue one{glm::vec4(1.0f), 1};

    if (cat == "texcoord") {
        res.v = glm::vec4(ctx.uv.x, ctx.uv.y, 0.0f, 0.0f);
        res.comps = 2;
        return res;
    }
    if (cat == "position") {
        res.v = glm::vec4(ctx.objPos, 1.0f);
        res.comps = 3;
        return res;
    }
    if (cat == "constant") {
        return evalBakeInput(node, "value", zero, ctx, depth);
    }
    if (cat == "multiply") {
        auto a = evalBakeInput(node, "in1", one, ctx, depth);
        auto b = evalBakeInput(node, "in2", one, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        res.v = (b.comps == 1) ? (a.v * b.v.x) : (a.comps == 1) ? (a.v.x * b.v) : (a.v * b.v);
        return res;
    }
    if (cat == "add") {
        auto a = evalBakeInput(node, "in1", zero, ctx, depth);
        auto b = evalBakeInput(node, "in2", zero, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        res.v = (b.comps == 1) ? (a.v + glm::vec4(b.v.x)) : (a.comps == 1) ? (glm::vec4(a.v.x) + b.v) : (a.v + b.v);
        return res;
    }
    if (cat == "subtract") {
        auto a = evalBakeInput(node, "in1", zero, ctx, depth);
        auto b = evalBakeInput(node, "in2", zero, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        res.v = a.v - b.v;
        return res;
    }
    if (cat == "divide") {
        auto a = evalBakeInput(node, "in1", zero, ctx, depth);
        auto b = evalBakeInput(node, "in2", one, ctx, depth);
        res.comps = std::max(a.comps, b.comps);
        for (int i = 0; i < 4; ++i) {
            const float denom = (b.comps == 1) ? b.v.x : b.v[i];
            res.v[i] = (std::abs(denom) > 1e-6f) ? (a.v[i] / denom) : 0.0f;
        }
        return res;
    }
    if (cat == "floor") {
        auto a = evalBakeInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::floor(a.v);
        return res;
    }
    if (cat == "ceil") {
        auto a = evalBakeInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::ceil(a.v);
        return res;
    }
    if (cat == "fract") {
        auto a = evalBakeInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::fract(a.v);
        return res;
    }
    if (cat == "absval") {
        auto a = evalBakeInput(node, "in", zero, ctx, depth);
        res.comps = a.comps;
        res.v = glm::abs(a.v);
        return res;
    }
    if (cat == "modulo") {
        auto a = evalBakeInput(node, "in1", zero, ctx, depth);
        auto b = evalBakeInput(node, "in2", one, ctx, depth);
        res.comps = a.comps;
        for (int i = 0; i < 4; ++i) {
            const float m = std::max((b.comps == 1) ? b.v.x : b.v[i], 1e-6f);
            float r = std::fmod(a.v[i], m);
            if (r < 0.0f) {
                r += m;
            }
            res.v[i] = r;
        }
        return res;
    }
    if (cat == "separate2" || cat == "separate3" || cat == "separate4") {
        auto a = evalBakeInput(node, "in", zero, ctx, depth);
        float c = a.v.x;
        if (outputName == "outy" || outputName == "outg") {
            c = a.v.y;
        } else if (outputName == "outz" || outputName == "outb") {
            c = a.v.z;
        } else if (outputName == "outw" || outputName == "outa") {
            c = a.v.w;
        }
        res.v = glm::vec4(c);
        res.comps = 1;
        return res;
    }
    if (cat == "mix") {
        auto fg = evalBakeInput(node, "fg", one, ctx, depth);
        auto bg = evalBakeInput(node, "bg", zero, ctx, depth);
        auto m = evalBakeInput(node, "mix", zero, ctx, depth);
        const float t = std::clamp(m.v.x, 0.0f, 1.0f);
        res.comps = std::max(fg.comps, bg.comps);
        res.v = glm::mix(bg.v, fg.v, t);
        return res;
    }
    if (cat == "remap") {
        auto inV = evalBakeInput(node, "in", zero, ctx, depth);
        auto inLow = evalBakeInput(node, "inlow", zero, ctx, depth);
        auto inHigh = evalBakeInput(node, "inhigh", one, ctx, depth);
        auto outLow = evalBakeInput(node, "outlow", zero, ctx, depth);
        auto outHi = evalBakeInput(node, "outhigh", one, ctx, depth);
        res.comps = inV.comps;
        for (int i = 0; i < 4; ++i) {
            const float denom = std::max(std::abs(inHigh.v[i] - inLow.v[i]), 1e-6f);
            const float sign = (inHigh.v[i] >= inLow.v[i]) ? 1.0f : -1.0f;
            const float t = (inV.v[i] - inLow.v[i]) / (sign * denom);
            res.v[i] = glm::mix(outLow.v[i], outHi.v[i], t);
        }
        return res;
    }
    if (cat == "smoothstep") {
        auto inV = evalBakeInput(node, "in", zero, ctx, depth);
        auto lo = evalBakeInput(node, "low", zero, ctx, depth);
        auto hi = evalBakeInput(node, "high", one, ctx, depth);
        res.comps = inV.comps;
        for (int i = 0; i < 4; ++i) {
            const float denom = std::max(hi.v[i] - lo.v[i], 1e-6f);
            const float t = std::clamp((inV.v[i] - lo.v[i]) / denom, 0.0f, 1.0f);
            res.v[i] = t * t * (3.0f - 2.0f * t);
        }
        return res;
    }
    if (cat == "clamp") {
        auto inV = evalBakeInput(node, "in", zero, ctx, depth);
        auto lo = evalBakeInput(node, "low", zero, ctx, depth);
        auto hi = evalBakeInput(node, "high", one, ctx, depth);
        res.comps = inV.comps;
        res.v = glm::clamp(inV.v, lo.v, hi.v);
        return res;
    }
    if (cat == "noise2d") {
        auto amp = evalBakeInput(node, "amplitude", one, ctx, depth);
        auto pivot = evalBakeInput(node, "pivot", zero, ctx, depth);
        BakeEvalValue defUv{glm::vec4(ctx.uv.x, ctx.uv.y, 0.0f, 0.0f), 2};
        auto tc = evalBakeInput(node, "texcoord", defUv, ctx, depth);
        const float n = bakePerlinNoise2D(glm::vec2(tc.v.x, tc.v.y)) * amp.v.x + pivot.v.x;
        res.v = glm::vec4(n);
        res.comps = 1;
        return res;
    }
    if (cat == "noise3d") {
        auto amp = evalBakeInput(node, "amplitude", one, ctx, depth);
        auto pivot = evalBakeInput(node, "pivot", zero, ctx, depth);
        BakeEvalValue defPos{glm::vec4(ctx.objPos, 1.0f), 3};
        auto pos = evalBakeInput(node, "position", defPos, ctx, depth);
        const float n = bakePerlinNoise3D(glm::vec3(pos.v)) * amp.v.x + pivot.v.x;
        res.v = glm::vec4(n);
        res.comps = 1;
        return res;
    }
    if (cat == "fractal3d") {
        auto amp = evalBakeInput(node, "amplitude", one, ctx, depth);
        BakeEvalValue defOct{glm::vec4(3.0f), 1};
        BakeEvalValue defLac{glm::vec4(2.0f), 1};
        BakeEvalValue defDim{glm::vec4(0.5f), 1};
        auto oct = evalBakeInput(node, "octaves", defOct, ctx, depth);
        auto lac = evalBakeInput(node, "lacunarity", defLac, ctx, depth);
        auto dim = evalBakeInput(node, "diminish", defDim, ctx, depth);
        BakeEvalValue defPos{glm::vec4(ctx.objPos, 1.0f), 3};
        auto pos = evalBakeInput(node, "position", defPos, ctx, depth);
        const float f =
            bakeFractalNoise3D(glm::vec3(pos.v), amp.v.x, static_cast<int>(std::round(oct.v.x)), lac.v.x, dim.v.x);
        res.v = glm::vec4(f);
        res.comps = 1;
        return res;
    }
    if (cat == "worleynoise3d") {
        BakeEvalValue defJit{glm::vec4(1.0f), 1};
        auto jit = evalBakeInput(node, "jitter", defJit, ctx, depth);
        BakeEvalValue defPos{glm::vec4(ctx.objPos, 1.0f), 3};
        auto pos = evalBakeInput(node, "position", defPos, ctx, depth);
        const float w = bakeWorleyNoise3D(glm::vec3(pos.v), jit.v.x);
        res.v = glm::vec4(w);
        res.comps = 1;
        return res;
    }
    if (cat == "heighttonormal") {
        auto scaleVal = evalBakeInput(node, "scale", one, ctx, depth);
        const float eps = 1.0f / 256.0f;
        auto spherePosFromUv = [](const glm::vec2& uv) -> glm::vec3 {
            const float theta = uv.x * glm::two_pi<float>();
            const float phi = std::clamp(uv.y, 0.0f, 1.0f) * glm::pi<float>();
            return glm::vec3(std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta)) * 0.45f;
        };
        BakeEvalContext cxP = ctx;
        cxP.uv.x += eps;
        cxP.objPos = spherePosFromUv(cxP.uv);
        BakeEvalContext cxM = ctx;
        cxM.uv.x -= eps;
        cxM.objPos = spherePosFromUv(cxM.uv);
        BakeEvalContext cyP = ctx;
        cyP.uv.y += eps;
        cyP.objPos = spherePosFromUv(cyP.uv);
        BakeEvalContext cyM = ctx;
        cyM.uv.y -= eps;
        cyM.objPos = spherePosFromUv(cyM.uv);
        const float hXP = evalBakeInput(node, "in", zero, cxP, depth).v.x;
        const float hXM = evalBakeInput(node, "in", zero, cxM, depth).v.x;
        const float hYP = evalBakeInput(node, "in", zero, cyP, depth).v.x;
        const float hYM = evalBakeInput(node, "in", zero, cyM, depth).v.x;
        const float dhdx = (hXP - hXM) * 0.5f * scaleVal.v.x * 18.0f;
        const float dhdy = (hYP - hYM) * 0.5f * scaleVal.v.x * 18.0f;
        const glm::vec3 n = glm::normalize(glm::vec3(-dhdx, -dhdy, 1.0f));
        res.v = glm::vec4(n * 0.5f + glm::vec3(0.5f), 1.0f);
        res.comps = 3;
        return res;
    }
    if (cat == "normalmap") {
        auto tsNorm = evalBakeInput(node, "in", BakeEvalValue{glm::vec4(0.5f, 0.5f, 1.0f, 1.0f), 3}, ctx, depth);
        auto scaleVal = evalBakeInput(node, "scale", one, ctx, depth);
        glm::vec3 n = glm::vec3(tsNorm.v) * 2.0f - glm::vec3(1.0f);
        n.x *= scaleVal.v.x;
        n.y *= scaleVal.v.x;
        n = glm::normalize(glm::vec3(n.x, n.y, std::max(n.z, 0.05f)));
        res.v = glm::vec4(n * 0.5f + glm::vec3(0.5f), 1.0f);
        res.comps = 3;
        return res;
    }
    return res;
}

void wireSurfaceInputToGBufferNode(const mx::NodePtr& surfaceNode, const char* srcInputName,
                                   const mx::NodePtr& gbufNode, const char* dstInputName, const char* expectedType) {
    if (!surfaceNode || !gbufNode) {
        return;
    }
    mx::InputPtr srcInp = surfaceNode->getInput(srcInputName);
    if (!srcInp || srcInp->getType() != expectedType) {
        return;
    }
    mx::InputPtr dstInp = gbufNode->getInput(dstInputName);
    if (!dstInp) {
        dstInp = gbufNode->addInput(dstInputName, expectedType);
    }
    dstInp->removeAttribute("value");
    dstInp->removeAttribute("nodename");
    dstInp->removeAttribute("nodegraph");
    dstInp->removeAttribute("output");

    if (srcInp->hasNodeGraphString()) {
        dstInp->setNodeGraphString(srcInp->getNodeGraphString());
        if (srcInp->hasOutputString()) {
            dstInp->setOutputString(srcInp->getOutputString());
        }
    } else if (srcInp->hasNodeName()) {
        dstInp->setNodeName(srcInp->getNodeName());
        if (srcInp->hasOutputString()) {
            dstInp->setOutputString(srcInp->getOutputString());
        }
    } else if (srcInp->hasValueString()) {
        dstInp->setValueString(srcInp->getValueString());
    }

    if (srcInp->hasColorSpace()) {
        dstInp->setColorSpace(srcInp->getColorSpace());
    }
    if (srcInp->hasUnit()) {
        dstInp->setUnit(srcInp->getUnit());
    }
    if (srcInp->hasUnitType()) {
        dstInp->setUnitType(srcInp->getUnitType());
    }
}

} // namespace

// ============================================================================
// MaterialXCompiler::Impl & Lifecycle
// ============================================================================

struct MaterialXCompiler::Impl {
    bool initialized = false;
    std::filesystem::path stdlibLibrariesDir;
    std::filesystem::path stdlibRootDir;
    mx::DocumentPtr stdLib;
    GlslCompileHook glslCompileHook;
    mutable std::mutex compileMutex;

    static std::filesystem::path discoverStdlibLibrariesDir(const std::filesystem::path& explicitPath);

    bool compileGlslStageToSpirv(const std::string& glslSource, ShaderStageKind stage, const std::string& sourceName,
                                 bool optimize, std::vector<uint32_t>& outSpirv, std::string& outError) const;

    MaterialCompiledArtifact compileDocumentInternal(const MaterialXCompiler& owner, const mx::DocumentPtr& userDoc,
                                                     const std::string& requestedMaterialName,
                                                     const std::string& sourceLabel,
                                                     const std::filesystem::path& baseDir, uint64_t inputContentHash,
                                                     const CompileOptions& opts) const;

    MaterialCompiledArtifact
    compileGBufferDocumentInternal(const MaterialXCompiler& owner, const mx::DocumentPtr& userDoc,
                                   const std::string& requestedMaterialName, const std::string& sourceLabel,
                                   const std::filesystem::path& baseDir, uint64_t inputContentHash,
                                   const CompileOptions& opts) const;
};

MaterialXCompiler::MaterialXCompiler() : m_impl(std::make_unique<Impl>()) {}

MaterialXCompiler::~MaterialXCompiler() = default;

bool MaterialXCompiler::isInitialized() const {
    if (!m_impl) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    return m_impl->initialized;
}

const std::filesystem::path& MaterialXCompiler::getStdlibPath() const {
    return m_impl->stdlibLibrariesDir;
}

const std::filesystem::path& MaterialXCompiler::getSearchRootPath() const {
    return m_impl->stdlibRootDir;
}

uint64_t MaterialXCompiler::hashString64(const std::string& text, uint64_t seed) {
    constexpr uint64_t kFnvPrime = 1099511628211ull;
    uint64_t h = seed;
    for (char ch : text) {
        h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
        h *= kFnvPrime;
    }
    return h;
}

std::string MaterialXCompiler::formatHashHex(uint64_t hash) {
    std::ostringstream ss;
    ss << std::hex << std::nouppercase << std::setfill('0') << std::setw(16) << hash;
    return ss.str();
}

std::filesystem::path MaterialXCompiler::Impl::discoverStdlibLibrariesDir(const std::filesystem::path& explicitPath) {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;

    auto pushCandidate = [&](const fs::path& p) {
        if (p.empty()) {
            return;
        }
        candidates.push_back(p);
        candidates.push_back(p / "libraries");
    };

    if (!explicitPath.empty()) {
        pushCandidate(explicitPath);
    }

    if (const auto envPath = getEnvVar("MATERIALX_SEARCH_PATH"); envPath.has_value()) {
#if defined(_WIN32)
        constexpr char kEnvPathListSep = ';';
#else
        constexpr char kEnvPathListSep = ':';
#endif
        std::istringstream ss(*envPath);
        std::string segment;
        while (std::getline(ss, segment, kEnvPathListSep)) {
            if (!segment.empty()) {
                pushCandidate(fs::path(segment));
            }
        }
    }

#ifdef MATERIALX_STDLIB_DIR
    pushCandidate(fs::path(MATERIALX_STDLIB_DIR));
#endif

    std::error_code ec;
    fs::path cur = fs::current_path(ec);
    if (!ec) {
        for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
            pushCandidate(cur / "third_party" / "openusd" / "deps" / "materialx" / "1.39.6" / "libraries");
            pushCandidate(cur / "third_party" / "openusd" / "deps" / "materialx" / "1.39.6");
            // Legacy fallback for pre-migration checkouts
            pushCandidate(cur / "OpenUSD" / "deps" / "materialx" / "1.39.6" / "libraries");
            pushCandidate(cur / "OpenUSD" / "deps" / "materialx" / "1.39.6");
            if (cur == cur.parent_path()) {
                break;
            }
            cur = cur.parent_path();
        }
    }

    for (const auto& candidate : candidates) {
        if (isValidLibrariesDir(candidate)) {
            fs::path canonical = fs::weakly_canonical(candidate, ec);
            return ec ? candidate : canonical;
        }
    }
    return {};
}

bool MaterialXCompiler::initialize(const std::filesystem::path& stdlibSearchPath) {
    std::lock_guard<std::mutex> lock(m_impl->compileMutex);

    std::filesystem::path librariesDir = Impl::discoverStdlibLibrariesDir(stdlibSearchPath);
    if (librariesDir.empty()) {
        SPDLOG_ERROR("MaterialXCompiler: Could not locate MaterialX v1.39.6 libraries "
                     "(expected bxdf/open_pbr_surface.mtlx)");
        return false;
    }

    m_impl->stdlibLibrariesDir = librariesDir;
    m_impl->stdlibRootDir = librariesDir.parent_path();

    try {
        m_impl->stdLib = mx::createDocument();
        mx::FileSearchPath searchPath;
        searchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        searchPath.append(mx::FilePath(m_impl->stdlibLibrariesDir.string()));

        mx::StringSet loaded = mx::loadLibraries({"libraries"}, searchPath, m_impl->stdLib);
        if (loaded.empty()) {
            SPDLOG_ERROR("MaterialXCompiler: loadLibraries loaded 0 files from '{}'",
                         m_impl->stdlibLibrariesDir.string());
            m_impl->stdLib.reset();
            return false;
        }

        if (!m_impl->stdLib->getNodeDef("ND_open_pbr_surface_surfaceshader")) {
            SPDLOG_ERROR("MaterialXCompiler: Standard library missing ND_open_pbr_surface_surfaceshader");
            m_impl->stdLib.reset();
            return false;
        }

        m_impl->initialized = true;
        SPDLOG_INFO("MaterialXCompiler: Initialized MaterialX v{} stdlib ({} files) from '{}'", mx::getVersionString(),
                    loaded.size(), m_impl->stdlibLibrariesDir.string());
        return true;
    } catch (const std::exception& e) {
        SPDLOG_ERROR("MaterialXCompiler: Initialization failed: {}", e.what());
        m_impl->stdLib.reset();
        m_impl->initialized = false;
        return false;
    }
}

void MaterialXCompiler::setGlslCompileHook(GlslCompileHook hook) {
    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    m_impl->glslCompileHook = std::move(hook);
}

std::vector<std::string> MaterialXCompiler::listMaterialsInFile(const std::filesystem::path& mtlxPath) const {
    std::vector<std::string> names;
    if (!m_impl || mtlxPath.empty()) {
        return names;
    }
    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        return names;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (mtlxPath.has_parent_path()) {
            readSearchPath.append(mx::FilePath(mtlxPath.parent_path().string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlFile(doc, mx::FilePath(mtlxPath.string()), readSearchPath);

        auto renderables = mx::findRenderableElements(doc);
        names.reserve(renderables.size());
        for (const auto& elem : renderables) {
            if (elem) {
                names.push_back(elem->getName());
            }
        }
    } catch (const std::exception& e) {
        SPDLOG_ERROR("MaterialXCompiler::listMaterialsInFile('{}') failed: {}", mtlxPath.string(), e.what());
    }
    return names;
}

std::string MaterialXCompiler::buildOpenPBRMaterialXDocument(const OpenPBRParams& params,
                                                             const std::string& materialName) const {
    mx::DocumentPtr doc = mx::createDocument();
    doc->setColorSpace("lin_rec709");

    const std::string safeMatName = sanitizeIdentifier(materialName, "OpenPBRMaterial");
    const std::string shaderNodeName = "SR_" + safeMatName;

    mx::NodePtr surfaceNode = doc->addNode("open_pbr_surface", shaderNodeName, mx::SURFACE_SHADER_TYPE_STRING);
    surfaceNode->setNodeDefString("ND_open_pbr_surface_surfaceshader");

    auto setFloat = [&](const char* name, float value) {
        mx::InputPtr inp = surfaceNode->addInput(name, "float");
        inp->setValue(value);
    };
    auto setBool = [&](const char* name, bool value) {
        mx::InputPtr inp = surfaceNode->addInput(name, "boolean");
        inp->setValue(value);
    };
    auto setColor3 = [&](const char* name, const glm::vec3& c) {
        mx::InputPtr inp = surfaceNode->addInput(name, "color3");
        inp->setValue(mx::Color3(c.r, c.g, c.b));
    };

    // Base
    setFloat("base_weight", std::clamp(params.baseWeight, 0.0f, 1.0f));
    setColor3("base_color", glm::max(params.baseColor, glm::vec3(0.0f)));
    setFloat("base_diffuse_roughness", std::clamp(params.baseDiffuseRoughness, 0.0f, 1.0f));
    setFloat("base_metalness", std::clamp(params.baseMetalness, 0.0f, 1.0f));

    // Specular
    setFloat("specular_weight", std::max(params.specularWeight, 0.0f));
    setColor3("specular_color", glm::max(params.specularColor, glm::vec3(0.0f)));
    setFloat("specular_roughness", std::clamp(params.specularRoughness, 0.0f, 1.0f));
    setFloat("specular_ior", std::max(params.specularIOR, 1.0f));
    setFloat("specular_roughness_anisotropy", std::clamp(params.specularAnisotropy, 0.0f, 1.0f));

    // Transmission
    setFloat("transmission_weight", std::clamp(params.transmissionWeight, 0.0f, 1.0f));
    setColor3("transmission_color", glm::clamp(params.transmissionColor, glm::vec3(0.0f), glm::vec3(1.0f)));
    setFloat("transmission_depth", std::max(params.transmissionDepth, 0.0f));
    setColor3("transmission_scatter", glm::clamp(params.transmissionScatter, glm::vec3(0.0f), glm::vec3(1.0f)));
    setFloat("transmission_scatter_anisotropy", std::clamp(params.transmissionScatterAnisotropy, -1.0f, 1.0f));
    setFloat("transmission_dispersion_scale", std::clamp(params.transmissionDispersionScale, 0.0f, 1.0f));
    setFloat("transmission_dispersion_abbe_number", std::max(params.transmissionDispersionAbbe, 1.0f));

    // Subsurface
    setFloat("subsurface_weight", std::clamp(params.subsurfaceWeight, 0.0f, 1.0f));
    setColor3("subsurface_color", glm::clamp(params.subsurfaceColor, glm::vec3(0.0f), glm::vec3(1.0f)));
    setFloat("subsurface_radius", std::max(params.subsurfaceRadius, 0.0f));
    setColor3("subsurface_radius_scale", glm::clamp(params.subsurfaceRadiusScale, glm::vec3(0.0f), glm::vec3(1.0f)));
    setFloat("subsurface_scatter_anisotropy", std::clamp(params.subsurfaceScatterAnisotropy, -1.0f, 1.0f));

    // Coat
    setFloat("coat_weight", std::clamp(params.coatWeight, 0.0f, 1.0f));
    setColor3("coat_color", glm::clamp(params.coatColor, glm::vec3(0.0f), glm::vec3(1.0f)));
    setFloat("coat_roughness", std::clamp(params.coatRoughness, 0.0f, 1.0f));
    setFloat("coat_roughness_anisotropy", std::clamp(params.coatAnisotropy, 0.0f, 1.0f));
    setFloat("coat_ior", std::max(params.coatIOR, 1.0f));
    setFloat("coat_darkening", std::clamp(params.coatDarkening, 0.0f, 1.0f));

    // Fuzz
    setFloat("fuzz_weight", std::clamp(params.fuzzWeight, 0.0f, 1.0f));
    setColor3("fuzz_color", glm::clamp(params.fuzzColor, glm::vec3(0.0f), glm::vec3(1.0f)));
    setFloat("fuzz_roughness", std::clamp(params.fuzzRoughness, 0.0f, 1.0f));

    // Thin-film (thickness in micrometers)
    setFloat("thin_film_weight", std::clamp(params.thinFilmWeight, 0.0f, 1.0f));
    setFloat("thin_film_thickness", std::max(params.thinFilmThickness, 0.0f));
    setFloat("thin_film_ior", std::max(params.thinFilmIOR, 1.0f));

    // Emission (luminance in nits)
    setFloat("emission_luminance", std::max(params.emissionLuminance, 0.0f));
    setColor3("emission_color", glm::max(params.emissionColor, glm::vec3(0.0f)));

    // Geometry
    setFloat("geometry_opacity", std::clamp(params.opacity, 0.0f, 1.0f));
    setBool("geometry_thin_walled", params.thinWalled);

    // Optional texture nodegraph when any texture path is authored
    if (params.hasAnyTextures()) {
        mx::NodeGraphPtr ng = doc->addNodeGraph("NG_" + safeMatName);

        auto bindImageInput = [&](const std::string& texPath, const char* nodeName, const char* outName,
                                  const char* surfaceInputName, const char* mxType, const char* colorSpace) {
            if (texPath.empty()) {
                return;
            }
            mx::NodePtr img = ng->addNode("image", nodeName, mxType);
            mx::InputPtr fileInp = img->addInput("file", "filename");
            fileInp->setValueString(texPath);
            if (colorSpace && colorSpace[0] != '\0') {
                fileInp->setColorSpace(colorSpace);
            }
            mx::OutputPtr ngOut = ng->addOutput(outName, mxType);
            ngOut->setConnectedNode(img);

            mx::InputPtr surfInp = surfaceNode->getInput(surfaceInputName);
            if (!surfInp) {
                surfInp = surfaceNode->addInput(surfaceInputName, mxType);
            }
            surfInp->removeAttribute("value");
            surfInp->setConnectedOutput(ngOut);
        };

        auto colorSpaceForColorTex = [](const std::string& texPath) -> const char* {
            std::string ext = std::filesystem::path(texPath).extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (ext == ".exr" || ext == ".hdr") {
                return "lin_rec709";
            }
            return "srgb_texture";
        };

        bindImageInput(params.baseColorTex, "tex_base_color", "out_base_color", "base_color", "color3",
                       colorSpaceForColorTex(params.baseColorTex));
        bindImageInput(params.metallicTex, "tex_metallic", "out_metallic", "base_metalness", "float", "none");
        bindImageInput(params.roughnessTex, "tex_roughness", "out_roughness", "specular_roughness", "float", "none");
        bindImageInput(params.emissionTex, "tex_emission", "out_emission", "emission_color", "color3",
                       colorSpaceForColorTex(params.emissionTex));
        bindImageInput(params.coatRoughnessTex, "tex_coat_rough", "out_coat_rough", "coat_roughness", "float", "none");
        bindImageInput(params.transmissionTex, "tex_transmission", "out_transmission", "transmission_weight", "float",
                       "none");
        bindImageInput(params.opacityTex, "tex_opacity", "out_opacity", "geometry_opacity", "float", "none");

        if (!params.normalTex.empty()) {
            mx::NodePtr img = ng->addNode("image", "tex_normal", "vector3");
            mx::InputPtr fileInp = img->addInput("file", "filename");
            fileInp->setValueString(params.normalTex);
            fileInp->setColorSpace("none");

            // ND_normalmap_vector3 in MaterialX v1.39.6 has inputs: in, scale, normal, tangent, bitangent (NO space)
            mx::NodePtr nmap = ng->addNode("normalmap", "ws_normal", "vector3");
            mx::InputPtr nmapIn = nmap->addInput("in", "vector3");
            nmapIn->setConnectedNode(img);
            mx::InputPtr nmapScale = nmap->addInput("scale", "float");
            nmapScale->setValue(std::max(params.normalScale, 0.0f));

            mx::OutputPtr ngOut = ng->addOutput("out_normal", "vector3");
            ngOut->setConnectedNode(nmap);

            mx::InputPtr surfInp = surfaceNode->addInput("geometry_normal", "vector3");
            surfInp->setConnectedOutput(ngOut);
        }
    }

    mx::NodePtr matNode = doc->addMaterialNode(safeMatName, surfaceNode);
    (void)matNode;

    mx::XmlWriteOptions writeOpts;
    writeOpts.writeXIncludeEnable = false;
    return mx::writeToXmlString(doc, &writeOpts);
}

std::string MaterialXCompiler::compileSurfaceEvalGLSL(const OpenPBRParams& params,
                                                      const std::string& functionName) const {
    const std::string safeFn = sanitizeIdentifier(functionName, "evalOpenPBRSurfaceParams");
    const GpuOpenPBRMaterial gpu = packGpuOpenPBRMaterial(params);

    std::ostringstream ss;
    ss << "// Auto-generated OpenPBR v1.1.2 surface parameter evaluator\n";
    ss << "// Source: " << (params.mtlxMaterialName.empty() ? safeFn : params.mtlxMaterialName) << "\n";
    ss << "GpuOpenPBRMaterial " << safeFn << "() {\n";
    ss << "    GpuOpenPBRMaterial m;\n";
    ss << "    m.baseColorWeight               = vec4(" << formatVec3Glsl(glm::vec3(gpu.baseColorWeight)) << ", "
       << formatFloatGlsl(gpu.baseColorWeight.w) << ");\n";
    ss << "    m.baseRoughMetalSpecWeightIor   = vec4(" << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.x) << ", "
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.y) << ", "
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.z) << ", "
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.w) << ");\n";
    ss << "    m.specularColorRoughness        = vec4(" << formatVec3Glsl(glm::vec3(gpu.specularColorRoughness)) << ", "
       << formatFloatGlsl(gpu.specularColorRoughness.w) << ");\n";
    ss << "    m.specularAnisoTransWeightDepth = vec4(" << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.x) << ", "
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.y) << ", "
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.z) << ", "
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.w) << ");\n";
    ss << "    m.transmissionColorOpacity      = vec4(" << formatVec3Glsl(glm::vec3(gpu.transmissionColorOpacity))
       << ", " << formatFloatGlsl(gpu.transmissionColorOpacity.w) << ");\n";
    ss << "    m.coatColorWeight               = vec4(" << formatVec3Glsl(glm::vec3(gpu.coatColorWeight)) << ", "
       << formatFloatGlsl(gpu.coatColorWeight.w) << ");\n";
    ss << "    m.coatRoughIorDarkAniso         = vec4(" << formatFloatGlsl(gpu.coatRoughIorDarkAniso.x) << ", "
       << formatFloatGlsl(gpu.coatRoughIorDarkAniso.y) << ", " << formatFloatGlsl(gpu.coatRoughIorDarkAniso.z) << ", "
       << formatFloatGlsl(gpu.coatRoughIorDarkAniso.w) << ");\n";
    ss << "    m.fuzzColorWeight               = vec4(" << formatVec3Glsl(glm::vec3(gpu.fuzzColorWeight)) << ", "
       << formatFloatGlsl(gpu.fuzzColorWeight.w) << ");\n";
    ss << "    m.fuzzRoughThinFilm             = vec4(" << formatFloatGlsl(gpu.fuzzRoughThinFilm.x) << ", "
       << formatFloatGlsl(gpu.fuzzRoughThinFilm.y) << ", " << formatFloatGlsl(gpu.fuzzRoughThinFilm.z) << ", "
       << formatFloatGlsl(gpu.fuzzRoughThinFilm.w) << ");\n";
    ss << "    m.emissionColorLuminance        = vec4(" << formatVec3Glsl(glm::vec3(gpu.emissionColorLuminance)) << ", "
       << formatFloatGlsl(gpu.emissionColorLuminance.w) << ");\n";
    ss << "    m.geometryParams                = vec4(" << formatFloatGlsl(gpu.geometryParams.x) << ", "
       << formatFloatGlsl(gpu.geometryParams.y) << ", " << formatFloatGlsl(gpu.geometryParams.z) << ", "
       << formatFloatGlsl(gpu.geometryParams.w) << ");\n";
    ss << "    m.subsurfaceColorPad            = vec4(" << formatVec3Glsl(glm::vec3(gpu.subsurfaceColorPad)) << ", "
       << formatFloatGlsl(gpu.subsurfaceColorPad.w) << ");\n";
    ss << "    m.texIndices0                   = ivec4(-1, -1, -1, -1);\n";
    ss << "    m.texIndices1                   = ivec4(-1, -1, -1, -1);\n";
    ss << "    m.flags                         = uvec4(" << gpu.flags.x << "u, " << gpu.flags.y << "u, " << gpu.flags.z
       << "u, " << gpu.flags.w << "u);\n";
    ss << "    m.transmissionScatterAniso      = vec4(" << formatVec3Glsl(glm::vec3(gpu.transmissionScatterAniso))
       << ", " << formatFloatGlsl(gpu.transmissionScatterAniso.w) << ");\n";
    ss << "    m.subsurfaceRadiusDispersion    = vec4(" << formatVec3Glsl(glm::vec3(gpu.subsurfaceRadiusDispersion))
       << ", " << formatFloatGlsl(gpu.subsurfaceRadiusDispersion.w) << ");\n";
    ss << "    m.dispersionCoatRotFabric       = vec4(" << formatFloatGlsl(gpu.dispersionCoatRotFabric.x) << ", "
       << formatFloatGlsl(gpu.dispersionCoatRotFabric.y) << ", " << formatFloatGlsl(gpu.dispersionCoatRotFabric.z)
       << ", " << formatFloatGlsl(gpu.dispersionCoatRotFabric.w) << ");\n";
    ss << "    m.texIndices2                   = ivec4(-1, -1, -1, -1);\n";
    ss << "    return m;\n";
    ss << "}\n";
    return ss.str();
}

bool MaterialXCompiler::extractOpenPBRParams(const std::filesystem::path& mtlxPath, const std::string& materialName,
                                             OpenPBRParams& outParams) const {
    if (!m_impl || mtlxPath.empty()) {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        return false;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (mtlxPath.has_parent_path()) {
            readSearchPath.append(mx::FilePath(mtlxPath.parent_path().string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlFile(doc, mx::FilePath(mtlxPath.string()), readSearchPath);

        auto renderables = mx::findRenderableElements(doc);
        mx::TypedElementPtr chosen;
        for (const auto& elem : renderables) {
            if (!elem) {
                continue;
            }
            if (materialName.empty() || elem->getName() == materialName) {
                chosen = elem;
                break;
            }
        }
        if (!chosen) {
            return false;
        }

        mx::NodePtr surfaceNode = findSurfaceShaderForElement(chosen);
        return extractParamsFromSurfaceNode(surfaceNode, chosen->getName(), mtlxPath.string(), mtlxPath.parent_path(),
                                            outParams);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("MaterialXCompiler::extractOpenPBRParams('{}') failed: {}", mtlxPath.string(), e.what());
        return false;
    }
}

bool MaterialXCompiler::Impl::compileGlslStageToSpirv(const std::string& glslSource, ShaderStageKind stage,
                                                      const std::string& sourceName, bool optimize,
                                                      std::vector<uint32_t>& outSpirv, std::string& outError) const {
    if (glslCompileHook) {
        return glslCompileHook(glslSource, stage, sourceName, optimize, outSpirv, outError);
    }

    if (glslSource.empty()) {
        outError = "Empty GLSL source for " + sourceName;
        return false;
    }

    shaderc::Compiler compiler;
    if (!compiler.IsValid()) {
        outError = "shaderc::Compiler failed to initialize";
        return false;
    }

    shaderc::CompileOptions options;
    options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    options.SetTargetSpirv(shaderc_spirv_version_1_6);
    options.SetOptimizationLevel(optimize ? shaderc_optimization_level_performance : shaderc_optimization_level_zero);
    if (!optimize) {
        options.SetGenerateDebugInfo();
    }

    const shaderc_shader_kind kind =
        (stage == ShaderStageKind::Vertex) ? shaderc_glsl_vertex_shader : shaderc_glsl_fragment_shader;

    shaderc::SpvCompilationResult result =
        compiler.CompileGlslToSpv(glslSource.data(), glslSource.size(), kind, sourceName.c_str(), "main", options);

    if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
        outError = result.GetErrorMessage();
        if (outError.empty()) {
            outError = "Unknown shaderc compilation failure";
        }
        return false;
    }

    if (result.GetNumWarnings() > 0) {
        SPDLOG_WARN("MaterialXCompiler: shaderc warnings for '{}':\n{}", sourceName, result.GetErrorMessage());
    }

    outSpirv.assign(result.cbegin(), result.cend());
    if (outSpirv.empty() || outSpirv[0] != 0x07230203u) {
        outError = "shaderc produced invalid or empty SPIR-V for " + sourceName;
        return false;
    }
    return true;
}

MaterialCompiledArtifact
MaterialXCompiler::Impl::compileDocumentInternal(const MaterialXCompiler& owner, const mx::DocumentPtr& userDoc,
                                                 const std::string& requestedMaterialName,
                                                 const std::string& sourceLabel, const std::filesystem::path& baseDir,
                                                 uint64_t inputContentHash, const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = sourceLabel;

    // Caller MUST hold compileMutex
    if (!initialized || !stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        // Validate the document with MaterialX stdlib imported
        std::string validationMsg;
        if (!userDoc->validate(&validationMsg)) {
            artifact.errorMessage = "MaterialX document validation failed: " + validationMsg;
            SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
            return artifact;
        }

        // Locate target renderable material / shader element
        std::vector<mx::TypedElementPtr> renderables = mx::findRenderableElements(userDoc);
        if (renderables.empty()) {
            artifact.errorMessage = "No renderable materials or surface shaders found in '" + sourceLabel + "'";
            SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
            return artifact;
        }

        mx::TypedElementPtr targetElement;
        if (requestedMaterialName.empty()) {
            targetElement = renderables.front();
        } else {
            for (const auto& elem : renderables) {
                if (elem && elem->getName() == requestedMaterialName) {
                    targetElement = elem;
                    break;
                }
            }
            if (!targetElement) {
                // Fallback: look up directly by name or path
                if (mx::ElementPtr byName = userDoc->getChild(requestedMaterialName)) {
                    targetElement = byName->asA<mx::TypedElement>();
                }
            }
        }

        if (!targetElement) {
            artifact.errorMessage = "Material '" + requestedMaterialName + "' not found in '" + sourceLabel + "'";
            SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
            return artifact;
        }

        artifact.materialName = targetElement->getName();

        // Extract OpenPBR parameters / procedural graph flag when inspectable
        if (mx::NodePtr surfaceNode = findSurfaceShaderForElement(targetElement)) {
            if (extractParamsFromSurfaceNode(surfaceNode, artifact.materialName, sourceLabel, baseDir,
                                             artifact.extractedOpenPBR)) {
                artifact.hasExtractedOpenPBR = true;
            }
        }

        // Create official MaterialX v1.39.6 Vulkan GLSL 450 generator + VkResourceBindingContext
        mx::ShaderGeneratorPtr generator = mx::VkShaderGenerator::create();

        // Attach default color management system (linear Rec.709 working space)
        mx::DefaultColorManagementSystemPtr cms = mx::DefaultColorManagementSystem::create(generator->getTarget());
        if (cms) {
            cms->loadLibrary(stdLib);
            generator->setColorManagementSystem(cms);
        }

        // Attach unit conversion system (distance & angle)
        mx::UnitSystemPtr unitSystem = mx::UnitSystem::create(generator->getTarget());
        if (unitSystem) {
            unitSystem->loadLibrary(stdLib);
            mx::UnitConverterRegistryPtr registry = mx::UnitConverterRegistry::create();
            if (mx::UnitTypeDefPtr distDef = stdLib->getUnitTypeDef("distance")) {
                registry->addUnitConverter(distDef, mx::LinearUnitConverter::create(distDef));
            }
            if (mx::UnitTypeDefPtr angleDef = stdLib->getUnitTypeDef("angle")) {
                registry->addUnitConverter(angleDef, mx::LinearUnitConverter::create(angleDef));
            }
            unitSystem->setUnitConverterRegistry(registry);
            generator->setUnitSystem(unitSystem);
        }

        mx::GenContext context(generator);
        mx::FileSearchPath codeSearchPath;
        codeSearchPath.append(mx::FilePath(stdlibRootDir.string()));
        codeSearchPath.append(mx::FilePath(stdlibLibrariesDir.string()));
        if (!baseDir.empty()) {
            codeSearchPath.append(mx::FilePath(baseDir.string()));
        }
        context.registerSourceCodeSearchPath(codeSearchPath);
        generator->registerTypeDefs(userDoc);

        // Configure explicit VkResourceBindingContext user data as well
        mx::VkResourceBindingContextPtr vkBindingCtx = mx::VkResourceBindingContext::create(0);
        context.pushUserData(mx::HW::USER_DATA_BINDING_CONTEXT, vkBindingCtx);

        // Configure Vulkan hardware shader generation options
        mx::GenOptions& genOpts = context.getOptions();
        genOpts.targetColorSpaceOverride = opts.targetColorSpace;
        genOpts.hwDirectionalAlbedoMethod = mx::DIRECTIONAL_ALBEDO_ANALYTIC;
        genOpts.hwSpecularEnvironmentMethod = mx::SPECULAR_ENVIRONMENT_PREFILTER;
        genOpts.hwMaxActiveLightSources = opts.maxActiveLightSources;
        genOpts.hwTransparency = mx::isTransparentSurface(targetElement, generator->getTarget());
        artifact.isTransparent = genOpts.hwTransparency;

        // Bind standard MaterialX analytical light shaders when requested
        if (opts.bindDefaultLights) {
            mx::HwShaderGenerator::unbindLightShaders(context);
            unsigned int lightTypeId = 1u;
            for (const char* lightDefName : {"ND_directional_light", "ND_point_light", "ND_spot_light"}) {
                if (mx::NodeDefPtr lightDef = userDoc->getNodeDef(lightDefName)) {
                    mx::HwShaderGenerator::bindLightShader(*lightDef, lightTypeId++, context);
                }
            }
        }

        const std::string shaderName = sanitizeIdentifier(artifact.materialName, "mtlx_shader");
        mx::ShaderPtr mxShader = generator->generate(shaderName, targetElement, context);
        if (!mxShader) {
            artifact.errorMessage = "VkShaderGenerator::generate returned null for '" + artifact.materialName + "'";
            SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
            return artifact;
        }

        const mx::ShaderStage& vertexStage = mxShader->getStage(mx::Stage::VERTEX);
        const mx::ShaderStage& pixelStage = mxShader->getStage(mx::Stage::PIXEL);
        artifact.vertexGlsl = vertexStage.getSourceCode();
        artifact.fragmentGlsl = pixelStage.getSourceCode();

        if (artifact.vertexGlsl.empty() || artifact.fragmentGlsl.empty()) {
            artifact.errorMessage = "VkShaderGenerator produced empty GLSL stage for '" + artifact.materialName + "'";
            SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
            return artifact;
        }

        // Compute stable content hash combining input hash + generated GLSL + target options
        uint64_t combinedHash = inputContentHash;
        combinedHash = hashString64(artifact.materialName, combinedHash);
        combinedHash = hashString64(artifact.vertexGlsl, combinedHash);
        combinedHash = hashString64(artifact.fragmentGlsl, combinedHash);
        combinedHash = hashString64(opts.optimizeSpirv ? "opt1" : "opt0", combinedHash);
        artifact.contentHash = combinedHash;
        artifact.contentHashHex = formatHashHex(combinedHash);

        // Extract vertex inputs, uniform blocks, sampler bindings, and referenced texture paths
        std::set<std::string> seenTextures;
        extractStageReflection(vertexStage, generator->getSyntax(), "vertex", artifact, seenTextures);
        extractStageReflection(pixelStage, generator->getSyntax(), "pixel", artifact, seenTextures);

        // Optionally synthesize Phase 3C OpenPBR surface evaluation GLSL helper
        if (opts.emitSurfaceEvalSnippet && artifact.hasExtractedOpenPBR) {
            artifact.surfaceEvalGlsl = owner.compileSurfaceEvalGLSL(artifact.extractedOpenPBR, "eval_" + shaderName);
        }

        // Compile both generated Vulkan GLSL 450 stages -> Vulkan 1.3 / SPIR-V 1.6 via shaderc
        if (opts.compileToSpirv) {
            std::string stageErr;
            if (!compileGlslStageToSpirv(artifact.vertexGlsl, ShaderStageKind::Vertex, shaderName + ".vert",
                                         opts.optimizeSpirv, artifact.vertexSpirv, stageErr)) {
                artifact.errorMessage =
                    "Vertex SPIR-V compilation failed for '" + artifact.materialName + "':\n" + stageErr;
                SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
                return artifact;
            }

            if (!compileGlslStageToSpirv(artifact.fragmentGlsl, ShaderStageKind::Fragment, shaderName + ".frag",
                                         opts.optimizeSpirv, artifact.fragmentSpirv, stageErr)) {
                artifact.errorMessage =
                    "Fragment SPIR-V compilation failed for '" + artifact.materialName + "':\n" + stageErr;
                SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
                return artifact;
            }
        }

        artifact.success = true;
        return artifact;
    } catch (const std::exception& e) {
        artifact.errorMessage = std::string("MaterialX exception compiling '") + sourceLabel + "': " + e.what();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileFromFile(const std::filesystem::path& mtlxPath,
                                                            const std::string& materialName,
                                                            const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = mtlxPath.string();

    std::error_code ec;
    if (!std::filesystem::exists(mtlxPath, ec) || ec) {
        artifact.errorMessage = "MaterialX file not found: " + mtlxPath.string();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }

    std::ifstream in(mtlxPath, std::ios::binary);
    if (!in.is_open()) {
        artifact.errorMessage = "Failed to open MaterialX file: " + mtlxPath.string();
        return artifact;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string rawXml = buffer.str();
    const uint64_t xmlHash = hashString64(rawXml);

    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (mtlxPath.has_parent_path()) {
            readSearchPath.append(mx::FilePath(mtlxPath.parent_path().string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlString(doc, rawXml, readSearchPath);

        return m_impl->compileDocumentInternal(*this, doc, materialName, mtlxPath.string(), mtlxPath.parent_path(),
                                               xmlHash, opts);
    } catch (const std::exception& e) {
        artifact.errorMessage = "Failed to parse MaterialX file '" + mtlxPath.string() + "': " + e.what();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileFromXmlString(const std::string& xmlSource,
                                                                 const std::string& materialName,
                                                                 const std::filesystem::path& baseDir,
                                                                 const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = "<inline_xml>";

    if (xmlSource.empty()) {
        artifact.errorMessage = "Empty MaterialX XML source";
        return artifact;
    }

    const uint64_t xmlHash = hashString64(xmlSource);

    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (!baseDir.empty()) {
            readSearchPath.append(mx::FilePath(baseDir.string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlString(doc, xmlSource, readSearchPath);

        return m_impl->compileDocumentInternal(*this, doc, materialName, "<inline_xml>", baseDir, xmlHash, opts);
    } catch (const std::exception& e) {
        artifact.errorMessage = std::string("Failed to parse MaterialX XML string: ") + e.what();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileFromOpenPBR(const OpenPBRParams& params,
                                                               const std::string& materialName,
                                                               const CompileOptions& opts) const {
    const std::string xmlDoc = buildOpenPBRMaterialXDocument(params, materialName);
    const std::string safeMatName = sanitizeIdentifier(materialName, "OpenPBRMaterial");
    std::filesystem::path baseDir;
    if (!params.mtlxFilePath.empty()) {
        baseDir = std::filesystem::path(params.mtlxFilePath).parent_path();
    }

    MaterialCompiledArtifact artifact = compileFromXmlString(xmlDoc, safeMatName, baseDir, opts);
    if (artifact.success) {
        artifact.extractedOpenPBR = params;
        artifact.extractedOpenPBR.mtlxMaterialName = safeMatName;
        artifact.hasExtractedOpenPBR = true;
        if (opts.emitSurfaceEvalSnippet) {
            artifact.surfaceEvalGlsl = compileSurfaceEvalGLSL(params, "eval_" + safeMatName);
        }
    }
    return artifact;
}

MaterialCompiledArtifact MaterialXCompiler::compileFromUsdPreviewSurface(const UsdPreviewSurfaceParams& params,
                                                                         const std::string& materialName,
                                                                         const CompileOptions& opts) const {
    OpenPBRParams openPbr = translateUsdPreviewSurfaceToOpenPBR(params);
    return compileFromOpenPBR(openPbr, materialName, opts);
}

MaterialCompiledArtifact MaterialXCompiler::Impl::compileGBufferDocumentInternal(
    const MaterialXCompiler& owner, const mx::DocumentPtr& userDoc, const std::string& requestedMaterialName,
    const std::string& sourceLabel, const std::filesystem::path& baseDir, uint64_t inputContentHash,
    const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = sourceLabel;

    // Caller MUST hold compileMutex
    if (!initialized || !stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        std::string validationMsg;
        if (!userDoc->validate(&validationMsg)) {
            artifact.errorMessage = "MaterialX document validation failed: " + validationMsg;
            SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
            return artifact;
        }

        std::vector<mx::TypedElementPtr> renderables = mx::findRenderableElements(userDoc);
        if (renderables.empty()) {
            artifact.errorMessage = "No renderable materials or surface shaders found in '" + sourceLabel + "'";
            SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
            return artifact;
        }

        mx::TypedElementPtr targetElement;
        if (requestedMaterialName.empty()) {
            targetElement = renderables.front();
        } else {
            for (const auto& elem : renderables) {
                if (elem && elem->getName() == requestedMaterialName) {
                    targetElement = elem;
                    break;
                }
            }
            if (!targetElement) {
                if (mx::ElementPtr byName = userDoc->getChild(requestedMaterialName)) {
                    targetElement = byName->asA<mx::TypedElement>();
                }
            }
        }

        if (!targetElement) {
            artifact.errorMessage = "Material '" + requestedMaterialName + "' not found in '" + sourceLabel + "'";
            SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
            return artifact;
        }

        artifact.materialName = targetElement->getName();

        mx::NodePtr surfaceNode = findSurfaceShaderForElement(targetElement);
        if (!surfaceNode) {
            artifact.errorMessage = "Target element '" + artifact.materialName + "' has no surface shader";
            SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
            return artifact;
        }

        if (extractParamsFromSurfaceNode(surfaceNode, artifact.materialName, sourceLabel, baseDir,
                                         artifact.extractedOpenPBR)) {
            artifact.hasExtractedOpenPBR = true;
        }

        // Define synthetic G-Buffer packer nodedef & implementation in userDoc
        if (!userDoc->getNodeDef("ND_usd_vk_gbuffer_pack")) {
            mx::NodeDefPtr gbufDef = userDoc->addNodeDef("ND_usd_vk_gbuffer_pack", "color4", "usd_vk_gbuffer_pack");
            gbufDef->addInput("base_color", "color3")->setValue(mx::Color3(0.8f, 0.8f, 0.8f));
            gbufDef->addInput("base_weight", "float")->setValue(1.0f);
            gbufDef->addInput("metalness", "float")->setValue(0.0f);
            gbufDef->addInput("roughness", "float")->setValue(0.3f);
            {
                mx::InputPtr nInp = gbufDef->addInput("normal", "vector3");
                nInp->setDefaultGeomPropString("Nworld");
            }
            gbufDef->addInput("emission_color", "color3")->setValue(mx::Color3(0.0f, 0.0f, 0.0f));
            gbufDef->addInput("emission_luminance", "float")->setValue(0.0f);
            gbufDef->addInput("opacity", "float")->setValue(1.0f);
        }
        if (!userDoc->getImplementation("IM_usd_vk_gbuffer_pack_genglsl")) {
            mx::ImplementationPtr impl = userDoc->addImplementation("IM_usd_vk_gbuffer_pack_genglsl");
            impl->setNodeDefString("ND_usd_vk_gbuffer_pack");
            impl->setTarget("genglsl");
        }

        const std::string gbufNodeName = "__usd_vk_gbuf_" + sanitizeIdentifier(artifact.materialName, "mat");
        if (mx::NodePtr existing = userDoc->getNode(gbufNodeName)) {
            userDoc->removeNode(gbufNodeName);
        }
        mx::NodePtr gbufNode = userDoc->addNode("usd_vk_gbuffer_pack", gbufNodeName, "color4");
        gbufNode->setNodeDefString("ND_usd_vk_gbuffer_pack");

        const std::string& surfCat = surfaceNode->getCategory();
        if (surfCat == "UsdPreviewSurface") {
            wireSurfaceInputToGBufferNode(surfaceNode, "diffuseColor", gbufNode, "base_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "metallic", gbufNode, "metalness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "roughness", gbufNode, "roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "normal", gbufNode, "normal", "vector3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emissiveColor", gbufNode, "emission_color", "color3");
            gbufNode->addInput("emission_luminance", "float")->setValue(100.0f);
            wireSurfaceInputToGBufferNode(surfaceNode, "opacity", gbufNode, "opacity", "float");
        } else if (surfCat == "standard_surface") {
            wireSurfaceInputToGBufferNode(surfaceNode, "base_color", gbufNode, "base_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "base", gbufNode, "base_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "metalness", gbufNode, "metalness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "specular_roughness", gbufNode, "roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "normal", gbufNode, "normal", "vector3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emission_color", gbufNode, "emission_color", "color3");
            // standard_surface emission is dimensionless linear radiance -> convert to OpenPBR nits (* 100.0)
            if (mx::InputPtr emInp = surfaceNode->getInput("emission"); emInp && emInp->getType() == "float") {
                if (emInp->hasNodeGraphString() || emInp->hasNodeName()) {
                    const std::string mulName = gbufNodeName + "_em_nits";
                    if (userDoc->getNode(mulName)) {
                        userDoc->removeNode(mulName);
                    }
                    mx::NodePtr mulNode = userDoc->addNode("multiply", mulName, "float");
                    wireSurfaceInputToGBufferNode(surfaceNode, "emission", mulNode, "in1", "float");
                    mulNode->addInput("in2", "float")->setValue(100.0f);
                    mx::InputPtr dstEm = gbufNode->getInput("emission_luminance");
                    if (!dstEm) {
                        dstEm = gbufNode->addInput("emission_luminance", "float");
                    }
                    dstEm->removeAttribute("value");
                    dstEm->setNodeName(mulName);
                } else if (mx::ValuePtr val = emInp->getValue(); val && val->isA<float>()) {
                    mx::InputPtr dstEm = gbufNode->getInput("emission_luminance");
                    if (!dstEm) {
                        dstEm = gbufNode->addInput("emission_luminance", "float");
                    }
                    dstEm->setValue(val->asA<float>() * 100.0f);
                }
            }
            if (mx::InputPtr opInp = surfaceNode->getInput("opacity"); opInp && opInp->getType() == "float") {
                wireSurfaceInputToGBufferNode(surfaceNode, "opacity", gbufNode, "opacity", "float");
            }
        } else {
            // Official OpenPBR v1.1.2 (`open_pbr_surface`) and compatible surface shaders
            wireSurfaceInputToGBufferNode(surfaceNode, "base_color", gbufNode, "base_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "base_weight", gbufNode, "base_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "base_metalness", gbufNode, "metalness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "specular_roughness", gbufNode, "roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "geometry_normal", gbufNode, "normal", "vector3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emission_color", gbufNode, "emission_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emission_luminance", gbufNode, "emission_luminance", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "geometry_opacity", gbufNode, "opacity", "float");
        }

        // Generate real MaterialX procedural GLSL via our VkShaderGenerator subclass
        mx::ShaderGeneratorPtr generator = UsdVkGBufferShaderGenerator::create();

        mx::DefaultColorManagementSystemPtr cms = mx::DefaultColorManagementSystem::create(generator->getTarget());
        if (cms) {
            cms->loadLibrary(stdLib);
            generator->setColorManagementSystem(cms);
        }

        mx::UnitSystemPtr unitSystem = mx::UnitSystem::create(generator->getTarget());
        if (unitSystem) {
            unitSystem->loadLibrary(stdLib);
            mx::UnitConverterRegistryPtr registry = mx::UnitConverterRegistry::create();
            if (mx::UnitTypeDefPtr distDef = stdLib->getUnitTypeDef("distance")) {
                registry->addUnitConverter(distDef, mx::LinearUnitConverter::create(distDef));
            }
            if (mx::UnitTypeDefPtr angleDef = stdLib->getUnitTypeDef("angle")) {
                registry->addUnitConverter(angleDef, mx::LinearUnitConverter::create(angleDef));
            }
            unitSystem->setUnitConverterRegistry(registry);
            generator->setUnitSystem(unitSystem);
        }

        mx::GenContext context(generator);
        mx::FileSearchPath codeSearchPath;
        codeSearchPath.append(mx::FilePath(stdlibRootDir.string()));
        codeSearchPath.append(mx::FilePath(stdlibLibrariesDir.string()));
        if (!baseDir.empty()) {
            codeSearchPath.append(mx::FilePath(baseDir.string()));
        }
        context.registerSourceCodeSearchPath(codeSearchPath);
        generator->registerTypeDefs(userDoc);

        mx::VkResourceBindingContextPtr vkBindingCtx = mx::VkResourceBindingContext::create(0);
        context.pushUserData(mx::HW::USER_DATA_BINDING_CONTEXT, vkBindingCtx);

        mx::GenOptions& genOpts = context.getOptions();
        genOpts.targetColorSpaceOverride = opts.targetColorSpace;
        genOpts.shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;
        genOpts.hwTransparency = mx::isTransparentSurface(targetElement, generator->getTarget());
        artifact.isTransparent = genOpts.hwTransparency;

        const std::string shaderName = sanitizeIdentifier(artifact.materialName, "mtlx_gbuffer");
        mx::ShaderPtr mxShader = generator->generate(shaderName + "_gbuf", gbufNode, context);
        if (!mxShader) {
            artifact.errorMessage =
                "UsdVkGBufferShaderGenerator::generate returned null for '" + artifact.materialName + "'";
            SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
            return artifact;
        }

        const mx::ShaderStage& pixelStage = mxShader->getStage(mx::Stage::PIXEL);
        artifact.vertexGlsl = getEmbeddedGBufferVertexGlsl();
        artifact.fragmentGlsl = pixelStage.getSourceCode();

        if (artifact.fragmentGlsl.empty()) {
            artifact.errorMessage = "Empty G-Buffer fragment GLSL for '" + artifact.materialName + "'";
            return artifact;
        }

        // Reflection metadata from MaterialX pixel stage
        std::set<std::string> seenTextures;
        extractStageReflection(pixelStage, generator->getSyntax(), "pixel", artifact, seenTextures);

        // Deterministic content hash (distinct namespace from forward shader hash!)
        uint64_t combinedHash = hashString64("gbuffer_mrt_v1|", inputContentHash);
        combinedHash = hashString64(artifact.materialName, combinedHash);
        combinedHash = hashString64(artifact.vertexGlsl, combinedHash);
        combinedHash = hashString64(artifact.fragmentGlsl, combinedHash);
        combinedHash = hashString64(opts.optimizeSpirv ? "opt1" : "opt0", combinedHash);
        artifact.contentHash = combinedHash;
        artifact.contentHashHex = formatHashHex(combinedHash);

        if (opts.emitSurfaceEvalSnippet && artifact.hasExtractedOpenPBR) {
            artifact.surfaceEvalGlsl = owner.compileSurfaceEvalGLSL(artifact.extractedOpenPBR, "eval_" + shaderName);
        }

        if (opts.compileToSpirv) {
            std::string stageErr;
            if (!compileGlslStageToSpirv(artifact.vertexGlsl, ShaderStageKind::Vertex, shaderName + "_gbuf.vert",
                                         opts.optimizeSpirv, artifact.vertexSpirv, stageErr)) {
                artifact.errorMessage =
                    "G-Buffer vertex SPIR-V compile failed for '" + artifact.materialName + "':\n" + stageErr;
                SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
                return artifact;
            }
            if (!compileGlslStageToSpirv(artifact.fragmentGlsl, ShaderStageKind::Fragment, shaderName + "_gbuf.frag",
                                         opts.optimizeSpirv, artifact.fragmentSpirv, stageErr)) {
                artifact.errorMessage =
                    "G-Buffer fragment SPIR-V compile failed for '" + artifact.materialName + "':\n" + stageErr;
                SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
                return artifact;
            }
        }

        artifact.success = true;
        return artifact;
    } catch (const std::exception& e) {
        artifact.errorMessage =
            std::string("MaterialX G-Buffer specialization exception for '") + sourceLabel + "': " + e.what();
        SPDLOG_ERROR("MaterialXCompiler::compileGBuffer: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileGBufferShader(const std::filesystem::path& mtlxFilePath,
                                                                 const std::string& materialName,
                                                                 const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = mtlxFilePath.string();

    std::error_code ec;
    if (!std::filesystem::exists(mtlxFilePath, ec) || ec) {
        artifact.errorMessage = "MaterialX file not found: " + mtlxFilePath.string();
        SPDLOG_ERROR("MaterialXCompiler::compileGBufferShader: {}", artifact.errorMessage);
        return artifact;
    }

    std::ifstream in(mtlxFilePath, std::ios::binary);
    if (!in.is_open()) {
        artifact.errorMessage = "Failed to open MaterialX file: " + mtlxFilePath.string();
        return artifact;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string rawXml = buffer.str();
    const uint64_t xmlHash = hashString64(rawXml);

    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (mtlxFilePath.has_parent_path()) {
            readSearchPath.append(mx::FilePath(mtlxFilePath.parent_path().string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlString(doc, rawXml, readSearchPath);

        return m_impl->compileGBufferDocumentInternal(*this, doc, materialName, mtlxFilePath.string(),
                                                      mtlxFilePath.parent_path(), xmlHash, opts);
    } catch (const std::exception& e) {
        artifact.errorMessage = "Failed to parse MaterialX file '" + mtlxFilePath.string() + "': " + e.what();
        SPDLOG_ERROR("MaterialXCompiler::compileGBufferShader: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileGBufferFromXml(const std::string& xmlSource,
                                                                  const std::string& materialName,
                                                                  const std::filesystem::path& baseDir,
                                                                  const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = "<inline_xml>";

    if (xmlSource.empty()) {
        artifact.errorMessage = "Empty MaterialX XML source";
        return artifact;
    }

    const uint64_t xmlHash = hashString64(xmlSource);

    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (!baseDir.empty()) {
            readSearchPath.append(mx::FilePath(baseDir.string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlString(doc, xmlSource, readSearchPath);

        return m_impl->compileGBufferDocumentInternal(*this, doc, materialName, "<inline_xml>", baseDir, xmlHash, opts);
    } catch (const std::exception& e) {
        artifact.errorMessage = std::string("Failed to parse MaterialX XML string: ") + e.what();
        SPDLOG_ERROR("MaterialXCompiler::compileGBufferFromXml: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileUvBakeShader(const std::filesystem::path& mtlxFilePath,
                                                                const std::string& materialName,
                                                                const CompileOptions& opts) const {
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = mtlxFilePath.string();

    std::error_code ec;
    if (mtlxFilePath.empty() || !std::filesystem::exists(mtlxFilePath, ec) || ec) {
        artifact.errorMessage = "MaterialX file not found: " + mtlxFilePath.string();
        return artifact;
    }

    std::ifstream in(mtlxFilePath, std::ios::binary);
    if (!in.is_open()) {
        artifact.errorMessage = "Failed to open MaterialX file: " + mtlxFilePath.string();
        return artifact;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string rawXml = buffer.str();
    const uint64_t xmlHash = hashString64(rawXml);

    std::lock_guard<std::mutex> lock(m_impl->compileMutex);
    if (!m_impl->initialized || !m_impl->stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    try {
        mx::DocumentPtr userDoc = mx::createDocument();
        userDoc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        const std::filesystem::path baseDir = mtlxFilePath.parent_path();
        if (!baseDir.empty()) {
            readSearchPath.append(mx::FilePath(baseDir.string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlString(userDoc, rawXml, readSearchPath);

        std::vector<mx::TypedElementPtr> renderables = mx::findRenderableElements(userDoc);
        mx::TypedElementPtr targetElement;
        if (!renderables.empty()) {
            if (materialName.empty()) {
                targetElement = renderables.front();
            } else {
                for (const auto& elem : renderables) {
                    if (elem && elem->getName() == materialName) {
                        targetElement = elem;
                        break;
                    }
                }
                if (!targetElement) {
                    if (mx::ElementPtr byName = userDoc->getChild(materialName)) {
                        targetElement = byName->asA<mx::TypedElement>();
                    }
                }
            }
        }
        if (!targetElement) {
            artifact.errorMessage = "No renderable material found in '" + mtlxFilePath.string() + "'";
            return artifact;
        }
        artifact.materialName = targetElement->getName();

        mx::NodePtr surfaceNode = findSurfaceShaderForElement(targetElement);
        if (!surfaceNode) {
            artifact.errorMessage = "Material '" + artifact.materialName + "' has no surface shader";
            return artifact;
        }

        if (extractParamsFromSurfaceNode(surfaceNode, artifact.materialName, mtlxFilePath.string(), baseDir,
                                         artifact.extractedOpenPBR)) {
            artifact.hasExtractedOpenPBR = true;
        }

        if (!userDoc->getNodeDef("ND_usd_vk_uvbake_pack")) {
            mx::NodeDefPtr bakeDef = userDoc->addNodeDef("ND_usd_vk_uvbake_pack", "color4", "usd_vk_uvbake_pack");
            bakeDef->addInput("base_color", "color3")->setValue(mx::Color3(0.8f, 0.8f, 0.8f));
            bakeDef->addInput("base_weight", "float")->setValue(1.0f);
            bakeDef->addInput("metalness", "float")->setValue(0.0f);
            bakeDef->addInput("roughness", "float")->setValue(0.3f);
            {
                mx::InputPtr nInp = bakeDef->addInput("normal", "vector3");
                nInp->setDefaultGeomPropString("Nworld");
            }
            bakeDef->addInput("emission_color", "color3")->setValue(mx::Color3(0.0f, 0.0f, 0.0f));
            bakeDef->addInput("emission_luminance", "float")->setValue(0.0f);
            bakeDef->addInput("opacity", "float")->setValue(1.0f);
            bakeDef->addInput("transmission_weight", "float")->setValue(0.0f);
            bakeDef->addInput("coat_roughness", "float")->setValue(0.0f);
            bakeDef->addInput("fuzz_weight", "float")->setValue(0.0f);
            bakeDef->addInput("coat_weight", "float")->setValue(0.0f);
        }
        if (!userDoc->getImplementation("IM_usd_vk_uvbake_pack_genglsl")) {
            mx::ImplementationPtr impl = userDoc->addImplementation("IM_usd_vk_uvbake_pack_genglsl");
            impl->setNodeDefString("ND_usd_vk_uvbake_pack");
            impl->setTarget("genglsl");
        }

        const std::string bakeNodeName = "__usd_vk_uvbake_" + sanitizeIdentifier(artifact.materialName, "mat");
        if (mx::NodePtr existing = userDoc->getNode(bakeNodeName)) {
            userDoc->removeNode(bakeNodeName);
        }
        mx::NodePtr bakeNode = userDoc->addNode("usd_vk_uvbake_pack", bakeNodeName, "color4");
        bakeNode->setNodeDefString("ND_usd_vk_uvbake_pack");

        const std::string& surfCat = surfaceNode->getCategory();
        if (surfCat == "UsdPreviewSurface") {
            wireSurfaceInputToGBufferNode(surfaceNode, "diffuseColor", bakeNode, "base_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "metallic", bakeNode, "metalness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "roughness", bakeNode, "roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "normal", bakeNode, "normal", "vector3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emissiveColor", bakeNode, "emission_color", "color3");
            bakeNode->getInput("emission_luminance")->setValue(100.0f);
            wireSurfaceInputToGBufferNode(surfaceNode, "opacity", bakeNode, "opacity", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "clearcoat", bakeNode, "coat_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "clearcoatRoughness", bakeNode, "coat_roughness", "float");
        } else if (surfCat == "standard_surface") {
            wireSurfaceInputToGBufferNode(surfaceNode, "base_color", bakeNode, "base_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "base", bakeNode, "base_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "metalness", bakeNode, "metalness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "specular_roughness", bakeNode, "roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "normal", bakeNode, "normal", "vector3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emission_color", bakeNode, "emission_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "transmission", bakeNode, "transmission_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "coat", bakeNode, "coat_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "coat_roughness", bakeNode, "coat_roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "sheen", bakeNode, "fuzz_weight", "float");
        } else {
            wireSurfaceInputToGBufferNode(surfaceNode, "base_color", bakeNode, "base_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "base_weight", bakeNode, "base_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "base_metalness", bakeNode, "metalness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "specular_roughness", bakeNode, "roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "geometry_normal", bakeNode, "normal", "vector3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emission_color", bakeNode, "emission_color", "color3");
            wireSurfaceInputToGBufferNode(surfaceNode, "emission_luminance", bakeNode, "emission_luminance", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "geometry_opacity", bakeNode, "opacity", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "transmission_weight", bakeNode, "transmission_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "coat_roughness", bakeNode, "coat_roughness", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "fuzz_weight", bakeNode, "fuzz_weight", "float");
            wireSurfaceInputToGBufferNode(surfaceNode, "coat_weight", bakeNode, "coat_weight", "float");
        }

        mx::ShaderGeneratorPtr generator = UsdVkGBufferShaderGenerator::create(nullptr, /*uvBakeMode=*/true);
        mx::DefaultColorManagementSystemPtr cms = mx::DefaultColorManagementSystem::create(generator->getTarget());
        if (cms) {
            cms->loadLibrary(m_impl->stdLib);
            generator->setColorManagementSystem(cms);
        }

        mx::GenContext genCtx(generator);
        mx::FileSearchPath codeSearchPath;
        codeSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        codeSearchPath.append(mx::FilePath(m_impl->stdlibLibrariesDir.string()));
        if (!baseDir.empty()) {
            codeSearchPath.append(mx::FilePath(baseDir.string()));
        }
        genCtx.registerSourceCodeSearchPath(codeSearchPath);
        generator->registerTypeDefs(userDoc);

        mx::VkResourceBindingContextPtr vkBindingCtx = mx::VkResourceBindingContext::create(0);
        genCtx.pushUserData(mx::HW::USER_DATA_BINDING_CONTEXT, vkBindingCtx);
        genCtx.getOptions().targetColorSpaceOverride = opts.targetColorSpace;
        genCtx.getOptions().shaderInterfaceType = mx::SHADER_INTERFACE_REDUCED;

        const std::string shaderName = sanitizeIdentifier(artifact.materialName, "mtlx_uvbake");
        mx::ShaderPtr mxShader = generator->generate(shaderName + "_uvbake", bakeNode, genCtx);
        if (!mxShader) {
            artifact.errorMessage =
                "UsdVkGBufferShaderGenerator(uvBake) returned null for '" + artifact.materialName + "'";
            return artifact;
        }

        const mx::ShaderStage& pixelStage = mxShader->getStage(mx::Stage::PIXEL);
        artifact.vertexGlsl =
            "#version 460\n"
            "layout(location = 0) out vec2 outUV;\n"
            "void main() {\n"
            "    vec2 pos = vec2((gl_VertexIndex == 1) ? 3.0 : -1.0, (gl_VertexIndex == 2) ? 3.0 : -1.0);\n"
            "    outUV = pos * 0.5 + 0.5;\n"
            "    gl_Position = vec4(pos, 0.0, 1.0);\n"
            "}\n";
        artifact.fragmentGlsl = pixelStage.getSourceCode();
        if (artifact.fragmentGlsl.empty()) {
            artifact.errorMessage = "Empty UV-bake fragment GLSL";
            return artifact;
        }

        std::set<std::string> seenTextures;
        extractStageReflection(pixelStage, generator->getSyntax(), "pixel", artifact, seenTextures);

        uint64_t combinedHash = hashString64("uvbake_mrt_v1|", xmlHash);
        combinedHash = hashString64(artifact.materialName, combinedHash);
        combinedHash = hashString64(artifact.fragmentGlsl, combinedHash);
        artifact.contentHash = combinedHash;
        artifact.contentHashHex = formatHashHex(combinedHash);

        if (opts.compileToSpirv) {
            std::string stageErr;
            if (!m_impl->compileGlslStageToSpirv(artifact.vertexGlsl, ShaderStageKind::Vertex,
                                                 shaderName + "_uvbake.vert", opts.optimizeSpirv, artifact.vertexSpirv,
                                                 stageErr)) {
                artifact.errorMessage = "UV-bake vertex SPIR-V compile failed: " + stageErr;
                return artifact;
            }
            if (!m_impl->compileGlslStageToSpirv(artifact.fragmentGlsl, ShaderStageKind::Fragment,
                                                 shaderName + "_uvbake.frag", opts.optimizeSpirv,
                                                 artifact.fragmentSpirv, stageErr)) {
                artifact.errorMessage = "UV-bake fragment SPIR-V compile failed: " + stageErr;
                return artifact;
            }
        }

        artifact.success = true;
        return artifact;
    } catch (const std::exception& e) {
        artifact.errorMessage = std::string("compileUvBakeShader failed: ") + e.what();
        return artifact;
    }
}

BakedProceduralMaps MaterialXCompiler::bakeProceduralMaps(const std::filesystem::path& mtlxFilePath,
                                                          const std::string& materialName, uint32_t resolution) const {
    BakedProceduralMaps result{};
    const uint32_t bakeRes = std::clamp(resolution, 16u, 2048u);

    std::error_code ec;
    if (mtlxFilePath.empty() || !std::filesystem::exists(mtlxFilePath, ec) || ec) {
        result.errorMessage = "MaterialX file not found: " + mtlxFilePath.string();
        return result;
    }

    std::filesystem::path stdlibRootCopy;
    if (m_impl) {
        std::lock_guard<std::mutex> lock(m_impl->compileMutex);
        if (m_impl->initialized) {
            stdlibRootCopy = m_impl->stdlibRootDir;
        }
    }

    try {
        mx::DocumentPtr doc = mx::createDocument();
        mx::FileSearchPath searchPath;
        if (mtlxFilePath.has_parent_path()) {
            searchPath.append(mx::FilePath(mtlxFilePath.parent_path().string()));
        }
        if (!stdlibRootCopy.empty()) {
            searchPath.append(mx::FilePath(stdlibRootCopy.string()));
        }
        mx::readFromXmlFile(doc, mx::FilePath(mtlxFilePath.string()), searchPath);

        mx::NodePtr matNode = !materialName.empty() ? doc->getNode(materialName) : nullptr;
        mx::NodePtr surfaceNode;
        if (matNode && matNode->getType() == mx::MATERIAL_TYPE_STRING) {
            if (mx::InputPtr ssInp = matNode->getInput("surfaceshader")) {
                surfaceNode = ssInp->getConnectedNode();
            }
        }
        if (!surfaceNode) {
            for (const mx::NodePtr& n : doc->getNodes()) {
                const std::string& cat = n->getCategory();
                if (cat == "open_pbr_surface" || cat == "standard_surface" || cat == "UsdPreviewSurface") {
                    if (materialName.empty() || n->getName().find(materialName) != std::string::npos) {
                        surfaceNode = n;
                        break;
                    }
                }
            }
        }
        if (!surfaceNode) {
            result.errorMessage = "Surface shader not found for '" + materialName + "'";
            return result;
        }

        const std::string& surfCat = surfaceNode->getCategory();
        const char* baseColorInpName = (surfCat == "UsdPreviewSurface") ? "diffuseColor" : "base_color";
        const char* metalInpName = (surfCat == "UsdPreviewSurface")
                                       ? "metallic"
                                       : ((surfCat == "standard_surface") ? "metalness" : "base_metalness");
        const char* roughInpName = (surfCat == "UsdPreviewSurface") ? "roughness" : "specular_roughness";
        const char* normalInpName = (surfCat == "open_pbr_surface") ? "geometry_normal" : "normal";
        const char* fuzzInpName = (surfCat == "standard_surface") ? "sheen" : "fuzz_weight";

        auto hasGraphInput = [&](const char* inputName) -> bool {
            mx::InputPtr inp = surfaceNode->getInput(inputName);
            return inp && (inp->hasNodeName() || inp->hasNodeGraphString());
        };

        const bool bakeBaseColor = hasGraphInput(baseColorInpName);
        const bool bakeMetal = hasGraphInput(metalInpName);
        const bool bakeRough = hasGraphInput(roughInpName);
        const bool bakeNormal = hasGraphInput(normalInpName);
        const bool bakeFuzz = hasGraphInput(fuzzInpName);

        if (!bakeBaseColor && !bakeMetal && !bakeRough && !bakeNormal && !bakeFuzz) {
            result.errorMessage = "Material '" + materialName + "' has no procedural graph inputs to bake";
            return result;
        }

        const size_t texelCount = static_cast<size_t>(bakeRes) * bakeRes;
        result.resolution = bakeRes;
        result.hasBaseColor = bakeBaseColor;
        result.hasMetalness = bakeMetal;
        result.hasRoughness = bakeRough;
        result.hasNormal = bakeNormal;
        result.hasFuzzWeight = bakeFuzz;

        if (bakeBaseColor)
            result.baseColorRgbaFloat.resize(texelCount * 4u);
        if (bakeMetal)
            result.metalnessRgba8.resize(texelCount * 4u);
        if (bakeRough)
            result.roughnessRgba8.resize(texelCount * 4u);
        if (bakeNormal)
            result.normalRgba8.resize(texelCount * 4u);

        double fuzzAccum = 0.0;
        for (uint32_t y = 0; y < bakeRes; ++y) {
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(bakeRes);
            for (uint32_t x = 0; x < bakeRes; ++x) {
                const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(bakeRes);
                const size_t idx = (static_cast<size_t>(y) * bakeRes + x) * 4u;

                const float theta = u * glm::two_pi<float>();
                const float phi = v * glm::pi<float>();
                BakeEvalContext evalCtx{};
                evalCtx.uv = glm::vec2(u, v);
                evalCtx.objPos =
                    glm::vec3(std::sin(phi) * std::cos(theta), std::cos(phi), std::sin(phi) * std::sin(theta)) * 0.45f;

                if (bakeBaseColor) {
                    auto c = evalBakeInput(surfaceNode, baseColorInpName,
                                           BakeEvalValue{glm::vec4(0.8f, 0.8f, 0.8f, 1.0f), 3}, evalCtx, 0);
                    result.baseColorRgbaFloat[idx + 0] = std::max(c.v.r, 0.0f);
                    result.baseColorRgbaFloat[idx + 1] = std::max(c.v.g, 0.0f);
                    result.baseColorRgbaFloat[idx + 2] = std::max(c.v.b, 0.0f);
                    result.baseColorRgbaFloat[idx + 3] = 1.0f;
                }
                if (bakeMetal) {
                    auto m = evalBakeInput(surfaceNode, metalInpName, BakeEvalValue{glm::vec4(0.0f), 1}, evalCtx, 0);
                    const uint8_t b = static_cast<uint8_t>(std::lround(std::clamp(m.v.x, 0.0f, 1.0f) * 255.0f));
                    result.metalnessRgba8[idx + 0] = b;
                    result.metalnessRgba8[idx + 1] = b;
                    result.metalnessRgba8[idx + 2] = b;
                    result.metalnessRgba8[idx + 3] = 255u;
                }
                if (bakeRough) {
                    auto r = evalBakeInput(surfaceNode, roughInpName, BakeEvalValue{glm::vec4(0.3f), 1}, evalCtx, 0);
                    const uint8_t b = static_cast<uint8_t>(std::lround(std::clamp(r.v.x, 0.0f, 1.0f) * 255.0f));
                    result.roughnessRgba8[idx + 0] = b;
                    result.roughnessRgba8[idx + 1] = b;
                    result.roughnessRgba8[idx + 2] = b;
                    result.roughnessRgba8[idx + 3] = 255u;
                }
                if (bakeNormal) {
                    auto n = evalBakeInput(surfaceNode, normalInpName,
                                           BakeEvalValue{glm::vec4(0.5f, 0.5f, 1.0f, 1.0f), 3}, evalCtx, 0);
                    result.normalRgba8[idx + 0] =
                        static_cast<uint8_t>(std::lround(std::clamp(n.v.x, 0.0f, 1.0f) * 255.0f));
                    result.normalRgba8[idx + 1] =
                        static_cast<uint8_t>(std::lround(std::clamp(n.v.y, 0.0f, 1.0f) * 255.0f));
                    result.normalRgba8[idx + 2] =
                        static_cast<uint8_t>(std::lround(std::clamp(n.v.z, 0.0f, 1.0f) * 255.0f));
                    result.normalRgba8[idx + 3] = 255u;
                }
                if (bakeFuzz) {
                    auto fz = evalBakeInput(surfaceNode, fuzzInpName, BakeEvalValue{glm::vec4(0.0f), 1}, evalCtx, 0);
                    fuzzAccum += std::clamp(fz.v.x, 0.0f, 1.0f);
                }
            }
        }

        if (bakeFuzz && texelCount > 0) {
            result.averageFuzzWeight = static_cast<float>(fuzzAccum / static_cast<double>(texelCount));
        }

        result.valid = true;
        return result;
    } catch (const std::exception& e) {
        result.errorMessage = std::string("bakeProceduralMaps failed: ") + e.what();
        SPDLOG_WARN("MaterialXCompiler::bakeProceduralMaps('{}', '{}'): {}", mtlxFilePath.string(), materialName,
                    e.what());
        return result;
    }
}

} // namespace usd_vk
