#include "render/gi/gpu_culling.hpp"
#include "render/shader.hpp"
#include "render/shader_loader.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace usd_vk {

namespace {

struct alignas(16) FrustumCullPushConstants {
    std::array<glm::vec4, 6> planes{};
    uint32_t instanceCount = 0u;
    uint32_t enableCulling = 1u;
    uint32_t maxDrawCount = 0u;
    uint32_t passMode = 0u;
};

static_assert(sizeof(FrustumCullPushConstants) == 112);

vk::ShaderModule loadComputeShaderModule(VulkanContext& context, const std::string& relGlslPath,
                                         const std::string& relSpvPath) {
    return loadShaderModule(context.getDevice(), relGlslPath, relSpvPath, Shader::Stage::Compute, "GpuFrustumCuller");
}

} // namespace

GpuFrustumCuller::~GpuFrustumCuller() {
    if (m_device) {
        if (m_pipeline)
            m_device.destroyPipeline(m_pipeline);
        if (m_pipelineLayout)
            m_device.destroyPipelineLayout(m_pipelineLayout);
        if (m_descriptorPool)
            m_device.destroyDescriptorPool(m_descriptorPool);
        if (m_descriptorSetLayout)
            m_device.destroyDescriptorSetLayout(m_descriptorSetLayout);
    }
}

