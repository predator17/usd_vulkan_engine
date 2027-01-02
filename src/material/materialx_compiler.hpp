#pragma once

#include "material/openpbr_material.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace usd_vk {

// ============================================================================
// Reflection & Compilation Artifact Structures
// ============================================================================

struct ShaderUniformMember {
    std::string name;
    std::string type;
    std::string defaultValue;
    std::string path;
};

struct ShaderUniformBlockInfo {
    std::string name;
    std::string stage; // "vertex" or "pixel"
    uint32_t binding = 0;
    std::vector<ShaderUniformMember> members;
};

struct ShaderSamplerBindingInfo {
    std::string name;
    std::string stage; // "vertex" or "pixel"
    uint32_t binding = 0;
    std::string filePath;
    std::string colorspace;
};

struct ShaderVertexInputInfo {
    std::string name;
    std::string type;
    uint32_t location = 0;
};

struct MaterialCompiledArtifact {
    bool success = false;
    std::string errorMessage;

    std::string materialName;
    std::string sourcePath;
    uint64_t contentHash = 0;
    std::string contentHashHex;

    std::string vertexGlsl;
    std::string fragmentGlsl;
    std::string surfaceEvalGlsl;

    std::vector<uint32_t> vertexSpirv;
    std::vector<uint32_t> fragmentSpirv;

    std::vector<ShaderVertexInputInfo> vertexInputs;
    std::vector<ShaderUniformBlockInfo> uniformBlocks;
    std::vector<ShaderSamplerBindingInfo> samplerBindings;
    std::vector<std::string> referencedTextures;

    bool hasExtractedOpenPBR = false;
    OpenPBRParams extractedOpenPBR;
    bool isTransparent = false;

    bool hasValidSpirv() const {
        return success && !vertexSpirv.empty() && vertexSpirv[0] == 0x07230203u && !fragmentSpirv.empty() &&
               fragmentSpirv[0] == 0x07230203u;
    }
};

struct MaterialCompileOptions {
    bool compileToSpirv = true;
    bool optimizeSpirv = false;
    bool bindDefaultLights = true;
    bool emitSurfaceEvalSnippet = true;
    uint32_t maxActiveLightSources = 3;
    std::string targetColorSpace = "lin_rec709";
};

struct BakedProceduralMaps {
    std::vector<float> baseColorRgbaFloat; // Linear RGBA32F (resolution * resolution * 4)
    std::vector<uint8_t> metalnessRgba8;   // Linear RGBA8 (resolution * resolution * 4)
    std::vector<uint8_t> roughnessRgba8;   // Linear RGBA8 (resolution * resolution * 4)
    std::vector<uint8_t> normalRgba8;      // Tangent-space [0..255] RGBA8 (resolution * resolution * 4)
    std::string errorMessage;

    uint32_t resolution = 0;
    float averageFuzzWeight = 0.0f;

    bool valid = false;
    bool hasBaseColor = false;
    bool hasMetalness = false;
    bool hasRoughness = false;
    bool hasNormal = false;
    bool hasFuzzWeight = false;
};

// ============================================================================
// Official ASWF MaterialX v1.39.6 Vulkan ShaderGen + shaderc Compiler
// ============================================================================

/**
 * @brief Compiles MaterialX v1.39.6 documents, procedural nodegraphs, and OpenPBR v1.1.2
 *        material descriptions into Vulkan 1.3 / SPIR-V 1.6 vertex & fragment shaders.
 *
 * Uses `MaterialX::VkShaderGenerator` + `MaterialX::VkResourceBindingContext` for GLSL 450
 * code generation and in-process `shaderc` for Vulkan 1.3 / SPIR-V 1.6 compilation.
 */
class MaterialXCompiler {
public:
    using CompileOptions = MaterialCompileOptions;

    enum class ShaderStageKind : uint32_t { Vertex = 0, Fragment = 1 };

    /// Optional external GLSL->SPIR-V compiler hook (defaults to in-process libshaderc Vulkan 1.3 / SPIR-V 1.6)
    using GlslCompileHook =
        std::function<bool(const std::string& glslSource, ShaderStageKind stage, const std::string& sourceName,
                           bool optimize, std::vector<uint32_t>& outSpirv, std::string& outError)>;

    MaterialXCompiler();
    ~MaterialXCompiler();

    MaterialXCompiler(const MaterialXCompiler&) = delete;
    MaterialXCompiler& operator=(const MaterialXCompiler&) = delete;

    /**
     * @brief Initialize MaterialX standard libraries (`third_party/openusd/deps/materialx/1.39.6/libraries`).
     *
     * Search order:
     *  1. Explicit `stdlibSearchPath` argument (either `.../libraries` or its parent directory)
     *  2. `MATERIALX_SEARCH_PATH` environment variable
     *  3. Compile-time `MATERIALX_STDLIB_DIR` macro from CMake
     *  4. Relative walk from current working directory (`third_party/openusd/deps/materialx/1.39.6/libraries`,
     *     with legacy `OpenUSD/deps/materialx/1.39.6/libraries` fallback)
     */
    bool initialize(const std::filesystem::path& stdlibSearchPath = {});

    bool isInitialized() const;
    const std::filesystem::path& getStdlibPath() const;
    const std::filesystem::path& getSearchRootPath() const;

    void setGlslCompileHook(GlslCompileHook hook);

    /**
     * @brief Enumerate all renderable material / surface shader names in a `.mtlx` file.
     */
    std::vector<std::string> listMaterialsInFile(const std::filesystem::path& mtlxPath) const;

