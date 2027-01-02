#pragma once

#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "gi/command_pool_ring.hpp"
#include "gi/gi_types.hpp"
#include "gi/gpu_culling.hpp"
#include "gi/gpu_profiler.hpp"
#include "gi/temporal_upscaler.hpp"
#include "scene/selection.hpp"
#include "texture_manager.hpp"
#include "vulkan_buffer.hpp"
#include "vulkan_pipeline.hpp"

namespace usd_vk {

class VulkanContext;
class Scene;
class Shader;
class Camera;
class SceneGpuBridge;
class LumenGIPipeline;

// ============================================================================
// GPU Viewport Selection & Picking Public Contracts
// ============================================================================

struct GpuPickRequest {
    float normU = 0.5f;
    float normV = 0.5f;
    SelectionOp op = SelectionOp::Replace;
    bool forceRaycast = false;
    bool skipTransparentGlass = false;
    std::vector<uint32_t> excludeSceneInstances;
    uint64_t userTag = 0;
};

struct GpuMarqueeRequest {
    float normU0 = 0.0f;
    float normV0 = 0.0f;
    float normU1 = 1.0f;
    float normV1 = 1.0f;
    SelectionOp op = SelectionOp::Replace;
    uint64_t userTag = 0;
};

struct GpuPickResult {
    bool hit = false;
    bool isMarquee = false;
    SelectionOp op = SelectionOp::Replace;
    uint32_t sceneInstanceIndex = UINT32_MAX;
    uint32_t triangleIndex = 0u;
    std::vector<uint32_t> marqueeSceneInstances;
    uint64_t userTag = 0;
};

/**
 * @brief 2028 zero-cost Async Vision Snapshot socket (#10 / #15).
 *
 * Allows future AI agent vision loops to request path-traced snapshots that wait for
 * minimum sample convergence / relative RMSE bounds without stalling interactive UI.
 */
struct VisionSnapshotRequest {
    struct ConvergenceCriteria {
        uint32_t minSamples = 16u;
        float maxRelativeRmse = 0.02f;
        uint32_t maxWaitMs = 5000u;
    };
    std::filesystem::path outputPath;
    ConvergenceCriteria convergence{};
};

using PickResultCallback = std::function<void(const GpuPickResult&)>;

/**
 * @brief Main Vulkan renderer for USD Vulkan Engine.
 *
 * Hosts the Hybrid Hardware-RT Lumen-Style GI pipeline plus Wave 2 GPU scalability:
 * GPU compute skinning + in-place BLAS refit, GPU frustum culling (`vkCmdDrawIndexedIndirectCount`),
 * live MaterialX procedural G-Buffer shader specialization, 3D volumetric raymarching,
 * temporal super-resolution upscaling (TAAU + RCAS), multi-threaded secondary command
 * recording, dedicated async compute timeline synchronization, GPU timestamp profiling,
 * and live GLSL shader hot-reload watching.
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

    using OverlayRenderCallback = std::function<void(vk::CommandBuffer)>;
    using SwapchainRecreatedCallback = std::function<void(vk::RenderPass, uint32_t, uint32_t)>;

    [[nodiscard]] bool initialize(VulkanContext& context);
    void cleanup(VulkanContext& context);

    void setScene(const Scene* scene);
    void setCamera(Camera* camera);
    void setOverlayRenderCallback(OverlayRenderCallback callback);
    void setSwapchainRecreatedCallback(SwapchainRecreatedCallback callback);

    // Viewport Selection Highlighting & Async / Sync GPU Picking
    void setSelection(const SelectionSet& selection);
    void setSelectionOutlineEnabled(bool enabled);
    bool isSelectionOutlineEnabled() const { return m_selectionOutlineEnabled; }
    void setPickResultCallback(PickResultCallback callback);
    void requestPointPick(const GpuPickRequest& request);
    void requestMarqueePick(const GpuMarqueeRequest& request);

    [[nodiscard]] GpuPickResult pickAtNormalizedSync(VulkanContext& context, float normU, float normV,
                                                     bool forceRaycast = false, bool skipTransparentGlass = false,
                                                     const std::vector<uint32_t>& excludeSceneInstances = {});

    [[nodiscard]] GpuPickResult pickMarqueeNormalizedSync(VulkanContext& context, float normU0, float normV0,
                                                          float normU1, float normV1);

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

    // Wave 2 GPU Subsystem Controls & Telemetry
    void setGpuSkinningEnabled(bool enabled);
    bool isGpuSkinningEnabled() const { return m_gpuSkinningEnabled; }
    void setPeriodicBlasRebuildInterval(uint32_t interval);

    void setGpuCullingEnabled(bool enabled);
    bool isGpuCullingEnabled() const;
    GpuCullStats getGpuCullStats() const;

    void setMaterialXLiveShadersEnabled(bool enabled);
    bool isMaterialXLiveShadersEnabled() const { return m_materialXLiveShadersEnabled; }

    void setVolumetricsEnabled(bool enabled);
    bool isVolumetricsEnabled() const { return m_volumetricsEnabled; }
    uint32_t getVolumeCount() const;

    void setUpscalerConfig(const UpscalerConfig& config);
    const UpscalerConfig& getUpscalerConfig() const { return m_upscalerConfig; }
    bool isUpscalerActive() const;
    UpscalerBackend getActiveUpscalerBackend() const;
    vk::Extent2D getInternalRenderExtent() const;

    void setMultithreadedRecording(bool enabled);
    bool isMultithreadedRecording() const { return m_multithreadedRecording; }
    uint32_t getRecorderWorkerCount() const;

    void setAsyncComputeEnabled(bool enabled);
    bool isAsyncComputeEnabled() const { return m_asyncComputeEnabled; }
    bool isUsingDedicatedComputeQueue() const;

    // Vulkan GPU Timestamp Profiler Telemetry
    const std::vector<GpuPassTiming>& getGpuPassTimings() const;
    double getTotalGpuMs() const;
    bool isGpuProfilerSupported() const;

    // VRAM Texture Residency & EXR Controls
    TextureResidencyStats getTextureResidencyStats() const;
    void setMaxTextureDimension(uint32_t maxDim);
    uint32_t getMaxTextureDimension() const { return m_maxTextureDimension; }
    void setTextureVramBudgetBytes(uint64_t bytes);
    uint64_t getTextureVramBudgetBytes() const { return m_textureVramBudgetBytes; }
    void setConvertExrAcesCgToLinearSrgb(bool enabled);
    bool getConvertExrAcesCgToLinearSrgb() const { return m_convertExrAcesCgToLinearSrgb; }

    // Live Shader Hot-Reload File Watcher
    void setShaderHotReloadEnabled(bool enabled);
    bool isShaderHotReloadEnabled() const { return m_shaderHotReloadEnabled; }
    void setShaderWatchDirectory(const std::filesystem::path& dir);
    bool pollShaderHotReload(VulkanContext& context, bool forceImmediate = false);
    uint32_t getShaderReloadCount() const { return m_shaderReloadCount; }
    const std::string& getLastShaderReloadStatus() const { return m_lastShaderReloadStatus; }

    usd_vk::LumenGIStats getGIStats() const;
    void resetTemporalHistory();
    void resetPathTracerAccumulation();
    void setAnimationPlaying(bool playing);
    void setPathDenoiserMode(usd_vk::PathDenoiserMode mode);
    void setPtMisTestMode(uint32_t misMode);

    [[nodiscard]] bool isLumenModeResourcesResident() const;
    [[nodiscard]] bool isHardwareSERReady() const;
    [[nodiscard]] bool isHardwareSERActive() const;
    [[nodiscard]] bool forceEnableSerRgenForTest(VulkanContext& context);
    [[nodiscard]] bool isPtConvergedIdle() const;
    [[nodiscard]] uint32_t getPtAccumulatedSamples() const;
    [[nodiscard]] uint64_t getPtDispatchCount() const;
    [[nodiscard]] vk::ImageView getActiveDepthView() const;

    // Headless / Automated Radiometric & Visual Capture (pre-ImGui)
    [[nodiscard]] bool capturePathTracerTierAFp32(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                                  std::vector<float>& outDirect, std::vector<float>& outIndirectDiff,
                                                  std::vector<float>& outIndirectSpec) const;

    // Camera lens parameters (synced from authored UsdGeomCamera or default 45 deg)
    void setCameraLens(float fovYDegrees, float nearClip = 0.05f, float farClip = 500.0f);
    float getCameraFovY() const { return m_cameraFovY; }
    float getCameraNearClip() const { return m_cameraNearClip; }
    float getCameraFarClip() const { return m_cameraFarClip; }

    void notifyFramebufferResized(uint32_t width, uint32_t height);
    bool handleResize(VulkanContext& context);
    bool isMinimized() const { return m_minimized; }

    bool render(VulkanContext& context, float time = 0.0f);

    // Headless / Automated Radiometric & Visual Capture (pre-ImGui)
    [[nodiscard]] bool captureLinearHDR(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                        std::vector<float>& outRgbaFloat) const;

    [[nodiscard]] bool captureTonemappedRGBA8(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                              std::vector<uint8_t>& outRgba8) const;

    [[nodiscard]] bool saveScreenshotPNG(VulkanContext& context, const std::filesystem::path& outputPath) const;
    [[nodiscard]] bool saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const;

    // Full-Window Composite Capture (Tonemap/Wireframe + Overlay, Vulkan §8.2 compatible)
    [[nodiscard]] bool captureCompositeRGBA8(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                             std::vector<uint8_t>& outRgba8);

    [[nodiscard]] bool saveCompositeScreenshotPNG(VulkanContext& context, const std::filesystem::path& outputPath);

    [[nodiscard]] uint32_t getCurrentFrame() const noexcept { return m_currentFrame; }
    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }

private:
    static constexpr uint32_t MAX_FRAMES_IN_FLIGHT = 2;

    // Legacy wireframe per-frame UBO at descriptor set 0, binding 0 (std140)
    struct FrameUniforms {
        alignas(16) glm::mat4 view{1.0f};
        alignas(16) glm::mat4 proj{1.0f};
        alignas(16) glm::vec4 cameraPosTime{0.0f, 0.0f, 5.0f, 0.0f};
    };
    static_assert(sizeof(FrameUniforms) == 144, "FrameUniforms must match std140 layout");

    // Per-draw push constants for wireframe pipeline (80 bytes <= 128-byte Vulkan minimum)
    struct DrawPushConstants {
        alignas(16) glm::mat4 model{1.0f};
        alignas(16) glm::vec4 highlightColor{0.0f, 0.0f, 0.0f, 0.0f};
    };
    static_assert(sizeof(DrawPushConstants) == 80, "DrawPushConstants must be 80 bytes");

    enum class InFlightPickKind : uint8_t { None = 0, PointGBuffer = 1, PointRay = 2, Marquee = 3 };

    struct InFlightPickSlot {
        InFlightPickKind kind = InFlightPickKind::None;
        SelectionOp op = SelectionOp::Replace;
        uint64_t userTag = 0;
        uint64_t mappingRevision = 0;
        uint32_t instanceCount = 0;
        uint32_t wordCount = 0;
    };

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
    usd_vk::GpuFrameUniforms buildGIFrameUniforms(vk::Extent2D renderExtent, vk::Extent2D displayExtent, float time,
                                                  glm::mat4& outUnjitteredViewProj);
    bool createMeshBuffers(VulkanContext& context, const Scene* scene);
    void destroyMeshBuffers(VulkanContext& context);
    void recordLegacyScenePass(vk::CommandBuffer cmd, vk::Extent2D extent, uint32_t frameSlot) const;
    void syncSelectionMask(VulkanContext& context);
    void collectCompletedPickSlot(VulkanContext& context, uint32_t slot);
    void computeUnjitteredCameraRay(vk::Extent2D displayExtent, float normU, float normV, glm::vec3& outOrigin,
                                    glm::vec3& outDir, float& outTMin, float& outTMax) const;
    GpuPickResult pickPointCPU(vk::Extent2D displayExtent, float normU, float normV, SelectionOp op,
                               bool skipTransparentGlass, const std::vector<uint32_t>& excludeSceneInstances,
                               uint64_t userTag) const;
    GpuPickResult pickMarqueeCPU(vk::Extent2D displayExtent, float normU0, float normV0, float normU1, float normV1,
                                 SelectionOp op, uint64_t userTag) const;
    std::filesystem::path discoverShaderWatchDir() const;

    // Non-owning VulkanContext reference for RAII destructor/move-assign safety
    VulkanContext* m_context = nullptr;

    // Swapchain-borrowed handles
    vk::RenderPass m_renderPass;
    std::vector<vk::Framebuffer> m_framebuffers;

    // Per-frame command buffers (MAX_FRAMES_IN_FLIGHT)
    std::vector<vk::CommandBuffer> m_commandBuffers;

    // Frame synchronization
    std::vector<vk::Semaphore> m_imageAvailable; // size: MAX_FRAMES_IN_FLIGHT
    std::vector<vk::Fence> m_inFlightFences;     // size: MAX_FRAMES_IN_FLIGHT
    std::vector<vk::Semaphore> m_renderFinished; // size: swapchain image count
    std::vector<vk::Fence> m_imagesInFlight;     // size: swapchain image count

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

    // Hybrid Hardware-RT Lumen GI & Wave 2 Subsystems
    std::unique_ptr<usd_vk::SceneGpuBridge> m_sceneBridge;
    std::unique_ptr<usd_vk::LumenGIPipeline> m_giPipeline;
    std::unique_ptr<usd_vk::GpuProfiler> m_gpuProfiler;
    std::unique_ptr<usd_vk::AsyncComputeSync> m_asyncCompute;
    std::array<bool, MAX_FRAMES_IN_FLIGHT> m_profilerSlotRecorded{};
    uint64_t m_lastGraphicsTimelineVal = 0ull;

    usd_vk::LumenGISettings m_giSettings{};
    usd_vk::RenderMode m_prevNonWireframeMode = usd_vk::RenderMode::LumenGI;
    UpscalerConfig m_upscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true};

    // Wave 2 Feature Toggle State
    bool m_gpuSkinningEnabled = false;
    bool m_gpuCullingEnabled = true;
    bool m_gpuCullingOverridden = false;
    bool m_materialXLiveShadersEnabled = false;
    bool m_volumetricsEnabled = true;
    bool m_multithreadedRecording = false;
    bool m_asyncComputeEnabled = false;
    bool m_upscalerConfigDirty = false;
    bool m_cullInstancesDirty = true;

    // Texture Residency & ACEScg EXR Controls (forwarded to TextureManager)
    uint32_t m_maxTextureDimension = 0u;      // 0 = TextureManager default
    uint64_t m_textureVramBudgetBytes = 0ull; // 0 = auto safe default (min(3.5 GiB, 35% VRAM))
    bool m_convertExrAcesCgToLinearSrgb = false;

    // Live Shader Hot-Reload File Watcher State
    bool m_shaderHotReloadEnabled = false;
    bool m_shaderWatchSeeded = false;
    std::filesystem::path m_shaderWatchDir;
    std::chrono::steady_clock::time_point m_lastHotReloadPoll{};
    std::unordered_map<std::string, std::filesystem::file_time_type> m_shaderWriteTimes;
    uint32_t m_shaderReloadCount = 0u;
    std::string m_lastShaderReloadStatus = "Idle";

    // Temporal camera tracking for motion vectors & disocclusion reset (ALWAYS unjittered)
    glm::mat4 m_prevViewProj{1.0f};
    glm::vec3 m_prevCameraPos{0.0f};
    glm::vec3 m_prevCameraForward{0.0f, 0.0f, -1.0f};
    glm::vec2 m_prevJitterUV{0.0f, 0.0f};
    bool m_hasPrevViewProj = false;

    float m_cameraFovY = 45.0f;
    float m_cameraNearClip = 0.05f;
    float m_cameraFarClip = 500.0f;

    // Non-owning references & injected overlay callbacks (no render -> ui coupling)
    const Scene* m_scene = nullptr;
    Camera* m_camera = nullptr;
    OverlayRenderCallback m_overlayRenderCallback;
    SwapchainRecreatedCallback m_swapchainRecreatedCallback;

    // Viewport Selection Highlight & Async Picking State
    SelectionSet m_selection;
    uint64_t m_uploadedSelectionRevision = UINT64_MAX;
    uint64_t m_uploadedMappingRevision = UINT64_MAX;
    std::vector<uint32_t> m_selectionMaskWords;
    std::vector<uint8_t> m_wireframeMeshSelectionState;
    bool m_selectionHasAny = false;
    bool m_selectionOutlineEnabled = true;
    bool m_selectionMaskDirty = true;

    PickResultCallback m_pickResultCallback;
    std::deque<GpuPickRequest> m_pendingPointPicks;
    std::deque<GpuMarqueeRequest> m_pendingMarqueePicks;
    std::array<InFlightPickSlot, MAX_FRAMES_IN_FLIGHT> m_inFlightPicks{};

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
    bool m_animationPlaying = false;
};

} // namespace usd_vk