bool GpuFrustumCuller::initialize(VulkanContext& context, uint32_t initialCapacity, uint32_t framesInFlight) {
    if (m_initialized) {
        cleanup(context);
    }

    if (!context.isInitialized() || !context.getDevice()) {
        SPDLOG_ERROR("GpuFrustumCuller::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device = context.getDevice();
    m_allocator = context.getVmaAllocator();
    m_framesInFlight = std::max(framesInFlight, 1u);
    m_capacity = 0u;
    m_instanceCount = 0u;
    m_stagedGeneration = 0u;
    m_stagedInstances.clear();
    m_slotUploadedGen.assign(m_framesInFlight, 0u);
    m_concurrentQueueFamilies.clear();
    if (context.hasDedicatedComputeQueue() &&
        context.getComputeQueueFamilyIndex() != context.getGraphicsQueueFamilyIndex()) {
        m_concurrentQueueFamilies = {context.getGraphicsQueueFamilyIndex(), context.getComputeQueueFamilyIndex()};
    }

    // Per-frame-in-flight 4-byte atomic draw count buffers (zero cross-frame WAR hazard!)
    m_countBuffers.resize(m_framesInFlight);
    for (uint32_t i = 0u; i < m_framesInFlight; ++i) {
        if (!m_countBuffers[i].createVma(
                context, sizeof(uint32_t),
                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndirectBuffer |
                    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, {}, {}, m_concurrentQueueFamilies)) {
            SPDLOG_ERROR("GpuFrustumCuller: Failed to allocate draw count buffer {}", i);
            m_initialized = true;
            cleanup(context);
            return false;
        }
    }

    if (!createPipeline(context) || !ensureBufferCapacity(context, std::max(initialCapacity, 64u))) {
        m_initialized = true;
        cleanup(context);
        return false;
    }

    m_initialized = true;
    SPDLOG_INFO("GpuFrustumCuller: Initialized (capacity={} draws, framesInFlight={}, concurrentAsync={}, "
                "drawIndirectCount={})",
                m_capacity, m_framesInFlight, m_concurrentQueueFamilies.size() >= 2u ? "ON" : "OFF",
                context.supportsDrawIndirectCount() ? "ON" : "FALLBACK");
    return true;
}

void GpuFrustumCuller::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    if (dev) {
        if (m_pipeline)
            dev.destroyPipeline(m_pipeline);
        if (m_pipelineLayout)
            dev.destroyPipelineLayout(m_pipelineLayout);
        if (m_descriptorPool)
            dev.destroyDescriptorPool(m_descriptorPool);
        if (m_descriptorSetLayout)
            dev.destroyDescriptorSetLayout(m_descriptorSetLayout);
    }

    m_pipeline = vk::Pipeline();
    m_pipelineLayout = vk::PipelineLayout();
    m_descriptorPool = vk::DescriptorPool();
    m_descriptorSets.clear();
    m_descriptorSetLayout = vk::DescriptorSetLayout();

    for (auto& b : m_instanceBuffers)
        b.cleanup(context);
    for (auto& b : m_instanceStagingBuffers)
        b.cleanup(context);
    for (auto& b : m_indirectBuffers)
        b.cleanup(context);
    for (auto& b : m_countBuffers)
        b.cleanup(context);
    for (auto& b : m_scratchBuffers)
        b.cleanup(context);
    m_instanceBuffers.clear();
    m_instanceStagingBuffers.clear();
    m_instanceStagingMapped.clear();
    m_slotUploadedGen.clear();
    m_stagedInstances.clear();
    m_indirectBuffers.clear();
    m_countBuffers.clear();
    m_scratchBuffers.clear();
    m_concurrentQueueFamilies.clear();

    m_device = vk::Device();
    m_allocator = VK_NULL_HANDLE;
    m_framesInFlight = 1u;
    m_capacity = 0u;
    m_instanceCount = 0u;
    m_stagedGeneration = 0u;
    m_initialized = false;
}

bool GpuFrustumCuller::createPipeline(VulkanContext& context) {
    std::array<vk::DescriptorSetLayoutBinding, 4> bindings{};
    for (uint32_t i = 0; i < 4u; ++i) {
        bindings[i].setBinding(i);
        bindings[i].setDescriptorType(vk::DescriptorType::eStorageBuffer);
        bindings[i].setDescriptorCount(1u);
        bindings[i].setStageFlags(vk::ShaderStageFlagBits::eCompute);
    }

    vk::DescriptorSetLayoutCreateInfo dslInfo{};
    dslInfo.setBindingCount(static_cast<uint32_t>(bindings.size()));
    dslInfo.setPBindings(bindings.data());
    if (m_device.createDescriptorSetLayout(&dslInfo, nullptr, &m_descriptorSetLayout) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuFrustumCuller: Failed to create descriptor set layout");
        return false;
    }

    vk::DescriptorPoolSize poolSize{vk::DescriptorType::eStorageBuffer, 4u * m_framesInFlight};
    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setMaxSets(m_framesInFlight);
    poolInfo.setPoolSizeCount(1u);
    poolInfo.setPPoolSizes(&poolSize);
    if (m_device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuFrustumCuller: Failed to create descriptor pool");
        return false;
    }

    std::vector<vk::DescriptorSetLayout> layouts(m_framesInFlight, m_descriptorSetLayout);
    m_descriptorSets.resize(m_framesInFlight);
    vk::DescriptorSetAllocateInfo allocInfo{};
    allocInfo.setDescriptorPool(m_descriptorPool);
    allocInfo.setDescriptorSetCount(m_framesInFlight);
    allocInfo.setPSetLayouts(layouts.data());
    if (m_device.allocateDescriptorSets(&allocInfo, m_descriptorSets.data()) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuFrustumCuller: Failed to allocate descriptor sets");
        m_descriptorSets.clear();
        return false;
    }

    vk::PushConstantRange pcRange{};
    pcRange.setStageFlags(vk::ShaderStageFlagBits::eCompute);
    pcRange.setOffset(0u);
    pcRange.setSize(sizeof(FrustumCullPushConstants));

    vk::PipelineLayoutCreateInfo plInfo{};
    plInfo.setSetLayoutCount(1u);
    plInfo.setPSetLayouts(&m_descriptorSetLayout);
    plInfo.setPushConstantRangeCount(1u);
    plInfo.setPPushConstantRanges(&pcRange);
    if (m_device.createPipelineLayout(&plInfo, nullptr, &m_pipelineLayout) != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuFrustumCuller: Failed to create pipeline layout");
        return false;
    }

    vk::ShaderModule shaderMod =
        loadComputeShaderModule(context, "src/shaders/gi/frustum_cull.comp", "shaders/gi/frustum_cull.comp.spv");
    if (!shaderMod) {
        return false;
    }

    vk::PipelineShaderStageCreateInfo stageInfo{};
    stageInfo.setStage(vk::ShaderStageFlagBits::eCompute);
    stageInfo.setModule(shaderMod);
    stageInfo.setPName("main");

    vk::ComputePipelineCreateInfo pipeInfo{};
    pipeInfo.setStage(stageInfo);
    pipeInfo.setLayout(m_pipelineLayout);

    vk::Result res = m_device.createComputePipelines(vk::PipelineCache(), 1u, &pipeInfo, nullptr, &m_pipeline);
    m_device.destroyShaderModule(shaderMod);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("GpuFrustumCuller: Failed to create compute pipeline: {}", vk::to_string(res));
        return false;
    }
    return true;
}

