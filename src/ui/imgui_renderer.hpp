#pragma once

#include <vulkan/vulkan.hpp>

#include <cstdint>

struct ImDrawData;

namespace usd_vk {

class VulkanContext;

/**
 * @brief Vulkan renderer backend wrapper for Dear ImGui v1.93.1.
 *
 * Uses the caller-supplied compatible RenderPass (e.g. VulkanSwapchain's render pass)
 * and updates the ImGui pipeline cleanly on swapchain recreation.
 */
class ImGuiRenderer {
public:
    ImGuiRenderer();
    ~ImGuiRenderer();

    // Non-copyable, non-movable
    ImGuiRenderer(const ImGuiRenderer&) = delete;
    ImGuiRenderer& operator=(const ImGuiRenderer&) = delete;
    ImGuiRenderer(ImGuiRenderer&&) = delete;
    ImGuiRenderer& operator=(ImGuiRenderer&&) = delete;

    /**
     * @brief Initialize Dear ImGui Vulkan backend against a caller-owned render pass.
     * @param context Vulkan context
     * @param renderPass Compatible render pass used to record ImGui draw commands
     * @param minImageCount Swapchain minimum image count (>= 2)
     * @param imageCount Swapchain image count (>= minImageCount)
     * @param subpass Subpass index within renderPass
     * @return true if successful
     */
    bool initialize(VulkanContext& context,
                    vk::RenderPass renderPass,
                    uint32_t minImageCount,
                    uint32_t imageCount,
                    uint32_t subpass = 0);

    /**
     * @brief Start a new Vulkan backend frame (calls ImGui_ImplVulkan_NewFrame()).
     */
    void newFrame();

    /**
     * @brief Record Dear ImGui draw data into the active render pass command buffer.
     * @param cmdBuffer Active primary command buffer inside a compatible render pass
     * @param drawData Optional ImDrawData pointer; falls back to ImGui::GetDrawData() if null
     */
    void renderDrawData(vk::CommandBuffer cmdBuffer, ImDrawData* drawData = nullptr);

    /**
     * @brief Notify ImGui backend after swapchain / render pass recreation.
     */
    void onSwapchainRecreated(vk::RenderPass renderPass,
                              uint32_t minImageCount,
                              uint32_t imageCount);

    /**
     * @brief Shutdown ImGui Vulkan backend and release descriptor pool.
     */
    void shutdown();

    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }
    [[nodiscard]] vk::RenderPass getRenderPass() const noexcept { return m_renderPass; }

private:
    bool createDescriptorPool(vk::Device device);
    void destroyDescriptorPool();
    bool initVulkanBackend();

    bool m_initialized = false;
    uint32_t m_apiVersion = 0;
    vk::Instance m_instance{};
    vk::PhysicalDevice m_physicalDevice{};
    vk::Device m_device{};
    uint32_t m_queueFamily = 0;
    vk::Queue m_queue{};
    vk::DescriptorPool m_descriptorPool{};
    vk::RenderPass m_renderPass{};
    uint32_t m_minImageCount = 2;
    uint32_t m_imageCount = 2;
    uint32_t m_subpass = 0;
};

} // namespace usd_vk
