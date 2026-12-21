#include "material/materialx_compiler.hpp"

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
#include <MaterialXGenShader/ShaderStage.h>
#include <MaterialXGenShader/UnitSystem.h>
#include <MaterialXGenShader/Util.h>

#include <shaderc/shaderc.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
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
    return !p.empty() &&
           std::filesystem::is_directory(p, ec) && !ec &&
           std::filesystem::exists(p / "bxdf" / "open_pbr_surface.mtlx", ec) && !ec;
}

std::string sanitizeIdentifier(const std::string& raw, const std::string& fallback) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_') {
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

void parseBindingMapFromGlsl(
    const std::string& glslCode,
    std::unordered_map<std::string, uint32_t>& outBlockBindings,
    std::unordered_map<std::string, uint32_t>& outSamplerBindings)
{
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

void extractStageReflection(
    const mx::ShaderStage& stage,
    const mx::Syntax& syntax,
    const std::string& stageLabel,
    MaterialCompiledArtifact& artifact,
    std::set<std::string>& seenTextures)
{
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
                info.name     = port->getVariable();
                info.type     = syntax.getTypeName(port->getType());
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
        blockInfo.name  = block.getName();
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
                sInfo.name       = port->getVariable();
                sInfo.stage      = stageLabel;
                sInfo.filePath   = port->getValueString();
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
                mem.name         = port->getVariable();
                mem.type         = syntax.getTypeName(port->getType());
                mem.defaultValue = port->getValueString();
                mem.path         = port->getPath();
                blockInfo.members.push_back(std::move(mem));
            }
        }

        if (!blockInfo.members.empty()) {
            artifact.uniformBlocks.push_back(std::move(blockInfo));
        }
    }
}