    /**
     * @brief Compile a `.mtlx` file (and optional named material; defaults to first renderable material).
     */
    MaterialCompiledArtifact compileFromFile(const std::filesystem::path& mtlxPath,
                                             const std::string& materialName = {},
                                             const CompileOptions& opts = {}) const;

    /**
     * @brief Compile a raw MaterialX XML string (with optional base directory for relative textures).
     */
    MaterialCompiledArtifact compileFromXmlString(const std::string& xmlSource, const std::string& materialName = {},
                                                  const std::filesystem::path& baseDir = {},
                                                  const CompileOptions& opts = {}) const;

    /**
     * @brief Build an official `ND_open_pbr_surface_surfaceshader` (v1.1.2) MaterialX document
     *        from `OpenPBRParams` and compile via `VkShaderGenerator` -> `shaderc`.
     */
    MaterialCompiledArtifact compileFromOpenPBR(const OpenPBRParams& params,
                                                const std::string& materialName = "OpenPBRMaterial",
                                                const CompileOptions& opts = {}) const;

    /**
     * @brief Translate `UsdPreviewSurfaceParams` to OpenPBR v1.1.2 and compile via MaterialX -> SPIR-V.
     */
    MaterialCompiledArtifact compileFromUsdPreviewSurface(const UsdPreviewSurfaceParams& params,
                                                          const std::string& materialName = "UsdPreviewSurfaceMaterial",
                                                          const CompileOptions& opts = {}) const;

    /**
     * @brief Synthesize an official MaterialX v1.39 XML document (`ND_open_pbr_surface_surfaceshader` v1.1.2)
     *        representing `OpenPBRParams` (all 8 lobes + optional texture graphs).
     */
    std::string buildOpenPBRMaterialXDocument(const OpenPBRParams& params,
                                              const std::string& materialName = "OpenPBRMaterial") const;

    /**
     * @brief Generate a standalone GLSL 460 surface-evaluation helper for Phase 3C G-buffer / RT shaders.
     */
    std::string compileSurfaceEvalGLSL(const OpenPBRParams& params,
                                       const std::string& functionName = "evalOpenPBRSurfaceParams") const;

    /**
     * @brief Compile a `.mtlx` file into a Vulkan 1.3 / GLSL 460 G-Buffer MRT shader pair
     *        matching the engine's exact `gbuffer.vert` interface and 5-attachment G-Buffer layout.
     *
     * Uses official ASWF MaterialX v1.39.6 `VkShaderGenerator` + `VkResourceBindingContext`
     * to emit real procedural nodegraph GLSL functions and compiles both stages via `shaderc`
     * to SPIR-V 1.6.
     */
    MaterialCompiledArtifact compileGBufferShader(const std::filesystem::path& mtlxFilePath,
                                                  const std::string& materialName = {},
                                                  const CompileOptions& opts = {}) const;

    /**
     * @brief Compile raw MaterialX XML into a Vulkan 1.3 / GLSL 460 G-Buffer MRT shader pair
     *        matching `gbuffer.vert` and our 5-attachment deferred G-Buffer MRT layout.
     */
    MaterialCompiledArtifact compileGBufferFromXml(const std::string& xmlSource, const std::string& materialName = {},
                                                   const std::filesystem::path& baseDir = {},
                                                   const CompileOptions& opts = {}) const;

    /**
     * @brief Compile a `.mtlx` procedural nodegraph into a standalone fullscreen UV-bake 4-MRT
     *        Vulkan 1.3 / GLSL 460 shader pair reusing `UsdVkGBufferShaderGenerator`.
     *
     * MRT outputs (`R16G16B16A16_SFLOAT`):
     *  - location 0: `(baseColor * baseWeight, metalness)`
     *  - location 1: `(tangentSpaceNormal * 0.5 + 0.5, specularRoughness)`
     *  - location 2: `(emissiveRadiance, opacity)`
     *  - location 3: `(transmissionWeight, coatRoughness, fuzzWeight, coatWeight)`
     */
    MaterialCompiledArtifact compileUvBakeShader(const std::filesystem::path& mtlxFilePath,
                                                 const std::string& materialName = {},
                                                 const CompileOptions& opts = {}) const;

    /**
     * @brief Evaluate procedural MaterialX nodegraphs on CPU into texture maps (albedo, metalness,
     *        roughness, tangent-space normal, average fuzz weight) for surface-cache / RT fallback.
     *
     * Encapsulates all MaterialX DAG traversal inside `usd_vk_material` so render-layer code
     * never needs direct `<MaterialXCore/...>` includes.
     */
    BakedProceduralMaps bakeProceduralMaps(const std::filesystem::path& mtlxFilePath,
                                           const std::string& materialName = {}, uint32_t resolution = 256u) const;

    /**
     * @brief Inspect a `.mtlx` file and extract constant OpenPBR parameters, texture paths, and
     *        whether procedural MaterialX nodegraphs are present.
     */
    bool extractOpenPBRParams(const std::filesystem::path& mtlxPath, const std::string& materialName,
                              OpenPBRParams& outParams) const;

    /**
     * @brief Deterministic 64-bit FNV-1a hash helper (and 16-char lowercase hex formatter).
     */
    static uint64_t hashString64(const std::string& text, uint64_t seed = 14695981039346656037ull);
    static std::string formatHashHex(uint64_t hash);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace usd_vk
