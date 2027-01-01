#include "render/gi/accel_structure.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstring>

namespace usd_vk {

namespace {

vk::DeviceAddress alignUpAddress(vk::DeviceAddress addr, vk::DeviceSize alignment) {
    if (alignment <= 1) {
        return addr;
    }
    return (addr + alignment - 1) & ~(alignment - 1);
}

VkTransformMatrixKHR glmToVkTransformMatrix(const glm::mat4& m) {
    VkTransformMatrixKHR out{};
    // GLM is column-major m[col][row]; VkTransformMatrixKHR is row-major out.matrix[row][col]
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 4; ++col) {
            out.matrix[row][col] = m[col][row];
        }
    }
    return out;
}

} // namespace

AccelStructureManager::~AccelStructureManager() {
    if (m_device) {
        destroyEntry(m_device, m_tlas);
        for (auto& blas : m_blases) {
            destroyEntry(m_device, blas);
        }
        m_blases.clear();
    }
}

bool AccelStructureManager::loadDispatchTable(vk::Device device) {
    VkDevice rawDev = static_cast<VkDevice>(device);
    m_dispatch.getBuildSizes = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(
        vkGetDeviceProcAddr(rawDev, "vkGetAccelerationStructureBuildSizesKHR"));
    m_dispatch.createAS = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(
        vkGetDeviceProcAddr(rawDev, "vkCreateAccelerationStructureKHR"));
    m_dispatch.destroyAS = reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(
        vkGetDeviceProcAddr(rawDev, "vkDestroyAccelerationStructureKHR"));
    m_dispatch.cmdBuildAS = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(
        vkGetDeviceProcAddr(rawDev, "vkCmdBuildAccelerationStructuresKHR"));
    m_dispatch.getDeviceAddr = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(
        vkGetDeviceProcAddr(rawDev, "vkGetAccelerationStructureDeviceAddressKHR"));
    m_dispatch.cmdWriteProperties = reinterpret_cast<PFN_vkCmdWriteAccelerationStructuresPropertiesKHR>(
        vkGetDeviceProcAddr(rawDev, "vkCmdWriteAccelerationStructuresPropertiesKHR"));
    m_dispatch.cmdCopyAS = reinterpret_cast<PFN_vkCmdCopyAccelerationStructureKHR>(
        vkGetDeviceProcAddr(rawDev, "vkCmdCopyAccelerationStructureKHR"));
    return m_dispatch.loaded();
}

bool AccelStructureManager::initialize(VulkanContext& context, bool enableRT) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("AccelStructureManager::initialize: VulkanContext not initialized");
        return false;
    }

    m_device = context.getDevice();
    m_initialized = true;
    m_rtActive = false;
    m_loggedInitialBlasBuild = false;
    m_tlasAllocationCount = 0u;
    m_tlasInPlaceRebuildCount = 0u;
    m_blasRefitCount = 0u;
    m_blasPeriodicRebuildCount = 0u;
    m_blasUncompactedBytes = 0u;
    m_blasCompactedBytes = 0u;
    m_compactedBlasCount = 0u;

    if (!enableRT || !context.supportsRayTracing() || !context.supportsBufferDeviceAddress()) {
        SPDLOG_INFO("AccelStructureManager: Running in non-RT mode (enableRT={}, hwRT={})", enableRT ? "true" : "false",
                    context.supportsRayTracing() ? "true" : "false");
        return true;
    }

    if (!loadDispatchTable(m_device)) {
        SPDLOG_WARN(
            "AccelStructureManager: Failed to resolve VK_KHR_acceleration_structure entry points; disabling RT");
        return true;
    }

    // Query required scratch buffer offset alignment (typically 128 or 256 bytes on RTX GPUs)
    vk::PhysicalDeviceProperties2 props2{};
    vk::PhysicalDeviceAccelerationStructurePropertiesKHR asProps{};
    props2.pNext = &asProps;
    context.getPhysicalDevice().getProperties2(&props2);
    m_scratchAlignment = std::max(asProps.minAccelerationStructureScratchOffsetAlignment, 256u);

    m_rtActive = true;
    SPDLOG_INFO("AccelStructureManager: Hardware RT active (scratchAlign={} B, maxGeom={}, maxInst={})",
                m_scratchAlignment, asProps.maxGeometryCount, asProps.maxInstanceCount);
    return true;
}

void AccelStructureManager::destroyEntry(vk::Device device, AccelStructureEntry& entry) {
    if (entry.handle && device && m_dispatch.destroyAS) {
        m_dispatch.destroyAS(static_cast<VkDevice>(device), static_cast<VkAccelerationStructureKHR>(entry.handle),
                             nullptr);
    }
    entry.handle = vk::AccelerationStructureKHR();
    entry.deviceAddress = 0;
    entry.valid = false;
    entry.allowUpdate = false;
    entry.buildFlags = 0;
    entry.buildScratchSize = 0;
    entry.updateScratchSize = 0;
    entry.refitCount = 0;
    entry.geometries.clear();
    entry.ranges.clear();
    // Note: entry.buffer VMA allocation cleans up cleanly via VulkanBuffer destructor or cleanup()
}

void AccelStructureManager::setPeriodicBlasRebuildInterval(uint32_t interval) {
    m_periodicBlasRebuildInterval = interval;
    uint32_t dynamicOrdinal = 0u;
    for (auto& blas : m_blases) {
        if (blas.allowUpdate) {
            blas.refitCount = (interval > 0u) ? (dynamicOrdinal++ % interval) : 0u;
        } else {
            blas.refitCount = 0u;
        }
    }
}

void AccelStructureManager::destroyTLAS(VulkanContext& context) {
    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    destroyEntry(dev, m_tlas);
    m_tlas.buffer.cleanup(context);
    m_instanceBuffer.cleanup(context);
    m_tlasInstanceCount = 0u;
    m_tlasInstanceCapacity = 0u;
    m_tlasInstanceBDA = 0;
    m_tlasBufferCapacity = 0;
    m_tlasScratchCapacity = 0;
    m_tlasBuildScratchSize = 0;
    for (uint32_t i = 0u; i < kUpdateScratchRingSize; ++i) {
        m_tlasUpdateScratchBuffers[i].cleanup(context);
        m_tlasUpdateScratchAddrs[i] = 0;
        m_tlasInstanceStagingBuffers[i].cleanup(context);
        m_stagedTlas[i] = StagedTlasFrame{};
    }
}

void AccelStructureManager::destroyAllBLAS(VulkanContext& context) {
    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    for (auto& blas : m_blases) {
        destroyEntry(dev, blas);
        blas.buffer.cleanup(context);
    }
    m_blases.clear();
    m_hasDynamicBlas = false;
    m_updateScratchCapacity = 0;
    m_blasUncompactedBytes = 0u;
    m_blasCompactedBytes = 0u;
    m_compactedBlasCount = 0u;
    for (uint32_t i = 0u; i < kUpdateScratchRingSize; ++i) {
        m_updateScratchBuffers[i].cleanup(context);
        m_updateScratchAddrs[i] = 0;
    }
}

