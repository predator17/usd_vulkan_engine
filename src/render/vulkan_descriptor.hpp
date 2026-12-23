#pragma once

#include <vulkan/vulkan.hpp>
#include <cstdint>
#include <vector>

namespace usd_vk {

class VulkanContext;

class VulkanDescriptor {
public:
    VulkanDescriptor() = default;
    ~VulkanDescriptor();

    // Non-copyable
    VulkanDescriptor(const VulkanDescriptor&) = delete;
    VulkanDescriptor& operator=(const VulkanDescriptor&) = delete;

    // Movable
    VulkanDescriptor(VulkanDescriptor&& other) noexcept;
    VulkanDescriptor& operator=(VulkanDescriptor&& other) noexcept;

    [[nodiscard]] bool createDescriptorPool(VulkanContext& context,
                                            const std::vector<vk::DescriptorPoolSize>& poolSizes,
                                            uint32_t maxSets);
    [[nodiscard]] bool createDescriptorSetLayout(VulkanContext& context,
                                                 const std::vector<vk::DescriptorSetLayoutBinding>& bindings);
    [[nodiscard]] bool allocateDescriptorSet(VulkanContext& context);
    [[nodiscard]] bool updateUniformBuffer(VulkanContext& context, uint32_t binding,
                                           vk::Buffer buffer, vk::DeviceSize offset, vk::DeviceSize range);

    [[nodiscard]] vk::DescriptorPool getDescriptorPool() const noexcept { return m_descriptorPool; }
    [[nodiscard]] vk::DescriptorSetLayout getDescriptorSetLayout() const noexcept { return m_descriptorSetLayout; }
    [[nodiscard]] vk::DescriptorSet getDescriptorSet() const noexcept { return m_descriptorSet; }

    void cleanup(VulkanContext& context);

private:
    void destroyResources(vk::Device device) noexcept;

    vk::Device m_device;
    vk::DescriptorPool m_descriptorPool;
    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::DescriptorSet m_descriptorSet;

    bool m_hasPool = false;
    bool m_hasLayout = false;
    bool m_hasDescriptorSet = false;
};

} // namespace usd_vk
