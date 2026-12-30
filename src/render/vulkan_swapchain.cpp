#include "vulkan_swapchain.hpp"
#include "vulkan_context.hpp"

#include <algorithm>
#include <array>
#include <spdlog/spdlog.h>
#include <utility>

namespace usd_vk {

VulkanSwapchain::~VulkanSwapchain() {
    if (m_device) {
        destroySwapchainResources(m_device, m_allocator, true);
        m_device = vk::Device();
        m_allocator = VK_NULL_HANDLE;
    }
}

VulkanSwapchain::VulkanSwapchain(VulkanSwapchain&& other) noexcept
    : m_device(std::exchange(other.m_device, vk::Device())),
      m_allocator(std::exchange(other.m_allocator, VK_NULL_HANDLE)),
      m_swapchain(std::exchange(other.m_swapchain, vk::SwapchainKHR())), m_images(std::move(other.m_images)),
      m_imageViews(std::move(other.m_imageViews)), m_framebuffers(std::move(other.m_framebuffers)),
      m_renderPass(std::exchange(other.m_renderPass, vk::RenderPass())),
      m_depthImage(std::exchange(other.m_depthImage, vk::Image())),
      m_depthAllocation(std::exchange(other.m_depthAllocation, VK_NULL_HANDLE)),
      m_depthImageView(std::exchange(other.m_depthImageView, vk::ImageView())),
      m_extent(std::exchange(other.m_extent, vk::Extent2D{0, 0})),
      m_imageFormat(std::exchange(other.m_imageFormat, vk::Format::eUndefined)),
      m_depthFormat(std::exchange(other.m_depthFormat, vk::Format::eUndefined)),
      m_minImageCount(std::exchange(other.m_minImageCount, 0u)),
      m_presentModePreference(std::exchange(other.m_presentModePreference, PresentModePreference::Auto)),
      m_activePresentMode(std::exchange(other.m_activePresentMode, vk::PresentModeKHR::eFifo)),
      m_initialized(std::exchange(other.m_initialized, false)) {
    other.m_images.clear();
    other.m_imageViews.clear();
    other.m_framebuffers.clear();
}

VulkanSwapchain& VulkanSwapchain::operator=(VulkanSwapchain&& other) noexcept {
    if (this != &other) {
        if (m_device) {
            destroySwapchainResources(m_device, m_allocator, true);
        }

        m_device = std::exchange(other.m_device, vk::Device());
        m_allocator = std::exchange(other.m_allocator, VK_NULL_HANDLE);
        m_swapchain = std::exchange(other.m_swapchain, vk::SwapchainKHR());
        m_images = std::move(other.m_images);
        m_imageViews = std::move(other.m_imageViews);
        m_framebuffers = std::move(other.m_framebuffers);
        m_renderPass = std::exchange(other.m_renderPass, vk::RenderPass());
        m_depthImage = std::exchange(other.m_depthImage, vk::Image());
        m_depthAllocation = std::exchange(other.m_depthAllocation, VK_NULL_HANDLE);
        m_depthImageView = std::exchange(other.m_depthImageView, vk::ImageView());
        m_extent = std::exchange(other.m_extent, vk::Extent2D{0, 0});
        m_imageFormat = std::exchange(other.m_imageFormat, vk::Format::eUndefined);
        m_depthFormat = std::exchange(other.m_depthFormat, vk::Format::eUndefined);
        m_minImageCount = std::exchange(other.m_minImageCount, 0u);
        m_presentModePreference = std::exchange(other.m_presentModePreference, PresentModePreference::Auto);
        m_activePresentMode = std::exchange(other.m_activePresentMode, vk::PresentModeKHR::eFifo);
        m_initialized = std::exchange(other.m_initialized, false);

        other.m_images.clear();
        other.m_imageViews.clear();
        other.m_framebuffers.clear();
    }
    return *this;
}

bool VulkanSwapchain::create(VulkanContext& context, vk::Extent2D extent) {
    if (m_initialized) {
        return false;
    }
    return createInternal(context, extent, vk::SwapchainKHR());
}

bool VulkanSwapchain::recreate(VulkanContext& context, uint32_t width, uint32_t height) {
    return recreate(context, vk::Extent2D{width, height});
}

bool VulkanSwapchain::recreate(VulkanContext& context, vk::Extent2D extent) {
    if (extent.width == 0 || extent.height == 0 || context.isDeviceLost()) {
        return false;
    }

    context.waitIdle();
    if (context.isDeviceLost()) {
        return false;
    }

    vk::Device device = context.getDevice();
    VmaAllocator allocator = context.getVmaAllocator();
    vk::SwapchainKHR oldSwapchain = m_swapchain;

    // Destroy dependent resources but keep oldSwapchain alive for handoff
    destroySwapchainResources(device, allocator, false);
    m_swapchain = vk::SwapchainKHR();
    m_initialized = false;

    bool ok = createInternal(context, extent, oldSwapchain);

    if (oldSwapchain && device) {
        device.destroySwapchainKHR(oldSwapchain);
    }

    return ok;
}

bool VulkanSwapchain::createInternal(VulkanContext& context, vk::Extent2D extent, vk::SwapchainKHR oldSwapchain) {
    vk::Device device = context.getDevice();
    vk::PhysicalDevice physicalDevice = context.getPhysicalDevice();
    vk::SurfaceKHR surface = context.getSurface();

    if (!device || !physicalDevice || !surface) {
        SPDLOG_ERROR("VulkanSwapchain: Invalid VulkanContext handles");
        return false;
    }

    m_device = device;
    m_allocator = context.getVmaAllocator();

    // Query surface formats
    std::vector<vk::SurfaceFormatKHR> formats;
    try {
        formats = physicalDevice.getSurfaceFormatsKHR(surface);
    } catch (const vk::SystemError& e) {
        SPDLOG_ERROR("VulkanSwapchain: Failed to query surface formats: {}", e.what());
        return false;
    }

    if (formats.empty()) {
        SPDLOG_ERROR("VulkanSwapchain: No surface formats available");
        return false;
    }

    vk::SurfaceFormatKHR surfaceFormat = formats[0];
    for (const auto& format : formats) {
        if (format.format == vk::Format::eB8G8R8A8Srgb && format.colorSpace == vk::ColorSpaceKHR::eSrgbNonlinear) {
            surfaceFormat = format;
            break;
        }
    }
    m_imageFormat = surfaceFormat.format;

    // Query present modes
    std::vector<vk::PresentModeKHR> presentModes;
    try {
        presentModes = physicalDevice.getSurfacePresentModesKHR(surface);
    } catch (const vk::SystemError& e) {
        SPDLOG_ERROR("VulkanSwapchain: Failed to query present modes: {}", e.what());
        return false;
    }

    vk::PresentModeKHR presentMode = vk::PresentModeKHR::eFifo;
    if (m_presentModePreference != PresentModePreference::Fifo) {
        for (const auto& mode : presentModes) {
            if (mode == vk::PresentModeKHR::eMailbox) {
                presentMode = mode;
                break;
            }
        }
        if (m_presentModePreference == PresentModePreference::Mailbox && presentMode != vk::PresentModeKHR::eMailbox) {
            SPDLOG_WARN(
                "VulkanSwapchain: Requested Mailbox present mode is unsupported on this surface; falling back to FIFO");
        }
    }
    m_activePresentMode = presentMode;

    // Query surface capabilities & choose extent
    vk::SurfaceCapabilitiesKHR capabilities{};
    try {
        capabilities = physicalDevice.getSurfaceCapabilitiesKHR(surface);
    } catch (const vk::SystemError& e) {
        SPDLOG_ERROR("VulkanSwapchain: Failed to query surface capabilities: {}", e.what());
        return false;
    }

    if (capabilities.currentExtent.width != 0xFFFFFFFF) {
        m_extent = capabilities.currentExtent;
    } else {
        m_extent.width = std::clamp(extent.width, capabilities.minImageExtent.width, capabilities.maxImageExtent.width);
        m_extent.height =
            std::clamp(extent.height, capabilities.minImageExtent.height, capabilities.maxImageExtent.height);
    }

    if (m_extent.width == 0 || m_extent.height == 0) {
        SPDLOG_DEBUG("VulkanSwapchain: Extent is 0x0 (window minimized), deferring creation");
        return false;
    }

    // Choose image count
    uint32_t imageCount = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0 && imageCount > capabilities.maxImageCount) {
        imageCount = capabilities.maxImageCount;
    }

