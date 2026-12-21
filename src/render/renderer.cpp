#include "renderer.hpp"
#include "vulkan_context.hpp"
#include "vulkan_swapchain.hpp"
#include "vulkan_pipeline.hpp"
#include "shader.hpp"
#include "scene/scene.hpp"
#include "camera/camera.hpp"
#include "ui/imgui_renderer.hpp"

#include <GLFW/glfw3.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <spdlog/spdlog.h>

#include <array>
#include <cstddef>
#include <utility>

namespace {

struct Vertex {
    glm::vec3 pos;
    glm::vec3 color;
    glm::vec3 normal;

    static vk::VertexInputBindingDescription getBindingDescription() {
        return vk::VertexInputBindingDescription(0, sizeof(Vertex), vk::VertexInputRate::eVertex);
    }

    static std::array<vk::VertexInputAttributeDescription, 3> getAttributeDescriptions() {
        std::array<vk::VertexInputAttributeDescription, 3> attributes{};

        // Position (location 0)
        attributes[0].setBinding(0);
        attributes[0].setLocation(0);
        attributes[0].setFormat(vk::Format::eR32G32B32Sfloat);
        attributes[0].setOffset(offsetof(Vertex, pos));

        // Color (location 1)
        attributes[1].setBinding(0);
        attributes[1].setLocation(1);
        attributes[1].setFormat(vk::Format::eR32G32B32Sfloat);
        attributes[1].setOffset(offsetof(Vertex, color));

        // Normal (location 2)
        attributes[2].setBinding(0);
        attributes[2].setLocation(2);
        attributes[2].setFormat(vk::Format::eR32G32B32Sfloat);
        attributes[2].setOffset(offsetof(Vertex, normal));

        return attributes;
    }
};

} // namespace

Renderer::Renderer() = default;

Renderer::~Renderer() = default;

Renderer::Renderer(Renderer&& other) noexcept
    : m_renderPass(std::exchange(other.m_renderPass, vk::RenderPass()))
    , m_framebuffers(std::move(other.m_framebuffers))
    , m_commandBuffers(std::move(other.m_commandBuffers))
    , m_imageAvailable(std::move(other.m_imageAvailable))
    , m_inFlightFences(std::move(other.m_inFlightFences))
    , m_renderFinished(std::move(other.m_renderFinished))
    , m_imagesInFlight(std::move(other.m_imagesInFlight))
    , m_descriptorSetLayout(std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout()))
    , m_descriptorPool(std::exchange(other.m_descriptorPool, vk::DescriptorPool()))
    , m_descriptorSets(std::move(other.m_descriptorSets))
    , m_frameUniformBuffers(std::move(other.m_frameUniformBuffers))
    , m_vertexShader(std::move(other.m_vertexShader))
    , m_fragmentShader(std::move(other.m_fragmentShader))
    , m_pipeline(std::move(other.m_pipeline))
    , m_wireframePipeline(std::move(other.m_wireframePipeline))
    , m_fillPipelineConfig(std::move(other.m_fillPipelineConfig))
    , m_wireframePipelineConfig(std::move(other.m_wireframePipelineConfig))
    , m_meshBuffers(std::move(other.m_meshBuffers))
    , m_scene(std::exchange(other.m_scene, nullptr))
    , m_camera(std::exchange(other.m_camera, nullptr))
    , m_imguiRenderer(std::exchange(other.m_imguiRenderer, nullptr))
    , m_currentFrame(std::exchange(other.m_currentFrame, 0u))
    , m_pendingWidth(std::exchange(other.m_pendingWidth, 0u))
    , m_pendingHeight(std::exchange(other.m_pendingHeight, 0u))
    , m_initialized(std::exchange(other.m_initialized, false))
    , m_sceneDirty(std::exchange(other.m_sceneDirty, false))
    , m_framebufferResized(std::exchange(other.m_framebufferResized, false))
    , m_wireframeMode(std::exchange(other.m_wireframeMode, false))
{}