void AccelStructureManager::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    destroyTLAS(context);
    destroyAllBLAS(context);
    m_scratchBuffer.cleanup(context);

    m_dispatch = DispatchTable{};
    m_device = vk::Device();
    m_rtActive = false;
    m_loggedInitialBlasBuild = false;
    m_tlasAllocationCount = 0u;
    m_tlasInPlaceRebuildCount = 0u;
    m_blasRefitCount = 0u;
    m_blasPeriodicRebuildCount = 0u;
    m_blasUncompactedBytes = 0u;
    m_blasCompactedBytes = 0u;
    m_compactedBlasCount = 0u;
    m_initialized = false;
}

bool AccelStructureManager::ensureScratchBuffer(VulkanContext& context, vk::DeviceSize requiredSize,
                                                vk::DeviceAddress& outAlignedAddr) {
    const vk::DeviceSize paddedSize = std::max<vk::DeviceSize>(requiredSize, 256u) + m_scratchAlignment;
    if (!m_scratchBuffer.isInitialized() || m_scratchBuffer.getSize() < paddedSize) {
        m_scratchBuffer.cleanup(context);
        if (!m_scratchBuffer.createVma(context, paddedSize,
                                       vk::BufferUsageFlagBits::eStorageBuffer |
                                           vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                       VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            SPDLOG_ERROR("AccelStructureManager: Failed to allocate scratch buffer ({} bytes)",
                         static_cast<uint64_t>(paddedSize));
            return false;
        }
    }

    const vk::DeviceAddress baseAddr = m_scratchBuffer.getDeviceAddress(context);
    if (baseAddr == 0) {
        SPDLOG_ERROR("AccelStructureManager: Scratch buffer device address is 0");
        return false;
    }
    outAlignedAddr = alignUpAddress(baseAddr, m_scratchAlignment);
    return true;
}

bool AccelStructureManager::ensureUpdateScratchBuffers(VulkanContext& context, vk::DeviceSize requiredSize) {
    const vk::DeviceSize usableRequired = std::max<vk::DeviceSize>(requiredSize, 256u);
    const vk::DeviceSize paddedSize = usableRequired + m_scratchAlignment;
    for (uint32_t i = 0u; i < kUpdateScratchRingSize; ++i) {
        if (!m_updateScratchBuffers[i].isInitialized() || m_updateScratchBuffers[i].getSize() < paddedSize) {
            m_updateScratchBuffers[i].cleanup(context);
            m_updateScratchAddrs[i] = 0;
            if (!m_updateScratchBuffers[i].createVma(context, paddedSize,
                                                     vk::BufferUsageFlagBits::eStorageBuffer |
                                                         vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                                     VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
                SPDLOG_ERROR("AccelStructureManager: Failed to allocate BLAS update scratch buffer {} ({} bytes)", i,
                             static_cast<uint64_t>(paddedSize));
                m_updateScratchCapacity = 0;
                return false;
            }
        }
        const vk::DeviceAddress baseAddr = m_updateScratchBuffers[i].getDeviceAddress(context);
        if (baseAddr == 0) {
            SPDLOG_ERROR("AccelStructureManager: BLAS update scratch buffer {} device address is 0", i);
            m_updateScratchCapacity = 0;
            return false;
        }
        m_updateScratchAddrs[i] = alignUpAddress(baseAddr, m_scratchAlignment);
    }
    m_updateScratchCapacity = std::max(m_updateScratchCapacity, usableRequired);
    return true;
}

bool AccelStructureManager::ensureTlasUpdateScratchBuffers(VulkanContext& context, vk::DeviceSize requiredSize) {
    const vk::DeviceSize usableRequired = std::max<vk::DeviceSize>(requiredSize, 256u);
    const vk::DeviceSize paddedSize = usableRequired + m_scratchAlignment;
    for (uint32_t i = 0u; i < kUpdateScratchRingSize; ++i) {
        if (!m_tlasUpdateScratchBuffers[i].isInitialized() || m_tlasUpdateScratchBuffers[i].getSize() < paddedSize) {
            m_tlasUpdateScratchBuffers[i].cleanup(context);
            m_tlasUpdateScratchAddrs[i] = 0;
            if (!m_tlasUpdateScratchBuffers[i].createVma(context, paddedSize,
                                                         vk::BufferUsageFlagBits::eStorageBuffer |
                                                             vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                                         VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
                SPDLOG_ERROR("AccelStructureManager: Failed to allocate TLAS update scratch buffer {} ({} bytes)", i,
                             static_cast<uint64_t>(paddedSize));
                m_tlasScratchCapacity = 0;
                return false;
            }
        }
        const vk::DeviceAddress baseAddr = m_tlasUpdateScratchBuffers[i].getDeviceAddress(context);
        if (baseAddr == 0) {
            m_tlasScratchCapacity = 0;
            return false;
        }
        m_tlasUpdateScratchAddrs[i] = alignUpAddress(baseAddr, m_scratchAlignment);
    }
    m_tlasScratchCapacity = std::max(m_tlasScratchCapacity, usableRequired);
    return true;
}

bool AccelStructureManager::ensureTlasInstanceStagingBuffers(VulkanContext& context, uint32_t requiredInstances) {
    const vk::DeviceSize requiredBytes =
        std::max<vk::DeviceSize>(sizeof(VkAccelerationStructureInstanceKHR) * requiredInstances, 64u);
    for (uint32_t i = 0u; i < kUpdateScratchRingSize; ++i) {
        if (!m_tlasInstanceStagingBuffers[i].isInitialized() ||
            m_tlasInstanceStagingBuffers[i].getSize() < requiredBytes ||
            m_tlasInstanceStagingBuffers[i].getMappedData() == nullptr) {
            m_tlasInstanceStagingBuffers[i].cleanup(context);
            if (!m_tlasInstanceStagingBuffers[i].createVma(
                    context, requiredBytes, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                    VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                    vk::MemoryPropertyFlagBits::eHostVisible) ||
                m_tlasInstanceStagingBuffers[i].getMappedData() == nullptr) {
                SPDLOG_ERROR("AccelStructureManager: Failed to allocate TLAS instance staging buffer {} ({} bytes)", i,
                             static_cast<uint64_t>(requiredBytes));
                return false;
            }
        }
    }
    return true;
}

void AccelStructureManager::buildVkInstances(const std::vector<TlasInstanceInput>& instances,
                                             std::vector<VkAccelerationStructureInstanceKHR>& outVkInstances) const {
    outVkInstances.clear();
    outVkInstances.reserve(instances.size());

    for (const auto& inst : instances) {
        if (inst.blasIndex >= m_blases.size() || !m_blases[inst.blasIndex].valid) {
            continue;
        }
        VkAccelerationStructureInstanceKHR vkInst{};
        vkInst.transform = glmToVkTransformMatrix(inst.transform);
        vkInst.instanceCustomIndex = inst.instanceCustomIndex & 0x00FFFFFFu;
        vkInst.mask = inst.mask;
        vkInst.instanceShaderBindingTableRecordOffset = 0;
        vkInst.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        vkInst.accelerationStructureReference = m_blases[inst.blasIndex].deviceAddress;
        outVkInstances.push_back(vkInst);
    }
}

bool AccelStructureManager::hasValidBLAS(uint32_t prototypeId) const {
    return prototypeId < m_blases.size() && m_blases[prototypeId].valid &&
           static_cast<bool>(m_blases[prototypeId].handle);
}

bool AccelStructureManager::isPrototypeDynamic(uint32_t prototypeId) const {
    return hasValidBLAS(prototypeId) && m_blases[prototypeId].allowUpdate;
}

uint32_t AccelStructureManager::getPrototypeBlasRefitCount(uint32_t prototypeId) const {
    return isPrototypeDynamic(prototypeId) ? m_blases[prototypeId].refitCount : 0u;
}

uint64_t AccelStructureManager::getTotalAccelStructureBytes() const {
    uint64_t total = 0ull;
    for (const auto& blas : m_blases) {
        if (blas.buffer.isInitialized()) {
            total += static_cast<uint64_t>(blas.buffer.getSize());
        }
    }
    if (m_tlas.buffer.isInitialized()) {
        total += static_cast<uint64_t>(m_tlas.buffer.getSize());
    }
    if (m_instanceBuffer.isInitialized()) {
        total += static_cast<uint64_t>(m_instanceBuffer.getSize());
    }
    if (m_scratchBuffer.isInitialized()) {
        total += static_cast<uint64_t>(m_scratchBuffer.getSize());
    }
    for (uint32_t i = 0u; i < kUpdateScratchRingSize; ++i) {
        if (m_updateScratchBuffers[i].isInitialized()) {
            total += static_cast<uint64_t>(m_updateScratchBuffers[i].getSize());
        }
        if (m_tlasUpdateScratchBuffers[i].isInitialized()) {
            total += static_cast<uint64_t>(m_tlasUpdateScratchBuffers[i].getSize());
        }
    }
    return total;
}

bool AccelStructureManager::buildAllBLAS(VulkanContext& context,
                                         const std::vector<std::vector<BlasSubMeshBuildInput>>& prototypeSubMeshes,
                                         const std::vector<bool>& dynamicPrototypes) {
    if (!m_rtActive) {
        return true;
    }

    context.waitIdle();
    destroyTLAS(context);
    destroyAllBLAS(context);

    if (prototypeSubMeshes.empty()) {
        return true;
    }

    const size_t protoCount = prototypeSubMeshes.size();
    m_blases.resize(protoCount);

    struct PendingBuild {
        size_t protoIndex = 0;
        std::vector<VkAccelerationStructureGeometryKHR> geometries;
        std::vector<uint32_t> primitiveCounts;
        std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
        VkBuildAccelerationStructureFlagsKHR buildFlags = 0;
        bool allowUpdate = false;
        bool allowCompaction = false;
        VkDeviceSize asSize = 0;
        VkDeviceSize scratchSize = 0;
        VkDeviceSize updateScratchSize = 0;
    };

    const bool canCompactStatic = m_dispatch.supportsCompaction();
    std::vector<PendingBuild> dynamicBuilds;
    std::vector<PendingBuild> staticBuilds;
    dynamicBuilds.reserve(protoCount);
    staticBuilds.reserve(protoCount);
    VkDeviceSize maxDynamicScratchSize = 0;
    VkDeviceSize maxUpdateScratchSize = 0;
    uint32_t dynamicOrdinal = 0u;

    VkDevice rawDev = static_cast<VkDevice>(m_device);

    for (size_t p = 0; p < protoCount; ++p) {
        const auto& subMeshes = prototypeSubMeshes[p];
        if (subMeshes.empty()) {
            continue;
        }

        bool isDynamic = (p < dynamicPrototypes.size() && dynamicPrototypes[p]);
        for (const auto& sm : subMeshes) {
            if (sm.allowUpdate) {
                isDynamic = true;
                break;
            }
        }

        PendingBuild pb{};
        pb.protoIndex = p;
        pb.allowUpdate = isDynamic;
        pb.allowCompaction = !isDynamic && canCompactStatic;
        pb.buildFlags = isDynamic
                            ? static_cast<VkBuildAccelerationStructureFlagsKHR>(
                                  VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR |
                                  VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR)
                            : static_cast<VkBuildAccelerationStructureFlagsKHR>(
                                  static_cast<uint32_t>(VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR) |
                                  (pb.allowCompaction
                                       ? static_cast<uint32_t>(VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR)
                                       : 0u));
        pb.geometries.reserve(subMeshes.size());
        pb.primitiveCounts.reserve(subMeshes.size());
        pb.ranges.reserve(subMeshes.size());

        for (const auto& sm : subMeshes) {
            if (sm.geometryKind == BlasGeometryKind::CustomAabb) {
                if (sm.aabbInput.aabbCount == 0u || sm.aabbInput.aabbBufferAddress == 0u) {
                    continue;
                }
                VkAccelerationStructureGeometryAabbsDataKHR aabbData{};
                aabbData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
                aabbData.data.deviceAddress = sm.aabbInput.aabbBufferAddress;
                aabbData.stride = std::max<uint32_t>(sm.aabbInput.stride, 24u);

                VkAccelerationStructureGeometryKHR geom{};
                geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
                geom.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
                geom.flags = sm.aabbInput.opaque ? static_cast<VkGeometryFlagsKHR>(VK_GEOMETRY_OPAQUE_BIT_KHR)
                                                 : VkGeometryFlagsKHR{0};
                geom.geometry.aabbs = aabbData;

                VkAccelerationStructureBuildRangeInfoKHR range{};
                range.primitiveCount = sm.aabbInput.aabbCount;
                range.primitiveOffset = 0;
                range.firstVertex = 0;
                range.transformOffset = 0;

                pb.geometries.push_back(geom);
                pb.primitiveCounts.push_back(sm.aabbInput.aabbCount);
                pb.ranges.push_back(range);
                continue;
            }

            const uint32_t triCount = sm.indexCount / 3u;
            if (triCount == 0 || sm.vertexCount == 0 || sm.vertexBufferAddress == 0 || sm.indexBufferAddress == 0) {
                continue;
            }

            VkAccelerationStructureGeometryTrianglesDataKHR triData{};
            triData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triData.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
            triData.vertexData.deviceAddress = sm.vertexBufferAddress;
            triData.vertexStride = sm.vertexStride;
            triData.maxVertex = sm.vertexCount - 1u;
            triData.indexType = VK_INDEX_TYPE_UINT32;
            triData.indexData.deviceAddress =
                sm.indexBufferAddress + static_cast<VkDeviceAddress>(sm.indexOffset) * sizeof(uint32_t);

            VkAccelerationStructureGeometryKHR geom{};
            geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geom.flags =
                sm.opaque ? static_cast<VkGeometryFlagsKHR>(VK_GEOMETRY_OPAQUE_BIT_KHR) : VkGeometryFlagsKHR{0};
            geom.geometry.triangles = triData;

            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount = triCount;
            range.primitiveOffset = 0;
            range.firstVertex = 0;
            range.transformOffset = 0;

            pb.geometries.push_back(geom);
            pb.primitiveCounts.push_back(triCount);
            pb.ranges.push_back(range);
        }

        if (pb.geometries.empty()) {
            continue;
        }

        VkAccelerationStructureBuildGeometryInfoKHR sizeQueryInfo{};
        sizeQueryInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        sizeQueryInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        sizeQueryInfo.flags = pb.buildFlags;
        sizeQueryInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        sizeQueryInfo.geometryCount = static_cast<uint32_t>(pb.geometries.size());
        sizeQueryInfo.pGeometries = pb.geometries.data();

        VkAccelerationStructureBuildSizesInfoKHR buildSizes{};
        buildSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        m_dispatch.getBuildSizes(rawDev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &sizeQueryInfo,
                                 pb.primitiveCounts.data(), &buildSizes);

        if (buildSizes.accelerationStructureSize == 0) {
            continue;
        }

        pb.asSize = buildSizes.accelerationStructureSize;
        pb.scratchSize = buildSizes.buildScratchSize;
        pb.updateScratchSize = buildSizes.updateScratchSize;

        if (isDynamic) {
            maxDynamicScratchSize = std::max(maxDynamicScratchSize, pb.scratchSize);
            maxUpdateScratchSize =
                std::max(maxUpdateScratchSize, std::max(buildSizes.buildScratchSize, buildSizes.updateScratchSize));
            dynamicBuilds.push_back(std::move(pb));
        } else {
            staticBuilds.push_back(std::move(pb));
        }
    }

    if (dynamicBuilds.empty() && staticBuilds.empty()) {
        m_scratchBuffer.cleanup(context);
        return true;
    }

    auto allocateBlasEntry = [&](VkDeviceSize asBytes, AccelStructureEntry& outEntry) -> bool {
        if (!outEntry.buffer.createVma(context, asBytes,
                                       vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                           vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                       VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            return false;
        }
        VkAccelerationStructureCreateInfoKHR createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = static_cast<VkBuffer>(outEntry.buffer.getBuffer());
        createInfo.offset = 0;
        createInfo.size = asBytes;
        createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;

        VkAccelerationStructureKHR rawAS = VK_NULL_HANDLE;
        if (m_dispatch.createAS(rawDev, &createInfo, nullptr, &rawAS) != VK_SUCCESS) {
            outEntry.buffer.cleanup(context);
            return false;
        }
        outEntry.handle = vk::AccelerationStructureKHR(rawAS);

        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
        addrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrInfo.accelerationStructure = rawAS;
        outEntry.deviceAddress = m_dispatch.getDeviceAddr(rawDev, &addrInfo);
        return outEntry.deviceAddress != 0;
    };

    // 1. Build dynamic/skinned prototypes (ALLOW_UPDATE | PREFER_FAST_BUILD, never compacted)
    if (!dynamicBuilds.empty()) {
        for (auto& pb : dynamicBuilds) {
            auto& entry = m_blases[pb.protoIndex];
            if (!allocateBlasEntry(pb.asSize, entry)) {
                SPDLOG_ERROR("AccelStructureManager: Failed to allocate dynamic BLAS for prototype {}", pb.protoIndex);
                destroyAllBLAS(context);
                return false;
            }
            entry.valid = false;
            entry.allowUpdate = true;
            entry.buildFlags = pb.buildFlags;
            entry.buildScratchSize = pb.scratchSize;
            entry.updateScratchSize = pb.updateScratchSize;
            entry.geometries = pb.geometries;
            entry.ranges = pb.ranges;
            entry.refitCount =
                (m_periodicBlasRebuildInterval > 0u) ? (dynamicOrdinal++ % m_periodicBlasRebuildInterval) : 0u;
            m_hasDynamicBlas = true;
        }

        vk::DeviceAddress scratchAddr = 0;
        if (!ensureScratchBuffer(context, maxDynamicScratchSize, scratchAddr) ||
            !ensureUpdateScratchBuffers(context, maxUpdateScratchSize)) {
            m_scratchBuffer.cleanup(context);
            destroyAllBLAS(context);
            return false;
        }

        auto cmdScope = context.acquireSingleTimeCommands();
        if (!cmdScope) {
            m_scratchBuffer.cleanup(context);
            destroyAllBLAS(context);
            return false;
        }
        vk::CommandBuffer cmd = cmdScope.get();
        VkCommandBuffer rawCmd = static_cast<VkCommandBuffer>(cmd);

        for (auto& pb : dynamicBuilds) {
            auto& entry = m_blases[pb.protoIndex];
            VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
            buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
            buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
            buildInfo.flags = pb.buildFlags;
            buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
            buildInfo.dstAccelerationStructure = static_cast<VkAccelerationStructureKHR>(entry.handle);
            buildInfo.geometryCount = static_cast<uint32_t>(pb.geometries.size());
            buildInfo.pGeometries = pb.geometries.data();
            buildInfo.scratchData.deviceAddress = scratchAddr;

            const VkAccelerationStructureBuildRangeInfoKHR* pRange = pb.ranges.data();
            m_dispatch.cmdBuildAS(rawCmd, 1, &buildInfo, &pRange);

            vk::MemoryBarrier barrier{};
            barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
            barrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                     vk::AccessFlagBits::eAccelerationStructureWriteKHR);
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                                vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR, {}, 1, &barrier, 0, nullptr,
                                0, nullptr);
        }

        if (!cmdScope.submitAndWait()) {
            SPDLOG_ERROR("AccelStructureManager: Failed to submit dynamic BLAS build");
            m_scratchBuffer.cleanup(context);
            destroyAllBLAS(context);
            return false;
        }

        for (const auto& pb : dynamicBuilds) {
            auto& entry = m_blases[pb.protoIndex];
            entry.valid = (entry.deviceAddress != 0 && static_cast<bool>(entry.handle));
        }
    }

    // 2. Scratch-budgeted batched static BLAS builds + hardware compaction (40-60% VRAM savings!)
    constexpr VkDeviceSize kStaticBatchUncompactedBudget = 64ull * 1024ull * 1024ull;
    constexpr size_t kMaxStaticBatchCount = 256u;

    size_t batchStart = 0u;
    while (batchStart < staticBuilds.size()) {
        VkDeviceSize batchUncompactedBytes = 0;
        VkDeviceSize batchMaxScratch = 0;
        size_t batchEnd = batchStart;
        while (batchEnd < staticBuilds.size() && (batchEnd - batchStart) < kMaxStaticBatchCount) {
            const VkDeviceSize nextBytes = staticBuilds[batchEnd].asSize;
            if (batchEnd > batchStart && (batchUncompactedBytes + nextBytes) > kStaticBatchUncompactedBudget) {
                break;
            }
            batchUncompactedBytes += nextBytes;
            batchMaxScratch = std::max(batchMaxScratch, staticBuilds[batchEnd].scratchSize);
            ++batchEnd;
        }

        const size_t batchCount = batchEnd - batchStart;
        vk::DeviceAddress scratchAddr = 0;
        if (!ensureScratchBuffer(context, batchMaxScratch, scratchAddr)) {
            m_scratchBuffer.cleanup(context);
            destroyAllBLAS(context);
            return false;
        }

        std::vector<AccelStructureEntry> tempUncompacted(batchCount);
        std::vector<VkAccelerationStructureKHR> batchHandles(batchCount, VK_NULL_HANDLE);
        for (size_t i = 0; i < batchCount; ++i) {
            const auto& pb = staticBuilds[batchStart + i];
            if (!allocateBlasEntry(pb.asSize, tempUncompacted[i])) {
                for (size_t k = 0; k < i; ++k) {
                    destroyEntry(m_device, tempUncompacted[k]);
                    tempUncompacted[k].buffer.cleanup(context);
                }
                m_scratchBuffer.cleanup(context);
                destroyAllBLAS(context);
                return false;
            }
            batchHandles[i] = static_cast<VkAccelerationStructureKHR>(tempUncompacted[i].handle);
        }

        vk::QueryPool compactQueryPool;
        if (canCompactStatic) {
            vk::QueryPoolCreateInfo qpi{};
            qpi.setQueryType(vk::QueryType::eAccelerationStructureCompactedSizeKHR);
            qpi.setQueryCount(static_cast<uint32_t>(batchCount));
            if (m_device.createQueryPool(&qpi, nullptr, &compactQueryPool) != vk::Result::eSuccess) {
                compactQueryPool = vk::QueryPool();
            }
        }

        {
            auto cmdScope = context.acquireSingleTimeCommands();
            if (!cmdScope) {
                if (compactQueryPool) {
                    m_device.destroyQueryPool(compactQueryPool);
                }
                for (auto& tmp : tempUncompacted) {
                    destroyEntry(m_device, tmp);
                    tmp.buffer.cleanup(context);
                }
                m_scratchBuffer.cleanup(context);
                destroyAllBLAS(context);
                return false;
            }
            vk::CommandBuffer cmd = cmdScope.get();
            VkCommandBuffer rawCmd = static_cast<VkCommandBuffer>(cmd);

            if (compactQueryPool) {
                cmd.resetQueryPool(compactQueryPool, 0u, static_cast<uint32_t>(batchCount));
            }

            for (size_t i = 0; i < batchCount; ++i) {
                auto& pb = staticBuilds[batchStart + i];
                VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
                buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
                buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
                buildInfo.flags = pb.buildFlags;
                buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
                buildInfo.dstAccelerationStructure = batchHandles[i];
                buildInfo.geometryCount = static_cast<uint32_t>(pb.geometries.size());
                buildInfo.pGeometries = pb.geometries.data();
                buildInfo.scratchData.deviceAddress = scratchAddr;

                const VkAccelerationStructureBuildRangeInfoKHR* pRange = pb.ranges.data();
                m_dispatch.cmdBuildAS(rawCmd, 1, &buildInfo, &pRange);

                vk::MemoryBarrier barrier{};
                barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
                barrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                         vk::AccessFlagBits::eAccelerationStructureWriteKHR);
                cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                                    vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR, {}, 1, &barrier, 0,
                                    nullptr, 0, nullptr);
            }

            if (compactQueryPool) {
                m_dispatch.cmdWriteProperties(rawCmd, static_cast<uint32_t>(batchCount), batchHandles.data(),
                                              VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR,
                                              static_cast<VkQueryPool>(compactQueryPool), 0u);
            }

            if (!cmdScope.submitAndWait()) {
                if (compactQueryPool) {
                    m_device.destroyQueryPool(compactQueryPool);
                }
                for (auto& tmp : tempUncompacted) {
                    destroyEntry(m_device, tmp);
                    tmp.buffer.cleanup(context);
                }
                m_scratchBuffer.cleanup(context);
                destroyAllBLAS(context);
                return false;
            }
        }

        std::vector<VkDeviceSize> compactedSizes(batchCount, 0);
        bool haveCompactedSizes = false;
        if (compactQueryPool) {
            const vk::Result qr = m_device.getQueryPoolResults(
                compactQueryPool, 0u, static_cast<uint32_t>(batchCount), batchCount * sizeof(VkDeviceSize),
                compactedSizes.data(), sizeof(VkDeviceSize),
                vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
            haveCompactedSizes = (qr == vk::Result::eSuccess);
            m_device.destroyQueryPool(compactQueryPool);
            compactQueryPool = vk::QueryPool();
        }

        // Compact every static BLAS in this batch where compactedSize < uncompactedSize
        std::vector<size_t> toCompactIndices;
        toCompactIndices.reserve(batchCount);
        for (size_t i = 0; i < batchCount; ++i) {
            const auto& pb = staticBuilds[batchStart + i];
            auto& dstEntry = m_blases[pb.protoIndex];
            m_blasUncompactedBytes += static_cast<uint64_t>(pb.asSize);

            if (haveCompactedSizes && compactedSizes[i] > 0 && compactedSizes[i] < pb.asSize) {
                if (allocateBlasEntry(compactedSizes[i], dstEntry)) {
                    dstEntry.allowUpdate = false;
                    dstEntry.buildFlags = pb.buildFlags;
                    dstEntry.buildScratchSize = pb.scratchSize;
                    toCompactIndices.push_back(i);
                    m_blasCompactedBytes += static_cast<uint64_t>(compactedSizes[i]);
                    ++m_compactedBlasCount;
                    continue;
                }
            }
            // Fallback: retain uncompacted static BLAS cleanly
            dstEntry = std::move(tempUncompacted[i]);
            dstEntry.allowUpdate = false;
            dstEntry.buildFlags = pb.buildFlags;
            dstEntry.buildScratchSize = pb.scratchSize;
            dstEntry.valid = (dstEntry.deviceAddress != 0 && static_cast<bool>(dstEntry.handle));
            m_blasCompactedBytes += static_cast<uint64_t>(pb.asSize);
        }

        if (!toCompactIndices.empty()) {
            auto copyScope = context.acquireSingleTimeCommands();
            if (!copyScope) {
                for (auto& tmp : tempUncompacted) {
                    destroyEntry(m_device, tmp);
                    tmp.buffer.cleanup(context);
                }
                m_scratchBuffer.cleanup(context);
                destroyAllBLAS(context);
                return false;
            }
            vk::CommandBuffer copyCmd = copyScope.get();
            VkCommandBuffer rawCopyCmd = static_cast<VkCommandBuffer>(copyCmd);

            for (size_t i : toCompactIndices) {
                const auto& pb = staticBuilds[batchStart + i];
                auto& dstEntry = m_blases[pb.protoIndex];
                VkCopyAccelerationStructureInfoKHR copyInfo{};
                copyInfo.sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR;
                copyInfo.src = static_cast<VkAccelerationStructureKHR>(tempUncompacted[i].handle);
                copyInfo.dst = static_cast<VkAccelerationStructureKHR>(dstEntry.handle);
                copyInfo.mode = VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR;
                m_dispatch.cmdCopyAS(rawCopyCmd, &copyInfo);
            }

            vk::MemoryBarrier barrier{};
            barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
            barrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                     vk::AccessFlagBits::eShaderRead);
            copyCmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                                    vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR |
                                        vk::PipelineStageFlagBits::eComputeShader,
                                    {}, 1, &barrier, 0, nullptr, 0, nullptr);

            if (!copyScope.submitAndWait()) {
                for (auto& tmp : tempUncompacted) {
                    destroyEntry(m_device, tmp);
                    tmp.buffer.cleanup(context);
                }
                m_scratchBuffer.cleanup(context);
                destroyAllBLAS(context);
                return false;
            }

            for (size_t i : toCompactIndices) {
                const auto& pb = staticBuilds[batchStart + i];
                auto& dstEntry = m_blases[pb.protoIndex];
                dstEntry.valid = (dstEntry.deviceAddress != 0 && static_cast<bool>(dstEntry.handle));
                destroyEntry(m_device, tempUncompacted[i]);
                tempUncompacted[i].buffer.cleanup(context);
            }
        }

        batchStart = batchEnd;
    }

    // Free transient synchronous build scratch immediately so peak VRAM is never retained (P1-1)
    m_scratchBuffer.cleanup(context);

    const size_t totalBuilt = dynamicBuilds.size() + staticBuilds.size();
    if (!m_loggedInitialBlasBuild) {
        const double savedPct = (m_blasUncompactedBytes > 0u)
                                    ? (100.0 * static_cast<double>(m_blasUncompactedBytes - m_blasCompactedBytes) /
                                       static_cast<double>(m_blasUncompactedBytes))
                                    : 0.0;
        SPDLOG_INFO(
            "AccelStructureManager: Built {} BLASes ({} static compacted: {:.2f} MB -> {:.2f} MB, saved {:.1f}%, "
            "dynamicUpdateScratch={} B)",
            totalBuilt, m_compactedBlasCount, static_cast<double>(m_blasUncompactedBytes) / (1024.0 * 1024.0),
            static_cast<double>(m_blasCompactedBytes) / (1024.0 * 1024.0), savedPct,
            static_cast<uint64_t>(maxUpdateScratchSize));
        m_loggedInitialBlasBuild = true;
    } else {
        SPDLOG_DEBUG("AccelStructureManager: Rebuilt {} BLASes ({} compacted)", totalBuilt, m_compactedBlasCount);
    }
    return true;
}

