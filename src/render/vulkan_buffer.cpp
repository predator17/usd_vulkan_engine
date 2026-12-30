#include "vulkan_buffer.hpp"
#include "vulkan_context.hpp"

#include <cstring>
#include <spdlog/spdlog.h>
#include <utility>

namespace usd_vk {

VulkanBuffer::~VulkanBuffer() {
    destroyInternal();
}

VulkanBuffer::VulkanBuffer(VulkanBuffer&& other) noexcept
    : m_allocator(std::exchange(other.m_allocator, VK_NULL_HANDLE)),
      m_buffer(std::exchange(other.m_buffer, vk::Buffer())),
      m_allocation(std::exchange(other.m_allocation, VK_NULL_HANDLE)),
      m_allocInfo(std::exchange(other.m_allocInfo, VmaAllocationInfo{})), m_size(std::exchange(other.m_size, 0)),
      m_mapped(std::exchange(other.m_mapped, nullptr)),
      m_persistentlyMapped(std::exchange(other.m_persistentlyMapped, false)),
      m_initialized(std::exchange(other.m_initialized, false)) {}

VulkanBuffer& VulkanBuffer::operator=(VulkanBuffer&& other) noexcept {
    if (this != &other) {
        destroyInternal();

        m_allocator = std::exchange(other.m_allocator, VK_NULL_HANDLE);
        m_buffer = std::exchange(other.m_buffer, vk::Buffer());
        m_allocation = std::exchange(other.m_allocation, VK_NULL_HANDLE);
        m_allocInfo = std::exchange(other.m_allocInfo, VmaAllocationInfo{});
        m_size = std::exchange(other.m_size, 0);
        m_mapped = std::exchange(other.m_mapped, nullptr);
        m_persistentlyMapped = std::exchange(other.m_persistentlyMapped, false);
        m_initialized = std::exchange(other.m_initialized, false);
    }
    return *this;
}

void VulkanBuffer::destroyInternal() {
    if (m_allocator != VK_NULL_HANDLE && m_buffer && m_allocation != VK_NULL_HANDLE) {
        if (m_mapped && !m_persistentlyMapped) {
            vmaUnmapMemory(m_allocator, m_allocation);
        }
        vmaDestroyBuffer(m_allocator, static_cast<VkBuffer>(m_buffer), m_allocation);
    }

    m_allocator = VK_NULL_HANDLE;
    m_buffer = vk::Buffer();
    m_allocation = VK_NULL_HANDLE;
    m_allocInfo = VmaAllocationInfo{};
    m_size = 0;
    m_mapped = nullptr;
    m_persistentlyMapped = false;
    m_initialized = false;
}

bool VulkanBuffer::create(VulkanContext& context, vk::DeviceSize size, vk::BufferUsageFlags usage,
                          vk::MemoryPropertyFlags properties) {
    if (m_initialized) {
        return false;
    }
    return createBuffer(context, size, usage, properties);
}

bool VulkanBuffer::createVma(VulkanContext& context, vk::DeviceSize size, vk::BufferUsageFlags usage,
                             VmaMemoryUsage memoryUsage, VmaAllocationCreateFlags allocFlags,
                             vk::MemoryPropertyFlags requiredFlags, vk::MemoryPropertyFlags preferredFlags,
                             const std::vector<uint32_t>& concurrentQueueFamilies) {
    if (m_initialized || size == 0) {
        return false;
    }

    VmaAllocator allocator = context.getVmaAllocator();
    if (allocator == VK_NULL_HANDLE) {
        SPDLOG_ERROR("VulkanBuffer: VMA allocator is null");
        return false;
    }

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = static_cast<VkDeviceSize>(size);
    bufferInfo.usage = static_cast<VkBufferUsageFlags>(usage);
    if (concurrentQueueFamilies.size() >= 2u) {
        bufferInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
        bufferInfo.queueFamilyIndexCount = static_cast<uint32_t>(concurrentQueueFamilies.size());
        bufferInfo.pQueueFamilyIndices = concurrentQueueFamilies.data();
    } else {
        bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }

    VmaAllocationCreateInfo allocCreateInfo{};
    allocCreateInfo.usage = memoryUsage;
    allocCreateInfo.flags = allocFlags;
    allocCreateInfo.requiredFlags = static_cast<VkMemoryPropertyFlags>(requiredFlags);
    allocCreateInfo.preferredFlags = static_cast<VkMemoryPropertyFlags>(preferredFlags);

    VkBuffer rawBuffer = VK_NULL_HANDLE;
    VkResult res = vmaCreateBuffer(allocator, &bufferInfo, &allocCreateInfo, &rawBuffer, &m_allocation, &m_allocInfo);
    if (res != VK_SUCCESS) {
        SPDLOG_ERROR("VulkanBuffer: vmaCreateBuffer failed (size={}, VkResult={})", static_cast<uint64_t>(size),
                     static_cast<int>(res));
        m_allocation = VK_NULL_HANDLE;
        m_allocInfo = VmaAllocationInfo{};
        return false;
    }

    m_allocator = allocator;
    m_buffer = vk::Buffer(rawBuffer);
    m_size = size;
    m_mapped = m_allocInfo.pMappedData;
    m_persistentlyMapped = (m_mapped != nullptr);
    m_initialized = true;
    return true;
}

bool VulkanBuffer::createBuffer(VulkanContext& context, vk::DeviceSize size, vk::BufferUsageFlags usage,
                                vk::MemoryPropertyFlags properties) {
    if (size == 0) {
        return false;
    }

    VmaMemoryUsage memUsage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VmaAllocationCreateFlags allocFlags = 0;
    vk::MemoryPropertyFlags requiredFlags{};
    vk::MemoryPropertyFlags preferredFlags{};

    const bool wantsHost = static_cast<bool>(properties & vk::MemoryPropertyFlagBits::eHostVisible);
    if (wantsHost) {
        const bool isTransferOnly =
            static_cast<bool>(usage & (vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst)) &&
            !static_cast<bool>(usage & (vk::BufferUsageFlagBits::eUniformBuffer |
                                        vk::BufferUsageFlagBits::eStorageBuffer |
                                        vk::BufferUsageFlagBits::eVertexBuffer |
                                        vk::BufferUsageFlagBits::eIndexBuffer));
        memUsage = isTransferOnly ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO;
        const bool isReadback = static_cast<bool>(properties & vk::MemoryPropertyFlagBits::eHostCached) ||
                                (static_cast<bool>(usage & vk::BufferUsageFlagBits::eTransferDst) &&
                                 !static_cast<bool>(usage & vk::BufferUsageFlagBits::eTransferSrc));
        allocFlags = (isReadback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                 : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT) |
                     VMA_ALLOCATION_CREATE_MAPPED_BIT;
        requiredFlags = properties;
    } else {
        memUsage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        preferredFlags = properties;
    }

    return createVma(context, size, usage, memUsage, allocFlags, requiredFlags, preferredFlags);
}

bool VulkanBuffer::uploadViaStaging(VulkanContext& context, const void* data, vk::DeviceSize size,
                                    vk::DeviceSize dstOffset) {
    if (!m_initialized || !data || size == 0 || dstOffset > m_size || size > (m_size - dstOffset)) {
        SPDLOG_ERROR("VulkanBuffer::uploadViaStaging: invalid parameters (init={}, size={}, offset={}, capacity={})",
                     m_initialized, static_cast<uint64_t>(size), static_cast<uint64_t>(dstOffset),
                     static_cast<uint64_t>(m_size));
        return false;
    }

    VulkanBuffer staging;
    if (!staging.createVma(context, size, vk::BufferUsageFlagBits::eTransferSrc, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                           VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                           vk::MemoryPropertyFlagBits::eHostVisible)) {
        SPDLOG_ERROR("VulkanBuffer::uploadViaStaging: failed to create staging buffer");
        return false;
    }

    if (!staging.m_mapped) {
        SPDLOG_ERROR("VulkanBuffer::uploadViaStaging: staging buffer is not host-mapped");
        staging.cleanup(context);
        return false;
    }
    std::memcpy(staging.m_mapped, data, static_cast<size_t>(size));
    VkResult flushRes = vmaFlushAllocation(staging.m_allocator, staging.m_allocation, 0, size);
    if (flushRes != VK_SUCCESS) {
        SPDLOG_ERROR("VulkanBuffer::uploadViaStaging: vmaFlushAllocation failed: {}", static_cast<int>(flushRes));
        staging.cleanup(context);
        return false;
    }

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        staging.cleanup(context);
        return false;
    }