Renderer& Renderer::operator=(Renderer&& other) noexcept {
    if (this != &other) {
        m_renderPass = std::exchange(other.m_renderPass, vk::RenderPass());
        m_framebuffers = std::move(other.m_framebuffers);
        m_commandBuffers = std::move(other.m_commandBuffers);
        m_imageAvailable = std::move(other.m_imageAvailable);
        m_inFlightFences = std::move(other.m_inFlightFences);
        m_renderFinished = std::move(other.m_renderFinished);
        m_imagesInFlight = std::move(other.m_imagesInFlight);
        m_descriptorSetLayout = std::exchange(other.m_descriptorSetLayout, vk::DescriptorSetLayout());
        m_descriptorPool = std::exchange(other.m_descriptorPool, vk::DescriptorPool());
        m_descriptorSets = std::move(other.m_descriptorSets);
        m_frameUniformBuffers = std::move(other.m_frameUniformBuffers);
        m_vertexShader = std::move(other.m_vertexShader);
        m_fragmentShader = std::move(other.m_fragmentShader);
        m_pipeline = std::move(other.m_pipeline);
        m_wireframePipeline = std::move(other.m_wireframePipeline);
        m_fillPipelineConfig = std::move(other.m_fillPipelineConfig);
        m_wireframePipelineConfig = std::move(other.m_wireframePipelineConfig);
        m_meshBuffers = std::move(other.m_meshBuffers);
        m_scene = std::exchange(other.m_scene, nullptr);
        m_camera = std::exchange(other.m_camera, nullptr);
        m_imguiRenderer = std::exchange(other.m_imguiRenderer, nullptr);
        m_currentFrame = std::exchange(other.m_currentFrame, 0u);
        m_pendingWidth = std::exchange(other.m_pendingWidth, 0u);
        m_pendingHeight = std::exchange(other.m_pendingHeight, 0u);
        m_initialized = std::exchange(other.m_initialized, false);
        m_sceneDirty = std::exchange(other.m_sceneDirty, false);
        m_framebufferResized = std::exchange(other.m_framebufferResized, false);
        m_wireframeMode = std::exchange(other.m_wireframeMode, false);
    }
    return *this;
}