bool AccelStructureManager::refitPrototypeBLAS(vk::CommandBuffer cmd, uint32_t prototypeId, uint32_t frameSlot,
                                               bool allowPeriodicCleanRebuild) {
    if (!m_rtActive || !cmd || !m_dispatch.cmdBuildAS) {
        return false;
    }
    if (prototypeId >= m_blases.size()) {
        SPDLOG_WARN("AccelStructureManager::refitPrototypeBLAS: prototypeId {} out of range ({})", prototypeId,
                    m_blases.size());
        return false;
    }

    AccelStructureEntry& entry = m_blases[prototypeId];
    if (!entry.valid || !entry.handle || !entry.allowUpdate || entry.geometries.empty() ||
        entry.ranges.size() != entry.geometries.size()) {
        SPDLOG_WARN("AccelStructureManager::refitPrototypeBLAS: prototype {} is not updatable", prototypeId);
        return false;
    }

    const uint32_t slot = frameSlot % kUpdateScratchRingSize;
    const bool doCleanRebuild = (m_periodicBlasRebuildInterval > 0u) && allowPeriodicCleanRebuild &&
                                (entry.refitCount >= m_periodicBlasRebuildInterval) &&
                                (m_updateScratchCapacity >= entry.buildScratchSize);
    const VkDeviceSize neededScratch = doCleanRebuild ? entry.buildScratchSize : entry.updateScratchSize;
    if (m_updateScratchAddrs[slot] == 0 || m_updateScratchCapacity < neededScratch) {
        SPDLOG_ERROR("AccelStructureManager::refitPrototypeBLAS: pre-allocated update scratch buffer unavailable");
        return false;
    }

    VkAccelerationStructureBuildGeometryInfoKHR updateInfo{};
    updateInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    updateInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    // Keep ALLOW_UPDATE_BIT_KHR on periodic clean rebuilds so subsequent refits remain valid (VUID-03667)
    updateInfo.flags = entry.buildFlags;
    if (doCleanRebuild) {
        updateInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        updateInfo.srcAccelerationStructure = VK_NULL_HANDLE;
        updateInfo.dstAccelerationStructure = static_cast<VkAccelerationStructureKHR>(entry.handle);
        entry.refitCount = 0u;
        ++m_blasPeriodicRebuildCount;
    } else {
        updateInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
        updateInfo.srcAccelerationStructure = static_cast<VkAccelerationStructureKHR>(entry.handle);
        updateInfo.dstAccelerationStructure = static_cast<VkAccelerationStructureKHR>(entry.handle);
        ++entry.refitCount;
        ++m_blasRefitCount;
    }
    updateInfo.geometryCount = static_cast<uint32_t>(entry.geometries.size());
    updateInfo.pGeometries = entry.geometries.data();
    updateInfo.scratchData.deviceAddress = m_updateScratchAddrs[slot];

    const VkAccelerationStructureBuildRangeInfoKHR* pRange = entry.ranges.data();
    m_dispatch.cmdBuildAS(static_cast<VkCommandBuffer>(cmd), 1, &updateInfo, &pRange);

    // Synchronize scratch reuse and make refitted/rebuilt BLAS visible to subsequent refits, TLAS build, and shaders
    vk::MemoryBarrier barrier{};
    barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
    barrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                             vk::AccessFlagBits::eAccelerationStructureWriteKHR | vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR |
                            vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        {}, 1, &barrier, 0, nullptr, 0, nullptr);

    return true;
}