    // Configure swapchain creation info (handle distinct graphics/present queue families)
    uint32_t graphicsFamily = context.getGraphicsQueueFamilyIndex();
    uint32_t presentFamily = context.getPresentQueueFamilyIndex();
    std::array<uint32_t, 2> queueFamilyIndices = {graphicsFamily, presentFamily};

    vk::SwapchainCreateInfoKHR createInfo{};
    createInfo.setSurface(surface);
    createInfo.setMinImageCount(imageCount);
    createInfo.setImageFormat(m_imageFormat);
    createInfo.setImageColorSpace(surfaceFormat.colorSpace);
    createInfo.setImageExtent(m_extent);
    createInfo.setImageArrayLayers(1);
    createInfo.setImageUsage(vk::ImageUsageFlagBits::eColorAttachment);

    if (graphicsFamily != presentFamily) {
        createInfo.setImageSharingMode(vk::SharingMode::eConcurrent);
        createInfo.setQueueFamilyIndexCount(static_cast<uint32_t>(queueFamilyIndices.size()));
        createInfo.setPQueueFamilyIndices(queueFamilyIndices.data());
    } else {
        createInfo.setImageSharingMode(vk::SharingMode::eExclusive);
    }

    createInfo.setPreTransform(capabilities.currentTransform);
    vk::CompositeAlphaFlagBitsKHR compositeAlpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    constexpr std::array<vk::CompositeAlphaFlagBitsKHR, 4> kCompositeAlphaPrefs = {
        vk::CompositeAlphaFlagBitsKHR::eOpaque,
        vk::CompositeAlphaFlagBitsKHR::ePreMultiplied,
        vk::CompositeAlphaFlagBitsKHR::ePostMultiplied,
        vk::CompositeAlphaFlagBitsKHR::eInherit,
    };
    for (auto candidate : kCompositeAlphaPrefs) {
        if (capabilities.supportedCompositeAlpha & candidate) {
            compositeAlpha = candidate;
            break;
        }
    }
    createInfo.setCompositeAlpha(compositeAlpha);
    createInfo.setPresentMode(presentMode);
    createInfo.setClipped(VK_TRUE);
    createInfo.setOldSwapchain(oldSwapchain);