bool GpuFrustumCuller::ensureBufferCapacity(VulkanContext& context, uint32_t requiredCount) {
    bool allSlotBuffersReady = (m_instanceBuffers.size() == m_framesInFlight) &&
                               (m_instanceStagingBuffers.size() == m_framesInFlight) &&
                               (m_instanceStagingMapped.size() == m_framesInFlight) &&
                               (m_indirectBuffers.size() == m_framesInFlight) &&
                               (m_scratchBuffers.size() == m_framesInFlight);
    if (allSlotBuffersReady) {
        for (uint32_t i = 0u; i < m_framesInFlight; ++i) {
            if (!m_instanceBuffers[i].isInitialized() || !m_instanceStagingBuffers[i].isInitialized() ||
                m_instanceStagingMapped[i] == nullptr || !m_indirectBuffers[i].isInitialized() ||
                !m_scratchBuffers[i].isInitialized()) {
                allSlotBuffersReady = false;
                break;
            }
        }
    }
    if (requiredCount <= m_capacity && allSlotBuffersReady) {
        return true;
    }

    if (m_capacity > 0u) {
        context.waitIdle();
    }

    const uint32_t newCap = std::max(requiredCount, std::max(m_capacity * 2u, 64u));
    const uint32_t maxGroups = (newCap + 63u) / 64u;
    for (auto& b : m_instanceBuffers) {
        b.cleanup(context);
    }
    for (auto& b : m_instanceStagingBuffers) {
        b.cleanup(context);
    }
    for (auto& b : m_indirectBuffers) {
        b.cleanup(context);
    }
    for (auto& b : m_scratchBuffers) {
        b.cleanup(context);
    }
    m_instanceBuffers.resize(m_framesInFlight);
    m_instanceStagingBuffers.resize(m_framesInFlight);
    m_instanceStagingMapped.assign(m_framesInFlight, nullptr);
    m_slotUploadedGen.assign(m_framesInFlight, 0u);
    m_indirectBuffers.resize(m_framesInFlight);
    m_scratchBuffers.resize(m_framesInFlight);

    const vk::DeviceSize instBytes = static_cast<vk::DeviceSize>(newCap) * sizeof(GpuCullInstance);
    const vk::DeviceSize indBytes = static_cast<vk::DeviceSize>(newCap) * sizeof(VkDrawIndexedIndirectCommand);
    const vk::DeviceSize scratchBytes = static_cast<vk::DeviceSize>(newCap + maxGroups) * sizeof(GpuCullScratchEntry);

    for (uint32_t i = 0u; i < m_framesInFlight; ++i) {
        if (!m_instanceBuffers[i].createVma(
                context, instBytes, vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, {}, {}, m_concurrentQueueFamilies)) {
            SPDLOG_ERROR("GpuFrustumCuller: Failed to allocate cull instance buffer {} ({} entries)", i, newCap);
            m_capacity = 0u;
            return false;
        }
        if (!m_instanceStagingBuffers[i].createVma(
                context, instBytes, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible, {}, m_concurrentQueueFamilies) ||
            m_instanceStagingBuffers[i].getMappedData() == nullptr) {
            SPDLOG_ERROR("GpuFrustumCuller: Failed to allocate cull instance staging buffer {} ({} entries)", i, newCap);
            m_capacity = 0u;
            return false;
        }
        m_instanceStagingMapped[i] = m_instanceStagingBuffers[i].getMappedData();

        if (!m_indirectBuffers[i].createVma(
                context, indBytes,
                vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eIndirectBuffer |
                    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, {}, {}, m_concurrentQueueFamilies)) {
            SPDLOG_ERROR("GpuFrustumCuller: Failed to allocate indirect command buffer {} ({} entries)", i, newCap);
            m_capacity = 0u;
            return false;
        }
        if (!m_scratchBuffers[i].createVma(context, scratchBytes, vk::BufferUsageFlagBits::eStorageBuffer,
                                           VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, {}, {}, m_concurrentQueueFamilies)) {
            SPDLOG_ERROR("GpuFrustumCuller: Failed to allocate deterministic prefix scratch buffer {}", i);
            m_capacity = 0u;
            return false;
        }
    }

    m_capacity = newCap;
    updateDescriptors();
    return true;
}

