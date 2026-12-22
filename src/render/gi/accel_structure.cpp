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

    m_device                 = context.getDevice();
    m_initialized            = true;
    m_rtActive               = false;
    m_loggedInitialBlasBuild = false;

    if (!enableRT || !context.supportsRayTracing() || !context.supportsBufferDeviceAddress()) {
        SPDLOG_INFO("AccelStructureManager: Running in non-RT mode (enableRT={}, hwRT={})",
                    enableRT ? "true" : "false",
                    context.supportsRayTracing() ? "true" : "false");
        return true;
    }

    if (!loadDispatchTable(m_device)) {
        SPDLOG_WARN("AccelStructureManager: Failed to resolve VK_KHR_acceleration_structure entry points; disabling RT");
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
                m_scratchAlignment,
                asProps.maxGeometryCount,
                asProps.maxInstanceCount);
    return true;
}

void AccelStructureManager::destroyEntry(vk::Device device, AccelStructureEntry& entry) {
    if (entry.handle && device && m_dispatch.destroyAS) {
        m_dispatch.destroyAS(static_cast<VkDevice>(device),
                             static_cast<VkAccelerationStructureKHR>(entry.handle),
                             nullptr);
    }
    entry.handle            = vk::AccelerationStructureKHR();
    entry.deviceAddress     = 0;
    entry.valid             = false;
    entry.allowUpdate       = false;
    entry.buildFlags        = 0;
    entry.updateScratchSize = 0;
    entry.geometries.clear();
    entry.ranges.clear();
    // Note: entry.buffer VMA allocation cleans up cleanly via VulkanBuffer destructor or cleanup()
}

void AccelStructureManager::destroyTLAS(VulkanContext& context) {
    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    destroyEntry(dev, m_tlas);
    m_tlas.buffer.cleanup(context);
}

void AccelStructureManager::destroyAllBLAS(VulkanContext& context) {
    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    for (auto& blas : m_blases) {
        destroyEntry(dev, blas);
        blas.buffer.cleanup(context);
    }
    m_blases.clear();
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
    m_instanceBuffer.cleanup(context);
    m_scratchBuffer.cleanup(context);
    m_updateScratchBuffer.cleanup(context);
    m_updateScratchAddr      = 0;

    m_dispatch               = DispatchTable{};
    m_device                 = vk::Device();
    m_rtActive               = false;
    m_loggedInitialBlasBuild = false;
    m_initialized            = false;
}