void inspectUpstreamForTextureOrProcedural(
    const mx::NodePtr& node,
    const std::filesystem::path& baseDir,
    std::string& outTexturePath,
    bool& outIsProcedural,
    std::unordered_set<const mx::Element*>& visited)
{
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

bool extractParamsFromSurfaceNode(
    const mx::NodePtr& surfaceNode,
    const std::string& materialName,
    const std::string& sourcePath,
    const std::filesystem::path& baseDir,
    OpenPBRParams& outParams)
{
    if (!surfaceNode) {
        return false;
    }

    const std::string& category = surfaceNode->getCategory();
    if (category != "open_pbr_surface" && category != "UsdPreviewSurface") {
        return false;
    }

    outParams = OpenPBRParams{};
    outParams.mtlxFilePath     = sourcePath;
    outParams.mtlxMaterialName = materialName;

    auto readFloat = [&](const mx::NodePtr& n, const char* name, float& dst) {
        if (mx::InputPtr inp = n->getInput(name)) {
            if (mx::ValuePtr val = inp->getValue(); val && val->isA<float>()) {
                dst = val->asA<float>();
            }
        }
    };
    auto readBool = [&](const mx::NodePtr& n, const char* name, bool& dst) {
        if (mx::InputPtr inp = n->getInput(name)) {
            if (mx::ValuePtr val = inp->getValue(); val && val->isA<bool>()) {
                dst = val->asA<bool>();
            }
        }
    };
    auto readColor3 = [&](const mx::NodePtr& n, const char* name, glm::vec3& dst) {
        if (mx::InputPtr inp = n->getInput(name)) {
            if (mx::ValuePtr val = inp->getValue(); val && val->isA<mx::Color3>()) {
                mx::Color3 c = val->asA<mx::Color3>();
                dst = glm::vec3(c[0], c[1], c[2]);
            }
        }
    };

    bool anyProcedural = false;
    auto inspectInputConnection = [&](const char* inputName, std::string* dstTexPath) {
        mx::InputPtr inp = surfaceNode->getInput(inputName);
        if (!inp) {
            return;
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
        }
    };

    if (category == "UsdPreviewSurface") {
        UsdPreviewSurfaceParams usd{};
        readColor3(surfaceNode, "diffuseColor", usd.diffuseColor);
        readColor3(surfaceNode, "emissiveColor", usd.emissiveColor);
        readColor3(surfaceNode, "specularColor", usd.specularColor);
        if (mx::InputPtr inp = surfaceNode->getInput("useSpecularWorkflow")) {
            if (mx::ValuePtr val = inp->getValue(); val && val->isA<int>()) {
                usd.useSpecularWorkflow = (val->asA<int>() != 0);
            }
        }
        readFloat(surfaceNode, "metallic", usd.metallic);
        readFloat(surfaceNode, "roughness", usd.roughness);
        readFloat(surfaceNode, "clearcoat", usd.clearcoat);
        readFloat(surfaceNode, "clearcoatRoughness", usd.clearcoatRoughness);
        readFloat(surfaceNode, "opacity", usd.opacity);
        readFloat(surfaceNode, "opacityThreshold", usd.opacityThreshold);
        readFloat(surfaceNode, "ior", usd.ior);
        readFloat(surfaceNode, "occlusion", usd.occlusion);

        inspectInputConnection("diffuseColor", &usd.diffuseColorTex);
        inspectInputConnection("metallic", &usd.metallicTex);
        inspectInputConnection("roughness", &usd.roughnessTex);
        inspectInputConnection("normal", &usd.normalTex);
        inspectInputConnection("emissiveColor", &usd.emissiveColorTex);
        inspectInputConnection("clearcoatRoughness", &usd.clearcoatRoughnessTex);
        inspectInputConnection("opacity", &usd.opacityTex);

        outParams = translateUsdPreviewSurfaceToOpenPBR(usd);
        outParams.mtlxFilePath       = sourcePath;
        outParams.mtlxMaterialName   = materialName;
        outParams.hasProceduralGraph = anyProcedural;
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
    inspectInputConnection("base_color", &outParams.baseColorTex);
    inspectInputConnection("base_metalness", &outParams.metallicTex);
    inspectInputConnection("specular_roughness", &outParams.roughnessTex);
    inspectInputConnection("geometry_normal", &outParams.normalTex);
    inspectInputConnection("emission_color", &outParams.emissionTex);
    inspectInputConnection("coat_roughness", &outParams.coatRoughnessTex);
    inspectInputConnection("transmission_weight", &outParams.transmissionTex);
    inspectInputConnection("geometry_opacity", &outParams.opacityTex);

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

    static std::filesystem::path discoverStdlibLibrariesDir(
        const std::filesystem::path& explicitPath);

    bool compileGlslStageToSpirv(
        const std::string& glslSource,
        ShaderStageKind stage,
        const std::string& sourceName,
        bool optimize,
        std::vector<uint32_t>& outSpirv,
        std::string& outError) const;

    MaterialCompiledArtifact compileDocumentInternal(
        const MaterialXCompiler& owner,
        const mx::DocumentPtr& userDoc,
        const std::string& requestedMaterialName,
        const std::string& sourceLabel,
        const std::filesystem::path& baseDir,
        uint64_t inputContentHash,
        const CompileOptions& opts) const;
};

MaterialXCompiler::MaterialXCompiler()
    : m_impl(std::make_unique<Impl>()) {}

MaterialXCompiler::~MaterialXCompiler() = default;

bool MaterialXCompiler::isInitialized() const {
    return m_impl && m_impl->initialized;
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
    for (unsigned char c : text) {
        h ^= static_cast<uint64_t>(c);
        h *= kFnvPrime;
    }
    return h;
}

std::string MaterialXCompiler::formatHashHex(uint64_t hash) {
    std::ostringstream ss;
    ss << std::hex << std::nouppercase << std::setfill('0') << std::setw(16) << hash;
    return ss.str();
}

std::filesystem::path MaterialXCompiler::Impl::discoverStdlibLibrariesDir(
    const std::filesystem::path& explicitPath)
{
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

    if (const char* envPath = std::getenv("MATERIALX_SEARCH_PATH"); envPath && envPath[0] != '\0') {
        std::string raw(envPath);
        std::istringstream ss(raw);
        std::string segment;
        while (std::getline(ss, segment, ':')) {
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
    m_impl->stdlibRootDir      = librariesDir.parent_path();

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
        SPDLOG_INFO("MaterialXCompiler: Initialized MaterialX v{} stdlib ({} files) from '{}'",
                    mx::getVersionString(), loaded.size(), m_impl->stdlibLibrariesDir.string());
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

std::vector<std::string> MaterialXCompiler::listMaterialsInFile(
    const std::filesystem::path& mtlxPath) const
{
    std::vector<std::string> names;
    if (!m_impl->initialized || mtlxPath.empty()) {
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
        SPDLOG_ERROR("MaterialXCompiler::listMaterialsInFile('{}') failed: {}",
                     mtlxPath.string(), e.what());
    }
    return names;
}

std::string MaterialXCompiler::buildOpenPBRMaterialXDocument(
    const OpenPBRParams& params,
    const std::string& materialName) const
{
    mx::DocumentPtr doc = mx::createDocument();
    doc->setColorSpace("lin_rec709");

    const std::string safeMatName    = sanitizeIdentifier(materialName, "OpenPBRMaterial");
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

        auto bindImageInput = [&](const std::string& texPath,
                                  const char* nodeName,
                                  const char* outName,
                                  const char* surfaceInputName,
                                  const char* mxType,
                                  const char* colorSpace) {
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

        bindImageInput(params.baseColorTex, "tex_base_color", "out_base_color", "base_color", "color3", "srgb_texture");
        bindImageInput(params.metallicTex, "tex_metallic", "out_metallic", "base_metalness", "float", "none");
        bindImageInput(params.roughnessTex, "tex_roughness", "out_roughness", "specular_roughness", "float", "none");
        bindImageInput(params.emissionTex, "tex_emission", "out_emission", "emission_color", "color3", "srgb_texture");
        bindImageInput(params.coatRoughnessTex, "tex_coat_rough", "out_coat_rough", "coat_roughness", "float", "none");
        bindImageInput(params.transmissionTex, "tex_transmission", "out_transmission", "transmission_weight", "float", "none");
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

std::string MaterialXCompiler::compileSurfaceEvalGLSL(
    const OpenPBRParams& params,
    const std::string& functionName) const
{
    const std::string safeFn = sanitizeIdentifier(functionName, "evalOpenPBRSurfaceParams");
    const GpuOpenPBRMaterial gpu = packGpuOpenPBRMaterial(params);

    std::ostringstream ss;
    ss << "// Auto-generated OpenPBR v1.1.2 surface parameter evaluator\n";
    ss << "// Source: " << (params.mtlxMaterialName.empty() ? safeFn : params.mtlxMaterialName) << "\n";
    ss << "GpuOpenPBRMaterial " << safeFn << "() {\n";
    ss << "    GpuOpenPBRMaterial m;\n";
    ss << "    m.baseColorWeight               = vec4(" << formatVec3Glsl(glm::vec3(gpu.baseColorWeight))
       << ", " << formatFloatGlsl(gpu.baseColorWeight.w) << ");\n";
    ss << "    m.baseRoughMetalSpecWeightIor   = vec4("
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.x) << ", "
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.y) << ", "
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.z) << ", "
       << formatFloatGlsl(gpu.baseRoughMetalSpecWeightIor.w) << ");\n";
    ss << "    m.specularColorRoughness        = vec4(" << formatVec3Glsl(glm::vec3(gpu.specularColorRoughness))
       << ", " << formatFloatGlsl(gpu.specularColorRoughness.w) << ");\n";
    ss << "    m.specularAnisoTransWeightDepth = vec4("
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.x) << ", "
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.y) << ", "
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.z) << ", "
       << formatFloatGlsl(gpu.specularAnisoTransWeightDepth.w) << ");\n";
    ss << "    m.transmissionColorOpacity      = vec4(" << formatVec3Glsl(glm::vec3(gpu.transmissionColorOpacity))
       << ", " << formatFloatGlsl(gpu.transmissionColorOpacity.w) << ");\n";
    ss << "    m.coatColorWeight               = vec4(" << formatVec3Glsl(glm::vec3(gpu.coatColorWeight))
       << ", " << formatFloatGlsl(gpu.coatColorWeight.w) << ");\n";
    ss << "    m.coatRoughIorDarkAniso         = vec4("
       << formatFloatGlsl(gpu.coatRoughIorDarkAniso.x) << ", "
       << formatFloatGlsl(gpu.coatRoughIorDarkAniso.y) << ", "
       << formatFloatGlsl(gpu.coatRoughIorDarkAniso.z) << ", "
       << formatFloatGlsl(gpu.coatRoughIorDarkAniso.w) << ");\n";
    ss << "    m.fuzzColorWeight               = vec4(" << formatVec3Glsl(glm::vec3(gpu.fuzzColorWeight))
       << ", " << formatFloatGlsl(gpu.fuzzColorWeight.w) << ");\n";
    ss << "    m.fuzzRoughThinFilm             = vec4("
       << formatFloatGlsl(gpu.fuzzRoughThinFilm.x) << ", "
       << formatFloatGlsl(gpu.fuzzRoughThinFilm.y) << ", "
       << formatFloatGlsl(gpu.fuzzRoughThinFilm.z) << ", "
       << formatFloatGlsl(gpu.fuzzRoughThinFilm.w) << ");\n";
    ss << "    m.emissionColorLuminance        = vec4(" << formatVec3Glsl(glm::vec3(gpu.emissionColorLuminance))
       << ", " << formatFloatGlsl(gpu.emissionColorLuminance.w) << ");\n";
    ss << "    m.geometryParams                = vec4("
       << formatFloatGlsl(gpu.geometryParams.x) << ", "
       << formatFloatGlsl(gpu.geometryParams.y) << ", "
       << formatFloatGlsl(gpu.geometryParams.z) << ", "
       << formatFloatGlsl(gpu.geometryParams.w) << ");\n";
    ss << "    m.subsurfaceColorPad            = vec4(" << formatVec3Glsl(glm::vec3(gpu.subsurfaceColorPad))
       << ", 0.0);\n";
    ss << "    m.texIndices0                   = ivec4(-1, -1, -1, -1);\n";
    ss << "    m.texIndices1                   = ivec4(-1, -1, -1, -1);\n";
    ss << "    m.flags                         = uvec4("
       << gpu.flags.x << "u, " << gpu.flags.y << "u, " << gpu.flags.z << "u, " << gpu.flags.w << "u);\n";
    ss << "    return m;\n";
    ss << "}\n";
    return ss.str();
}

bool MaterialXCompiler::extractOpenPBRParams(
    const std::filesystem::path& mtlxPath,
    const std::string& materialName,
    OpenPBRParams& outParams) const
{
    if (!m_impl->initialized || mtlxPath.empty()) {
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
        return extractParamsFromSurfaceNode(
            surfaceNode, chosen->getName(), mtlxPath.string(), mtlxPath.parent_path(), outParams);
    } catch (const std::exception& e) {
        SPDLOG_ERROR("MaterialXCompiler::extractOpenPBRParams('{}') failed: {}",
                     mtlxPath.string(), e.what());
        return false;
    }
}

bool MaterialXCompiler::Impl::compileGlslStageToSpirv(
    const std::string& glslSource,
    ShaderStageKind stage,
    const std::string& sourceName,
    bool optimize,
    std::vector<uint32_t>& outSpirv,
    std::string& outError) const
{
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
    options.SetOptimizationLevel(optimize ? shaderc_optimization_level_performance
                                          : shaderc_optimization_level_zero);
    if (!optimize) {
        options.SetGenerateDebugInfo();
    }

    const shaderc_shader_kind kind = (stage == ShaderStageKind::Vertex)
                                         ? shaderc_glsl_vertex_shader
                                         : shaderc_glsl_fragment_shader;

    shaderc::SpvCompilationResult result = compiler.CompileGlslToSpv(
        glslSource.data(),
        glslSource.size(),
        kind,
        sourceName.c_str(),
        "main",
        options);

    if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
        outError = result.GetErrorMessage();
        if (outError.empty()) {
            outError = "Unknown shaderc compilation failure";
        }
        return false;
    }

    if (result.GetNumWarnings() > 0) {
        SPDLOG_WARN("MaterialXCompiler: shaderc warnings for '{}':\n{}",
                    sourceName, result.GetErrorMessage());
    }

    outSpirv.assign(result.cbegin(), result.cend());
    if (outSpirv.empty() || outSpirv[0] != 0x07230203u) {
        outError = "shaderc produced invalid or empty SPIR-V for " + sourceName;
        return false;
    }
    return true;
}

