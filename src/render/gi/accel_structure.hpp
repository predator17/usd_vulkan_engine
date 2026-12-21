#pragma once

#include "render/vulkan_buffer.hpp"

#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>

#include <cstdint>
#include <vector>

namespace usd_vk {

class VulkanContext;

struct BlasSubMeshBuildInput {
    vk::DeviceAddress vertexBufferAddress = 0;
    vk::DeviceAddress indexBufferAddress  = 0;
    uint32_t          vertexCount         = 0;
    uint32_t          vertexStride        = 64;
    uint32_t          indexOffset         = 0;
    uint32_t          indexCount          = 0;
    bool              opaque              = true;
};

struct TlasInstanceInput {
    glm::mat4 transform{1.0f};
    uint32_t  instanceCustomIndex = 0; // Indexed into GpuInstanceData[]
    uint32_t  blasIndex           = 0; // Prototype BLAS index
    uint8_t   mask                = 0xFFu;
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
     */
    bool buildAllBLAS(VulkanContext& context,
                      const std::vector<std::vector<BlasSubMeshBuildInput>>& prototypeSubMeshes);

    /**
     * @brief Build or rebuild the TLAS from the current frame's scene instances.
     */
    bool buildTLAS(VulkanContext& context, const std::vector<TlasInstanceInput>& instances);

    void destroyTLAS(VulkanContext& context);
    void destroyAllBLAS(VulkanContext& context);

    vk::AccelerationStructureKHR getTLAS() const { return m_tlas.handle; }
    bool hasValidTLAS() const { return m_rtActive && static_cast<bool>(m_tlas.handle); }
    uint32_t getBLASCount() const { return static_cast<uint32_t>(m_blases.size()); }

private:
    struct AccelStructureEntry {
        vk::AccelerationStructureKHR handle;
        VulkanBuffer                 buffer;
        vk::DeviceAddress            deviceAddress = 0;
        bool                         valid         = false;
    };

    struct DispatchTable {
        PFN_vkGetAccelerationStructureBuildSizesKHR   getBuildSizes   = nullptr;
        PFN_vkCreateAccelerationStructureKHR          createAS        = nullptr;
        PFN_vkDestroyAccelerationStructureKHR         destroyAS       = nullptr;
        PFN_vkCmdBuildAccelerationStructuresKHR       cmdBuildAS      = nullptr;
        PFN_vkGetAccelerationStructureDeviceAddressKHR getDeviceAddr  = nullptr;

        bool loaded() const {
            return getBuildSizes && createAS && destroyAS && cmdBuildAS && getDeviceAddr;
        }
    };

    bool loadDispatchTable(vk::Device device);
    void destroyEntry(vk::Device device, AccelStructureEntry& entry);
    bool ensureScratchBuffer(VulkanContext& context, vk::DeviceSize requiredSize,
                             vk::DeviceAddress& outAlignedAddr);

    vk::Device    m_device;
    DispatchTable m_dispatch{};
    uint32_t      m_scratchAlignment = 256u;

    std::vector<AccelStructureEntry> m_blases;
    AccelStructureEntry              m_tlas;
    VulkanBuffer                     m_instanceBuffer;
    VulkanBuffer                     m_scratchBuffer;

    bool m_initialized            = false;
    bool m_rtActive               = false;
    bool m_loggedInitialBlasBuild = false;
};

} // namespace usd_vk
