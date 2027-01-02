#pragma once

#include <vulkan/vulkan.hpp>

#include <cstdint>

namespace usd_vk {

class VulkanContext;
class SceneGpuBridge;

/**
 * @brief 2028 Zero-Cost Architecture Socket isolating Set 0 Vulkan 1.2 bindless
 *        descriptor binding from integrators so future `VK_EXT_descriptor_heap` v1
 *        (Vulkan 1.4.370+) can swap in once llvmpipe/MoltenVK parity matures.
 */
enum class ResourceBindingBackend : uint8_t {
    DescriptorSetBindless = 0, // Vulkan 1.2 descriptor indexing (active today)
    DescriptorHeapEXT = 1      // Future VK_EXT_descriptor_heap v1 socket
};

struct SceneResourceBindings {
    ResourceBindingBackend backend = ResourceBindingBackend::DescriptorSetBindless;
    vk::DescriptorSetLayout set0Layout;
    vk::DescriptorSet set0Sets[2]{};
    uint32_t maxBindlessTextures = 0u;
    bool supportsDescriptorHeap = false;
    bool includesRaygenStage = false;

    [[nodiscard]] vk::DescriptorSet getSet0(uint32_t frameSlot) const noexcept { return set0Sets[frameSlot & 1u]; }
};

} // namespace usd_vk