bool Renderer::initialize(VulkanContext& context) {
    if (m_initialized) {
        SPDLOG_WARN("Renderer: Already initialized");
        return true;
    }

    VulkanSwapchain& swapchain = context.getSwapchain();
    m_renderPass = swapchain.getRenderPass();
    m_framebuffers = swapchain.getFramebuffers();
    if (!m_renderPass || m_framebuffers.empty()) {
        SPDLOG_ERROR("Renderer: Swapchain render pass or framebuffers not ready");
        return false;
    }

    if (!createDescriptorResources(context)) {
        SPDLOG_ERROR("Renderer: Failed to create descriptor resources");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!createPipeline(context)) {
        SPDLOG_ERROR("Renderer: Failed to create graphics pipelines");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!createCommandBuffers(context)) {
        SPDLOG_ERROR("Renderer: Failed to create command buffers");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!createSyncObjects(context)) {
        SPDLOG_ERROR("Renderer: Failed to create synchronization objects");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    m_initialized = true;
    if (m_scene != nullptr) {
        m_sceneDirty = true;
    }
    SPDLOG_INFO("Renderer: Initialized ({} frames in flight, {} swapchain images)",
                MAX_FRAMES_IN_FLIGHT, swapchain.getImageCount());
    return true;
}

void Renderer::setScene(const Scene* scene) {
    m_scene = scene;
    m_sceneDirty = true;
}

void Renderer::setCamera(const Camera* camera) {
    m_camera = camera;
}

void Renderer::setImGuiRenderer(usd_vk::ImGuiRenderer* imguiRenderer) {
    m_imguiRenderer = imguiRenderer;
}

void Renderer::setWireframeMode(bool enabled) {
    m_wireframeMode = enabled;
}

void Renderer::notifyFramebufferResized(uint32_t width, uint32_t height) {
    m_pendingWidth = width;
    m_pendingHeight = height;
    m_framebufferResized = true;
}

void Renderer::render(VulkanContext& context, float time) {
    if (!m_initialized) {
        return;
    }

    vk::Device device = context.getDevice();
    VulkanSwapchain& swapchain = context.getSwapchain();

    // Handle explicit resize notification before acquiring an image
    if (m_framebufferResized || context.getFramebufferResized()) {
        if (!recreateSwapchain(context)) {
            return;
        }
    }

    // Rebuild VMA mesh buffers whenever the scene was changed or reloaded
    if (m_sceneDirty || (m_scene && m_meshBuffers.size() != m_scene->getMeshCount())) {
        context.waitIdle();
        if (m_scene) {
            createMeshBuffers(context, m_scene);
        } else {
            destroyMeshBuffers(context);
        }
        m_sceneDirty = false;
    }

    // Check GLSL shader hot-reload (rebuilds both fill and wireframe pipelines safely)
    bool shadersReloaded = false;
    if (m_vertexShader && m_vertexShader->checkForReload(context)) {
        shadersReloaded = true;
    }
    if (m_fragmentShader && m_fragmentShader->checkForReload(context)) {
        shadersReloaded = true;
    }
    if (shadersReloaded) {
        context.waitIdle();
        m_fillPipelineConfig.renderPass = m_renderPass;
        m_fillPipelineConfig.extent = swapchain.getExtent();
        if (m_pipeline) {
            m_pipeline->rebuildGraphicsPipeline(context, m_fillPipelineConfig);
        }
        if (m_wireframePipeline) {
            m_wireframePipelineConfig.renderPass = m_renderPass;
            m_wireframePipelineConfig.extent = swapchain.getExtent();
            m_wireframePipeline->rebuildGraphicsPipeline(context, m_wireframePipelineConfig);
        }
    }

    // Wait for the previous frame using this frame-in-flight slot
    vk::Result waitRes = device.waitForFences(1, &m_inFlightFences[m_currentFrame], VK_TRUE, UINT64_MAX);
    if (waitRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: waitForFences failed: {}", vk::to_string(waitRes));
        return;
    }

    // Acquire next swapchain image
    uint32_t imageIndex = 0;
    vk::Result acquireRes = swapchain.acquireNextImage(
        context, m_imageAvailable[m_currentFrame], imageIndex, UINT64_MAX
    );

    if (acquireRes == vk::Result::eErrorOutOfDateKHR) {
        recreateSwapchain(context);
        return;
    }
    if (acquireRes != vk::Result::eSuccess && acquireRes != vk::Result::eSuboptimalKHR) {
        SPDLOG_ERROR("Renderer: acquireNextImageKHR failed: {}", vk::to_string(acquireRes));
        return;
    }

    // If a prior frame-in-flight is still presenting/rendering into this swapchain image, wait for it
    if (imageIndex < m_imagesInFlight.size() && m_imagesInFlight[imageIndex]) {
        vk::Result imgWait = device.waitForFences(1, &m_imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX);
        if (imgWait != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: waitForFences (image-in-flight) failed: {}", vk::to_string(imgWait));
            return;
        }
    }
    if (imageIndex < m_imagesInFlight.size()) {
        m_imagesInFlight[imageIndex] = m_inFlightFences[m_currentFrame];
    }

    // Reset fence only after acquire succeeded (prevents deadlock on out-of-date early return)
    vk::Result resetRes = device.resetFences(1, &m_inFlightFences[m_currentFrame]);
    if (resetRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: resetFences failed: {}", vk::to_string(resetRes));
        return;
    }

    // Update per-frame uniform buffer (view, proj, cameraPos, time)
    updateFrameUniforms(context, m_currentFrame, time);

    // Record command buffer for this frame-in-flight
    vk::CommandBuffer cmd = m_commandBuffers[m_currentFrame];
    cmd.reset({});

    vk::CommandBufferBeginInfo beginInfo{};
    beginInfo.setFlags(vk::CommandBufferUsageFlagBits::eOneTimeSubmit);
    vk::Result beginRes = cmd.begin(&beginInfo);
    if (beginRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: commandBuffer.begin failed: {}", vk::to_string(beginRes));
        return;
    }

    vk::Extent2D extent = swapchain.getExtent();

    std::array<vk::ClearValue, 2> clearValues{};
    clearValues[0].color = vk::ClearColorValue(std::array<float, 4>{0.06f, 0.07f, 0.09f, 1.0f});
    clearValues[1].depthStencil = vk::ClearDepthStencilValue(1.0f, 0);

    vk::RenderPassBeginInfo renderPassInfo{};
    renderPassInfo.setRenderPass(m_renderPass);
    renderPassInfo.setFramebuffer(m_framebuffers[imageIndex]);
    renderPassInfo.setRenderArea(vk::Rect2D{{0, 0}, extent});
    renderPassInfo.setClearValueCount(static_cast<uint32_t>(clearValues.size()));
    renderPassInfo.setPClearValues(clearValues.data());

    cmd.beginRenderPass(renderPassInfo, vk::SubpassContents::eInline);

    // Select active graphics pipeline (fallback to solid fill if wireframe unsupported)
    VulkanPipeline* activePipeline =
        (m_wireframeMode && m_wireframePipeline && m_wireframePipeline->getPipeline())
            ? m_wireframePipeline.get()
            : m_pipeline.get();

    if (activePipeline && activePipeline->getPipeline()) {
        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, activePipeline->getPipeline());

        vk::Viewport viewport{};
        viewport.setX(0.0f);
        viewport.setY(0.0f);
        viewport.setWidth(static_cast<float>(extent.width));
        viewport.setHeight(static_cast<float>(extent.height));
        viewport.setMinDepth(0.0f);
        viewport.setMaxDepth(1.0f);

        vk::Rect2D scissor{};
        scissor.setOffset({0, 0});
        scissor.setExtent(extent);

        cmd.setViewport(0, 1, &viewport);
        cmd.setScissor(0, 1, &scissor);

        // Bind per-frame UBO descriptor set (set 0, binding 0)
        cmd.bindDescriptorSets(
            vk::PipelineBindPoint::eGraphics,
            activePipeline->getPipelineLayout(),
            0,
            1,
            &m_descriptorSets[m_currentFrame],
            0,
            nullptr
        );

        // Draw ALL valid meshes 0..N-1 in the scene
        if (m_scene && !m_meshBuffers.empty()) {
            const auto& meshes = m_scene->getMeshes();
            const size_t drawCount = std::min(m_meshBuffers.size(), meshes.size());

            for (size_t i = 0; i < drawCount; ++i) {
                const auto& meshBuf = m_meshBuffers[i];
                if (!meshBuf.valid || meshBuf.indexBuffer.getIndexCount() == 0) {
                    continue;
                }

                vk::Buffer vertexBuffers[] = {meshBuf.vertexBuffer.getBuffer()};
                vk::DeviceSize offsets[] = {0};
                cmd.bindVertexBuffers(0, 1, vertexBuffers, offsets);
                cmd.bindIndexBuffer(meshBuf.indexBuffer.getBuffer(), 0, vk::IndexType::eUint32);

                const auto& meshData = meshes[i];
                glm::mat4 translation = glm::translate(glm::mat4(1.0f), meshData.translation);
                glm::mat4 rotation = glm::mat4_cast(meshData.rotation);
                glm::mat4 scale = glm::scale(glm::mat4(1.0f), meshData.scale);

                DrawPushConstants push{};
                push.model = translation * rotation * scale;

                cmd.pushConstants(
                    activePipeline->getPipelineLayout(),
                    vk::ShaderStageFlagBits::eVertex,
                    0,
                    sizeof(DrawPushConstants),
                    &push
                );

                cmd.drawIndexed(meshBuf.indexBuffer.getIndexCount(), 1, 0, 0, 0);
            }
        }
    }

    // Record ImGui overlay inside the shared swapchain render pass
    if (m_imguiRenderer) {
        m_imguiRenderer->renderDrawData(cmd, nullptr);
    }

    cmd.endRenderPass();
    cmd.end();

    // Submit command buffer using per-swapchain-image renderFinished semaphore (eliminates VUID-00067)
    vk::Semaphore waitSemaphores[] = {m_imageAvailable[m_currentFrame]};
    vk::PipelineStageFlags waitStages[] = {vk::PipelineStageFlagBits::eColorAttachmentOutput};
    vk::Semaphore signalSemaphores[] = {m_renderFinished[imageIndex]};

    vk::SubmitInfo submitInfo{};
    submitInfo.setWaitSemaphoreCount(1);
    submitInfo.setPWaitSemaphores(waitSemaphores);
    submitInfo.setPWaitDstStageMask(waitStages);
    submitInfo.setCommandBufferCount(1);
    submitInfo.setPCommandBuffers(&cmd);
    submitInfo.setSignalSemaphoreCount(1);
    submitInfo.setPSignalSemaphores(signalSemaphores);

    vk::Result submitRes = context.getGraphicsQueue().submit(1, &submitInfo, m_inFlightFences[m_currentFrame]);
    if (submitRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: graphicsQueue.submit failed: {}", vk::to_string(submitRes));
        return;
    }

    // Present swapchain image
    vk::SwapchainKHR swapchainHandle = swapchain.getSwapchain();
    vk::PresentInfoKHR presentInfo{};
    presentInfo.setWaitSemaphoreCount(1);
    presentInfo.setPWaitSemaphores(signalSemaphores);
    presentInfo.setSwapchainCount(1);
    presentInfo.setPSwapchains(&swapchainHandle);
    presentInfo.setPImageIndices(&imageIndex);

    vk::Result presentRes = context.getPresentQueue().presentKHR(&presentInfo);
    if (presentRes == vk::Result::eErrorOutOfDateKHR ||
        presentRes == vk::Result::eSuboptimalKHR ||
        m_framebufferResized ||
        context.getFramebufferResized()) {
        recreateSwapchain(context);
    } else if (presentRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: presentKHR failed: {}", vk::to_string(presentRes));
    }

    m_currentFrame = (m_currentFrame + 1) % MAX_FRAMES_IN_FLIGHT;
}

