#pragma once

#include <vulkan/vulkan.hpp>
#include <glm/glm.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "gi/gi_types.hpp"
#include "vulkan_buffer.hpp"
#include "vulkan_pipeline.hpp"

namespace usd_vk {

class VulkanContext;
class Scene;
class Shader;
class Camera;
class ImGuiRenderer;
class SceneGpuBridge;
class LumenGIPipeline;

/**
 * @brief Main Vulkan renderer for USD Vulkan Engine.
 *
 * Hosts the Phase 3C 6-pass Hybrid Hardware-RT Lumen-Style GI pipeline
 * (G-Buffer, Hi-Z, World-Space Surface Cache, Hybrid SSGI/SSR + RT Final Gather,
 * Spatiotemporal À-Trous Denoiser, and ACES/AgX Tonemapper) alongside a hardware
 * wireframe overlay fallback, dynamic swapchain recreation, and headless HDR/PNG capture.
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
    void setCamera(Camera* camera);
    void setImGuiRenderer(ImGuiRenderer* imguiRenderer);

    // Display & GI Controls
    void setWireframeMode(bool enabled);
    bool isWireframeMode() const { return m_wireframeMode; }

    void setGISettings(const usd_vk::LumenGISettings& settings);
    const usd_vk::LumenGISettings& getGISettings() const { return m_giSettings; }

    void setRenderMode(usd_vk::RenderMode mode);
    usd_vk::RenderMode getRenderMode() const { return m_giSettings.renderMode; }

    void setDebugView(usd_vk::DebugView view);
    usd_vk::DebugView getDebugView() const { return m_giSettings.debugView; }

    void setTonemapMode(usd_vk::TonemapMode mode);
    usd_vk::TonemapMode getTonemapMode() const { return m_giSettings.tonemapMode; }

    void setForceDisableRT(bool disable);
    bool isForceDisableRT() const { return m_giSettings.forceDisableRT; }
    bool isRayTracingActive() const;

    usd_vk::LumenGIStats getGIStats() const;
    void resetTemporalHistory();

    // Camera lens parameters (synced from authored UsdGeomCamera or default 45 deg)
    void setCameraLens(float fovYDegrees, float nearClip = 0.05f, float farClip = 500.0f);
    float getCameraFovY() const { return m_cameraFovY; }
    float getCameraNearClip() const { return m_cameraNearClip; }
    float getCameraFarClip() const { return m_cameraFarClip; }

    void notifyFramebufferResized(uint32_t width, uint32_t height);
    bool handleResize(VulkanContext& context);
    bool isMinimized() const { return m_minimized; }

    void render(VulkanContext& context, float time = 0.0f);

    // Headless / Automated Radiometric & Visual Capture (pre-ImGui)
    bool captureLinearHDR(VulkanContext& context,
                          uint32_t& outWidth,
                          uint32_t& outHeight,
                          std::vector<float>& outRgbaFloat) const;

    bool captureTonemappedRGBA8(VulkanContext& context,
                                uint32_t& outWidth,
                                uint32_t& outHeight,
                                std::vector<uint8_t>& outRgba8) const;

    bool saveScreenshotPNG(VulkanContext& context, const std::filesystem::path& outputPath) const;
    bool saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const;

    uint32_t getCurrentFrame() const { return m_currentFrame; }
    bool isInitialized() const { return m_initialized; }

private:
    static constexpr uint32_t MAX_FRAMES_IN_FLIGHT = 2;

    // Legacy wireframe per-frame UBO at descriptor set 0, binding 0 (std140)
    struct FrameUniforms {
        alignas(16) glm::mat4 view{1.0f};
        alignas(16) glm::mat4 proj{1.0f};
        alignas(16) glm::vec4 cameraPosTime{0.0f, 0.0f, 5.0f, 0.0f};
    };
    static_assert(sizeof(FrameUniforms) == 144, "FrameUniforms must match std140 layout");

    // Per-draw push constants for wireframe pipeline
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
    usd_vk::GpuFrameUniforms buildGIFrameUniforms(vk::Extent2D extent, float time);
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
    std::vector<vk::Semaphore> m_renderFinished;   // size: swapchain image count
    std::vector<vk::Fence> m_imagesInFlight;       // size: swapchain image count

    // Legacy wireframe UBO & descriptor sets
    vk::DescriptorSetLayout m_descriptorSetLayout;
    vk::DescriptorPool m_descriptorPool;
    std::vector<vk::DescriptorSet> m_descriptorSets;
    std::vector<UniformBuffer> m_frameUniformBuffers;

    // Legacy fill/wireframe shaders & pipelines
    std::unique_ptr<Shader> m_vertexShader;
    std::unique_ptr<Shader> m_fragmentShader;
    std::unique_ptr<VulkanPipeline> m_pipeline;
    std::unique_ptr<VulkanPipeline> m_wireframePipeline;
    PipelineConfig m_fillPipelineConfig{};
    PipelineConfig m_wireframePipelineConfig{};

    // Legacy VMA-backed scene geometry buffers (built on demand for Wireframe mode)
    std::vector<MeshBuffers> m_meshBuffers;

    // Phase 3C Hybrid Hardware-RT Lumen GI subsystem
    std::unique_ptr<usd_vk::SceneGpuBridge> m_sceneBridge;
    std::unique_ptr<usd_vk::LumenGIPipeline> m_giPipeline;
    usd_vk::LumenGISettings m_giSettings{};
    usd_vk::RenderMode m_prevNonWireframeMode = usd_vk::RenderMode::LumenGI;

    // Temporal camera tracking for motion vectors & disocclusion reset
    glm::mat4 m_prevViewProj{1.0f};
    glm::vec3 m_prevCameraPos{0.0f};
    bool m_hasPrevViewProj = false;

    float m_cameraFovY = 45.0f;
    float m_cameraNearClip = 0.05f;
    float m_cameraFarClip = 500.0f;

    // Non-owning references
    const Scene* m_scene = nullptr;
    Camera* m_camera = nullptr;
    ImGuiRenderer* m_imguiRenderer = nullptr;

    uint32_t m_currentFrame = 0;
    uint32_t m_pendingWidth = 0;
    uint32_t m_pendingHeight = 0;
    bool m_initialized = false;
    bool m_sceneDirty = false;
    bool m_wireframeSceneDirty = false;
    bool m_rtModeDirty = false;
    bool m_descriptorsDirty = true;
    bool m_framebufferResized = false;
    bool m_minimized = false;
    bool m_wireframeMode = false;
};

} // namespace usd_vk
