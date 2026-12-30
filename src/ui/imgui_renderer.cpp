#include "imgui_renderer.hpp"

#include "imgui.h"
#include "imgui_impl_vulkan.h"

#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <atomic>

namespace usd_vk {

namespace {

// Lightweight atomic device-lost latch for ImGui's C callback (avoids dangling static context pointers)
std::atomic<bool> g_imguiDeviceLost{false};

void checkImGuiVkResult(VkResult err) {
    if (err != VK_SUCCESS) {
        if (err == VK_ERROR_DEVICE_LOST) {
            g_imguiDeviceLost.store(true, std::memory_order_release);
        }
        SPDLOG_ERROR("ImGui Vulkan error: {}", static_cast<int>(err));
    }
}

} // namespace

void ImGuiRenderer::propagateDeviceLost() {
    if (g_imguiDeviceLost.exchange(false, std::memory_order_acq_rel) && m_context != nullptr) {
        m_context->markDeviceLost("ImGuiRenderer");
    }
}

ImGuiRenderer::ImGuiRenderer() = default;

ImGuiRenderer::~ImGuiRenderer() {
    shutdown();
}

bool ImGuiRenderer::initVulkanBackend() {
    // Dear ImGui v1.93.1 Vulkan initialization using PipelineInfoMain
    ImGui_ImplVulkan_InitInfo initInfo{};
    initInfo.ApiVersion = m_apiVersion;
    initInfo.Instance = static_cast<VkInstance>(m_instance);
    initInfo.PhysicalDevice = static_cast<VkPhysicalDevice>(m_physicalDevice);
    initInfo.Device = static_cast<VkDevice>(m_device);
    initInfo.QueueFamily = m_queueFamily;
    initInfo.Queue = static_cast<VkQueue>(m_queue);
    initInfo.DescriptorPool = static_cast<VkDescriptorPool>(m_descriptorPool);
    initInfo.MinImageCount = m_minImageCount;
    initInfo.ImageCount = m_imageCount;
    initInfo.PipelineInfoMain.RenderPass = static_cast<VkRenderPass>(m_renderPass);
    initInfo.PipelineInfoMain.Subpass = m_subpass;
    initInfo.PipelineInfoMain.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    initInfo.CheckVkResultFn = checkImGuiVkResult;

    return ImGui_ImplVulkan_Init(&initInfo);
}

bool ImGuiRenderer::initialize(VulkanContext& context, vk::RenderPass renderPass, uint32_t minImageCount,
                               uint32_t imageCount, uint32_t subpass) {
    if (m_initialized) {
        SPDLOG_WARN("ImGuiRenderer already initialized");
        return true;
    }

    if (ImGui::GetCurrentContext() == nullptr) {
        SPDLOG_ERROR("ImGuiRenderer::initialize requires an active Dear ImGui context");
        return false;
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

    g_imguiDeviceLost.store(false, std::memory_order_release);
    m_context = &context;
    m_apiVersion = context.getApiVersion();
    m_instance = instance;
    m_physicalDevice = physicalDevice;
    m_device = device;
    m_queueFamily = context.getGraphicsQueueFamilyIndex();
    m_queue = queue;
    m_renderPass = renderPass;
    m_minImageCount = std::max(minImageCount, 2u);
    m_imageCount = std::max(imageCount, m_minImageCount);
    m_subpass = subpass;

    if (!createDescriptorPool(m_device)) {
        SPDLOG_ERROR("Failed to create ImGui descriptor pool");
        m_context = nullptr;
        m_instance = vk::Instance{};
        m_physicalDevice = vk::PhysicalDevice{};
        m_device = vk::Device{};
        m_queue = vk::Queue{};
        m_renderPass = vk::RenderPass{};
        return false;
    }

    if (!initVulkanBackend()) {
        propagateDeviceLost();
        SPDLOG_ERROR("Failed to initialize ImGui Vulkan backend");
        destroyDescriptorPool();
        m_context = nullptr;
        m_instance = vk::Instance{};
        m_physicalDevice = vk::PhysicalDevice{};
        m_device = vk::Device{};
        m_queue = vk::Queue{};
        m_renderPass = vk::RenderPass{};
        return false;
    }
    propagateDeviceLost();

    m_initialized = true;
    SPDLOG_INFO("ImGuiRenderer initialized (API {}.{}.{}, images {}/{})", VK_API_VERSION_MAJOR(m_apiVersion),
                VK_API_VERSION_MINOR(m_apiVersion), VK_API_VERSION_PATCH(m_apiVersion), m_minImageCount, m_imageCount);
    return true;
}

void ImGuiRenderer::newFrame() {
    if (!m_initialized || ImGui::GetCurrentContext() == nullptr || (m_context && m_context->isDeviceLost())) {
        return;
    }

    ImGui_ImplVulkan_NewFrame();
    propagateDeviceLost();
}

void ImGuiRenderer::renderDrawData(vk::CommandBuffer cmdBuffer, ImDrawData* drawData) {
    if (!m_initialized || !cmdBuffer || ImGui::GetCurrentContext() == nullptr ||
        (m_context && m_context->isDeviceLost())) {
        return;
    }

    if (!drawData) {
        drawData = ImGui::GetDrawData();
    }

    if (drawData && drawData->DisplaySize.x > 0.0f && drawData->DisplaySize.y > 0.0f) {
        ImGui_ImplVulkan_RenderDrawData(drawData, static_cast<VkCommandBuffer>(cmdBuffer));
        propagateDeviceLost();
    }
}

void ImGuiRenderer::onSwapchainRecreated(vk::RenderPass renderPass, uint32_t minImageCount, uint32_t imageCount) {
    if (!m_initialized || ImGui::GetCurrentContext() == nullptr || (m_context && m_context->isDeviceLost())) {
        return;
    }

    const uint32_t clampedMin = std::max(minImageCount, 2u);
    const uint32_t clampedCount = std::max(imageCount, clampedMin);
    const vk::RenderPass targetRenderPass = renderPass ? renderPass : m_renderPass;

    // Dear ImGui's ImGui_ImplVulkan_SetMinImageCount() only updates MinImageCount and
    // leaves VulkanInitInfo.ImageCount (and MainWindowRenderBuffers.Count) untouched.
    // Re-initialize the Vulkan backend cleanly whenever ImageCount changes so buffer
    // ring size and MinImageCount <= ImageCount always stay synchronized.
    if (clampedCount != m_imageCount || clampedMin > m_imageCount) {
        if (m_context) {
            m_context->waitIdle();
        } else if (m_device) {
            static_cast<void>(vkDeviceWaitIdle(static_cast<VkDevice>(m_device)));
        }
        if (ImGui::GetIO().BackendRendererUserData != nullptr) {
            ImGui_ImplVulkan_Shutdown();
        }
        if (m_descriptorPool && m_device) {
            m_device.resetDescriptorPool(m_descriptorPool);
        }

        m_minImageCount = clampedMin;
        m_imageCount = clampedCount;
        m_renderPass = targetRenderPass;

        if (!initVulkanBackend()) {
            propagateDeviceLost();
            SPDLOG_ERROR(
                "ImGuiRenderer: Failed to re-initialize Vulkan backend after swapchain image count change ({}/{})",
                m_minImageCount, m_imageCount);
            m_initialized = false;
            return;
        }
        propagateDeviceLost();

        // Re-upload destroyed dynamic font/UI textures immediately so any ImDrawData
        // already constructed for the current frame holds valid VkDescriptorSet TexIDs.
        for (ImTextureData* tex : ImGui::GetPlatformIO().Textures) {
            if (tex && tex->Status == ImTextureStatus_Destroyed && !tex->WantDestroyNextFrame &&
                tex->Pixels != nullptr) {
                tex->SetStatus(ImTextureStatus_WantCreate);
                ImGui_ImplVulkan_UpdateTexture(tex);
                propagateDeviceLost();
            }
        }
        return;
    }

    if (clampedMin != m_minImageCount) {
        ImGui_ImplVulkan_SetMinImageCount(clampedMin);
        m_minImageCount = clampedMin;
    }

    if (renderPass) {
        if (m_context) {
            m_context->waitIdle();
        } else if (m_device) {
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
        propagateDeviceLost();
    }
}

void ImGuiRenderer::shutdown() {
    if (!m_initialized) {
        return;
    }

    if (m_context) {
        m_context->waitIdleForShutdown();
    } else if (m_device) {
        static_cast<void>(vkDeviceWaitIdle(static_cast<VkDevice>(m_device)));
    }

    if (ImGui::GetCurrentContext() != nullptr && ImGui::GetIO().BackendRendererUserData != nullptr) {
        ImGui_ImplVulkan_Shutdown();
    }
    destroyDescriptorPool();

    m_context = nullptr;
    m_renderPass = vk::RenderPass{};
    m_queue = vk::Queue{};
    m_device = vk::Device{};
    m_physicalDevice = vk::PhysicalDevice{};
    m_instance = vk::Instance{};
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