bool AccelStructureManager::recordTLASBuildInternal(vk::CommandBuffer cmd, uint32_t primitiveCount,
                                                    uint32_t frameSlot) {
    if (!m_rtActive || !cmd || !m_dispatch.cmdBuildAS || !m_tlas.valid || !m_tlas.handle || primitiveCount == 0u ||
        primitiveCount > m_tlasInstanceCapacity || m_tlasInstanceBDA == 0) {
        return false;
    }

    const uint32_t slot = frameSlot % kUpdateScratchRingSize;
    if (m_tlasUpdateScratchAddrs[slot] == 0 || m_tlasScratchCapacity < m_tlasBuildScratchSize) {
        return false;
    }

    // WAR barrier: ensure any prior ray-query shaders or AS builds finish reading m_tlas before in-place rebuild
    vk::MemoryBarrier preBarrier{};
    preBarrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                vk::AccessFlagBits::eAccelerationStructureWriteKHR | vk::AccessFlagBits::eShaderRead);
    preBarrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR |
                                vk::AccessFlagBits::eAccelerationStructureWriteKHR | vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR, {}, 1, &preBarrier, 0, nullptr, 0,
                        nullptr);

    VkAccelerationStructureGeometryInstancesDataKHR instData{};
    instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = m_tlasInstanceBDA;

    VkAccelerationStructureGeometryKHR geom{};
    geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geom.flags = 0;
    geom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.dstAccelerationStructure = static_cast<VkAccelerationStructureKHR>(m_tlas.handle);
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geom;
    buildInfo.scratchData.deviceAddress = m_tlasUpdateScratchAddrs[slot];

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = primitiveCount;
    range.primitiveOffset = 0;
    range.firstVertex = 0;
    range.transformOffset = 0;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;

    m_dispatch.cmdBuildAS(static_cast<VkCommandBuffer>(cmd), 1, &buildInfo, &pRange);

    vk::MemoryBarrier postBarrier{};
    postBarrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
    postBarrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR | vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        {}, 1, &postBarrier, 0, nullptr, 0, nullptr);

    m_tlasInstanceCount = primitiveCount;
    ++m_tlasInPlaceRebuildCount;
    return true;
}

