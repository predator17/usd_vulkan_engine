#pragma once

#include "material/materialx_compiler.hpp"
#include "material/openpbr_material.hpp"

#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace usd_vk {

class VulkanContext;

struct CachedMaterialShaders {
    uint64_t contentHash = 0;
    std::string contentHashHex;
    std::string materialName;

    vk::ShaderModule vertexModule;
    vk::ShaderModule fragmentModule;

    std::vector<uint32_t> vertexSpirv;
    std::vector<uint32_t> fragmentSpirv;

    std::vector<ShaderVertexInputInfo> vertexInputs;
    std::vector<ShaderUniformBlockInfo> uniformBlocks;
    std::vector<ShaderSamplerBindingInfo> samplerBindings;
    std::vector<std::string> referencedTextures;

    bool isTransparent = false;

    bool valid() const {
        return static_cast<bool>(vertexModule) &&
               static_cast<bool>(fragmentModule) &&
               !vertexSpirv.empty() &&
               !fragmentSpirv.empty();
    }
};

struct MaterialCacheStats {
    uint64_t memoryHits   = 0;
    uint64_t diskHits     = 0;
    uint64_t misses       = 0;
    uint64_t compilations = 0;
    size_t cachedEntries  = 0;
};

/**
 * @brief Content-hash keyed in-memory + optional on-disk SPIR-V and `vk::ShaderModule` cache.
 *
 * On-disk layout when `diskCacheDir` is configured:
 *   `<diskCacheDir>/<hash16>.vert.spv`
 *   `<diskCacheDir>/<hash16>.frag.spv`
 */
class MaterialPipelineCache {
public:
    MaterialPipelineCache() = default;
    ~MaterialPipelineCache();

    MaterialPipelineCache(const MaterialPipelineCache&) = delete;
    MaterialPipelineCache& operator=(const MaterialPipelineCache&) = delete;

    MaterialPipelineCache(MaterialPipelineCache&& other) noexcept;
    MaterialPipelineCache& operator=(MaterialPipelineCache&& other) noexcept;

    bool initialize(VulkanContext& context, const std::filesystem::path& diskCacheDir = {});
    void setDiskCacheDirectory(const std::filesystem::path& diskCacheDir);
    const std::filesystem::path& getDiskCacheDirectory() const { return m_diskCacheDir; }

    /**
     * @brief Destroy all cached `vk::ShaderModule`s in memory (keeps disk cache intact).
     */
    void clearMemoryCache(VulkanContext& context);

    /**
     * @brief Destroy all GPU shader modules and reset cache state deterministically.
     */
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }

    /**
     * @brief Cache or retrieve `vk::ShaderModule` pair from a compiled MaterialX artifact.
     */
    const CachedMaterialShaders* getOrCreateFromArtifact(
        VulkanContext& context,
        const MaterialCompiledArtifact& artifact);

    /**
     * @brief Lookup or compile a `.mtlx` file (with memory & disk SPIR-V caching keyed by file+material hash).
     */
    const CachedMaterialShaders* getOrCompileFromFile(
        VulkanContext& context,
        const MaterialXCompiler& compiler,
        const std::filesystem::path& mtlxPath,
        const std::string& materialName = {},
        const MaterialXCompiler::CompileOptions& opts = {});

    /**
     * @brief Lookup or compile programmatic `OpenPBRParams` (keyed by deterministic parameter hash).
     */
    const CachedMaterialShaders* getOrCompileFromOpenPBR(
        VulkanContext& context,
        const MaterialXCompiler& compiler,
        const OpenPBRParams& params,
        const std::string& materialName = "OpenPBRMaterial",
        const MaterialXCompiler::CompileOptions& opts = {});

    /**
     * @brief Lookup or compile arbitrary GLSL vertex+fragment pair via `ShaderCompiler` (`shaderc`).
     */
    const CachedMaterialShaders* getOrCompileFromGLSL(
        VulkanContext& context,
        uint64_t contentHash,
        const std::string& materialName,
        const std::string& vertexGlsl,
        const std::string& fragmentGlsl,
        const std::vector<std::string>& includeDirs = {},
        bool optimize = false);

    const CachedMaterialShaders* find(uint64_t contentHash) const;
    MaterialCacheStats getStats() const;

private:
    bool createShaderModule(const std::vector<uint32_t>& spirv, vk::ShaderModule& outModule) const;
    bool tryLoadFromDisk(uint64_t contentHash,
                         const std::string& hashHex,
                         std::vector<uint32_t>& outVertSpirv,
                         std::vector<uint32_t>& outFragSpirv) const;
    void saveToDisk(const std::string& hashHex,
                    const std::vector<uint32_t>& vertSpirv,
                    const std::vector<uint32_t>& fragSpirv) const;
    void destroyAllModules();

    vk::Device m_device;
    bool m_initialized = false;
    std::filesystem::path m_diskCacheDir;

    std::unordered_map<uint64_t, std::unique_ptr<CachedMaterialShaders>> m_entries;
    MaterialCacheStats m_stats{};
};

} // namespace usd_vk
