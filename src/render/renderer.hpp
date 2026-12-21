#pragma once

#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>
#include <cstdint>
#include <memory>
#include <vector>

#include "vulkan_buffer.hpp"
#include "vulkan_pipeline.hpp"

class VulkanContext;
class Scene;
class Shader;
class Camera;

namespace usd_vk {
    class ImGuiRenderer;
}

/**
 * @brief Main Vulkan renderer for USD Vulkan Engine
 *
 * Manages per-frame synchronization, VMA-backed scene mesh buffers, per-frame uniform buffers,
 * dynamic-state graphics pipelines, swapchain recreation on resize, and ImGui overlay composition.
 */
class Renderer {
public:
    Renderer();
    ~Renderer();

    // Non-copyable
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Movable
    Renderer(Renderer&& other) noexcept;
    Renderer& operator=(Renderer&& other) noexcept;

    bool initialize(VulkanContext& context);
    void cleanup(VulkanContext& context);

    void setScene(const Scene* scene);
    void setCamera(const Camera* camera);
    void setImGuiRenderer(usd_vk::ImGuiRenderer* imguiRenderer);

    void setWireframeMode(bool enabled);
    bool isWireframeMode() const { return m_wireframeMode; }

    void notifyFramebufferResized(uint32_t width, uint32_t height);

    void render(VulkanContext& context, float time = 0.0f);

    uint32_t getCurrentFrame() const { return m_currentFrame; }
    bool isInitialized() const { return m_initialized; }

private:
    static constexpr uint32_t MAX_FRAMES_IN_FLIGHT = 2;

    // Per-frame UBO at descriptor set 0, binding 0 (std140)
    struct FrameUniforms {
        alignas(16) glm::mat4 view{1.0f};
        alignas(16) glm::mat4 proj{1.0f};
        alignas(16) glm::vec4 cameraPosTime{0.0f, 0.0f, 5.0f, 0.0f};
    };
    static_assert(sizeof(FrameUniforms) == 144, "FrameUniforms must match std140 layout");

    // Per-draw push constants (64 bytes <= 128-byte Vulkan minimum guarantee)
    struct DrawPushConstants {
        alignas(16) glm::mat4 model{1.0f};
    };
    static_assert(sizeof(DrawPushConstants) == 64, "DrawPushConstants must be 64 bytes");

    struct MeshBuffers {
        VertexBuffer vertexBuffer;
        IndexBuffer indexBuffer;
        bool valid = false;
    };

    bool createDescriptorResources(VulkanContext& context);
    bool createCommandBuffers(VulkanContext& context);
    bool createSyncObjects(VulkanContext& context);
    bool createSwapchainSyncObjects(VulkanContext& context);
    void destroySwapchainSyncObjects(vk::Device device);
    bool createPipeline(VulkanContext& context);
    bool recreateSwapchain(VulkanContext& context);

    void updateFrameUniforms(VulkanContext& context, uint32_t frameIndex, float time);
    bool createMeshBuffers(VulkanContext& context, const Scene* scene);
    void destroyMeshBuffers(VulkanContext& context);

    // Swapchain-borrowed handles
    vk::RenderPass m_renderPass;
    std::vector<vk::Framebuffer> m_framebuffers;

    // Per-frame command buffers (MAX_FRAMES_IN_FLIGHT)
    std::vector<vk::CommandBuffer> m_commandBuffers;

    // Frame synchronization
    std::vector<vk::Semaphore> m_imageAvailable;   // size: MAX_FRAMES_IN_FLIGHT
    std::vector<vk::Fence> m_inFlightFences;       // size: MAX_FRAMES_IN_FLIGHT
    std::vector<vk::Semaphore> m_renderFinished;   // size: swapchain image count (eliminates VUID-00067)
    std::vector<vk::Fence> m_imagesInFlight;       // size: swapchain image count

    // Per-frame UBO & descriptor sets (set 0, binding 0)
    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::DescriptorPool m_descriptorPool;
    std::vector<vk::DescriptorSet> m_descriptorSets;
    std::vector<UniformBuffer> m_frameUniformBuffers;

    // Pipelines and shaders
    std::unique_ptr<Shader> m_vertexShader;
    std::unique_ptr<Shader> m_fragmentShader;
    std::unique_ptr<VulkanPipeline> m_pipeline;
    std::unique_ptr<VulkanPipeline> m_wireframePipeline;
    PipelineConfig m_fillPipelineConfig{};
    PipelineConfig m_wireframePipelineConfig{};

    // VMA-backed scene geometry buffers
    std::vector<MeshBuffers> m_meshBuffers;

    // Non-owning references
    const Scene* m_scene = nullptr;
    const Camera* m_camera = nullptr;
    usd_vk::ImGuiRenderer* m_imguiRenderer = nullptr;

    uint32_t m_currentFrame = 0;
    uint32_t m_pendingWidth = 0;
    uint32_t m_pendingHeight = 0;
    bool m_initialized = false;
    bool m_sceneDirty = false;
    bool m_framebufferResized = false;
    bool m_wireframeMode = false;
};