    vk::BufferCopy copyRegion{};
    copyRegion.setSrcOffset(0);
    copyRegion.setDstOffset(dstOffset);
    copyRegion.setSize(size);
    cmdScope.get().copyBuffer(staging.getBuffer(), m_buffer, 1, &copyRegion);

    const bool submitted = cmdScope.submitAndWait();
    staging.cleanup(context);
    return submitted;
}

bool VulkanBuffer::readback(VulkanContext& context, void* outData, vk::DeviceSize size,
                            vk::DeviceSize srcOffset) const {
    if (!m_initialized || !outData || size == 0 || srcOffset > m_size || size > (m_size - srcOffset)) {
        return false;
    }

    VulkanBuffer readbackStaging;
    if (!readbackStaging.createVma(context, size, vk::BufferUsageFlagBits::eTransferDst,
                                   VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                   vk::MemoryPropertyFlagBits::eHostVisible)) {
        SPDLOG_ERROR("VulkanBuffer::readback: failed to create readback staging buffer");
        return false;
    }

    if (!readbackStaging.m_mapped) {
        SPDLOG_ERROR("VulkanBuffer::readback: readback staging buffer is not host-mapped");
        readbackStaging.cleanup(context);
        return false;
    }

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        readbackStaging.cleanup(context);
        return false;
    }

    vk::BufferCopy copyRegion{};
    copyRegion.setSrcOffset(srcOffset);
    copyRegion.setDstOffset(0);
    copyRegion.setSize(size);
    cmdScope.get().copyBuffer(m_buffer, readbackStaging.getBuffer(), 1, &copyRegion);

    if (!cmdScope.submitAndWait()) {
        readbackStaging.cleanup(context);
        return false;
    }

    VkResult invRes = vmaInvalidateAllocation(readbackStaging.m_allocator, readbackStaging.m_allocation, 0, size);
    if (invRes != VK_SUCCESS) {
        SPDLOG_ERROR("VulkanBuffer::readback: vmaInvalidateAllocation failed: {}", static_cast<int>(invRes));
        readbackStaging.cleanup(context);
        return false;
    }

    std::memcpy(outData, readbackStaging.m_mapped, static_cast<size_t>(size));
    readbackStaging.cleanup(context);
    return true;
}