void GpuFrustumCuller::updateDescriptors() {
    if (!m_device || m_descriptorSets.size() != m_framesInFlight || m_instanceBuffers.size() != m_framesInFlight ||
        m_indirectBuffers.size() != m_framesInFlight || m_countBuffers.size() != m_framesInFlight ||
        m_scratchBuffers.size() != m_framesInFlight) {
        return;
    }

    for (uint32_t i = 0u; i < m_framesInFlight; ++i) {
        if (!m_descriptorSets[i] || !m_instanceBuffers[i].isInitialized() || !m_indirectBuffers[i].isInitialized() ||
            !m_countBuffers[i].isInitialized() || !m_scratchBuffers[i].isInitialized()) {
            continue;
        }
        vk::DescriptorBufferInfo instInfo{m_instanceBuffers[i].getBuffer(), 0, VK_WHOLE_SIZE};
        vk::DescriptorBufferInfo indInfo{m_indirectBuffers[i].getBuffer(), 0, VK_WHOLE_SIZE};
        vk::DescriptorBufferInfo cntInfo{m_countBuffers[i].getBuffer(), 0, sizeof(uint32_t)};
        vk::DescriptorBufferInfo scrInfo{m_scratchBuffers[i].getBuffer(), 0, VK_WHOLE_SIZE};

        std::array<vk::WriteDescriptorSet, 4> writes{};
        writes[0].setDstSet(m_descriptorSets[i]);
        writes[0].setDstBinding(0u);
        writes[0].setDescriptorCount(1u);
        writes[0].setDescriptorType(vk::DescriptorType::eStorageBuffer);
        writes[0].setPBufferInfo(&instInfo);

        writes[1].setDstSet(m_descriptorSets[i]);
        writes[1].setDstBinding(1u);
        writes[1].setDescriptorCount(1u);
        writes[1].setDescriptorType(vk::DescriptorType::eStorageBuffer);
        writes[1].setPBufferInfo(&indInfo);

        writes[2].setDstSet(m_descriptorSets[i]);
        writes[2].setDstBinding(2u);
        writes[2].setDescriptorCount(1u);
        writes[2].setDescriptorType(vk::DescriptorType::eStorageBuffer);
        writes[2].setPBufferInfo(&cntInfo);

        writes[3].setDstSet(m_descriptorSets[i]);
        writes[3].setDstBinding(3u);
        writes[3].setDescriptorCount(1u);
        writes[3].setDescriptorType(vk::DescriptorType::eStorageBuffer);
        writes[3].setPBufferInfo(&scrInfo);

        m_device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);
    }
}

bool GpuFrustumCuller::stageInstances(VulkanContext& context, const std::vector<GpuCullInstance>& instances) {
    if (!m_initialized) {
        SPDLOG_ERROR("GpuFrustumCuller::stageInstances: Not initialized");
        return false;
    }

    if (instances.empty()) {
        m_stagedInstances.clear();
        m_instanceCount = 0u;
        ++m_stagedGeneration;
        return true;
    }

    const uint32_t count = static_cast<uint32_t>(instances.size());
    if (!ensureBufferCapacity(context, count)) {
        return false;
    }

    m_stagedInstances = instances;
    m_instanceCount = count;
    ++m_stagedGeneration;
    return true;
}

bool GpuFrustumCuller::uploadInstances(VulkanContext& context, const std::vector<GpuCullInstance>& instances) {
    return stageInstances(context, instances);
}