bool AccelStructureManager::recordTLASUpdate(vk::CommandBuffer cmd, uint32_t frameSlot) {
    return recordTLASBuildInternal(cmd, m_tlasInstanceCount, frameSlot);
}

bool AccelStructureManager::stageTLASUpdate(VulkanContext& context, const std::vector<TlasInstanceInput>& instances,
                                            uint32_t frameSlot, bool& outNeedsColdRebuild) {
    outNeedsColdRebuild = false;
    const uint32_t slot = frameSlot % kUpdateScratchRingSize;
    m_stagedTlas[slot] = StagedTlasFrame{};

    if (!m_rtActive) {
        return true;
    }

    std::vector<VkAccelerationStructureInstanceKHR> vkInstances;
    buildVkInstances(instances, vkInstances);

    if (vkInstances.empty()) {
        if (m_tlas.valid || m_tlas.handle) {
            outNeedsColdRebuild = true;
        }
        return true;
    }

    const uint32_t primitiveCount = static_cast<uint32_t>(vkInstances.size());
    const vk::DeviceSize instBytes = sizeof(VkAccelerationStructureInstanceKHR) * vkInstances.size();

    const bool canReuseInPlace = m_tlas.valid && static_cast<bool>(m_tlas.handle) && m_instanceBuffer.isInitialized() &&
                                 m_tlasInstanceBDA != 0 && primitiveCount <= m_tlasInstanceCapacity &&
                                 m_instanceBuffer.getSize() >= instBytes &&
                                 m_tlasInstanceStagingBuffers[slot].isInitialized() &&
                                 m_tlasInstanceStagingBuffers[slot].getSize() >= instBytes &&
                                 m_tlasInstanceStagingBuffers[slot].getMappedData() != nullptr &&
                                 m_tlasUpdateScratchBuffers[slot].isInitialized() &&
                                 m_tlasUpdateScratchAddrs[slot] != 0 && m_tlasScratchCapacity >= m_tlasBuildScratchSize;

    if (!canReuseInPlace) {
        outNeedsColdRebuild = true;
        return true;
    }

    void* mapped = m_tlasInstanceStagingBuffers[slot].getMappedData();
    std::memcpy(mapped, vkInstances.data(), static_cast<size_t>(instBytes));
    const VkResult flushRes =
        vmaFlushAllocation(context.getVmaAllocator(), m_tlasInstanceStagingBuffers[slot].getAllocation(), 0, instBytes);
    if (flushRes != VK_SUCCESS) {
        SPDLOG_ERROR("AccelStructureManager::stageTLASUpdate: vmaFlushAllocation failed: {}",
                     static_cast<int>(flushRes));
        return false;
    }

    m_stagedTlas[slot].instanceCount = primitiveCount;
    m_stagedTlas[slot].copyBytes = instBytes;
    m_stagedTlas[slot].hasInstanceCopy = true;
    m_stagedTlas[slot].hasBuild = true;
    return true;
}

