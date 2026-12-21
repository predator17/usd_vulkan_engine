#include "vulkan_descriptor.hpp"
#include "vulkan_context.hpp"

#include <spdlog/spdlog.h>
#include <utility>

namespace usd_vk {

VulkanDescriptor::~VulkanDescriptor() {
    if (m_device) {
        destroyResources(m_device);
        m_device = vk::Device();
    }
}

VulkanDescriptor::VulkanDescriptor(VulkanDescriptor&& other) noexcept
    : m_device(std::exchange(other.m_device, vk::Device()))
    , m_descriptorPool(std::exchange(other.m_descriptorPool, vk::DescriptorPool()))
    , m_descriptorSetLayout(std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout()))
    , m_descriptorSet(std::exchange(other.m_descriptorSet, vk::DescriptorSet()))
    , m_hasPool(std::exchange(other.m_hasPool, false))
    , m_hasLayout(std::exchange(other.m_hasLayout, false))
    , m_hasDescriptorSet(std::exchange(other.m_hasDescriptorSet, false))
{}

VulkanDescriptor& VulkanDescriptor::operator=(VulkanDescriptor&& other) noexcept {
    if (this != &other) {
        if (m_device) {
            destroyResources(m_device);
        }

        m_device = std::exchange(other.m_device, vk::Device());
        m_descriptorPool = std::exchange(other.m_descriptorPool, vk::DescriptorPool());
        m_descriptorSetLayout = std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout());
        m_descriptorSet = std::exchange(other.m_descriptorSet, vk::DescriptorSet());
        m_hasPool = std::exchange(other.m_hasPool, false);
        m_hasLayout = std::exchange(other.m_hasLayout, false);
        m_hasDescriptorSet = std::exchange(other.m_hasDescriptorSet, false);
    }
    return *this;
}

bool VulkanDescriptor::createDescriptorPool(VulkanContext& context,
                                            const std::vector<vk::DescriptorPoolSize>& poolSizes,
                                            uint32_t maxSets) {
    if (poolSizes.empty() || maxSets == 0 || m_hasPool) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size()));
    poolInfo.setPPoolSizes(poolSizes.data());
    poolInfo.setMaxSets(maxSets);
    poolInfo.setFlags(vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet);

    vk::Result result = device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasPool = true;
        return true;
    }
    SPDLOG_ERROR("VulkanDescriptor: createDescriptorPool failed: {}", vk::to_string(result));
    return false;
}

bool VulkanDescriptor::createDescriptorSetLayout(VulkanContext& context,
                                                 const std::vector<vk::DescriptorSetLayoutBinding>& bindings) {
    if (bindings.empty() || m_hasLayout) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::DescriptorSetLayoutCreateInfo createInfo{};
    createInfo.setBindingCount(static_cast<uint32_t>(bindings.size()));
    createInfo.setPBindings(bindings.data());

    vk::Result result = device.createDescriptorSetLayout(&createInfo, nullptr, &m_descriptorSetLayout);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasLayout = true;
        return true;
    }
    SPDLOG_ERROR("VulkanDescriptor: createDescriptorSetLayout failed: {}", vk::to_string(result));
    return false;
}

bool VulkanDescriptor::allocateDescriptorSet(VulkanContext& context) {
    if (m_hasDescriptorSet || !m_hasPool || !m_hasLayout) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::DescriptorSetAllocateInfo allocInfo{};
    allocInfo.setDescriptorPool(m_descriptorPool);
    allocInfo.setDescriptorSetCount(1);
    allocInfo.setPSetLayouts(&m_descriptorSetLayout);

    vk::Result result = device.allocateDescriptorSets(&allocInfo, &m_descriptorSet);
    if (result == vk::Result::eSuccess) {
        m_device = device;
        m_hasDescriptorSet = true;
        return true;
    }
    SPDLOG_ERROR("VulkanDescriptor: allocateDescriptorSets failed: {}", vk::to_string(result));
    return false;
}

bool VulkanDescriptor::updateUniformBuffer(VulkanContext& context, uint32_t binding,
                                           vk::Buffer buffer, vk::DeviceSize offset, vk::DeviceSize range) {
    if (!m_hasDescriptorSet || !buffer) {
        return false;
    }

    vk::Device device = context.getDevice();
    if (!device) {
        return false;
    }

    vk::DescriptorBufferInfo bufferInfo{};
    bufferInfo.setBuffer(buffer);
    bufferInfo.setOffset(offset);
    bufferInfo.setRange(range);

    vk::WriteDescriptorSet descriptorWrite{};
    descriptorWrite.setDstSet(m_descriptorSet);
    descriptorWrite.setDstBinding(binding);
    descriptorWrite.setDstArrayElement(0);
    descriptorWrite.setDescriptorType(vk::DescriptorType::eUniformBuffer);
    descriptorWrite.setDescriptorCount(1);
    descriptorWrite.setPBufferInfo(&bufferInfo);

    device.updateDescriptorSets(1, &descriptorWrite, 0, nullptr);
    return true;
}

void VulkanDescriptor::destroyResources(vk::Device device) {
    if (device) {
        if (m_hasDescriptorSet && m_hasPool && m_descriptorSet && m_descriptorPool) {
            vk::Result res = device.freeDescriptorSets(m_descriptorPool, 1, &m_descriptorSet);
            if (res != vk::Result::eSuccess) {
                SPDLOG_WARN("VulkanDescriptor: freeDescriptorSets returned {}", vk::to_string(res));
            }
        }
        if (m_descriptorSetLayout) {
            device.destroyDescriptorSetLayout(m_descriptorSetLayout);
        }
        if (m_descriptorPool) {
            device.destroyDescriptorPool(m_descriptorPool);
        }
    }

    m_descriptorSet = vk::DescriptorSet{};
    m_descriptorSetLayout = vk::DescriptorSetLayout{};
    m_descriptorPool = vk::DescriptorPool{};
    m_hasDescriptorSet = false;
    m_hasLayout = false;
    m_hasPool = false;
}

void VulkanDescriptor::cleanup(VulkanContext& context) {
    vk::Device device = context.getDevice() ? context.getDevice() : m_device;
    destroyResources(device);
    m_device = vk::Device();
}

} // namespace usd_vk