MaterialCompiledArtifact MaterialXCompiler::Impl::compileDocumentInternal(
    const MaterialXCompiler& owner,
    const mx::DocumentPtr& userDoc,
    const std::string& requestedMaterialName,
    const std::string& sourceLabel,
    const std::filesystem::path& baseDir,
    uint64_t inputContentHash,
    const CompileOptions& opts) const
{
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = sourceLabel;

    if (!initialized || !stdLib) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    std::lock_guard<std::mutex> lock(compileMutex);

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
            if (extractParamsFromSurfaceNode(
                    surfaceNode, artifact.materialName, sourceLabel, baseDir, artifact.extractedOpenPBR)) {
                artifact.hasExtractedOpenPBR = true;
            }
        }

        // Create official MaterialX v1.39.6 Vulkan GLSL 450 generator + VkResourceBindingContext
        mx::ShaderGeneratorPtr generator = mx::VkShaderGenerator::create();

        // Attach default color management system (linear Rec.709 working space)
        mx::DefaultColorManagementSystemPtr cms =
            mx::DefaultColorManagementSystem::create(generator->getTarget());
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
        genOpts.targetColorSpaceOverride    = opts.targetColorSpace;
        genOpts.hwDirectionalAlbedoMethod   = mx::DIRECTIONAL_ALBEDO_ANALYTIC;
        genOpts.hwSpecularEnvironmentMethod = mx::SPECULAR_ENVIRONMENT_PREFILTER;
        genOpts.hwMaxActiveLightSources     = opts.maxActiveLightSources;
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
        const mx::ShaderStage& pixelStage  = mxShader->getStage(mx::Stage::PIXEL);
        artifact.vertexGlsl   = vertexStage.getSourceCode();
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
        artifact.contentHash    = combinedHash;
        artifact.contentHashHex = formatHashHex(combinedHash);

        // Extract vertex inputs, uniform blocks, sampler bindings, and referenced texture paths
        std::set<std::string> seenTextures;
        extractStageReflection(vertexStage, generator->getSyntax(), "vertex", artifact, seenTextures);
        extractStageReflection(pixelStage, generator->getSyntax(), "pixel", artifact, seenTextures);

        // Optionally synthesize Phase 3C OpenPBR surface evaluation GLSL helper
        if (opts.emitSurfaceEvalSnippet && artifact.hasExtractedOpenPBR) {
            artifact.surfaceEvalGlsl =
                owner.compileSurfaceEvalGLSL(artifact.extractedOpenPBR, "eval_" + shaderName);
        }

        // Compile both generated Vulkan GLSL 450 stages -> Vulkan 1.3 / SPIR-V 1.6 via shaderc
        if (opts.compileToSpirv) {
            std::string stageErr;
            if (!compileGlslStageToSpirv(artifact.vertexGlsl,
                                         ShaderStageKind::Vertex,
                                         shaderName + ".vert",
                                         opts.optimizeSpirv,
                                         artifact.vertexSpirv,
                                         stageErr)) {
                artifact.errorMessage = "Vertex SPIR-V compilation failed for '" +
                                        artifact.materialName + "':\n" + stageErr;
                SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
                return artifact;
            }

            if (!compileGlslStageToSpirv(artifact.fragmentGlsl,
                                         ShaderStageKind::Fragment,
                                         shaderName + ".frag",
                                         opts.optimizeSpirv,
                                         artifact.fragmentSpirv,
                                         stageErr)) {
                artifact.errorMessage = "Fragment SPIR-V compilation failed for '" +
                                        artifact.materialName + "':\n" + stageErr;
                SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
                return artifact;
            }
        }

        artifact.success = true;
        return artifact;
    } catch (const std::exception& e) {
        artifact.errorMessage = std::string("MaterialX exception compiling '") +
                                sourceLabel + "': " + e.what();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileFromFile(
    const std::filesystem::path& mtlxPath,
    const std::string& materialName,
    const CompileOptions& opts) const
{
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = mtlxPath.string();

    if (!m_impl->initialized) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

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

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (mtlxPath.has_parent_path()) {
            readSearchPath.append(mx::FilePath(mtlxPath.parent_path().string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlFile(doc, mx::FilePath(mtlxPath.string()), readSearchPath);

        return m_impl->compileDocumentInternal(
            *this, doc, materialName, mtlxPath.string(), mtlxPath.parent_path(), xmlHash, opts);
    } catch (const std::exception& e) {
        artifact.errorMessage = "Failed to parse MaterialX file '" + mtlxPath.string() + "': " + e.what();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileFromXmlString(
    const std::string& xmlSource,
    const std::string& materialName,
    const std::filesystem::path& baseDir,
    const CompileOptions& opts) const
{
    MaterialCompiledArtifact artifact{};
    artifact.sourcePath = "<inline_xml>";

    if (!m_impl->initialized) {
        artifact.errorMessage = "MaterialXCompiler is not initialized";
        return artifact;
    }

    if (xmlSource.empty()) {
        artifact.errorMessage = "Empty MaterialX XML source";
        return artifact;
    }

    const uint64_t xmlHash = hashString64(xmlSource);

    try {
        mx::DocumentPtr doc = mx::createDocument();
        doc->importLibrary(m_impl->stdLib);

        mx::FileSearchPath readSearchPath;
        if (!baseDir.empty()) {
            readSearchPath.append(mx::FilePath(baseDir.string()));
        }
        readSearchPath.append(mx::FilePath(m_impl->stdlibRootDir.string()));
        mx::readFromXmlString(doc, xmlSource, readSearchPath);

        return m_impl->compileDocumentInternal(
            *this, doc, materialName, "<inline_xml>", baseDir, xmlHash, opts);
    } catch (const std::exception& e) {
        artifact.errorMessage = std::string("Failed to parse MaterialX XML string: ") + e.what();
        SPDLOG_ERROR("MaterialXCompiler: {}", artifact.errorMessage);
        return artifact;
    }
}

MaterialCompiledArtifact MaterialXCompiler::compileFromOpenPBR(
    const OpenPBRParams& params,
    const std::string& materialName,
    const CompileOptions& opts) const
{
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

MaterialCompiledArtifact MaterialXCompiler::compileFromUsdPreviewSurface(
    const UsdPreviewSurfaceParams& params,
    const std::string& materialName,
    const CompileOptions& opts) const
{
    OpenPBRParams openPbr = translateUsdPreviewSurfaceToOpenPBR(params);
    return compileFromOpenPBR(openPbr, materialName, opts);
}

} // namespace usd_vk