    vk::Result result = device.createSwapchainKHR(&createInfo, nullptr, &m_swapchain);
    if (result != vk::Result::eSuccess) {
        (void)context.checkDeviceLost(result, "VulkanSwapchain::createSwapchainKHR");
        SPDLOG_ERROR("VulkanSwapchain: createSwapchainKHR failed: {}", vk::to_string(result));
        return false;
    }

    // Retrieve swapchain images
    try {
        m_images = device.getSwapchainImagesKHR(m_swapchain);
    } catch (const vk::SystemError& e) {
        SPDLOG_ERROR("VulkanSwapchain: getSwapchainImagesKHR failed: {}", e.what());
        cleanup(context);
        return false;
    }

    uint32_t actualCount = static_cast<uint32_t>(m_images.size());
    m_minImageCount = std::max(2u, std::min(capabilities.minImageCount, actualCount));
    if (actualCount < m_minImageCount) {
        m_minImageCount = actualCount;
    }

    if (!createImageViews(context)) {
        cleanup(context);
        return false;
    }

    if (!createDepthBuffer(context)) {
        cleanup(context);
        return false;
    }

    if (!createRenderPass(context)) {
        cleanup(context);
        return false;
    }

    if (!createFramebuffers(context)) {
        cleanup(context);
        return false;
    }

    m_initialized = true;
    return true;
}