void Renderer::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }

    vk::Device device = context.getDevice();
    context.waitIdle();

    // Destroy per-frame sync objects
    if (device) {
        for (auto& fence : m_inFlightFences) {
            if (fence) {
                device.destroyFence(fence);
            }
        }
        for (auto& sem : m_imageAvailable) {
            if (sem) {
                device.destroySemaphore(sem);
            }
        }
        destroySwapchainSyncObjects(device);

        // Free command buffers
        if (!m_commandBuffers.empty() && context.getCommandPool()) {
            device.freeCommandBuffers(
                context.getCommandPool(),
                static_cast<uint32_t>(m_commandBuffers.size()),
                m_commandBuffers.data()
            );
        }
    }

    m_inFlightFences.clear();
    m_imageAvailable.clear();
    m_commandBuffers.clear();

    // Destroy VMA-backed scene mesh buffers
    destroyMeshBuffers(context);

    // Destroy per-frame UBOs and descriptor pool/layout
    for (auto& ubo : m_frameUniformBuffers) {
        ubo.cleanup(context);
    }
    m_frameUniformBuffers.clear();
    m_descriptorSets.clear();

    if (device) {
        if (m_descriptorPool) {
            device.destroyDescriptorPool(m_descriptorPool);
        }
        if (m_descriptorSetLayout) {
            device.destroyDescriptorSetLayout(m_descriptorSetLayout);
        }
    }
    m_descriptorPool = vk::DescriptorPool();
    m_descriptorSetLayout = vk::DescriptorSetLayout();

    // Explicitly cleanup pipelines and shaders BEFORE resetting unique_ptrs
    if (m_pipeline) {
        m_pipeline->cleanup(context);
        m_pipeline.reset();
    }
    if (m_wireframePipeline) {
        m_wireframePipeline->cleanup(context);
        m_wireframePipeline.reset();
    }
    if (m_vertexShader) {
        m_vertexShader->cleanup(context);
        m_vertexShader.reset();
    }
    if (m_fragmentShader) {
        m_fragmentShader->cleanup(context);
        m_fragmentShader.reset();
    }

    // Borrowed swapchain handles
    m_framebuffers.clear();
    m_renderPass = vk::RenderPass();

    m_currentFrame = 0;
    m_pendingWidth = 0;
    m_pendingHeight = 0;
    m_sceneDirty = false;
    m_framebufferResized = false;
    m_initialized = false;
}

