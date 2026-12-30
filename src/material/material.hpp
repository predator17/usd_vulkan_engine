#pragma once

#include "material/materialx_compiler.hpp"
#include "material/opacity_classifier.hpp"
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
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4324) // GpuOpenPBRMaterial intentionally uses alignas(16) for std430 layout
#endif
class Material {
public:
    Material() = default;
    explicit Material(std::string name, OpenPBRParams params = {});

    [[nodiscard]] static Material fromOpenPBR(std::string name, const OpenPBRParams& params);
    [[nodiscard]] static Material fromUsdPreviewSurface(std::string name, const UsdPreviewSurfaceParams& params);
    [[nodiscard]] static Material fromMaterialXFile(const MaterialXCompiler& compiler,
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
    [[nodiscard]] bool compile(const MaterialXCompiler& compiler, const MaterialXCompiler::CompileOptions& opts = {});

    /**
     * @brief Compile a specialized G-Buffer MRT shader for this material via `MaterialXCompiler`.
     */
    [[nodiscard]] bool compileGBuffer(const MaterialXCompiler& compiler,
                                      const MaterialXCompiler::CompileOptions& opts = {});

    [[nodiscard]] bool hasCompiledArtifact() const noexcept { return m_artifact.has_value() && m_artifact->success; }
    [[nodiscard]] const MaterialCompiledArtifact* getCompiledArtifact() const noexcept {
        return m_artifact ? &(*m_artifact) : nullptr;
    }

    [[nodiscard]] bool hasCompiledGBufferArtifact() const noexcept {
        return m_gbufferArtifact.has_value() && m_gbufferArtifact->success;
    }
    [[nodiscard]] const MaterialCompiledArtifact* getCompiledGBufferArtifact() const noexcept {
        return m_gbufferArtifact ? &(*m_gbufferArtifact) : nullptr;
    }

    [[nodiscard]] uint64_t getContentHash() const;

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
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

/**
 * @brief Fast cached CPU sampling of a representative dielectric IOR from an IOR texture
 *        (supports single files and `<UDIM>` patterns in `.exr`, `.dds` BC4, `.png`/`.jpg`).
 *
 * Filters non-finite padding texels (NaN/Inf) and takes the median dielectric IOR in `[1.01, 2.5]`
 * when present (falling back to clamped valid texels or `fallbackIor`), so textured `ior` maps
 * (e.g. ALab workbench/wall/chalkboard `1.35`, plaster `1.45`, glass `1.49`) eliminate excessive
 * `1.5` Fresnel without requiring an extra bindless texture slot.
 */
float sampleRepresentativeDielectricIor(const std::string& iorTexturePath, float fallbackIor = 1.5f);

/**
 * @brief Fast cached CPU inspection of paired opacity + roughness textures (`.dds` BC4 or `.exr`,
 *        including `<UDIM>` tiles) to distinguish matte/satin backlit translucent panels
 *        (e.g. corrugated skylights: `opacity` in `[0.50, 0.985]` and `roughness >= 0.30`) from
 *        smooth closed refractive glass (`opacity < 0.45` and `roughness < 0.25`).
 *
 * Returns true if valid texture statistics were inspected and updates `inOutThinWalled` /
 * `inOutBacklitTranslucent` accordingly.
 */
bool refineTranslucentClassificationFromTextures(const std::string& opacityTexturePath,
                                                 const std::string& roughnessTexturePath, bool& inOutThinWalled,
                                                 bool& inOutBacklitTranslucent);

} // namespace usd_vk