bool VulkanSwapchain::createImageViews(VulkanContext& context) {
    vk::Device device = context.getDevice();

    m_imageViews.assign(m_images.size(), vk::ImageView());
    for (size_t i = 0; i < m_images.size(); ++i) {
        vk::ImageViewCreateInfo createInfo{};
        createInfo.setImage(m_images[i]);
        createInfo.setViewType(vk::ImageViewType::e2D);
        createInfo.setFormat(m_imageFormat);
        createInfo.setComponents(vk::ComponentMapping());
        createInfo.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});

        vk::Result result = device.createImageView(&createInfo, nullptr, &m_imageViews[i]);
        if (result != vk::Result::eSuccess) {
            SPDLOG_ERROR("VulkanSwapchain: Failed to create swapchain image view {}: {}", i, vk::to_string(result));
            return false;
        }
    }
    return true;
}

vk::Format VulkanSwapchain::chooseDepthFormat(vk::PhysicalDevice physicalDevice, bool& outSupportsSampled) const {
    const std::array<vk::Format, 3> candidates = {vk::Format::eD32Sfloat, vk::Format::eD32SfloatS8Uint,
                                                  vk::Format::eD24UnormS8Uint};

    const vk::FormatFeatureFlags idealFeatures =
        vk::FormatFeatureFlagBits::eDepthStencilAttachment | vk::FormatFeatureFlagBits::eSampledImage;

    // First pass: find depth format supporting both attachment and sampled usage (Hi-Z ready)
    for (vk::Format candidate : candidates) {
        vk::FormatProperties props = physicalDevice.getFormatProperties(candidate);
        if ((props.optimalTilingFeatures & idealFeatures) == idealFeatures) {
            outSupportsSampled = true;
            return candidate;
        }
    }

    // Second pass: depth attachment only fallback
    for (vk::Format candidate : candidates) {
        vk::FormatProperties props = physicalDevice.getFormatProperties(candidate);
        if ((props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment) ==
            vk::FormatFeatureFlagBits::eDepthStencilAttachment) {
            outSupportsSampled = false;
            return candidate;
        }
    }

    outSupportsSampled = false;
    return vk::Format::eUndefined;
}

bool VulkanSwapchain::createDepthBuffer(VulkanContext& context) {
    vk::Device device = context.getDevice();
    vk::PhysicalDevice physicalDevice = context.getPhysicalDevice();
    VmaAllocator allocator = context.getVmaAllocator();

    if (allocator == VK_NULL_HANDLE) {
        SPDLOG_ERROR("VulkanSwapchain: VMA allocator is null");
        return false;
    }

    bool supportsSampled = false;
    m_depthFormat = chooseDepthFormat(physicalDevice, supportsSampled);
    if (m_depthFormat == vk::Format::eUndefined) {
        SPDLOG_ERROR("VulkanSwapchain: No supported depth format found");
        return false;
    }

    vk::ImageUsageFlags depthUsage = vk::ImageUsageFlagBits::eDepthStencilAttachment;
    if (supportsSampled) {
        depthUsage |= vk::ImageUsageFlagBits::eSampled;
    }

    vk::ImageCreateInfo imageInfo{};
    imageInfo.setImageType(vk::ImageType::e2D);
    imageInfo.setExtent(vk::Extent3D{m_extent.width, m_extent.height, 1u});
    imageInfo.setMipLevels(1u);
    imageInfo.setArrayLayers(1u);
    imageInfo.setFormat(m_depthFormat);
    imageInfo.setTiling(vk::ImageTiling::eOptimal);
    imageInfo.setInitialLayout(vk::ImageLayout::eUndefined);
    imageInfo.setUsage(depthUsage);
    imageInfo.setSamples(vk::SampleCountFlagBits::e1);
    imageInfo.setSharingMode(vk::SharingMode::eExclusive);
    const VkImageCreateInfo rawImageInfo = static_cast<VkImageCreateInfo>(imageInfo);

    VmaAllocationCreateInfo allocCreateInfo{};
    allocCreateInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocCreateInfo.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;

    VkImage rawDepthImage = VK_NULL_HANDLE;
    VkResult vmaRes =
        vmaCreateImage(allocator, &rawImageInfo, &allocCreateInfo, &rawDepthImage, &m_depthAllocation, nullptr);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("VulkanSwapchain: vmaCreateImage failed for depth buffer: {}", static_cast<int>(vmaRes));
        return false;
    }
    m_depthImage = vk::Image(rawDepthImage);

    // Create depth image view (depth aspect only for Hi-Z sampling compatibility)
    vk::ImageViewCreateInfo viewInfo{};
    viewInfo.setImage(m_depthImage);
    viewInfo.setViewType(vk::ImageViewType::e2D);
    viewInfo.setFormat(m_depthFormat);
    viewInfo.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1});

    vk::Result result = device.createImageView(&viewInfo, nullptr, &m_depthImageView);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanSwapchain: Failed to create depth image view: {}", vk::to_string(result));
        return false;
    }

    return true;
}