bool AccelStructureManager::ensureScratchBuffer(VulkanContext& context,
                                                vk::DeviceSize requiredSize,
                                                vk::DeviceAddress& outAlignedAddr) {
    const vk::DeviceSize paddedSize = std::max<vk::DeviceSize>(requiredSize, 256u) + m_scratchAlignment;
    if (!m_scratchBuffer.isInitialized() || m_scratchBuffer.getSize() < paddedSize) {
        m_scratchBuffer.cleanup(context);
        if (!m_scratchBuffer.createVma(
                context,
                paddedSize,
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

bool AccelStructureManager::ensureUpdateScratchBuffer(VulkanContext& context,
                                                      vk::DeviceSize requiredSize) {
    const vk::DeviceSize paddedSize = std::max<vk::DeviceSize>(requiredSize, 256u) + m_scratchAlignment;
    if (!m_updateScratchBuffer.isInitialized() || m_updateScratchBuffer.getSize() < paddedSize) {
        m_updateScratchBuffer.cleanup(context);
        m_updateScratchAddr = 0;
        if (!m_updateScratchBuffer.createVma(
                context,
                paddedSize,
                vk::BufferUsageFlagBits::eStorageBuffer |
                    vk::BufferUsageFlagBits::eShaderDeviceAddress,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            SPDLOG_ERROR("AccelStructureManager: Failed to allocate BLAS update scratch buffer ({} bytes)",
                         static_cast<uint64_t>(paddedSize));
            return false;
        }
    }

    const vk::DeviceAddress baseAddr = m_updateScratchBuffer.getDeviceAddress(context);
    if (baseAddr == 0) {
        SPDLOG_ERROR("AccelStructureManager: BLAS update scratch buffer device address is 0");
        return false;
    }
    m_updateScratchAddr = alignUpAddress(baseAddr, m_scratchAlignment);
    return true;
}

bool AccelStructureManager::hasValidBLAS(uint32_t prototypeId) const {
    return prototypeId < m_blases.size() && m_blases[prototypeId].valid &&
           static_cast<bool>(m_blases[prototypeId].handle);
}

bool AccelStructureManager::isPrototypeDynamic(uint32_t prototypeId) const {
    return hasValidBLAS(prototypeId) && m_blases[prototypeId].allowUpdate;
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
    if (m_updateScratchBuffer.isInitialized()) {
        total += static_cast<uint64_t>(m_updateScratchBuffer.getSize());
    }
    return total;
}

bool AccelStructureManager::buildAllBLAS(
    VulkanContext& context,
    const std::vector<std::vector<BlasSubMeshBuildInput>>& prototypeSubMeshes,
    const std::vector<bool>& dynamicPrototypes)
{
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
        VkDeviceSize scratchSize = 0;
        VkDeviceSize updateScratchSize = 0;
    };

    std::vector<PendingBuild> builds;
    builds.reserve(protoCount);
    VkDeviceSize maxScratchSize       = 0;
    VkDeviceSize maxUpdateScratchSize = 0;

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
        pb.protoIndex  = p;
        pb.allowUpdate = isDynamic;
        pb.buildFlags  = isDynamic
            ? static_cast<VkBuildAccelerationStructureFlagsKHR>(
                  VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR |
                  VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR)
            : static_cast<VkBuildAccelerationStructureFlagsKHR>(
                  VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR);
        pb.geometries.reserve(subMeshes.size());
        pb.primitiveCounts.reserve(subMeshes.size());
        pb.ranges.reserve(subMeshes.size());

        for (const auto& sm : subMeshes) {
            const uint32_t triCount = sm.indexCount / 3u;
            if (triCount == 0 || sm.vertexCount == 0 ||
                sm.vertexBufferAddress == 0 || sm.indexBufferAddress == 0) {
                continue;
            }

            VkAccelerationStructureGeometryTrianglesDataKHR triData{};
            triData.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            triData.vertexFormat  = VK_FORMAT_R32G32B32_SFLOAT;
            triData.vertexData.deviceAddress = sm.vertexBufferAddress;
            triData.vertexStride  = sm.vertexStride;
            triData.maxVertex     = sm.vertexCount - 1u;
            triData.indexType     = VK_INDEX_TYPE_UINT32;
            triData.indexData.deviceAddress =
                sm.indexBufferAddress + static_cast<VkDeviceAddress>(sm.indexOffset) * sizeof(uint32_t);

            VkAccelerationStructureGeometryKHR geom{};
            geom.sType              = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
            geom.geometryType       = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geom.flags              = sm.opaque ? static_cast<VkGeometryFlagsKHR>(VK_GEOMETRY_OPAQUE_BIT_KHR)
                                                : VkGeometryFlagsKHR{0};
            geom.geometry.triangles = triData;

            VkAccelerationStructureBuildRangeInfoKHR range{};
            range.primitiveCount  = triCount;
            range.primitiveOffset = 0;
            range.firstVertex     = 0;
            range.transformOffset = 0;

            pb.geometries.push_back(geom);
            pb.primitiveCounts.push_back(triCount);
            pb.ranges.push_back(range);
        }

        if (pb.geometries.empty()) {
            continue;
        }

        VkAccelerationStructureBuildGeometryInfoKHR sizeQueryInfo{};
        sizeQueryInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        sizeQueryInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        sizeQueryInfo.flags         = pb.buildFlags;
        sizeQueryInfo.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        sizeQueryInfo.geometryCount = static_cast<uint32_t>(pb.geometries.size());
        sizeQueryInfo.pGeometries   = pb.geometries.data();

        VkAccelerationStructureBuildSizesInfoKHR buildSizes{};
        buildSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
        m_dispatch.getBuildSizes(
            rawDev,
            VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
            &sizeQueryInfo,
            pb.primitiveCounts.data(),
            &buildSizes);

        if (buildSizes.accelerationStructureSize == 0) {
            continue;
        }

        auto& entry = m_blases[p];
        if (!entry.buffer.createVma(
                context,
                buildSizes.accelerationStructureSize,
                vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                    vk::BufferUsageFlagBits::eShaderDeviceAddress,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            SPDLOG_ERROR("AccelStructureManager: Failed to allocate BLAS buffer for prototype {}", p);
            return false;
        }

        VkAccelerationStructureCreateInfoKHR createInfo{};
        createInfo.sType  = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
        createInfo.buffer = static_cast<VkBuffer>(entry.buffer.getBuffer());
        createInfo.offset = 0;
        createInfo.size   = buildSizes.accelerationStructureSize;
        createInfo.type   = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;

        VkAccelerationStructureKHR rawAS = VK_NULL_HANDLE;
        VkResult res = m_dispatch.createAS(rawDev, &createInfo, nullptr, &rawAS);
        if (res != VK_SUCCESS) {
            SPDLOG_ERROR("AccelStructureManager: vkCreateAccelerationStructureKHR failed for BLAS {}: {}",
                         p, static_cast<int>(res));
            return false;
        }
        entry.handle = vk::AccelerationStructureKHR(rawAS);

        VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
        addrInfo.sType                 = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
        addrInfo.accelerationStructure = rawAS;
        entry.deviceAddress            = m_dispatch.getDeviceAddr(rawDev, &addrInfo);
        entry.valid                    = (entry.deviceAddress != 0);
        entry.allowUpdate              = pb.allowUpdate;
        entry.buildFlags               = pb.buildFlags;
        entry.updateScratchSize        = buildSizes.updateScratchSize;

        if (pb.allowUpdate) {
            entry.geometries = pb.geometries;
            entry.ranges     = pb.ranges;
            maxUpdateScratchSize = std::max(maxUpdateScratchSize, buildSizes.updateScratchSize);
        }

        pb.scratchSize       = buildSizes.buildScratchSize;
        pb.updateScratchSize = buildSizes.updateScratchSize;
        maxScratchSize       = std::max(maxScratchSize, pb.scratchSize);
        builds.push_back(std::move(pb));
    }

    if (builds.empty()) {
        return true;
    }

    vk::DeviceAddress scratchAddr = 0;
    if (!ensureScratchBuffer(context, maxScratchSize, scratchAddr)) {
        return false;
    }

    if (maxUpdateScratchSize > 0) {
        if (!ensureUpdateScratchBuffer(context, maxUpdateScratchSize)) {
            return false;
        }
    }

    // Record sequential BLAS builds reusing the single aligned scratch buffer with barriers between them
    vk::CommandBuffer cmd = context.beginSingleTimeCommands();
    if (!cmd) {
        return false;
    }

    VkCommandBuffer rawCmd = static_cast<VkCommandBuffer>(cmd);
    for (size_t i = 0; i < builds.size(); ++i) {
        auto& pb    = builds[i];
        auto& entry = m_blases[pb.protoIndex];

        VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
        buildInfo.sType                     = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
        buildInfo.type                      = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        buildInfo.flags                     = pb.buildFlags;
        buildInfo.mode                      = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        buildInfo.dstAccelerationStructure  = static_cast<VkAccelerationStructureKHR>(entry.handle);
        buildInfo.geometryCount             = static_cast<uint32_t>(pb.geometries.size());
        buildInfo.pGeometries               = pb.geometries.data();
        buildInfo.scratchData.deviceAddress = scratchAddr;

        const VkAccelerationStructureBuildRangeInfoKHR* pRange = pb.ranges.data();
        m_dispatch.cmdBuildAS(rawCmd, 1, &buildInfo, &pRange);

        // Synchronize scratch buffer reuse & BLAS visibility before next build or TLAS
        vk::MemoryBarrier barrier{};
        barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
        barrier.setDstAccessMask(
            vk::AccessFlagBits::eAccelerationStructureReadKHR |
            vk::AccessFlagBits::eAccelerationStructureWriteKHR);
        cmd.pipelineBarrier(
            vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
            vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
            {}, 1, &barrier, 0, nullptr, 0, nullptr);
    }

    if (!context.endSingleTimeCommands(cmd)) {
        SPDLOG_ERROR("AccelStructureManager: Failed to submit BLAS build command buffer");
        return false;
    }

    if (!m_loggedInitialBlasBuild) {
        SPDLOG_INFO("AccelStructureManager: Built {} BLASes cleanly (dynamicUpdateScratch={} B)",
                    builds.size(), static_cast<uint64_t>(maxUpdateScratchSize));
        m_loggedInitialBlasBuild = true;
    } else {
        SPDLOG_DEBUG("AccelStructureManager: Rebuilt {} BLASes", builds.size());
    }
    return true;
}

bool AccelStructureManager::refitPrototypeBLAS(vk::CommandBuffer cmd, uint32_t prototypeId) {
    if (!m_rtActive || !cmd || !m_dispatch.cmdBuildAS) {
        return false;
    }
    if (prototypeId >= m_blases.size()) {
        SPDLOG_WARN("AccelStructureManager::refitPrototypeBLAS: prototypeId {} out of range ({})",
                    prototypeId, m_blases.size());
        return false;
    }

    const AccelStructureEntry& entry = m_blases[prototypeId];
    if (!entry.valid || !entry.handle || !entry.allowUpdate ||
        entry.geometries.empty() || entry.ranges.size() != entry.geometries.size()) {
        SPDLOG_WARN("AccelStructureManager::refitPrototypeBLAS: prototype {} is not updatable",
                    prototypeId);
        return false;
    }

    if (m_updateScratchAddr == 0 || m_updateScratchBuffer.getSize() < entry.updateScratchSize) {
        SPDLOG_ERROR("AccelStructureManager::refitPrototypeBLAS: pre-allocated update scratch buffer unavailable");
        return false;
    }

    VkAccelerationStructureBuildGeometryInfoKHR updateInfo{};
    updateInfo.sType                     = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    updateInfo.type                      = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    updateInfo.flags                     = entry.buildFlags;
    updateInfo.mode                      = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
    updateInfo.srcAccelerationStructure  = static_cast<VkAccelerationStructureKHR>(entry.handle);
    updateInfo.dstAccelerationStructure  = static_cast<VkAccelerationStructureKHR>(entry.handle);
    updateInfo.geometryCount             = static_cast<uint32_t>(entry.geometries.size());
    updateInfo.pGeometries               = entry.geometries.data();
    updateInfo.scratchData.deviceAddress = m_updateScratchAddr;

    const VkAccelerationStructureBuildRangeInfoKHR* pRange = entry.ranges.data();
    m_dispatch.cmdBuildAS(static_cast<VkCommandBuffer>(cmd), 1, &updateInfo, &pRange);

    // Synchronize scratch reuse and make refitted BLAS visible to subsequent refits, TLAS build, and shaders
    vk::MemoryBarrier barrier{};
    barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
    barrier.setDstAccessMask(
        vk::AccessFlagBits::eAccelerationStructureReadKHR |
        vk::AccessFlagBits::eAccelerationStructureWriteKHR |
        vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(
        vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
        vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR |
            vk::PipelineStageFlagBits::eComputeShader,
        {}, 1, &barrier, 0, nullptr, 0, nullptr);

    return true;
}

bool AccelStructureManager::buildTLAS(VulkanContext& context,
                                      const std::vector<TlasInstanceInput>& instances)
{
    if (!m_rtActive) {
        return true;
    }

    context.waitIdle();
    destroyTLAS(context);

    std::vector<VkAccelerationStructureInstanceKHR> vkInstances;
    vkInstances.reserve(instances.size());

    for (const auto& inst : instances) {
        if (inst.blasIndex >= m_blases.size() || !m_blases[inst.blasIndex].valid) {
            continue;
        }
        VkAccelerationStructureInstanceKHR vkInst{};
        vkInst.transform                              = glmToVkTransformMatrix(inst.transform);
        vkInst.instanceCustomIndex                    = inst.instanceCustomIndex & 0x00FFFFFFu;
        vkInst.mask                                   = inst.mask;
        vkInst.instanceShaderBindingTableRecordOffset = 0;
        vkInst.flags                                  = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        vkInst.accelerationStructureReference         = m_blases[inst.blasIndex].deviceAddress;
        vkInstances.push_back(vkInst);
    }

    if (vkInstances.empty()) {
        return true;
    }

    const vk::DeviceSize instBytes = sizeof(VkAccelerationStructureInstanceKHR) * vkInstances.size();
    if (!m_instanceBuffer.isInitialized() || m_instanceBuffer.getSize() < instBytes) {
        m_instanceBuffer.cleanup(context);
        if (!m_instanceBuffer.createVma(
                context,
                std::max<vk::DeviceSize>(instBytes, 64u),
                vk::BufferUsageFlagBits::eTransferDst |
                    vk::BufferUsageFlagBits::eShaderDeviceAddress |
                    vk::BufferUsageFlagBits::eAccelerationStructureBuildInputReadOnlyKHR,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            SPDLOG_ERROR("AccelStructureManager: Failed to create TLAS instance buffer");
            return false;
        }
    }

    if (!m_instanceBuffer.uploadViaStaging(context, vkInstances.data(), instBytes, 0)) {
        SPDLOG_ERROR("AccelStructureManager: Failed to upload TLAS instance data");
        return false;
    }

    const vk::DeviceAddress instBDA = m_instanceBuffer.getDeviceAddress(context);
    if (instBDA == 0) {
        SPDLOG_ERROR("AccelStructureManager: TLAS instance buffer BDA is 0");
        return false;
    }

    VkAccelerationStructureGeometryInstancesDataKHR instData{};
    instData.sType              = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    instData.arrayOfPointers    = VK_FALSE;
    instData.data.deviceAddress = instBDA;

    VkAccelerationStructureGeometryKHR geom{};
    geom.sType              = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geom.geometryType       = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geom.flags              = 0; // Per-BLAS geometry VK_GEOMETRY_OPAQUE_BIT_KHR controls opaque vs non-opaque
    geom.geometry.instances = instData;

    const uint32_t primitiveCount = static_cast<uint32_t>(vkInstances.size());

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType         = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type          = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags         = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode          = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.geometryCount = 1;
    buildInfo.pGeometries   = &geom;

    VkDevice rawDev = static_cast<VkDevice>(m_device);
    VkAccelerationStructureBuildSizesInfoKHR buildSizes{};
    buildSizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
    m_dispatch.getBuildSizes(
        rawDev,
        VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
        &buildInfo,
        &primitiveCount,
        &buildSizes);

    if (!m_tlas.buffer.createVma(
            context,
            buildSizes.accelerationStructureSize,
            vk::BufferUsageFlagBits::eAccelerationStructureStorageKHR |
                vk::BufferUsageFlagBits::eShaderDeviceAddress,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
        SPDLOG_ERROR("AccelStructureManager: Failed to allocate TLAS buffer");
        return false;
    }

    VkAccelerationStructureCreateInfoKHR createInfo{};
    createInfo.sType  = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR;
    createInfo.buffer = static_cast<VkBuffer>(m_tlas.buffer.getBuffer());
    createInfo.offset = 0;
    createInfo.size   = buildSizes.accelerationStructureSize;
    createInfo.type   = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;

    VkAccelerationStructureKHR rawTLAS = VK_NULL_HANDLE;
    VkResult res = m_dispatch.createAS(rawDev, &createInfo, nullptr, &rawTLAS);
    if (res != VK_SUCCESS) {
        SPDLOG_ERROR("AccelStructureManager: vkCreateAccelerationStructureKHR failed for TLAS: {}",
                     static_cast<int>(res));
        return false;
    }
    m_tlas.handle = vk::AccelerationStructureKHR(rawTLAS);

    VkAccelerationStructureDeviceAddressInfoKHR addrInfo{};
    addrInfo.sType                 = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR;
    addrInfo.accelerationStructure = rawTLAS;
    m_tlas.deviceAddress           = m_dispatch.getDeviceAddr(rawDev, &addrInfo);
    m_tlas.valid                   = (m_tlas.deviceAddress != 0);

    vk::DeviceAddress scratchAddr = 0;
    if (!ensureScratchBuffer(context, buildSizes.buildScratchSize, scratchAddr)) {
        return false;
    }

    buildInfo.dstAccelerationStructure  = rawTLAS;
    buildInfo.scratchData.deviceAddress = scratchAddr;

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount  = primitiveCount;
    range.primitiveOffset = 0;
    range.firstVertex     = 0;
    range.transformOffset = 0;
    const VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;

    vk::CommandBuffer cmd = context.beginSingleTimeCommands();
    if (!cmd) {
        return false;
    }

    m_dispatch.cmdBuildAS(static_cast<VkCommandBuffer>(cmd), 1, &buildInfo, &pRange);

    vk::MemoryBarrier barrier{};
    barrier.setSrcAccessMask(vk::AccessFlagBits::eAccelerationStructureWriteKHR);
    barrier.setDstAccessMask(
        vk::AccessFlagBits::eAccelerationStructureReadKHR |
        vk::AccessFlagBits::eShaderRead);
    cmd.pipelineBarrier(
        vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
        {}, 1, &barrier, 0, nullptr, 0, nullptr);

    if (!context.endSingleTimeCommands(cmd)) {
        SPDLOG_ERROR("AccelStructureManager: Failed to submit TLAS build command buffer");
        return false;
    }

    return true;
}

} // namespace usd_vk