bool AccelStructureManager::recordStagedTLASInstanceCopy(vk::CommandBuffer cmd, uint32_t frameSlot) {
    const uint32_t slot = frameSlot % kUpdateScratchRingSize;
    if (!m_rtActive || !cmd || !m_stagedTlas[slot].hasInstanceCopy || m_stagedTlas[slot].copyBytes == 0u ||
        !m_tlasInstanceStagingBuffers[slot].isInitialized() || !m_instanceBuffer.isInitialized()) {
        return false;
    }

    vk::BufferCopy copyRegion{};
    copyRegion.setSrcOffset(0u);
    copyRegion.setDstOffset(0u);
    copyRegion.setSize(m_stagedTlas[slot].copyBytes);
    cmd.copyBuffer(m_tlasInstanceStagingBuffers[slot].getBuffer(), m_instanceBuffer.getBuffer(), 1u, &copyRegion);
    m_stagedTlas[slot].hasInstanceCopy = false;
    return true;
}

bool AccelStructureManager::recordStagedTLASBuild(vk::CommandBuffer cmd, uint32_t frameSlot) {
    const uint32_t slot = frameSlot % kUpdateScratchRingSize;
    if (!m_stagedTlas[slot].hasBuild) {
        return false;
    }
    const uint32_t primitiveCount = m_stagedTlas[slot].instanceCount;
    m_stagedTlas[slot].hasBuild = false;
    return recordTLASBuildInternal(cmd, primitiveCount, slot);
}

