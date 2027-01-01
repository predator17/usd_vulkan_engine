#pragma once

#include "material/materialx_compiler.hpp"
#include "material/openpbr_material.hpp"
#include "render/gi/accel_structure.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/gpu_culling.hpp"
#include "render/gi/gpu_skinning.hpp"
#include "render/gi/light_sampling.hpp"
#include "render/gi/volumetric_pass.hpp"
#include "render/material_pipeline_cache.hpp"
#include "render/texture_manager.hpp"
#include "render/vulkan_buffer.hpp"
#include "scene/scene.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace usd_vk {

class VulkanContext;
class SelectionSet;

struct GpuPrototypeMesh {
    VulkanBuffer vertexBuffer; // Allocated ONLY for dynamic GPU-skinned prototypes (empty for static!)
    vk::DeviceAddress vertexBDA = 0;
    vk::DeviceAddress indexBDA = 0;
    vk::DeviceAddress prevPosBDA = 0; // BDA of previous-frame vec4(pos, halfWidth) slice (0 if static/no BDA)
    uint32_t vertexCount = 0;
    uint32_t indexCount = 0;
    uint32_t mergedVertexOffset = 0;
    uint32_t mergedIndexOffset = 0;
    uint32_t prevPosSliceOffset = 0; // Element offset (in vec4) inside m_prevDynamicPosBuffer
    std::vector<SubMesh> subMeshes;
    bool isDynamic = false;         // True for GPU-skinned prototypes (dedicated VB)
    bool isDynamicGeocache = false; // True for constant-topology animated geocaches (in-place merged VB + BLAS refit)
    bool hasDynamicMotion =
        false; // True ONLY on the frame immediately after this prototype's vertices updated in-place
    bool valid = false;
};

struct DrawSubMeshCommand {
    uint32_t prototypeId = 0;
    uint32_t instanceId = 0;
    uint32_t subMeshRefIndex = 0;
    uint32_t indexOffset = 0;
    uint32_t indexCount = 0;
    uint32_t materialIndex = 0;
    glm::vec3 worldBoundsMin{0.0f};
    glm::vec3 worldBoundsMax{0.0f};
    bool hasValidBounds = false;
    bool isSkinned = false;
};

struct SceneSyncFlags {
    bool geometryRebuilt = false;
    bool transformsUpdated = false;
    bool lightsChanged = false;
    bool descriptorsDirty = false;
    bool bindlessTexturesDirty = false;
    bool cullInstancesDirty = false;
    bool clearSurfaceCache = false;
    bool resetHistory = false;
};