bool Renderer::createDescriptorResources(VulkanContext& context) {
    vk::Device device = context.getDevice();

    // Descriptor set 0, binding 0: per-frame Uniform Buffer (vertex + fragment stages)
    vk::DescriptorSetLayoutBinding uboBinding{};
    uboBinding.setBinding(0);
    uboBinding.setDescriptorType(vk::DescriptorType::eUniformBuffer);
    uboBinding.setDescriptorCount(1);
    uboBinding.setStageFlags(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment);

    vk::DescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.setBindingCount(1);
    layoutInfo.setPBindings(&uboBinding);

    vk::Result res = device.createDescriptorSetLayout(&layoutInfo, nullptr, &m_descriptorSetLayout);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: createDescriptorSetLayout failed: {}", vk::to_string(res));
        return false;
    }

    // Descriptor pool sized for MAX_FRAMES_IN_FLIGHT UBO sets
    vk::DescriptorPoolSize poolSize{};
    poolSize.setType(vk::DescriptorType::eUniformBuffer);
    poolSize.setDescriptorCount(MAX_FRAMES_IN_FLIGHT);

    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setPoolSizeCount(1);
    poolInfo.setPPoolSizes(&poolSize);
    poolInfo.setMaxSets(MAX_FRAMES_IN_FLIGHT);

    res = device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool);
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: createDescriptorPool failed: {}", vk::to_string(res));
        return false;
    }

    // Allocate per-frame descriptor sets
    std::vector<vk::DescriptorSetLayout> layouts(MAX_FRAMES_IN_FLIGHT, m_descriptorSetLayout);
    vk::DescriptorSetAllocateInfo allocInfo{};
    allocInfo.setDescriptorPool(m_descriptorPool);
    allocInfo.setDescriptorSetCount(MAX_FRAMES_IN_FLIGHT);
    allocInfo.setPSetLayouts(layouts.data());

    m_descriptorSets.resize(MAX_FRAMES_IN_FLIGHT);
    res = device.allocateDescriptorSets(&allocInfo, m_descriptorSets.data());
    if (res != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: allocateDescriptorSets failed: {}", vk::to_string(res));
        return false;
    }

    // Create persistently mapped VMA uniform buffers and bind them to descriptor sets
    m_frameUniformBuffers.resize(MAX_FRAMES_IN_FLIGHT);
    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        if (!m_frameUniformBuffers[i].create(context, sizeof(FrameUniforms))) {
            SPDLOG_ERROR("Renderer: Failed to create frame UniformBuffer {}", i);
            return false;
        }

        vk::DescriptorBufferInfo bufferInfo{};
        bufferInfo.setBuffer(m_frameUniformBuffers[i].getBuffer());
        bufferInfo.setOffset(0);
        bufferInfo.setRange(sizeof(FrameUniforms));

        vk::WriteDescriptorSet write{};
        write.setDstSet(m_descriptorSets[i]);
        write.setDstBinding(0);
        write.setDstArrayElement(0);
        write.setDescriptorType(vk::DescriptorType::eUniformBuffer);
        write.setDescriptorCount(1);
        write.setPBufferInfo(&bufferInfo);

        device.updateDescriptorSets(1, &write, 0, nullptr);
    }

    return true;
}