std::array<glm::vec4, 6> GpuFrustumCuller::extractFrustumPlanes(const glm::mat4& viewProj) {
    // GLM is column-major: viewProj[col][row]
    const glm::vec4 row0(viewProj[0][0], viewProj[1][0], viewProj[2][0], viewProj[3][0]);
    const glm::vec4 row1(viewProj[0][1], viewProj[1][1], viewProj[2][1], viewProj[3][1]);
    const glm::vec4 row2(viewProj[0][2], viewProj[1][2], viewProj[2][2], viewProj[3][2]);
    const glm::vec4 row3(viewProj[0][3], viewProj[1][3], viewProj[2][3], viewProj[3][3]);

    // Gribb-Hartmann frustum extraction for Vulkan [0, 1] Z clip space:
    //   -w <= x <= w,  -w <= y <= w,  0 <= z <= w
    std::array<glm::vec4, 6> planes = {
        row3 + row0, // Left   (x + w >= 0)
        row3 - row0, // Right  (w - x >= 0)
        row3 + row1, // Bottom (y + w >= 0)
        row3 - row1, // Top    (w - y >= 0)
        row2,        // Near   (z >= 0)
        row3 - row2  // Far    (w - z >= 0)
    };

    for (auto& plane : planes) {
        const float len = glm::length(glm::vec3(plane));
        if (len > 1e-8f) {
            plane /= len;
        }
    }
    return planes;
}

bool GpuFrustumCuller::isAabbVisible(const std::array<glm::vec4, 6>& planes, const glm::vec3& aabbMin,
                                     const glm::vec3& aabbMax) {
    const glm::vec3 center = 0.5f * (aabbMin + aabbMax);
    const glm::vec3 extent = glm::max(0.5f * (aabbMax - aabbMin), glm::vec3(0.0f));

    for (const auto& plane : planes) {
        const float signedDist = glm::dot(glm::vec3(plane), center) + plane.w;
        const float radius = glm::dot(glm::abs(glm::vec3(plane)), extent);
        if (signedDist + radius < 0.0f) {
            return false;
        }
    }
    return true;
}

void GpuFrustumCuller::invalidateSlotUpload(uint32_t frameSlot) {
    if (m_slotUploadedGen.empty()) {
        return;
    }
    const uint32_t slot = frameSlot % m_framesInFlight;
    if (slot < m_slotUploadedGen.size()) {
        m_slotUploadedGen[slot] = 0u;
    }
}

