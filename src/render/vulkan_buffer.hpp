#pragma once

#include <vulkan/vulkan.hpp>
#include <vk_mem_alloc.h>
#include <cstdint>
#include <vector>

namespace usd_vk {

class VulkanContext;

class VulkanBuffer {
public:
    VulkanBuffer() = default;
    virtual ~VulkanBuffer();

    // Non-copyable
    VulkanBuffer(const VulkanBuffer&) = delete;
    VulkanBuffer& operator=(const VulkanBuffer&) = delete;

    // Movable (destroys existing allocation before taking ownership)
    VulkanBuffer(VulkanBuffer&& other) noexcept;
    VulkanBuffer& operator=(VulkanBuffer&& other) noexcept;

    bool create(VulkanContext& context, vk::DeviceSize size,
                vk::BufferUsageFlags usage,
                vk::MemoryPropertyFlags properties);

    bool createVma(VulkanContext& context, vk::DeviceSize size,
                   vk::BufferUsageFlags usage,
                   VmaMemoryUsage memoryUsage,
                   VmaAllocationCreateFlags allocFlags = 0,
                   vk::MemoryPropertyFlags requiredFlags = {},
                   vk::MemoryPropertyFlags preferredFlags = {},
                   const std::vector<uint32_t>& concurrentQueueFamilies = {});

    bool uploadViaStaging(VulkanContext& context, const void* data,
                          vk::DeviceSize size, vk::DeviceSize dstOffset = 0);

    bool readback(VulkanContext& context, void* outData,
                  vk::DeviceSize size, vk::DeviceSize srcOffset = 0) const;

    virtual void cleanup(VulkanContext& context);

    vk::Buffer getBuffer() const { return m_buffer; }
    vk::DeviceMemory getMemory() const { return vk::DeviceMemory(m_allocInfo.deviceMemory); }
    VmaAllocation getAllocation() const { return m_allocation; }
    vk::DeviceSize getSize() const { return m_size; }
    vk::DeviceAddress getDeviceAddress(const VulkanContext& context) const;
    bool isInitialized() const { return m_initialized; }

protected:
    bool createBuffer(VulkanContext& context, vk::DeviceSize size,
                      vk::BufferUsageFlags usage,
                      vk::MemoryPropertyFlags properties);
    void destroyInternal();

    VmaAllocator m_allocator = VK_NULL_HANDLE;
    vk::Buffer m_buffer;
    VmaAllocation m_allocation = VK_NULL_HANDLE;
    VmaAllocationInfo m_allocInfo{};
    vk::DeviceSize m_size = 0;
    void* m_mapped = nullptr;
    bool m_persistentlyMapped = false;
    bool m_initialized = false;
};

class VertexBuffer : public VulkanBuffer {
public:
    VertexBuffer() = default;
    VertexBuffer(VertexBuffer&&) noexcept = default;
    VertexBuffer& operator=(VertexBuffer&&) noexcept = default;

    bool create(VulkanContext& context, vk::DeviceSize size);
    bool create(VulkanContext& context, const void* data, vk::DeviceSize size);
    bool update(VulkanContext& context, const void* data, vk::DeviceSize size, vk::DeviceSize offset = 0);
};

class IndexBuffer : public VulkanBuffer {
public:
    IndexBuffer() = default;
    IndexBuffer(IndexBuffer&& other) noexcept;
    IndexBuffer& operator=(IndexBuffer&& other) noexcept;

    uint32_t getIndexCount() const { return m_indexCount; }
    bool create(VulkanContext& context, vk::DeviceSize size);
    bool create(VulkanContext& context, const void* data, vk::DeviceSize size, uint32_t indexCount);
    bool update(VulkanContext& context, const void* data, vk::DeviceSize size, vk::DeviceSize offset = 0);
    void cleanup(VulkanContext& context) override;

private:
    uint32_t m_indexCount = 0;
};

class UniformBuffer : public VulkanBuffer {
public:
    UniformBuffer() = default;
    UniformBuffer(UniformBuffer&& other) noexcept;
    UniformBuffer& operator=(UniformBuffer&& other) noexcept;

    bool create(VulkanContext& context, vk::DeviceSize size);
    bool setData(VulkanContext& context, const void* data, vk::DeviceSize size, vk::DeviceSize offset = 0);
    void* map(VulkanContext& context);
    void unmap(VulkanContext& context);
    void cleanup(VulkanContext& context) override;

private:
    bool m_manuallyMapped = false;
};

} // namespace usd_vk