bool Renderer::createCommandBuffers(VulkanContext& context) {
    vk::Device device = context.getDevice();
    m_commandBuffers.resize(MAX_FRAMES_IN_FLIGHT);

    vk::CommandBufferAllocateInfo allocInfo{};
    allocInfo.setCommandPool(context.getCommandPool());
    allocInfo.setLevel(vk::CommandBufferLevel::ePrimary);
    allocInfo.setCommandBufferCount(MAX_FRAMES_IN_FLIGHT);

    vk::Result result = device.allocateCommandBuffers(&allocInfo, m_commandBuffers.data());
    if (result != vk::Result::eSuccess) {
        SPDLOG_ERROR("Renderer: allocateCommandBuffers failed: {}", vk::to_string(result));
        m_commandBuffers.clear();
        return false;
    }

    return true;
}

bool Renderer::createSwapchainSyncObjects(VulkanContext& context) {
    vk::Device device = context.getDevice();
    uint32_t imageCount = context.getSwapchain().getImageCount();
    if (imageCount == 0) {
        return false;
    }

    destroySwapchainSyncObjects(device);

    m_renderFinished.assign(imageCount, vk::Semaphore());
    m_imagesInFlight.assign(imageCount, vk::Fence());

    vk::SemaphoreCreateInfo semaphoreInfo{};
    for (uint32_t i = 0; i < imageCount; ++i) {
        vk::Result res = device.createSemaphore(&semaphoreInfo, nullptr, &m_renderFinished[i]);
        if (res != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: Failed to create renderFinished semaphore {}: {}",
                         i, vk::to_string(res));
            return false;
        }
    }
    return true;
}

void Renderer::destroySwapchainSyncObjects(vk::Device device) {
    if (device) {
        for (auto& sem : m_renderFinished) {
            if (sem) {
                device.destroySemaphore(sem);
            }
        }
    }
    m_renderFinished.clear();
    m_imagesInFlight.clear();
}

bool Renderer::createSyncObjects(VulkanContext& context) {
    vk::Device device = context.getDevice();

    m_imageAvailable.assign(MAX_FRAMES_IN_FLIGHT, vk::Semaphore());
    m_inFlightFences.assign(MAX_FRAMES_IN_FLIGHT, vk::Fence());

    vk::SemaphoreCreateInfo semaphoreInfo{};
    vk::FenceCreateInfo fenceInfo(vk::FenceCreateFlagBits::eSignaled);

    for (uint32_t i = 0; i < MAX_FRAMES_IN_FLIGHT; ++i) {
        vk::Result r1 = device.createSemaphore(&semaphoreInfo, nullptr, &m_imageAvailable[i]);
        vk::Result r2 = device.createFence(&fenceInfo, nullptr, &m_inFlightFences[i]);
        if (r1 != vk::Result::eSuccess || r2 != vk::Result::eSuccess) {
            SPDLOG_ERROR("Renderer: Failed to create frame sync objects");
            return false;
        }
    }

    return createSwapchainSyncObjects(context);
}

