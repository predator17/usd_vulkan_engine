#pragma once

#include "material/materialx_compiler.hpp"
#include "material/openpbr_material.hpp"
#include "render/gi/accel_structure.hpp"
#include "render/gi/gi_types.hpp"
#include "render/material_pipeline_cache.hpp"
#include "render/texture_manager.hpp"
#include "render/vulkan_buffer.hpp"
#include "scene/scene.hpp"

#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

class VulkanContext;

namespace usd_vk {

struct GpuPrototypeMesh {
    VulkanBuffer            vertexBuffer;
    VulkanBuffer            indexBuffer;
    vk::DeviceAddress       vertexBDA   = 0;
    vk::DeviceAddress       indexBDA    = 0;
    uint32_t                vertexCount = 0;
    uint32_t                indexCount  = 0;
    std::vector<SubMesh>    subMeshes;
    bool                    valid       = false;
};

struct DrawSubMeshCommand {
    uint32_t prototypeId   = 0;
    uint32_t instanceId    = 0;
    uint32_t indexOffset   = 0;
    uint32_t indexCount    = 0;
    uint32_t materialIndex = 0;
};

struct SceneSyncFlags {
    bool geometryRebuilt    = false;
    bool transformsUpdated  = false;
    bool descriptorsDirty   = false;
    bool clearSurfaceCache  = false;
    bool resetHistory       = false;
};

/**
 * @brief Bridges OpenUSD `Scene` data into GPU SSBOs, bindless textures, MaterialX pipelines,
 *        baked procedural MaterialX surface maps, and hardware-RT BLAS/TLAS structures.
 */
class SceneGpuBridge {
public:
    SceneGpuBridge() = default;
    ~SceneGpuBridge();

    SceneGpuBridge(const SceneGpuBridge&) = delete;
    SceneGpuBridge& operator=(const SceneGpuBridge&) = delete;

    bool initialize(VulkanContext& context, bool enableRT = true);
    void cleanup(VulkanContext& context);

    bool setRayTracingEnabled(VulkanContext& context, bool enableRT);
    bool isRayTracingActive() const { return m_accelStructures.isRayTracingActive(); }

    /**
     * @brief Force full GPU resynchronization on the next `syncScene()` call
     *        (e.g. when switching to a newly constructed Scene at a reused address).
     */
    void invalidate() { m_forceFullRebuild = true; }

    /**
     * @brief Synchronize GPU scene state against `scene`'s geometry/transform revisions.
     */
    SceneSyncFlags syncScene(VulkanContext& context, const Scene* scene);

    // GPU Buffer & Resource Accessors
    const std::vector<GpuPrototypeMesh>& getPrototypes() const { return m_prototypes; }
    const std::vector<DrawSubMeshCommand>& getDrawCommands() const { return m_drawCommands; }

    vk::Buffer getMaterialBuffer() const { return m_materialBuffer.getBuffer(); }
    vk::Buffer getLightBuffer() const { return m_lightBuffer.getBuffer(); }
    vk::Buffer getInstanceBuffer() const { return m_instanceBuffer.getBuffer(); }
    vk::Buffer getSubMeshRefBuffer() const { return m_subMeshRefBuffer.getBuffer(); }

    const TextureManager& getTextureManager() const { return m_textureManager; }
    TextureManager& getTextureManager() { return m_textureManager; }

    const AccelStructureManager& getAccelStructures() const { return m_accelStructures; }
    const MaterialPipelineCache& getMaterialPipelineCache() const { return m_materialCache; }

    uint32_t getMaterialCount() const { return m_materialCount; }
    uint32_t getProceduralMaterialCount() const { return m_proceduralMaterialCount; }
    uint32_t getLightCount() const { return m_lightCount; }
    uint32_t getInstanceCount() const { return m_instanceCount; }
    uint32_t getPrototypeCount() const { return static_cast<uint32_t>(m_prototypes.size()); }

    const glm::vec3& getSceneCenter() const { return m_sceneCenter; }
    float getSceneExtent() const { return m_sceneExtent; }
    float getSurfaceCacheCellSize() const { return m_surfaceCacheCellSize; }
    int32_t getDomeLightEnvTexSlot() const { return m_domeEnvTexSlot; }

    bool isInitialized() const { return m_initialized; }

private:
    bool uploadDummyBuffers(VulkanContext& context);
    bool rebuildPrototypesAndBLAS(VulkanContext& context, const Scene& scene);
    bool rebuildMaterials(VulkanContext& context, const Scene& scene);
    bool rebuildLights(VulkanContext& context, const Scene& scene);
    bool rebuildInstancesAndTLAS(VulkanContext& context, const Scene& scene);
    void destroyPrototypes(VulkanContext& context);

    bool bakeProceduralMaterialX(VulkanContext& context,
                                 const std::string& mtlxPath,
                                 const std::string& mtlxMatName,
                                 OpenPBRParams& inOutParams,
                                 OpenPBRTextureSlots& inOutSlots);

    void updateSceneBoundsMetrics(const Scene& scene);

    TextureManager        m_textureManager;
    MaterialXCompiler     m_mtlxCompiler;
    MaterialPipelineCache m_materialCache;
    AccelStructureManager m_accelStructures;

    std::vector<GpuPrototypeMesh>   m_prototypes;
    std::vector<DrawSubMeshCommand> m_drawCommands;

    VulkanBuffer m_materialBuffer;
    VulkanBuffer m_lightBuffer;
    VulkanBuffer m_instanceBuffer;
    VulkanBuffer m_subMeshRefBuffer;

    uint32_t m_materialCount           = 0;
    uint32_t m_defaultMaterialIndex    = 0;
    uint32_t m_proceduralMaterialCount = 0;
    uint32_t m_lightCount              = 0;
    uint32_t m_instanceCount           = 0;
    int32_t  m_domeEnvTexSlot          = -1;

    glm::vec3 m_sceneCenter{0.0f, 0.0f, 0.0f};
    float     m_sceneExtent          = 1.0f;
    float     m_surfaceCacheCellSize = 0.075f;

    const Scene* m_lastScenePtr          = nullptr;
    uint64_t     m_lastGeometryRevision  = UINT64_MAX;
    uint64_t     m_lastTransformRevision = UINT64_MAX;
    bool         m_forceFullRebuild      = true;
    bool         m_initialized           = false;
};

} // namespace usd_vk