void GpuFrustumCuller::recordCull(vk::CommandBuffer cmd, const glm::mat4& viewProj, bool enableCulling,
                                  uint32_t frameSlot) {
    if (!m_initialized || !cmd || m_countBuffers.empty() || m_indirectBuffers.empty() || m_scratchBuffers.empty() ||
        m_descriptorSets.empty()) {
        return;
    }

    const uint32_t slot = frameSlot % m_framesInFlight;
    vk::Buffer countBuf = m_countBuffers[slot].getBuffer();
    vk::Buffer indirectBuf = m_indirectBuffers[slot].getBuffer();
    vk::Buffer scratchBuf = m_scratchBuffers[slot].getBuffer();

    // Lazy per-slot host->device copy of staged cull instances onto `cmd` (0 waitIdle, 0 single-time submits!)
    if (slot < m_slotUploadedGen.size() && m_slotUploadedGen[slot] != m_stagedGeneration) {
        if (!m_stagedInstances.empty() && slot < m_instanceStagingBuffers.size() && slot < m_instanceBuffers.size() &&
            m_instanceStagingMapped[slot] != nullptr && m_instanceBuffers[slot].isInitialized()) {
            const vk::DeviceSize copyBytes =
                static_cast<vk::DeviceSize>(m_stagedInstances.size()) * sizeof(GpuCullInstance);
            std::memcpy(m_instanceStagingMapped[slot], m_stagedInstances.data(), static_cast<size_t>(copyBytes));
            if (m_allocator != VK_NULL_HANDLE) {
                (void)vmaFlushAllocation(m_allocator, m_instanceStagingBuffers[slot].getAllocation(), 0, copyBytes);
            }

            vk::BufferMemoryBarrier instWar{};
            instWar.setSrcAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferWrite);
            instWar.setDstAccessMask(vk::AccessFlagBits::eTransferWrite);
            instWar.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
            instWar.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
            instWar.setBuffer(m_instanceBuffers[slot].getBuffer());
            instWar.setOffset(0u);
            instWar.setSize(copyBytes);
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
                                vk::PipelineStageFlagBits::eTransfer, {}, 0u, nullptr, 1u, &instWar, 0u, nullptr);

            vk::BufferCopy copyRegion{0u, 0u, copyBytes};
            cmd.copyBuffer(m_instanceStagingBuffers[slot].getBuffer(), m_instanceBuffers[slot].getBuffer(), 1u,
                           &copyRegion);

            vk::BufferMemoryBarrier instReady{};
            instReady.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
            instReady.setDstAccessMask(vk::AccessFlagBits::eShaderRead);
            instReady.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
            instReady.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
            instReady.setBuffer(m_instanceBuffers[slot].getBuffer());
            instReady.setOffset(0u);
            instReady.setSize(copyBytes);
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader, {}, 0u,
                                nullptr, 1u, &instReady, 0u, nullptr);
        }
        m_slotUploadedGen[slot] = m_stagedGeneration;
    }

    // Pre-cull WAR barrier: ensure any prior indirect draw / transfer / compute read of this slot finishes before overwrite (P0-10)
    std::array<vk::BufferMemoryBarrier, 3> warBarriers{};
    warBarriers[0].setSrcAccessMask(vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eTransferRead |
                                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    warBarriers[0].setDstAccessMask(vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eShaderWrite);
    warBarriers[0].setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    warBarriers[0].setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    warBarriers[0].setBuffer(countBuf);
    warBarriers[0].setOffset(0u);
    warBarriers[0].setSize(sizeof(uint32_t));

    warBarriers[1].setSrcAccessMask(vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eTransferRead |
                                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    warBarriers[1].setDstAccessMask(vk::AccessFlagBits::eShaderWrite);
    warBarriers[1].setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    warBarriers[1].setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    warBarriers[1].setBuffer(indirectBuf);
    warBarriers[1].setOffset(0u);
    warBarriers[1].setSize(VK_WHOLE_SIZE);

    warBarriers[2].setSrcAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    warBarriers[2].setDstAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    warBarriers[2].setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    warBarriers[2].setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    warBarriers[2].setBuffer(scratchBuf);
    warBarriers[2].setOffset(0u);
    warBarriers[2].setSize(VK_WHOLE_SIZE);

    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eTransfer |
                            vk::PipelineStageFlagBits::eComputeShader,
                        vk::PipelineStageFlagBits::eTransfer | vk::PipelineStageFlagBits::eComputeShader, {}, 0u,
                        nullptr, static_cast<uint32_t>(warBarriers.size()), warBarriers.data(), 0u, nullptr);

    // Zero atomic draw counter on GPU
    cmd.fillBuffer(countBuf, 0u, sizeof(uint32_t), 0u);

    if (m_instanceCount == 0u) {
        vk::BufferMemoryBarrier zeroBarrier{};
        zeroBarrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
        zeroBarrier.setDstAccessMask(vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eTransferRead);
        zeroBarrier.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
        zeroBarrier.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
        zeroBarrier.setBuffer(countBuf);
        zeroBarrier.setOffset(0u);
        zeroBarrier.setSize(sizeof(uint32_t));
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
                            vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eTransfer, {}, 0u,
                            nullptr, 1u, &zeroBarrier, 0u, nullptr);
        return;
    }

    // Transfer write (fillBuffer) -> Compute read/write on count buffer
    vk::BufferMemoryBarrier preBarrier{};
    preBarrier.setSrcAccessMask(vk::AccessFlagBits::eTransferWrite);
    preBarrier.setDstAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    preBarrier.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    preBarrier.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    preBarrier.setBuffer(countBuf);
    preBarrier.setOffset(0u);
    preBarrier.setSize(sizeof(uint32_t));
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader, {}, 0u,
                        nullptr, 1u, &preBarrier, 0u, nullptr);

    FrustumCullPushConstants pc{};
    pc.planes = extractFrustumPlanes(viewProj);
    pc.instanceCount = m_instanceCount;
    pc.enableCulling = enableCulling ? 1u : 0u;
    pc.maxDrawCount = m_capacity;
    pc.passMode = 0u;

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_pipelineLayout, 0u, 1u, &m_descriptorSets[slot], 0u,
                           nullptr);

    const uint32_t groupCount = (m_instanceCount + 63u) / 64u;

    // Pass 0: Frustum visibility test + per-workgroup visible counts
    cmd.pushConstants(m_pipelineLayout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
    cmd.dispatch(groupCount, 1u, 1u);

    vk::MemoryBarrier passBarrier{};
    passBarrier.setSrcAccessMask(vk::AccessFlagBits::eShaderWrite);
    passBarrier.setDstAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader, {}, 1u,
                        &passBarrier, 0u, nullptr, 0u, nullptr);

    // Pass 1: Deterministic exclusive prefix sum over workgroup counts + final drawCount write
    pc.passMode = 1u;
    cmd.pushConstants(m_pipelineLayout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
    cmd.dispatch(1u, 1u, 1u);

    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader, {}, 1u,
                        &passBarrier, 0u, nullptr, 0u, nullptr);

    // Pass 2: Deterministic order-preserving indirect command scatter (strictly ascending instance order -> zero z-fighting!)
    pc.passMode = 2u;
    cmd.pushConstants(m_pipelineLayout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
    cmd.dispatch(groupCount, 1u, 1u);

    // Compute write -> Indirect draw & transfer readback barrier
    vk::MemoryBarrier postBarrier{};
    postBarrier.setSrcAccessMask(vk::AccessFlagBits::eShaderWrite);
    postBarrier.setDstAccessMask(vk::AccessFlagBits::eIndirectCommandRead | vk::AccessFlagBits::eShaderRead |
                                 vk::AccessFlagBits::eTransferRead);
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader,
                        vk::PipelineStageFlagBits::eDrawIndirect | vk::PipelineStageFlagBits::eComputeShader |
                            vk::PipelineStageFlagBits::eTransfer,
                        {}, 1u, &postBarrier, 0u, nullptr, 0u, nullptr);
}