bool Renderer::createPipeline(VulkanContext& context) {
    m_vertexShader = std::make_unique<Shader>();
    m_fragmentShader = std::make_unique<Shader>();

    // Prefer live GLSL compilation (enables hot-reload); fallback to precompiled SPIR-V
    bool vertLoaded = m_vertexShader->loadFromGLSL(context, "src/shaders/basic.vert", Shader::Stage::Vertex);
    if (!vertLoaded) {
        vertLoaded = m_vertexShader->loadFromSPIRV(context, "shaders/basic.vert.spv", Shader::Stage::Vertex);
    }
    if (!vertLoaded) {
        SPDLOG_ERROR("Renderer: Failed to load vertex shader (GLSL and SPIR-V both failed)");
        return false;
    }

    bool fragLoaded = m_fragmentShader->loadFromGLSL(context, "src/shaders/basic.frag", Shader::Stage::Fragment);
    if (!fragLoaded) {
        fragLoaded = m_fragmentShader->loadFromSPIRV(context, "shaders/basic.frag.spv", Shader::Stage::Fragment);
    }
    if (!fragLoaded) {
        SPDLOG_ERROR("Renderer: Failed to load fragment shader (GLSL and SPIR-V both failed)");
        return false;
    }

    // 64-byte push constant range (mat4 model) + set 0 UBO descriptor layout
    vk::PushConstantRange pushConstantRange{};
    pushConstantRange.setStageFlags(vk::ShaderStageFlagBits::eVertex);
    pushConstantRange.setOffset(0);
    pushConstantRange.setSize(sizeof(DrawPushConstants));

    std::vector<vk::DescriptorSetLayout> setLayouts = {m_descriptorSetLayout};
    std::vector<vk::PushConstantRange> pushRanges = {pushConstantRange};

    // Fill pipeline
    m_pipeline = std::make_unique<VulkanPipeline>();
    if (!m_pipeline->attachVertexShader(context, *m_vertexShader) ||
        !m_pipeline->attachFragmentShader(context, *m_fragmentShader) ||
        !m_pipeline->createPipelineLayout(context, setLayouts, pushRanges)) {
        SPDLOG_ERROR("Renderer: Failed to configure fill pipeline layout");
        return false;
    }

    auto attribs = Vertex::getAttributeDescriptions();
    m_fillPipelineConfig = PipelineConfig{};
    m_fillPipelineConfig.renderPass = m_renderPass;
    m_fillPipelineConfig.extent = context.getSwapchain().getExtent();
    m_fillPipelineConfig.vertexBinding = Vertex::getBindingDescription();
    m_fillPipelineConfig.vertexAttributes.assign(attribs.begin(), attribs.end());
    m_fillPipelineConfig.polygonMode = vk::PolygonMode::eFill;

    if (!m_pipeline->createGraphicsPipeline(context, m_fillPipelineConfig)) {
        SPDLOG_ERROR("Renderer: Failed to create fill graphics pipeline");
        return false;
    }

    // Wireframe pipeline (created only when device supports fillModeNonSolid)
    if (context.supportsFillModeNonSolid()) {
        m_wireframePipeline = std::make_unique<VulkanPipeline>();
        if (!m_wireframePipeline->attachVertexShader(context, *m_vertexShader) ||
            !m_wireframePipeline->attachFragmentShader(context, *m_fragmentShader) ||
            !m_wireframePipeline->createPipelineLayout(context, setLayouts, pushRanges)) {
            SPDLOG_WARN("Renderer: Failed to configure wireframe pipeline layout");
            m_wireframePipeline->cleanup(context);
            m_wireframePipeline.reset();
        } else {
            m_wireframePipelineConfig = m_fillPipelineConfig;
            m_wireframePipelineConfig.polygonMode = vk::PolygonMode::eLine;
            if (!m_wireframePipeline->createGraphicsPipeline(context, m_wireframePipelineConfig)) {
                SPDLOG_WARN("Renderer: Failed to create wireframe graphics pipeline");
                m_wireframePipeline->cleanup(context);
                m_wireframePipeline.reset();
            }
        }
    } else {
        SPDLOG_INFO("Renderer: GPU lacks fillModeNonSolid; wireframe mode will fall back to fill");
    }

    return true;
}

bool Renderer::recreateSwapchain(VulkanContext& context) {
    uint32_t width = m_pendingWidth;
    uint32_t height = m_pendingHeight;

    if (GLFWwindow* window = context.getWindow()) {
        int fbW = 0;
        int fbH = 0;
        glfwGetFramebufferSize(window, &fbW, &fbH);
        width = static_cast<uint32_t>(std::max(0, fbW));
        height = static_cast<uint32_t>(std::max(0, fbH));
    }

    // Minimized window — defer recreation until restored
    if (width == 0 || height == 0) {
        return false;
    }

    context.waitIdle();

    VulkanSwapchain& swapchain = context.getSwapchain();
    if (!swapchain.recreate(context, width, height)) {
        SPDLOG_ERROR("Renderer: Swapchain recreation failed ({}x{})", width, height);
        return false;
    }

    m_renderPass = swapchain.getRenderPass();
    m_framebuffers = swapchain.getFramebuffers();

    if (!createSwapchainSyncObjects(context)) {
        SPDLOG_ERROR("Renderer: Failed to recreate swapchain sync objects");
        return false;
    }

    // Rebuild pipelines against the newly created render pass
    m_fillPipelineConfig.renderPass = m_renderPass;
    m_fillPipelineConfig.extent = swapchain.getExtent();
    if (m_pipeline && !m_pipeline->rebuildGraphicsPipeline(context, m_fillPipelineConfig)) {
        SPDLOG_ERROR("Renderer: Failed to rebuild fill pipeline after swapchain recreation");
        return false;
    }

    if (m_wireframePipeline) {
        m_wireframePipelineConfig.renderPass = m_renderPass;
        m_wireframePipelineConfig.extent = swapchain.getExtent();
        if (!m_wireframePipeline->rebuildGraphicsPipeline(context, m_wireframePipelineConfig)) {
            SPDLOG_WARN("Renderer: Failed to rebuild wireframe pipeline after swapchain recreation");
        }
    }

    if (m_imguiRenderer) {
        m_imguiRenderer->onSwapchainRecreated(
            m_renderPass,
            swapchain.getMinImageCount(),
            swapchain.getImageCount()
        );
    }

    m_framebufferResized = false;
    context.setFramebufferResized(false);
    SPDLOG_INFO("Renderer: Recreated swapchain ({}x{}, {} images)",
                swapchain.getExtent().width, swapchain.getExtent().height, swapchain.getImageCount());
    return true;
}

