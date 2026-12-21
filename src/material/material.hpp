#pragma once

#include "material/materialx_compiler.hpp"
#include "material/openpbr_material.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace usd_vk {

/**
 * @brief High-level OpenPBR / MaterialX material asset binding CPU parameters,
 *        std430 GPU payload, and optional compiled MaterialX SPIR-V artifact.
 */
class Material {
public:
    Material() = default;
    explicit Material(std::string name, OpenPBRParams params = {});

    static Material fromOpenPBR(std::string name, const OpenPBRParams& params);
    static Material fromUsdPreviewSurface(std::string name, const UsdPreviewSurfaceParams& params);
    static Material fromMaterialXFile(
        const MaterialXCompiler& compiler,
        const std::filesystem::path& mtlxPath,
        const std::string& materialName = {},
        const MaterialXCompiler::CompileOptions& opts = {});

    const std::string& getName() const { return m_name; }
    void setName(std::string name) { m_name = std::move(name); }

    OpenPBRParams& getParams() { return m_params; }
    const OpenPBRParams& getParams() const { return m_params; }
    void setParams(const OpenPBRParams& params);

    const OpenPBRTextureSlots& getTextureSlots() const { return m_textureSlots; }
    void setTextureSlots(const OpenPBRTextureSlots& slots);

    uint32_t getMaterialId() const { return m_materialId; }
    void setMaterialId(uint32_t id);

    uint32_t getShaderPipelineId() const { return m_shaderPipelineId; }
    void setShaderPipelineId(uint32_t pipelineId);

    /**
     * @brief Repack `m_gpuData` from `m_params`, texture slots, and IDs.
     */
    const GpuOpenPBRMaterial& syncGpuData();
    const GpuOpenPBRMaterial& getGpuData() const { return m_gpuData; }

    /**
     * @brief Compile this material through `MaterialXCompiler` (using its `.mtlx` file if present,
     *        otherwise synthesizing an OpenPBR v1.1.2 MaterialX graph from `m_params`).
     */
    bool compile(const MaterialXCompiler& compiler,
                 const MaterialXCompiler::CompileOptions& opts = {});

    /**
     * @brief Compile a specialized G-Buffer MRT shader for this material via `MaterialXCompiler`.
     */
    bool compileGBuffer(const MaterialXCompiler& compiler,
                        const MaterialXCompiler::CompileOptions& opts = {});

    bool hasCompiledArtifact() const {
        return m_artifact.has_value() && m_artifact->success;
    }
    const MaterialCompiledArtifact* getCompiledArtifact() const {
        return m_artifact ? &(*m_artifact) : nullptr;
    }

    bool hasCompiledGBufferArtifact() const {
        return m_gbufferArtifact.has_value() && m_gbufferArtifact->success;
    }
    const MaterialCompiledArtifact* getCompiledGBufferArtifact() const {
        return m_gbufferArtifact ? &(*m_gbufferArtifact) : nullptr;
    }

    uint64_t getContentHash() const;

private:
    std::string m_name = "DefaultOpenPBR";
    OpenPBRParams m_params{};
    OpenPBRTextureSlots m_textureSlots{};
    uint32_t m_materialId = 0u;
    uint32_t m_shaderPipelineId = 0u;
    GpuOpenPBRMaterial m_gpuData = packGpuOpenPBRMaterial(m_params);
    std::optional<MaterialCompiledArtifact> m_artifact;
    std::optional<MaterialCompiledArtifact> m_gbufferArtifact;
};

} // namespace usd_vk
