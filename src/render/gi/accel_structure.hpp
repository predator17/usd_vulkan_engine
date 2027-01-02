#pragma once

#include "render/vulkan_buffer.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <vector>

namespace usd_vk {

class VulkanContext;

enum class BlasGeometryKind : uint8_t {
    Triangles = 0,
    BasisCurvesRibbon = 1,
    CustomAabb = 2,          // 2028 socket: UsdVolParticleField3DGaussianSplat (3DGRT/3DGUT) custom-AABB BLAS
    LinearSweptSpheresNV = 3 // 2028 socket: Blackwell VK_NV_ray_tracing_linear_swept_spheres
};

struct BlasAabbBuildInput {
    vk::DeviceAddress aabbBufferAddress = 0;
    uint32_t aabbCount = 0;
    uint32_t stride = 24; // sizeof(VkAabbPositionsKHR)
    bool opaque = true;
};

struct BlasSubMeshBuildInput {
    vk::DeviceAddress vertexBufferAddress = 0;
    vk::DeviceAddress indexBufferAddress = 0;
    uint32_t vertexCount = 0;
    uint32_t vertexStride = 64;
    uint32_t indexOffset = 0;
    uint32_t indexCount = 0;
    bool opaque = true;
    bool allowUpdate = false;
    BlasGeometryKind geometryKind = BlasGeometryKind::Triangles;
    BlasAabbBuildInput aabbInput{};
};

struct TlasInstanceInput {
    glm::mat4 transform{1.0f};
    uint32_t instanceCustomIndex = 0; // Indexed into GpuInstanceData[]
    uint32_t blasIndex = 0;           // Prototype BLAS index
    uint8_t mask = 0xFFu;
};

/**
 * @brief Hardware Ray-Tracing Acceleration Structure manager (VK_KHR_acceleration_structure).
 *
 * Manages per-prototype multi-submesh BLASes (`ePreferFastTrace`) and per-frame dynamic TLASes
 * with dynamically resolved device function pointers, alignment-safe VMA scratch buffers,
 * deterministic cleanup, and clean no-op behavior when ray tracing is unavailable or disabled.
 */
class AccelStructureManager {
public:
    AccelStructureManager() = default;
    ~AccelStructureManager();

    AccelStructureManager(const AccelStructureManager&) = delete;
    AccelStructureManager& operator=(const AccelStructureManager&) = delete;

    AccelStructureManager(AccelStructureManager&&) = delete;
    AccelStructureManager& operator=(AccelStructureManager&&) = delete;

    bool initialize(VulkanContext& context, bool enableRT = true);
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }
    bool isRayTracingActive() const { return m_rtActive; }

    /**
     * @brief Destroy all existing BLASes and build fresh multi-submesh BLASes for each prototype.
     *
     * Static prototypes are built with `ePreferFastTrace`. Dynamic/skinned prototypes
     * (indicated either by `dynamicPrototypes[p] == true` or any submesh having `allowUpdate == true`)
     * are built with `eAllowUpdate | ePreferFastBuild` and pre-allocate a persistent update scratch
     * buffer for zero-allocation in-place GPU refitting via `refitPrototypeBLAS()`.
     */
    bool buildAllBLAS(VulkanContext& context, const std::vector<std::vector<BlasSubMeshBuildInput>>& prototypeSubMeshes,
                      const std::vector<bool>& dynamicPrototypes = {});

    /**
     * @brief Record an in-place GPU BLAS refit (`eUpdate`) or staggered periodic clean rebuild
     *        (`eBuild`, preserving `ALLOW_UPDATE_BIT_KHR`) for a dynamic/skinned prototype.
     *
     * Uses the pre-allocated persistent update scratch buffer with zero per-frame allocations and
     * emits an acceleration-structure build memory barrier after recording.
     */
    bool refitPrototypeBLAS(vk::CommandBuffer cmd, uint32_t prototypeId, uint32_t frameSlot = 0u,
                            bool allowPeriodicCleanRebuild = true);