/**
 * @brief Bridges OpenUSD `Scene` data into GPU SSBOs, bindless textures, MaterialX pipelines,
 *        baked procedural MaterialX surface maps, GPU compute skinning, 3D volumes, and
 *        hardware-RT BLAS/TLAS structures.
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

    // GPU Compute Skinning + In-Place BLAS Refit controls
    void setGpuSkinningEnabled(bool enabled);
    bool isGpuSkinningEnabled() const { return m_gpuSkinningEnabled; }
    bool hasGpuSkinnedMeshes() const { return m_gpuSkinner.getRegisteredMeshCount() > 0u; }
    bool hasPendingGpuSkinning() const { return m_pendingGpuSkinning && m_gpuSkinner.getRegisteredMeshCount() > 0u; }
    void recordGpuSkinningAndRefit(vk::CommandBuffer cmd, uint32_t frameSlot = 0u);
    void setPeriodicBlasRebuildInterval(uint32_t interval) {
        m_accelStructures.setPeriodicBlasRebuildInterval(interval);
    }

    // MaterialX Custom Procedural G-Buffer Shader Specialization controls
    void setMaterialXLiveShadersEnabled(bool enabled);
    bool isMaterialXLiveShadersEnabled() const { return m_materialXLiveShadersEnabled; }
    bool hasLiveMaterialXShader(uint32_t materialIndex) const;
    vk::Pipeline getMaterialGBufferPipeline(VulkanContext& context, uint32_t materialIndex, vk::RenderPass renderPass,
                                            vk::PipelineLayout pipelineLayout);
    void clearMaterialGBufferPipelines(VulkanContext& context);

    // Volumetric 3D Raymarching accessors & dispatcher
    bool hasActiveVolumes() const;
    uint32_t getVolumeCount() const { return static_cast<uint32_t>(m_volumes.size()); }
    void recordVolumetrics(vk::CommandBuffer cmd, vk::ImageView hdrStorageView, vk::ImageView depthView,
                           const glm::mat4& invViewProj, const glm::vec3& cameraPos, uint32_t width, uint32_t height,
                           uint32_t frameIndex);

    /**
     * @brief Force full GPU resynchronization on the next `syncScene()` call
     *        (e.g. when switching to a newly constructed Scene at a reused address).
     */
    void invalidate() { m_forceFullRebuild = true; }

    /**
     * @brief Returns true when synchronizing `scene` requires a cold waitIdle/rebuild path
     *        (scene load/unload, geometry topology change, skinning mode toggle, or live MaterialX toggle).
     */
    [[nodiscard]] bool needsColdSync(const Scene* scene) const;

    /**
     * @brief Synchronize GPU scene state against `scene`'s revisions (standalone synchronous path).
     */
    SceneSyncFlags syncScene(VulkanContext& context, const Scene* scene);

    /**
     * @brief Stage animated per-frame GPU updates into `frameSlot`'s persistent system-RAM staging
     *        ring for single-submission execution via `recordPendingFrameUpdates()` (0 waitIdle /
     *        0 single-time submits / 0 VMA allocations on steady-state animated frames).
     */
    SceneSyncFlags syncSceneForFrame(VulkanContext& context, const Scene* scene, uint32_t frameSlot);

    /**
     * @brief Returns true when staged buffer copies, GPU skinning, or BLAS/TLAS updates must be
     *        recorded into the active frame command buffer.
     */
    [[nodiscard]] bool hasPendingFrameUpdates() const { return m_pendingUpdate.active || hasPendingGpuSkinning(); }

    /**
     * @brief Record all staged copies, GPU skinning, dynamic BLAS refits/rebuilds, and at most one
     *        in-place TLAS build into `cmd` with Sync-Val-clean Vulkan barriers.
     */
    void recordPendingFrameUpdates(vk::CommandBuffer cmd, VulkanContext& context, uint32_t frameSlot);

    /**
     * @brief Finalize staged CPU mirrors & committed revision state strictly AFTER graphics queue
     *        submission returns `eSuccess` (preserves rollback safety on swapchain resize retries).
     */
    void commitPendingFrameUpdates();

    /**
     * @brief Discard unsubmitted staged updates cleanly (e.g. on swapchain resize or aborted submit).
     */
    void discardPendingFrameUpdates();

    // GPU Buffer & Resource Accessors
    const std::vector<GpuPrototypeMesh>& getPrototypes() const { return m_prototypes; }
    const std::vector<DrawSubMeshCommand>& getDrawCommands() const { return m_drawCommands; }

    /**
     * @brief Build `GpuCullInstance` entries for standard-pipeline indirect multi-draw.
     *
     * When `excludeLiveMaterialX` is true, submeshes that use a live specialized MaterialX
     * G-Buffer pipeline are excluded from the standard indirect batch (so they can be drawn
     * cleanly with their specialized pipeline bound).
     */
    std::vector<GpuCullInstance> buildStandardCullInstances(bool excludeLiveMaterialX) const;

    vk::Buffer getMergedVertexBuffer() const { return m_mergedVertexBuffer.getBuffer(); }
    vk::Buffer getMergedIndexBuffer() const { return m_mergedIndexBuffer.getBuffer(); }
    bool hasMergedGeometry() const {
        return m_mergedVertexCount > 0u && m_mergedIndexCount > 0u && m_mergedVertexBuffer.isInitialized() &&
               m_mergedIndexBuffer.isInitialized();
    }

    vk::Buffer getMaterialBuffer() const { return m_materialBuffer.getBuffer(); }
    vk::Buffer getLightBuffer() const { return m_lightBuffer.getBuffer(); }
    vk::Buffer getInstanceBuffer() const { return m_instanceBuffer.getBuffer(); }
    vk::Buffer getSubMeshRefBuffer() const { return m_subMeshRefBuffer.getBuffer(); }
    vk::Buffer getUdimTableBuffer() const { return m_udimTableBuffer.getBuffer(); }

    // 2D HDRI Environment Importance-Sampling CDF & Emissive-Triangle Alias Table buffers
    vk::Buffer getEnvCdfHeaderBuffer() const { return m_envCdfHeaderBuffer.getBuffer(); }
    vk::Buffer getEnvMarginalCdfBuffer() const { return m_envMarginalCdfBuffer.getBuffer(); }
    vk::Buffer getEnvCondCdfBuffer() const { return m_envCondCdfBuffer.getBuffer(); }
    vk::Buffer getEnvPdfTableBuffer() const { return m_envPdfTableBuffer.getBuffer(); }
    bool isEnvCdfActive() const { return m_envCdfActive; }
    uint32_t getEnvCdfWidth() const { return m_envCdfWidth; }
    uint32_t getEnvCdfHeight() const { return m_envCdfHeight; }

    vk::Buffer getEmissiveTriBuffer() const { return m_emissiveTriBuffer.getBuffer(); }
    vk::Buffer getEmissiveAliasBuffer() const { return m_emissiveAliasBuffer.getBuffer(); }
    uint32_t getEmissiveTriCount() const { return m_emissiveTriCount; }
    float getEmissiveTotalPower() const { return m_emissiveTotalPower; }

    const TextureManager& getTextureManager() const { return m_textureManager; }
    TextureManager& getTextureManager() { return m_textureManager; }

    const AccelStructureManager& getAccelStructures() const { return m_accelStructures; }
    AccelStructureManager& getAccelStructures() { return m_accelStructures; }
    const MaterialPipelineCache& getMaterialPipelineCache() const { return m_materialCache; }
    const GpuSkinner& getGpuSkinner() const { return m_gpuSkinner; }

    uint32_t getMaterialCount() const { return m_materialCount; }
    uint32_t getProceduralMaterialCount() const { return m_proceduralMaterialCount; }
    uint32_t getLightCount() const { return m_lightCount; }
    uint32_t getInstanceCount() const { return m_instanceCount; }
    uint32_t getPrototypeCount() const { return static_cast<uint32_t>(m_prototypes.size()); }
    uint32_t getUdimSetCount() const { return m_udimSetCount; }
    uint32_t getUdimTileCount() const { return m_udimTileCount; }
    uint32_t getMaxBindlessTextures() const { return m_maxBindlessTextures; }
    uint64_t getTotalTriangleCount() const { return m_totalTriangleCount; }
    uint64_t getPrototypeTriangleCount() const { return m_prototypeTriangleCount; }
    uint64_t getGeometryVramBytes() const;
    uint64_t getTlasBuildCount() const { return m_tlasBuildCount; }
    uint64_t getMotionFlushCount() const { return m_motionFlushCount; }
    uint64_t getLightUploadCount() const { return m_lightUploadCount; }
    bool hasPendingMotion() const { return m_hasDynamicMotion || m_hasTransformMotion; }

    const glm::vec3& getSceneCenter() const { return m_sceneCenter; }
    float getSceneExtent() const { return m_sceneExtent; }
    float getSurfaceCacheCellSize() const { return m_surfaceCacheCellSize; }
    int32_t getDomeLightEnvTexSlot() const { return m_domeEnvTexSlot; }

    // Dense GPU Instance <-> Scene Instance Reverse Index Mapping & Selection Bitmask Packing
    [[nodiscard]] std::optional<uint32_t> mapGpuInstanceToSceneIndex(uint32_t gpuInstId) const;
    [[nodiscard]] std::optional<uint32_t> mapSceneIndexToGpuInstance(uint32_t sceneInstanceIndex) const;
    [[nodiscard]] uint64_t getInstanceMappingRevision() const { return m_instanceMappingRevision; }
    void buildSelectionMaskWords(const Scene& scene, const SelectionSet& selection, std::vector<uint32_t>& outWords,
                                 bool& outHasAnySelected) const;

    bool isInitialized() const { return m_initialized; }