GpuCullStats GpuFrustumCuller::readbackStats(VulkanContext& context, uint32_t frameSlot) const {
    GpuCullStats stats{};
    stats.totalInstances = m_instanceCount;
    if (!m_initialized || m_instanceCount == 0u || m_countBuffers.empty()) {
        return stats;
    }

    const uint32_t slot = frameSlot % m_framesInFlight;
    if (!m_countBuffers[slot].isInitialized()) {
        return stats;
    }

    uint32_t visible = 0u;
    if (m_countBuffers[slot].readback(context, &visible, sizeof(uint32_t), 0u)) {
        stats.visibleInstances = std::min(visible, m_instanceCount);
        stats.culledInstances = m_instanceCount - stats.visibleInstances;
    }
    return stats;
}

std::vector<VkDrawIndexedIndirectCommand> GpuFrustumCuller::readbackIndirectCommands(VulkanContext& context,
                                                                                     uint32_t frameSlot) const {
    std::vector<VkDrawIndexedIndirectCommand> cmds;
    const GpuCullStats stats = readbackStats(context, frameSlot);
    if (stats.visibleInstances == 0u || m_indirectBuffers.empty()) {
        return cmds;
    }

    const uint32_t slot = frameSlot % m_framesInFlight;
    if (!m_indirectBuffers[slot].isInitialized()) {
        return cmds;
    }

    cmds.resize(stats.visibleInstances);
    const vk::DeviceSize bytes =
        static_cast<vk::DeviceSize>(stats.visibleInstances) * sizeof(VkDrawIndexedIndirectCommand);
    if (!m_indirectBuffers[slot].readback(context, cmds.data(), bytes, 0u)) {
        cmds.clear();
    }
    return cmds;
}

} // namespace usd_vk
