#pragma once

#include <cstdint>
#include <vector>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan.hpp>

namespace usd_vk {

class VulkanContext;

/**
 * @brief Preferred swapchain presentation mode (`--present-mode`).
 */
enum class PresentModePreference : uint8_t {
    Auto = 0,    ///< Default: prefer Mailbox when available, fallback to Fifo
    Fifo = 1,    ///< Strict VSync (VK_PRESENT_MODE_FIFO_KHR — always supported)
    Mailbox = 2  ///< Prefer Mailbox when available, fallback to Fifo if unsupported
};

class VulkanSwapchain {
public:
    VulkanSwapchain() = default;
    ~VulkanSwapchain();

    // Non-copyable
    VulkanSwapchain(const VulkanSwapchain&) = delete;
    VulkanSwapchain& operator=(const VulkanSwapchain&) = delete;

    // Movable
    VulkanSwapchain(VulkanSwapchain&& other) noexcept;
    VulkanSwapchain& operator=(VulkanSwapchain&& other) noexcept;

    bool create(VulkanContext& context, vk::Extent2D extent);
    bool recreate(VulkanContext& context, uint32_t width, uint32_t height);
    bool recreate(VulkanContext& context, vk::Extent2D extent);
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }
    vk::SwapchainKHR getSwapchain() const { return m_swapchain; }
    const std::vector<vk::Image>& getImages() const { return m_images; }
    const std::vector<vk::ImageView>& getImageViews() const { return m_imageViews; }
    const std::vector<vk::Framebuffer>& getFramebuffers() const { return m_framebuffers; }
    vk::RenderPass getRenderPass() const { return m_renderPass; }
    vk::Extent2D getExtent() const { return m_extent; }
    vk::Format getImageFormat() const { return m_imageFormat; }
    vk::Format getDepthFormat() const { return m_depthFormat; }
    uint32_t getImageCount() const { return static_cast<uint32_t>(m_images.size()); }
    uint32_t getMinImageCount() const { return m_minImageCount; }
    vk::Image getDepthImage() const { return m_depthImage; }
    vk::ImageView getDepthImageView() const { return m_depthImageView; }
    void setPresentModePreference(PresentModePreference pref) { m_presentModePreference = pref; }
    PresentModePreference getPresentModePreference() const { return m_presentModePreference; }
    vk::PresentModeKHR getActivePresentMode() const { return m_activePresentMode; }

    vk::Result acquireNextImage(VulkanContext& context, vk::Semaphore signalSemaphore, uint32_t& outImageIndex,
                                uint64_t timeout = UINT64_MAX) const;

private:
    bool createInternal(VulkanContext& context, vk::Extent2D extent, vk::SwapchainKHR oldSwapchain);
    bool createImageViews(VulkanContext& context);
    bool createDepthBuffer(VulkanContext& context);
    bool createRenderPass(VulkanContext& context);
    bool createFramebuffers(VulkanContext& context);
    vk::Format chooseDepthFormat(vk::PhysicalDevice physicalDevice, bool& outSupportsSampled) const;
    void destroySwapchainResources(vk::Device device, VmaAllocator allocator, bool destroySwapchainHandle);

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;

    vk::SwapchainKHR m_swapchain;
    std::vector<vk::Image> m_images;
    std::vector<vk::ImageView> m_imageViews;
    std::vector<vk::Framebuffer> m_framebuffers;
    vk::RenderPass m_renderPass;
    vk::Image m_depthImage;
    VmaAllocation m_depthAllocation = VK_NULL_HANDLE;
    vk::ImageView m_depthImageView;

    vk::Extent2D m_extent{0, 0};
    vk::Format m_imageFormat = vk::Format::eUndefined;
    vk::Format m_depthFormat = vk::Format::eUndefined;
    uint32_t m_minImageCount = 0;
    PresentModePreference m_presentModePreference = PresentModePreference::Auto;
    vk::PresentModeKHR m_activePresentMode = vk::PresentModeKHR::eFifo;

    bool m_initialized = false;
};

} // namespace usd_vk