    /**
     * @brief Configure the periodic clean BLAS rebuild interval for dynamic prototypes (0 = disabled).
     */
    void setPeriodicBlasRebuildInterval(uint32_t interval);
    uint32_t getPeriodicBlasRebuildInterval() const { return m_periodicBlasRebuildInterval; }

    /**
     * @brief Stage TLAS instance transforms into `frameSlot`'s persistent system-RAM staging buffer
     *        for zero-allocation in-place GPU TLAS rebuilding on the active frame command buffer.
     *
     * Sets `outNeedsColdRebuild = true` if the TLAS does not yet exist, capacity needs to grow,
     * or the visible RT instance list became empty while a TLAS exists.
     */
    bool stageTLASUpdate(VulkanContext& context, const std::vector<TlasInstanceInput>& instances, uint32_t frameSlot,
                         bool& outNeedsColdRebuild);

    /**
     * @brief Record the staged host-to-device copy for `frameSlot`'s TLAS instance buffer.
     */
    bool recordStagedTLASInstanceCopy(vk::CommandBuffer cmd, uint32_t frameSlot);

    /**
     * @brief Record an in-place GPU TLAS `MODE_BUILD_KHR` using `frameSlot`'s staged instance count
     *        and persistent scratch buffer, followed by a post-build visibility barrier.
     */
    bool recordStagedTLASBuild(vk::CommandBuffer cmd, uint32_t frameSlot);

    /**
     * @brief Discard any unsubmitted staged TLAS state for `frameSlot`.
     */
    void clearStagedTLAS(uint32_t frameSlot);

    /**
     * @brief Record an in-place GPU TLAS rebuild on `cmd` after dynamic BLAS refits so TLAS
     *        bounding boxes stay 100% in sync on the same frame (zero 1-frame stale AABB lag).
     */
    bool recordTLASUpdate(vk::CommandBuffer cmd, uint32_t frameSlot = 0u);

    /**
     * @brief Build or rebuild the TLAS from the current frame's scene instances (reuses in-place
     *        when capacity suffices; allocates with capacity headroom only on initial build or growth).
     */
    bool buildTLAS(VulkanContext& context, const std::vector<TlasInstanceInput>& instances);

    void destroyTLAS(VulkanContext& context);
    void destroyAllBLAS(VulkanContext& context);

    vk::AccelerationStructureKHR getTLAS() const { return m_tlas.handle; }
    bool hasValidTLAS() const { return m_rtActive && static_cast<bool>(m_tlas.handle); }
    uint32_t getBLASCount() const { return static_cast<uint32_t>(m_blases.size()); }
    bool hasValidBLAS(uint32_t prototypeId) const;
    bool isPrototypeDynamic(uint32_t prototypeId) const;
    uint32_t getPrototypeBlasRefitCount(uint32_t prototypeId) const;
    uint64_t getTotalAccelStructureBytes() const;

    // Stability & BVH maintenance telemetry
    uint64_t getTlasAllocationCount() const { return m_tlasAllocationCount; }
    uint64_t getTlasInPlaceRebuildCount() const { return m_tlasInPlaceRebuildCount; }
    uint64_t getBlasRefitCount() const { return m_blasRefitCount; }
    uint64_t getBlasPeriodicRebuildCount() const { return m_blasPeriodicRebuildCount; }
    uint64_t getBlasUncompactedBytes() const { return m_blasUncompactedBytes; }
    uint64_t getBlasCompactedBytes() const { return m_blasCompactedBytes; }
    uint32_t getCompactedBlasCount() const { return m_compactedBlasCount; }

private:
    struct AccelStructureEntry {
        vk::AccelerationStructureKHR handle;
        VulkanBuffer buffer;
        vk::DeviceAddress deviceAddress = 0;
        bool valid = false;
        bool allowUpdate = false;
        VkBuildAccelerationStructureFlagsKHR buildFlags = 0;
        VkDeviceSize buildScratchSize = 0;
        VkDeviceSize updateScratchSize = 0;
        uint32_t refitCount = 0;
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    };

    struct StagedTlasFrame {
        uint32_t instanceCount = 0u;
        vk::DeviceSize copyBytes = 0u;
        bool hasInstanceCopy = false;
        bool hasBuild = false;
    };