bool VulkanSwapchain::createRenderPass(VulkanContext& context) {
    vk::Device device = context.getDevice();

    // Color attachment
    vk::AttachmentDescription colorAttachment{};
    colorAttachment.setFormat(m_imageFormat);
    colorAttachment.setSamples(vk::SampleCountFlagBits::e1);
    colorAttachment.setLoadOp(vk::AttachmentLoadOp::eClear);
    colorAttachment.setStoreOp(vk::AttachmentStoreOp::eStore);
    colorAttachment.setStencilLoadOp(vk::AttachmentLoadOp::eDontCare);
    colorAttachment.setStencilStoreOp(vk::AttachmentStoreOp::eDontCare);
    colorAttachment.setInitialLayout(vk::ImageLayout::eUndefined);
    colorAttachment.setFinalLayout(vk::ImageLayout::ePresentSrcKHR);

    // Depth attachment
    vk::AttachmentDescription depthAttachment{};
    depthAttachment.setFormat(m_depthFormat);
    depthAttachment.setSamples(vk::SampleCountFlagBits::e1);
    depthAttachment.setLoadOp(vk::AttachmentLoadOp::eClear);
    depthAttachment.setStoreOp(vk::AttachmentStoreOp::eStore);
    depthAttachment.setStencilLoadOp(vk::AttachmentLoadOp::eDontCare);
    depthAttachment.setStencilStoreOp(vk::AttachmentStoreOp::eDontCare);
    depthAttachment.setInitialLayout(vk::ImageLayout::eUndefined);
    depthAttachment.setFinalLayout(vk::ImageLayout::eDepthStencilAttachmentOptimal);

    vk::AttachmentReference colorRef{};
    colorRef.setAttachment(0);
    colorRef.setLayout(vk::ImageLayout::eColorAttachmentOptimal);

    vk::AttachmentReference depthRef{};
    depthRef.setAttachment(1);
    depthRef.setLayout(vk::ImageLayout::eDepthStencilAttachmentOptimal);

    vk::SubpassDescription subpass{};
    subpass.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics);
    subpass.setColorAttachmentCount(1);
    subpass.setPColorAttachments(&colorRef);
    subpass.setPDepthStencilAttachment(&depthRef);

    // Synchronize both color output and shared depth attachment across consecutive frames
    vk::SubpassDependency dependency{};
    dependency.setSrcSubpass(VK_SUBPASS_EXTERNAL);
    dependency.setDstSubpass(0);
    dependency.setSrcStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                               vk::PipelineStageFlagBits::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits::eLateFragmentTests);
    dependency.setSrcAccessMask(vk::AccessFlagBits::eDepthStencilAttachmentWrite);
    dependency.setDstStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                               vk::PipelineStageFlagBits::eEarlyFragmentTests |
                               vk::PipelineStageFlagBits::eLateFragmentTests);
    dependency.setDstAccessMask(vk::AccessFlagBits::eColorAttachmentWrite |
                                vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                vk::AccessFlagBits::eDepthStencilAttachmentWrite);

    std::array<vk::AttachmentDescription, 2> attachments = {colorAttachment, depthAttachment};
    vk::RenderPassCreateInfo createInfo{};
    createInfo.setAttachmentCount(static_cast<uint32_t>(attachments.size()));
    createInfo.setPAttachments(attachments.data());
    createInfo.setSubpassCount(1);
    createInfo.setPSubpasses(&subpass);
    createInfo.setDependencyCount(1);
    createInfo.setPDependencies(&dependency);

    vk::Result result = device.createRenderPass(&createInfo, nullptr, &m_renderPass);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("VulkanSwapchain: createRenderPass failed: {}", vk::to_string(result));
        return false;
    }

    return true;
}