vk::DeviceAddress VulkanBuffer::getDeviceAddress(const VulkanContext& context) const {
    if (!m_initialized || !m_buffer || !context.supportsBufferDeviceAddress()) {
        return 0;
    }
    vk::BufferDeviceAddressInfo addrInfo{};
    addrInfo.setBuffer(m_buffer);
    return context.getDevice().getBufferAddress(addrInfo);
}

void VulkanBuffer::cleanup(VulkanContext& /*context*/) {
    destroyInternal();
}

// ============================================================================
// VertexBuffer
// ============================================================================

bool VertexBuffer::create(VulkanContext& context, vk::DeviceSize size) {
    if (m_initialized || size == 0) {
        return false;
    }
    return createVma(context, size,
                     vk::BufferUsageFlagBits::eVertexBuffer | vk::BufferUsageFlagBits::eTransferDst |
                         vk::BufferUsageFlagBits::eTransferSrc,
                     VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
}

bool VertexBuffer::create(VulkanContext& context, const void* data, vk::DeviceSize size) {
    if (m_initialized || !data || size == 0) {
        return false;
    }

    if (!create(context, size)) {
        return false;
    }

    if (!uploadViaStaging(context, data, size, 0)) {
        cleanup(context);
        return false;
    }

    return true;
}

bool VertexBuffer::update(VulkanContext& context, const void* data, vk::DeviceSize size, vk::DeviceSize offset) {
    return uploadViaStaging(context, data, size, offset);
}

// ============================================================================
// IndexBuffer
// ============================================================================

IndexBuffer::IndexBuffer(IndexBuffer&& other) noexcept
    : VulkanBuffer(static_cast<VulkanBuffer&&>(other)), m_indexCount(std::exchange(other.m_indexCount, 0u)) {}

IndexBuffer& IndexBuffer::operator=(IndexBuffer&& other) noexcept {
    if (this != &other) {
        const uint32_t movedIndexCount = std::exchange(other.m_indexCount, 0u);
        VulkanBuffer::operator=(static_cast<VulkanBuffer&&>(other));
        m_indexCount = movedIndexCount;
    }
    return *this;
}

bool IndexBuffer::create(VulkanContext& context, vk::DeviceSize size) {
    if (m_initialized || size == 0) {
        return false;
    }
    m_indexCount = 0;
    return createVma(context, size,
                     vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eTransferDst |
                         vk::BufferUsageFlagBits::eTransferSrc,
                     VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE);
}

bool IndexBuffer::create(VulkanContext& context, const void* data, vk::DeviceSize size, uint32_t indexCount) {
    if (m_initialized || !data || size == 0) {
        return false;
    }

    if (!create(context, size)) {
        return false;
    }

    if (!uploadViaStaging(context, data, size, 0)) {
        cleanup(context);
        return false;
    }

    m_indexCount = indexCount;
    return true;
}

bool IndexBuffer::update(VulkanContext& context, const void* data, vk::DeviceSize size, vk::DeviceSize offset) {
    return uploadViaStaging(context, data, size, offset);
}

void IndexBuffer::cleanup(VulkanContext& context) {
    m_indexCount = 0;
    VulkanBuffer::cleanup(context);
}

// ============================================================================
// UniformBuffer
// ============================================================================

UniformBuffer::UniformBuffer(UniformBuffer&& other) noexcept
    : VulkanBuffer(static_cast<VulkanBuffer&&>(other)), m_manuallyMapped(std::exchange(other.m_manuallyMapped, false)) {
}

UniformBuffer& UniformBuffer::operator=(UniformBuffer&& other) noexcept {
    if (this != &other) {
        const bool movedManuallyMapped = std::exchange(other.m_manuallyMapped, false);
        VulkanBuffer::operator=(static_cast<VulkanBuffer&&>(other));
        m_manuallyMapped = movedManuallyMapped;
    }
    return *this;
}

bool UniformBuffer::create(VulkanContext& context, vk::DeviceSize size) {
    if (m_initialized || size == 0) {
        return false;
    }

    return createVma(context, size, vk::BufferUsageFlagBits::eUniformBuffer, VMA_MEMORY_USAGE_AUTO,
                     VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                     vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent);
}

bool UniformBuffer::setData(VulkanContext& /*context*/, const void* data, vk::DeviceSize size, vk::DeviceSize offset) {
    if (!m_initialized || !data || size == 0 || offset > m_size || size > (m_size - offset)) {
        SPDLOG_ERROR("UniformBuffer::setData: invalid bounds (init={}, size={}, offset={}, capacity={})", m_initialized,
                     static_cast<uint64_t>(size), static_cast<uint64_t>(offset), static_cast<uint64_t>(m_size));
        return false;
    }

    if (m_mapped) {
        std::memcpy(static_cast<uint8_t*>(m_mapped) + offset, data, static_cast<size_t>(size));
        VkResult flushRes = vmaFlushAllocation(m_allocator, m_allocation, offset, size);
        return flushRes == VK_SUCCESS;
    }

    void* ptr = nullptr;
    VkResult mapRes = vmaMapMemory(m_allocator, m_allocation, &ptr);
    if (mapRes != VK_SUCCESS || !ptr) {
        return false;
    }
    std::memcpy(static_cast<uint8_t*>(ptr) + offset, data, static_cast<size_t>(size));
    VkResult flushRes = vmaFlushAllocation(m_allocator, m_allocation, offset, size);
    vmaUnmapMemory(m_allocator, m_allocation);
    return flushRes == VK_SUCCESS;
}

void* UniformBuffer::map(VulkanContext& /*context*/) {
    if (!m_initialized) {
        return nullptr;
    }
    if (m_persistentlyMapped) {
        return m_mapped;
    }
    if (m_manuallyMapped) {
        return m_mapped;
    }
    void* ptr = nullptr;
    if (vmaMapMemory(m_allocator, m_allocation, &ptr) == VK_SUCCESS) {
        m_mapped = ptr;
        m_manuallyMapped = true;
        return m_mapped;
    }
    return nullptr;
}

void UniformBuffer::unmap(VulkanContext& /*context*/) {
    if (!m_initialized) {
        return;
    }
    if (m_persistentlyMapped) {
        // Flush any host writes on unmap for callers expecting flush semantics
        (void)vmaFlushAllocation(m_allocator, m_allocation, 0, VK_WHOLE_SIZE);
        return;
    }
    if (m_manuallyMapped && m_allocator != VK_NULL_HANDLE && m_allocation != VK_NULL_HANDLE) {
        (void)vmaFlushAllocation(m_allocator, m_allocation, 0, VK_WHOLE_SIZE);
        vmaUnmapMemory(m_allocator, m_allocation);
        m_mapped = nullptr;
        m_manuallyMapped = false;
    }
}

void UniformBuffer::cleanup(VulkanContext& context) {
    m_manuallyMapped = false;
    VulkanBuffer::cleanup(context);
}

} // namespace usd_vk