void Renderer::updateFrameUniforms(VulkanContext& context, uint32_t frameIndex, float time) {
    FrameUniforms ubo{};

    vk::Extent2D extent = context.getSwapchain().getExtent();
    float aspect = (extent.height > 0)
                       ? static_cast<float>(extent.width) / static_cast<float>(extent.height)
                       : 1.0f;

    glm::vec3 cameraPos{2.0f, 2.0f, 2.0f};
    if (m_camera) {
        ubo.view = m_camera->getViewMatrix();
        // Camera::getProjectionMatrix() already applies Vulkan Y-flip + [0,1] depth
        ubo.proj = m_camera->getProjectionMatrix(aspect);
        cameraPos = m_camera->getPosition();
    } else {
        ubo.view = glm::lookAt(
            cameraPos,
            glm::vec3(0.0f, 0.0f, 0.0f),
            glm::vec3(0.0f, 1.0f, 0.0f)
        );
        ubo.proj = glm::perspective(glm::radians(45.0f), aspect, 0.1f, 1000.0f);
        ubo.proj[1][1] *= -1.0f;
    }

    ubo.cameraPosTime = glm::vec4(cameraPos, time);
    m_frameUniformBuffers[frameIndex].setData(context, &ubo, sizeof(FrameUniforms));
}

void Renderer::destroyMeshBuffers(VulkanContext& context) {
    for (auto& meshBuf : m_meshBuffers) {
        meshBuf.vertexBuffer.cleanup(context);
        meshBuf.indexBuffer.cleanup(context);
        meshBuf.valid = false;
    }
    m_meshBuffers.clear();
}

bool Renderer::createMeshBuffers(VulkanContext& context, const Scene* scene) {
    destroyMeshBuffers(context);

    if (!scene || scene->getMeshes().empty()) {
        return true;
    }

    const auto& meshes = scene->getMeshes();
    m_meshBuffers.resize(meshes.size());

    for (size_t meshIdx = 0; meshIdx < meshes.size(); ++meshIdx) {
        const auto& meshData = meshes[meshIdx];
        if (meshData.vertices.empty() || meshData.indices.empty()) {
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        std::vector<Vertex> vertices;
        vertices.reserve(meshData.vertices.size());

        for (size_t i = 0; i < meshData.vertices.size(); ++i) {
            Vertex v{};
            v.pos = meshData.vertices[i];
            v.color = (i < meshData.colors.size()) ? meshData.colors[i] : meshData.baseColor;
            v.normal = (i < meshData.normals.size()) ? meshData.normals[i] : glm::vec3(0.0f, 1.0f, 0.0f);
            vertices.push_back(v);
        }

        const vk::DeviceSize vertexSize = sizeof(Vertex) * vertices.size();
        const vk::DeviceSize indexSize = sizeof(uint32_t) * meshData.indices.size();

        if (!m_meshBuffers[meshIdx].vertexBuffer.create(context, vertices.data(), vertexSize)) {
            SPDLOG_ERROR("Renderer: Failed to create VertexBuffer for mesh {}", meshIdx);
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        if (!m_meshBuffers[meshIdx].indexBuffer.create(
                context, meshData.indices.data(), indexSize,
                static_cast<uint32_t>(meshData.indices.size()))) {
            SPDLOG_ERROR("Renderer: Failed to create IndexBuffer for mesh {}", meshIdx);
            m_meshBuffers[meshIdx].vertexBuffer.cleanup(context);
            m_meshBuffers[meshIdx].valid = false;
            continue;
        }

        m_meshBuffers[meshIdx].valid = true;
    }

    return true;
}