private:
    struct MaterialGBufferShaderEntry {
        std::string mtlxPath;
        std::string mtlxMatName;
        bool hasProceduralGraph = false;
        bool attemptedCompile = false;
        uint64_t contentHash = 0;
        std::vector<uint32_t> vertSpirv;
        std::vector<uint32_t> fragSpirv;

        bool hasValidSpirv() const { return !vertSpirv.empty() && !fragSpirv.empty(); }
    };

    struct GpuVolumeEntry {
        std::unique_ptr<VolumetricPass> pass;
        std::string primPath;
        bool visible = true;
    };

    struct PendingDynamicSliceCommit {
        uint32_t protoId = 0u;
        uint32_t prevSliceOff = 0u;
        uint32_t stagedPrevOffset = 0u;
        uint32_t vertexCount = 0u;
        bool hasPrevCopy = false;
    };

    struct PendingFrameUpdate {
        bool active = false;
        bool recorded = false;
        uint32_t frameSlot = 0u;

        std::vector<vk::BufferCopy> dynVertCopies;
        std::vector<vk::BufferCopy> dynPrevPosCopies;
        std::vector<uint32_t> dirtyDynamicBlasProtos;
        std::vector<PendingDynamicSliceCommit> pendingDynCommits;
        bool clearAllDynamicMotionOnCommit = false;
        bool setHasDynamicMotion = false;

        vk::DeviceSize instanceCopyBytes = 0u;
        vk::DeviceSize subMeshRefCopyBytes = 0u;
        uint32_t subMeshRefCountToCommit = 0u;
        bool hasInstanceMappingUpdate = false;
        vk::DeviceSize lightCopyBytes = 0u;
        bool hasLightUpload = false;
        std::vector<GpuLight> pendingUploadedLights;

        bool runGpuSkinning = false;
        bool hasTlasInstanceCopy = false;
        bool needsTlasBuild = false;
        bool incrementBridgeTlasBuildCount = false;

        bool isRestingMotionFlush = false;
        bool nextHasTransformMotion = false;

        const Scene* nextScenePtr = nullptr;
        uint64_t nextGeomRev = UINT64_MAX;
        uint64_t nextDynVtxRev = UINT64_MAX;
        uint64_t nextTransformRev = UINT64_MAX;
        uint64_t nextLightRev = UINT64_MAX;
        bool nextEffectiveGpuSkinning = false;
    };

    static constexpr uint32_t kStagingRingSize = 2u;

    bool uploadDummyBuffers(VulkanContext& context);
    bool ensureDeviceStorageBufferCapacity(VulkanContext& context, VulkanBuffer& buf, vk::DeviceSize requiredBytes,
                                           bool& outRecreated, const char* debugLabel);
    bool ensureHostStagingBuffer(VulkanContext& context, VulkanBuffer& buf, vk::DeviceSize requiredBytes,
                                 const char* debugLabel);
    void cleanupStagingRings(VulkanContext& context);
    SceneSyncFlags syncSceneCold(VulkanContext& context, const Scene* scene);
    bool rebuildPrototypesAndBLAS(VulkanContext& context, const Scene& scene);
    bool stageDynamicGeocacheVertices(VulkanContext& context, const Scene& scene,
                                      const std::vector<uint32_t>& dirtyProtoIds, uint32_t frameSlot,
                                      std::vector<uint8_t>& outFrameProtoHasDynamicMotion);
    bool rebuildMaterials(VulkanContext& context, const Scene& scene);
    bool buildAndUploadLights(VulkanContext& context, const Scene& scene, bool coldUpload, uint32_t frameSlot,
                              bool& outBufferRecreated, bool& outBindlessTextureAdded);
    bool buildAndUploadInstancesAndTLAS(VulkanContext& context, const Scene& scene, bool coldUpload,
                                        bool fallbackGeomRebuilt, uint32_t frameSlot,
                                        const std::vector<uint8_t>* frameProtoHasDynamicMotion,
                                        bool& outDescriptorsDirty);
    bool stageRestingMotionFlush(VulkanContext& context, uint32_t frameSlot, bool& outBufferRecreated);
    bool rebuildVolumes(VulkanContext& context, const Scene& scene);
    void updateVolumeTransforms(const Scene& scene);
    void ensureMaterialXLiveShadersCompiled();
    void destroyPrototypes(VulkanContext& context);
    void destroyVolumes(VulkanContext& context);

    bool bakeProceduralMaterialX(VulkanContext& context, const std::string& mtlxPath, const std::string& mtlxMatName,
                                 OpenPBRParams& inOutParams, OpenPBRTextureSlots& inOutSlots);
    bool tryGpuUvBakeMaterialX(VulkanContext& context, const std::string& mtlxPath, const std::string& mtlxMatName,
                               OpenPBRParams& inOutParams, OpenPBRTextureSlots& inOutSlots);
    bool rebuildEnvCdf(VulkanContext& context, const std::vector<GpuLight>& activeLights, bool waitIdleIfChanged,
                       bool& outBufferRecreated);
    bool rebuildEmissiveAliasTable(VulkanContext& context, const Scene& scene, bool& outBufferRecreated);

    void updateSceneBoundsMetrics(const Scene& scene);

    TextureManager m_textureManager;
    MaterialXCompiler m_mtlxCompiler;
    MaterialPipelineCache m_materialCache;
    AccelStructureManager m_accelStructures;
    GpuSkinner m_gpuSkinner;

    std::vector<GpuPrototypeMesh> m_prototypes;
    std::vector<DrawSubMeshCommand> m_drawCommands;
    std::vector<uint32_t> m_gpuToSceneInstanceIdx;
    std::vector<uint32_t> m_committedGpuToSceneInstanceIdx;
    std::vector<uint32_t> m_sceneToGpuInstanceIdx;
    uint64_t m_instanceMappingRevision = 0u;
    uint32_t m_lastUploadedSubMeshRefCount = 0u;
    std::vector<MaterialGBufferShaderEntry> m_materialGBufferShaders;
    std::vector<GpuVolumeEntry> m_volumes;

    VulkanBuffer m_mergedVertexBuffer;
    VulkanBuffer m_mergedIndexBuffer;
    VulkanBuffer
        m_prevDynamicPosBuffer; // Compact device-local BDA buffer of vec4(prevLocalPos, prevSignedHalfWidth) for dynamic geocaches/curves
    VulkanBuffer m_dynamicVertexStagingBuffers[kStagingRingSize];
    VulkanBuffer m_instanceStagingBuffers[kStagingRingSize];
    VulkanBuffer m_subMeshRefStagingBuffers[kStagingRingSize];
    VulkanBuffer m_lightStagingBuffers[kStagingRingSize];
    std::vector<glm::vec4>
        m_prevDynamicPosCpu; // CPU mirror of committed vec4(pos, halfWidth) for dynamic geocaches/curves
    std::vector<glm::vec4>
        m_stagedNextPrevDynamicPos; // Cached system-RAM staging for next m_prevDynamicPosCpu (committed post-submit)
    uint32_t m_mergedVertexCount = 0;
    uint32_t m_mergedIndexCount = 0;
    uint32_t m_prevDynamicPosCount = 0;
    bool m_hasDynamicMotion =
        false; // True when >=1 dynamic prototype emitted non-zero prevVertMeta.xy on previous committed sync
    bool m_hasTransformMotion =
        false; // True when >=1 GPU instance emitted prevModel != model on previous committed sync
    std::vector<GpuInstanceData> m_gpuInstancesCpu;
    std::vector<GpuInstanceData> m_stagedGpuInstancesCpu;
    std::vector<GpuLight> m_lastUploadedLights;
    bool m_lightsChangedThisSync = false;
    uint64_t m_tlasBuildCount = 0;
    uint64_t m_motionFlushCount = 0;
    uint64_t m_lightUploadCount = 0;
    std::vector<uint8_t> m_materialNonOpaque;

    VulkanBuffer m_materialBuffer;
    VulkanBuffer m_lightBuffer;
    VulkanBuffer m_instanceBuffer;
    VulkanBuffer m_subMeshRefBuffer;
    VulkanBuffer m_udimTableBuffer;
    VulkanBuffer m_envCdfHeaderBuffer;
    VulkanBuffer m_envMarginalCdfBuffer;
    VulkanBuffer m_envCondCdfBuffer;
    VulkanBuffer m_envPdfTableBuffer;
    VulkanBuffer m_emissiveTriBuffer;
    VulkanBuffer m_emissiveAliasBuffer;

    std::vector<GpuOpenPBRMaterial> m_gpuMaterialsCpu;

    std::unordered_set<uint32_t> m_activeMaterialTexSlots;
    std::unordered_set<uint32_t> m_activeLightTexSlots;

    uint32_t m_materialCount = 0;
    uint32_t m_defaultMaterialIndex = 0;
    uint32_t m_proceduralMaterialCount = 0;
    uint32_t m_lightCount = 0;
    uint32_t m_instanceCount = 0;
    uint32_t m_udimSetCount = 0;
    uint32_t m_udimTileCount = 0;
    uint32_t m_maxBindlessTextures = kMaxBindlessTextures;
    uint64_t m_totalTriangleCount = 0;
    uint64_t m_prototypeTriangleCount = 0;
    int32_t m_domeEnvTexSlot = -1;
    uint32_t m_envCdfWidth = 0u;
    uint32_t m_envCdfHeight = 0u;
    bool m_envCdfActive = false;
    uint32_t m_emissiveTriCount = 0u;
    float m_emissiveTotalPower = 0.0f;
    int32_t m_lastCdfDomeTexSlot = -2;
    int32_t m_lastCdfDomeLightIndex = -2;
    glm::vec3 m_lastCdfDomeColor{-1.0f};
    float m_lastCdfDomeIntensity = -1.0f;

    glm::vec3 m_sceneCenter{0.0f, 0.0f, 0.0f};
    float m_sceneExtent = 1.0f;
    float m_surfaceCacheCellSize = 0.075f;
    bool m_hasLoggedCoreBounds = false;
    glm::vec3 m_lastLoggedCoreCenter{0.0f};
    float m_lastLoggedCoreSpan = 0.0f;
    float m_lastLoggedRawSpan = 0.0f;
    float m_lastLoggedCellSize = 0.0f;

    glm::vec3 m_primaryLightToDir{0.55f, 0.78f, 0.42f};
    glm::vec3 m_primaryLightColor{3.0f, 2.88f, 2.64f};

    const Scene* m_lastScenePtr = nullptr;
    uint64_t m_lastGeometryRevision = UINT64_MAX;
    uint64_t m_lastDynamicVertexRevision = UINT64_MAX;
    uint64_t m_lastTransformRevision = UINT64_MAX;
    uint64_t m_lastLightRevision = UINT64_MAX;
    bool m_gpuSkinningEnabled = false;
    bool m_lastEffectiveGpuSkinning = false;
    bool m_pendingGpuSkinning = false;
    bool m_recordedGpuSkinningThisFrame = false;
    bool m_materialXLiveShadersEnabled = false;
    bool m_materialXLiveShadersDirty = false;
    bool m_forceFullRebuild = true;
    bool m_initialized = false;

    PendingFrameUpdate m_pendingUpdate{};
};

} // namespace usd_vk