bool VulkanSwapchain::createFramebuffers(VulkanContext& context) {
    vk::Device device = context.getDevice();
    m_framebuffers.assign(m_imageViews.size(), vk::Framebuffer());

    for (size_t i = 0; i < m_imageViews.size(); ++i) {
        std::array<vk::ImageView, 2> attachments = {m_imageViews[i], m_depthImageView};

        vk::FramebufferCreateInfo createInfo{};
        createInfo.setRenderPass(m_renderPass);
        createInfo.setAttachmentCount(static_cast<uint32_t>(attachments.size()));
        createInfo.setPAttachments(attachments.data());
        createInfo.setWidth(m_extent.width);
        createInfo.setHeight(m_extent.height);
        createInfo.setLayers(1);

        vk::Result result = device.createFramebuffer(&createInfo, nullptr, &m_framebuffers[i]);
        if (result != vk::Result::eSuccess) {
            SPDLOG_ERROR("VulkanSwapchain: Failed to create framebuffer {}: {}", i, vk::to_string(result));
            return false;
        }
    }
    return true;
}

void VulkanSwapchain::destroySwapchainResources(vk::Device device, VmaAllocator allocator,
                                                bool destroySwapchainHandle) {
    if (device) {
        for (auto& fb : m_framebuffers) {
            if (fb) {
                device.destroyFramebuffer(fb);
            }
        }
        for (auto& iv : m_imageViews) {
            if (iv) {
                device.destroyImageView(iv);
            }
        }

        if (m_depthImageView) {
            device.destroyImageView(m_depthImageView);
        }

        if (m_depthImage) {
            if (allocator != VK_NULL_HANDLE && m_depthAllocation != VK_NULL_HANDLE) {
                vmaDestroyImage(allocator, static_cast<VkImage>(m_depthImage), m_depthAllocation);
            } else {
                device.destroyImage(m_depthImage);
            }
        }

        if (m_renderPass) {
            device.destroyRenderPass(m_renderPass);
        }

        if (destroySwapchainHandle && m_swapchain) {
            device.destroySwapchainKHR(m_swapchain);
        }
    }

    m_framebuffers.clear();
    m_imageViews.clear();
    m_images.clear();
    m_depthImageView = vk::ImageView();
    m_depthImage = vk::Image();
    m_depthAllocation = VK_NULL_HANDLE;
    m_renderPass = vk::RenderPass();
    if (destroySwapchainHandle) {
        m_swapchain = vk::SwapchainKHR();
    }
    m_extent = vk::Extent2D{0, 0};
    m_imageFormat = vk::Format::eUndefined;
    m_depthFormat = vk::Format::eUndefined;
    m_minImageCount = 0;
    m_initialized = false;
}

void VulkanSwapchain::cleanup(VulkanContext& context) {
    vk::Device device = context.getDevice() ? context.getDevice() : m_device;
    VmaAllocator allocator = context.getVmaAllocator() != VK_NULL_HANDLE ? context.getVmaAllocator() : m_allocator;

    destroySwapchainResources(device, allocator, true);
    m_device = vk::Device();
    m_allocator = VK_NULL_HANDLE;
}

vk::Result VulkanSwapchain::acquireNextImage(VulkanContext& context, vk::Semaphore signalSemaphore,
                                             uint32_t& outImageIndex, uint64_t timeout) const {
    if (context.isDeviceLost()) {
        return vk::Result::eErrorDeviceLost;
    }
    if (!m_initialized || !m_swapchain || !context.getDevice()) {
        return vk::Result::eErrorInitializationFailed;
    }

    const VkResult rawRes =
        vkAcquireNextImageKHR(static_cast<VkDevice>(context.getDevice()), static_cast<VkSwapchainKHR>(m_swapchain),
                              timeout, static_cast<VkSemaphore>(signalSemaphore), VK_NULL_HANDLE, &outImageIndex);
    (void)context.checkDeviceLost(rawRes, "VulkanSwapchain::acquireNextImage");
    return static_cast<vk::Result>(rawRes);
}

} // namespace usd_vk