void AccelStructureManager::clearStagedTLAS(uint32_t frameSlot) {
    const uint32_t slot = frameSlot % kUpdateScratchRingSize;
    m_stagedTlas[slot] = StagedTlasFrame{};
}

bool AccelStructureManager::buildTLAS(VulkanContext& context, const std::vector<TlasInstanceInput>& instances) {
    if (!m_rtActive) {
        return true;
    }

    std::vector<VkAccelerationStructureInstanceKHR> vkInstances;
    buildVkInstances(instances, vkInstances);

    if (vkInstances.empty()) {
        context.waitIdle();
        destroyTLAS(context);
        return true;
    }

    const uint32_t primitiveCount = static_cast<uint32_t>(vkInstances.size());
    const vk::DeviceSize instBytes = sizeof(VkAccelerationStructureInstanceKHR) * vkInstances.size();

    // Fast path: reuse existing TLAS & scratch/instance buffers in-place whenever capacity suffices
    const bool canReuseInPlace =
        m_tlas.valid && static_cast<bool>(m_tlas.handle) && m_instanceBuffer.isInitialized() &&
        m_tlasInstanceBDA != 0 && primitiveCount <= m_tlasInstanceCapacity && m_instanceBuffer.getSize() >= instBytes &&
        m_tlasInstanceStagingBuffers[0].isInitialized() && m_tlasInstanceStagingBuffers[0].getSize() >= instBytes &&
        m_tlasInstanceStagingBuffers[0].getMappedData() != nullptr && m_tlasUpdateScratchBuffers[0].isInitialized() &&
        m_tlasUpdateScratchAddrs[0] != 0 && m_tlasScratchCapacity >= m_tlasBuildScratchSize;

    if (canReuseInPlace) {
        context.waitIdle();
        std::memcpy(m_tlasInstanceStagingBuffers[0].getMappedData(), vkInstances.data(),
                    static_cast<size_t>(instBytes));
        (void)vmaFlushAllocation(context.getVmaAllocator(), m_tlasInstanceStagingBuffers[0].getAllocation(), 0,
                                 instBytes);

        auto cmdScope = context.acquireSingleTimeCommands();
        if (!cmdScope) {
            return false;
        }
        vk::CommandBuffer cmd = cmdScope.get();

        vk::BufferCopy copyRegion{0u, 0u, instBytes};
        cmd.copyBuffer(m_tlasInstanceStagingBuffers[0].getBuffer(), m_instanceBuffer.getBuffer(), 1u, &copyRegion);

        vk::MemoryBarrier copyBarrier{};
        copyBarrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
        copyBarrier.setDstAccessMask(vk::AccessFlagBits::eShaderRead |
                                     vk::AccessFlagBits::eAccelerationStructureReadKHR);
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR, {}, 1u, &copyBarrier, 0u,
                            nullptr, 0u, nullptr);

        if (!recordTLASBuildInternal(cmd, primitiveCount, 0u)) {
            return false;
        }
        return cmdScope.submitAndWait();
    }

    // Cold path: allocate TLAS, instance buffer, 2-slot host staging, and 2-slot scratch with capacity headroom
    context.waitIdle();
    const uint32_t prevCap = m_tlasInstanceCapacity;
    destroyTLAS(context);

    const uint32_t allocCapacity = std::max<uint32_t>(primitiveCount, std::max<uint32_t>(prevCap * 2u, 64u));
    const vk::DeviceSize allocInstBytes = sizeof(VkAccelerationStructureInstanceKHR) * allocCapacity;

    if (!m_instanceBuffer.createVma(context, allocInstBytes,
                                    vk::BufferUsageFlagBits::eTransferDst |
                                        vk::BufferUsageFlagBits::eShaderDeviceAddress |
                                        vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                                    VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
        SPDLOG_ERROR("AccelStructureManager: Failed to create TLAS instance buffer");
        return false;
    }

    if (!ensureTlasInstanceStagingBuffers(context, allocCapacity)) {
        destroyTLAS(context);
        return false;
    }

    const vk::DeviceAddress instBDA = m_instanceBuffer.getDeviceAddress(context);
    if (instBDA == 0) {
        SPDLOG_ERROR("AccelStructureManager: TLAS instance buffer BDA is 0");
        destroyTLAS(context);
        return false;
    }

    VkAccelerationStructureGeometryInstancesDataKHR instData{};
    instData.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instData.arrayOfPointers = VK_FALSE;
    instData.data.deviceAddress = instBDA;

    VkAccelerationStructureGeometryKHR geom{};
    geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geom.flags = 0; // Per-BLAS geometry VK_GEOMETRY_OPAQUE_BIT_KHR controls opaque vs non-opaque
    geom.geometry.instances = instData;

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries = &geom;

    VkDevice rawDev = static_cast<VkDevice>(m_device);
    VkAccelerationStructureBuildSizesInfoKHR buildSizes{};
    buildSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    // Query upper-bound sizes for allocCapacity so any primitiveCount <= allocCapacity fits in-place
    m_dispatch.getBuildSizes(rawDev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &buildInfo, &allocCapacity,
                             &buildSizes);

    if (!m_tlas.buffer.createVma(context, buildSizes.accelerationStructureSize,
                                 vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                                     vk::BufferUsageFlagBits::eShaderDeviceAddress,
                                 VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
        SPDLOG_ERROR("AccelStructureManager: Failed to allocate TLAS buffer");
        destroyTLAS(context);
        return false;
    }

    VkAccelerationStructureCreateInfoKHR createInfo{};
    createInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    createInfo.buffer = static_cast<VkBuffer>(m_tlas.buffer.getBuffer());
    createInfo.offset = 0;
    createInfo.size = buildSizes.accelerationStructureSize;
    createInfo.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

    VkAccelerationStructureKHR rawTLAS = VK_NULL_HANDLE;
    VkResult res = m_dispatch.createAS(rawDev, &createInfo, nullptr, &rawTLAS);
    if (res != VK_SUCCESS) {
        SPDLOG_ERROR("AccelStructureManager: vkCreateAccelerationStructureKHR failed for TLAS: {}",
                     static_cast<int>(res));
        destroyTLAS(context);
        return false;
    }
    m_tlas.handle = vk::AccelerationStructureKHR(rawTLAS);

    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
    addrInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    addrInfo.accelerationStructure = rawTLAS;
    m_tlas.deviceAddress = m_dispatch.getDeviceAddr(rawDev, &addrInfo);
    m_tlas.valid = false; // Marked valid strictly AFTER GPU build submission succeeds

    // Allocate persistent 2-slot TLAS scratch buffers and reuse slot 0 directly (zero transient m_scratchBuffer!)
    if (!ensureTlasUpdateScratchBuffers(context, buildSizes.buildScratchSize)) {
        destroyTLAS(context);
        return false;
    }

    std::memcpy(m_tlasInstanceStagingBuffers[0].getMappedData(), vkInstances.data(), static_cast<size_t>(instBytes));
    (void)vmaFlushAllocation(context.getVmaAllocator(), m_tlasInstanceStagingBuffers[0].getAllocation(), 0, instBytes);

    buildInfo.dstAccelerationStructure = rawTLAS;
    buildInfo.scratchData.deviceAddress = m_tlasUpdateScratchAddrs[0];

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount = primitiveCount;
    range.primitiveOffset = 0;
    range.firstVertex = 0;
    range.transformOffset = 0;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        destroyTLAS(context);
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    vk::BufferCopy copyRegion{0u, 0u, instBytes};
    cmd.copyBuffer(m_tlasInstanceStagingBuffers[0].getBuffer(), m_instanceBuffer.getBuffer(), 1u, &copyRegion);

    vk::MemoryBarrier copyBarrier{};
    copyBarrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
    copyBarrier.setDstAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eAccelerationStructureReadKHR);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        {}, 1u, &copyBarrier, 0u, nullptr, 0u, nullptr);

    m_dispatch.cmdBuildAS(static_cast<VkCommandBuffer>(cmd), 1, &buildInfo, &pRange);

    vk::MemoryBarrier barrier{};
    barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
    barrier.setDstAccessMask(vk::AccessFlagBits::eAccelerationStructureReadKHR | vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                        {}, 1, &barrier, 0, nullptr, 0, nullptr);

    const bool submitted = cmdScope.submitAndWait();
    if (!submitted) {
        SPDLOG_ERROR("AccelStructureManager: Failed to submit TLAS build command buffer");
        destroyTLAS(context);
        return false;
    }

    m_tlas.valid = (m_tlas.deviceAddress != 0 && static_cast<bool>(m_tlas.handle));
    m_tlasInstanceCount = primitiveCount;
    m_tlasInstanceCapacity = allocCapacity;
    m_tlasInstanceBDA = instBDA;
    m_tlasBufferCapacity = buildSizes.accelerationStructureSize;
    m_tlasBuildScratchSize = buildSizes.buildScratchSize;
    if (m_tlas.valid) {
        ++m_tlasAllocationCount;
    }

    return m_tlas.valid;
}

} // namespace usd_vk