    struct DispatchTable {
        PFN_vkGetAccelerationStructureBuildSizesKHR getBuildSizes = nullptr;
        PFN_vkCreateAccelerationStructureKHR createAS = nullptr;
        PFN_vkDestroyAccelerationStructureKHR destroyAS = nullptr;
        PFN_vkCmdBuildAccelerationStructuresKHR cmdBuildAS = nullptr;
        PFN_vkGetAccelerationStructureDeviceAddressKHR getDeviceAddr = nullptr;
        PFN_vkCmdWriteAccelerationStructuresPropertiesKHR cmdWriteProperties = nullptr;
        PFN_vkCmdCopyAccelerationStructureKHR cmdCopyAS = nullptr;

        bool loaded() const { return getBuildSizes && createAS && destroyAS && cmdBuildAS && getDeviceAddr; }
        bool supportsCompaction() const { return cmdWriteProperties != nullptr && cmdCopyAS != nullptr; }
    };

    bool loadDispatchTable(vk::Device device);
    void destroyEntry(vk::Device device, AccelStructureEntry& entry);
    void buildVkInstances(const std::vector<TlasInstanceInput>& instances,
                          std::vector<VkAccelerationStructureInstanceKHR>& outVkInstances) const;
    bool ensureScratchBuffer(VulkanContext& context, vk::DeviceSize requiredSize, vk::DeviceAddress& outAlignedAddr);
    bool ensureUpdateScratchBuffers(VulkanContext& context, vk::DeviceSize requiredSize);
    bool ensureTlasUpdateScratchBuffers(VulkanContext& context, vk::DeviceSize requiredSize);
    bool ensureTlasInstanceStagingBuffers(VulkanContext& context, uint32_t requiredInstances);
    bool recordTLASBuildInternal(vk::CommandBuffer cmd, uint32_t primitiveCount, uint32_t frameSlot);

    static constexpr uint32_t kUpdateScratchRingSize = 2u;

    vk::Device m_device;
    DispatchTable m_dispatch{};
    uint32_t m_scratchAlignment = 256u;
    uint32_t m_periodicBlasRebuildInterval = 250u;

    std::vector<AccelStructureEntry> m_blases;
    AccelStructureEntry m_tlas;
    VulkanBuffer m_instanceBuffer;
    VulkanBuffer m_scratchBuffer;
    VulkanBuffer m_updateScratchBuffers[kUpdateScratchRingSize];
    vk::DeviceAddress m_updateScratchAddrs[kUpdateScratchRingSize] = {0, 0};
    vk::DeviceSize m_updateScratchCapacity = 0;

    VulkanBuffer m_tlasUpdateScratchBuffers[kUpdateScratchRingSize];
    vk::DeviceAddress m_tlasUpdateScratchAddrs[kUpdateScratchRingSize] = {0, 0};
    VulkanBuffer m_tlasInstanceStagingBuffers[kUpdateScratchRingSize];
    StagedTlasFrame m_stagedTlas[kUpdateScratchRingSize]{};

    uint32_t m_tlasInstanceCount = 0u;
    uint32_t m_tlasInstanceCapacity = 0u;
    vk::DeviceAddress m_tlasInstanceBDA = 0;
    vk::DeviceSize m_tlasBufferCapacity = 0;
    vk::DeviceSize m_tlasScratchCapacity = 0;
    vk::DeviceSize m_tlasBuildScratchSize = 0;
    bool m_hasDynamicBlas = false;

    uint64_t m_tlasAllocationCount = 0u;
    uint64_t m_tlasInPlaceRebuildCount = 0u;
    uint64_t m_blasRefitCount = 0u;
    uint64_t m_blasPeriodicRebuildCount = 0u;
    uint64_t m_blasUncompactedBytes = 0u;
    uint64_t m_blasCompactedBytes = 0u;
    uint32_t m_compactedBlasCount = 0u;

    bool m_initialized = false;
    bool m_rtActive = false;
    bool m_loggedInitialBlasBuild = false;
};

} // namespace usd_vk
