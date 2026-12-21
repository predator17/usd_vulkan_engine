#include "material/material.hpp"

#include <utility>

namespace usd_vk {

Material::Material(std::string name, OpenPBRParams params)
    : m_name(std::move(name))
    , m_params(std::move(params))
    , m_gpuData(packGpuOpenPBRMaterial(m_params, m_textureSlots, m_shaderPipelineId, m_materialId))
{}

Material Material::fromOpenPBR(std::string name, const OpenPBRParams& params) {
    return Material(std::move(name), params);
}

Material Material::fromUsdPreviewSurface(std::string name, const UsdPreviewSurfaceParams& params) {
    return Material(std::move(name), translateUsdPreviewSurfaceToOpenPBR(params));
}

Material Material::fromMaterialXFile(
    const MaterialXCompiler& compiler,
    const std::filesystem::path& mtlxPath,
    const std::string& materialName,
    const MaterialXCompiler::CompileOptions& opts)
{
    MaterialCompiledArtifact artifact = compiler.compileFromFile(mtlxPath, materialName, opts);
    std::string resolvedName = !artifact.materialName.empty()
                                   ? artifact.materialName
                                   : (!materialName.empty() ? materialName : mtlxPath.stem().string());

    OpenPBRParams params{};
    if (artifact.hasExtractedOpenPBR) {
        params = artifact.extractedOpenPBR;
    } else {
        params.mtlxFilePath     = mtlxPath.string();
        params.mtlxMaterialName = resolvedName;
        params.sourceKind       = MaterialSourceKind::MaterialXGraph;
    }

    Material mat(std::move(resolvedName), std::move(params));
    mat.m_artifact = std::move(artifact);
    mat.syncGpuData();
    return mat;
}

void Material::setParams(const OpenPBRParams& params) {
    m_params = params;
    syncGpuData();
}

void Material::setTextureSlots(const OpenPBRTextureSlots& slots) {
    m_textureSlots = slots;
    syncGpuData();
}

void Material::setMaterialId(uint32_t id) {
    m_materialId = id;
    syncGpuData();
}

void Material::setShaderPipelineId(uint32_t pipelineId) {
    m_shaderPipelineId = pipelineId;
    syncGpuData();
}

const GpuOpenPBRMaterial& Material::syncGpuData() {
    m_gpuData = packGpuOpenPBRMaterial(m_params, m_textureSlots, m_shaderPipelineId, m_materialId);
    return m_gpuData;
}

bool Material::compile(const MaterialXCompiler& compiler,
                       const MaterialXCompiler::CompileOptions& opts)
{
    if (!m_params.mtlxFilePath.empty() && m_params.hasProceduralGraph) {
        m_artifact = compiler.compileFromFile(m_params.mtlxFilePath, m_params.mtlxMaterialName, opts);
    } else {
        m_artifact = compiler.compileFromOpenPBR(m_params, m_name, opts);
    }
    return hasCompiledArtifact();
}

bool Material::compileGBuffer(const MaterialXCompiler& compiler,
                              const MaterialXCompiler::CompileOptions& opts)
{
    if (!m_params.mtlxFilePath.empty()) {
        m_gbufferArtifact = compiler.compileGBufferShader(
            m_params.mtlxFilePath, m_params.mtlxMaterialName, opts);
    } else {
        const std::string xml = compiler.buildOpenPBRMaterialXDocument(m_params, m_name);
        m_gbufferArtifact = compiler.compileGBufferFromXml(xml, m_name, {}, opts);
    }
    return hasCompiledGBufferArtifact();
}

uint64_t Material::getContentHash() const {
    if (m_artifact && m_artifact->contentHash != 0) {
        return m_artifact->contentHash;
    }
    return m_params.computeContentHash();
}

} // namespace usd_vk
