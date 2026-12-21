#include "imgui_renderer.hpp"

#include "imgui.h"
#include "imgui_impl_vulkan.h"

#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>

namespace usd_vk {

ImGuiRenderer::ImGuiRenderer() = default;

ImGuiRenderer::~ImGuiRenderer() {
    shutdown();
}

bool ImGuiRenderer::initialize(VulkanContext& context,
                               vk::RenderPass renderPass,
                               uint32_t minImageCount,
                               uint32_t imageCount,
                               uint32_t subpass) {
    if (m_initialized) {
        SPDLOG_WARN("ImGuiRenderer already initialized");
        return true;
    }

    if (!renderPass) {
        SPDLOG_ERROR("ImGuiRenderer::initialize requires a valid vk::RenderPass");
        return false;
    }

    const vk::Instance instance = context.getInstance();
    const vk::PhysicalDevice physicalDevice = context.getPhysicalDevice();
    const vk::Device device = context.getDevice();
    const vk::Queue queue = context.getGraphicsQueue();

    if (!instance || !physicalDevice || !device || !queue) {
        SPDLOG_ERROR("ImGuiRenderer::initialize called with an uninitialized VulkanContext");
        return false;
    }

    m_device = device;
    m_renderPass = renderPass;
    m_minImageCount = std::max(minImageCount, 2u);
    m_imageCount = std::max(imageCount, m_minImageCount);
    m_subpass = subpass;

    if (!createDescriptorPool(m_device)) {
        SPDLOG_ERROR("Failed to create ImGui descriptor pool");
        m_device = vk::Device{};
        m_renderPass = vk::RenderPass{};
        return false;
    }

    // Dear ImGui v1.93.1 Vulkan initialization using PipelineInfoMain
    ImGui_ImplVulkan_InitInfo initInfo{};
    initInfo.ApiVersion = context.getApiVersion();
    initInfo.Instance = static_cast<VkInstance>(instance);
    initInfo.PhysicalDevice = static_cast<VkPhysicalDevice>(physicalDevice);
    initInfo.Device = static_cast<VkDevice>(m_device);
    initInfo.QueueFamily = context.getGraphicsQueueFamilyIndex();
    initInfo.Queue = static_cast<VkQueue>(queue);
    initInfo.DescriptorPool = static_cast<VkDescriptorPool>(m_descriptorPool);
    initInfo.MinImageCount = m_minImageCount;
    initInfo.ImageCount = m_imageCount;
    initInfo.PipelineInfoMain.RenderPass = static_cast<VkRenderPass>(m_renderPass);
    initInfo.PipelineInfoMain.Subpass = m_subpass;
    initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    initInfo.CheckVkResultFn = [](VkResult err) {
        if (err != VK_SUCCESS) {
            SPDLOG_ERROR("ImGui Vulkan error: {}", static_cast<int>(err));
        }
    };

    if (!ImGui_ImplVulkan_Init(&initInfo)) {
        SPDLOG_ERROR("Failed to initialize ImGui Vulkan backend");
        destroyDescriptorPool();
        m_device = vk::Device{};
        m_renderPass = vk::RenderPass{};
        return false;
    }

    m_initialized = true;
    SPDLOG_INFO("ImGuiRenderer initialized (API {}.{}.{}, images {}/{})",
                VK_API_VERSION_MAJOR(initInfo.ApiVersion),
                VK_API_VERSION_MINOR(initInfo.ApiVersion),
                VK_API_VERSION_PATCH(initInfo.ApiVersion),
                m_minImageCount,
                m_imageCount);
    return true;
}

void ImGuiRenderer::newFrame() {
    if (!m_initialized) {
        return;
    }

    ImGui_ImplVulkan_NewFrame();
}

void ImGuiRenderer::renderDrawData(vk::CommandBuffer cmdBuffer, ImDrawData* drawData) {
    if (!m_initialized || !cmdBuffer) {
        return;
    }

    if (!drawData) {
        drawData = ImGui::GetDrawData();
    }

    if (drawData && drawData->DisplaySize.x > 0.0f && drawData->DisplaySize.y > 0.0f) {
        ImGui_ImplVulkan_RenderDrawData(drawData, static_cast<VkCommandBuffer>(cmdBuffer));
    }
}

void ImGuiRenderer::onSwapchainRecreated(vk::RenderPass renderPass,
                                         uint32_t minImageCount,
                                         uint32_t imageCount) {
    if (!m_initialized) {
        return;
    }

    const uint32_t clampedMin = std::max(minImageCount, 2u);
    const uint32_t clampedCount = std::max(imageCount, clampedMin);

    if (clampedMin != m_minImageCount) {
        ImGui_ImplVulkan_SetMinImageCount(clampedMin);
        m_minImageCount = clampedMin;
    }
    m_imageCount = clampedCount;

    if (renderPass) {
        if (m_device) {
            static_cast<void>(vkDeviceWaitIdle(static_cast<VkDevice>(m_device)));
        }

        // Always rebuild the main ImGui pipeline on swapchain recreation because
        // Vulkan drivers may recycle the exact numeric VkRenderPass handle address.
        m_renderPass = renderPass;

        ImGui_ImplVulkan_PipelineInfo pipelineInfo{};
        pipelineInfo.RenderPass = static_cast<VkRenderPass>(m_renderPass);
        pipelineInfo.Subpass = m_subpass;
        pipelineInfo.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
        ImGui_ImplVulkan_CreateMainPipeline(&pipelineInfo);
    }
}

void ImGuiRenderer::shutdown() {
    if (!m_initialized) {
        return;
    }

    if (m_device) {
        static_cast<void>(vkDeviceWaitIdle(static_cast<VkDevice>(m_device)));
    }

    ImGui_ImplVulkan_Shutdown();
    destroyDescriptorPool();

    m_renderPass = vk::RenderPass{};
    m_device = vk::Device{};
    m_initialized = false;

    SPDLOG_INFO("ImGuiRenderer shutdown");
}

bool ImGuiRenderer::createDescriptorPool(vk::Device device) {
    // Dear ImGui v1.93.1 uses separate SAMPLED_IMAGE + SAMPLER descriptor sets;
    // also reserve COMBINED_IMAGE_SAMPLER for compatibility with any custom widgets.
    const std::array<vk::DescriptorPoolSize, 3> poolSizes = {
        vk::DescriptorPoolSize(vk::DescriptorType::eSampledImage, 128),
        vk::DescriptorPoolSize(vk::DescriptorType::eSampler, 16),
        vk::DescriptorPoolSize(vk::DescriptorType::eCombinedImageSampler, 128),
    };

    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.flags = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet;
    poolInfo.maxSets = 272;
    poolInfo.poolSizeCount = static_cast<uint32_t>(poolSizes.size());
    poolInfo.pPoolSizes = poolSizes.data();

    const vk::Result result = device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool);
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("Failed to create ImGui descriptor pool: {}", static_cast<int>(result));
        return false;
    }

    return true;
}

void ImGuiRenderer::destroyDescriptorPool() {
    if (m_descriptorPool && m_device) {
        m_device.destroyDescriptorPool(m_descriptorPool);
        m_descriptorPool = vk::DescriptorPool{};
    }
}

} // namespace usd_vk
