#pragma once

#include "render/gi/command_pool_ring.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/gpu_culling.hpp"
#include "render/gi/gpu_profiler.hpp"
#include "render/gi/scene_gpu_bridge.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/vulkan_buffer.hpp"

#include <vulkan/vulkan.hpp>
#include <vk_mem_alloc.h>
#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace usd_vk {

class VulkanContext;

struct GpuImage {
    vk::Image     image;
    VmaAllocation allocation = VK_NULL_HANDLE;
    vk::ImageView view;
    vk::Format    format     = vk::Format::eUndefined;
    uint32_t      width      = 0;
    uint32_t      height     = 0;
    uint32_t      mipLevels  = 1;

    bool valid() const {
        return static_cast<bool>(image) && allocation != VK_NULL_HANDLE && static_cast<bool>(view);
    }
};

/**
 * @brief Hybrid Hardware-RT Lumen-Style Global Illumination Pipeline with Wave 2 GPU scalability:
 *
 * Passes:
 *  0a. GPU Compute Skinning + In-Place BLAS Refit (`GpuSkinner` + `refitPrototypeBLAS`)
 *  0b. GPU Frustum Culling + Atomic Indirect Compaction (`GpuFrustumCuller`, graphics or async compute)
 *  1.  Deferred G-Buffer + Motion Vectors (`gbuffer.vert`/`gbuffer.frag`, `vkCmdDrawIndexedIndirectCount`,
 *      optional live MaterialX procedural G-Buffer pipelines, optional multi-threaded secondary cmd recording)
 *  2.  Hi-Z Min/Max Depth Pyramid (`gi/hiz_build.comp`)
 *  3.  World-Space Persistent Surface / Radiance Cache (`gi/surface_cache_update.comp`, RT)
 *  4.  Hybrid Direct OpenPBR + SSGI/SSR + Hardware RT Gather (`gi/lumen_gather.comp` / `_fallback.comp`)
 *  5.  Spatiotemporal Edge-Stopping Denoiser + Linear HDR Compose (`gi/lumen_denoise.comp`, `gi/lumen_atrous.comp`)
 *  5c. Depth-Aware Volumetric 3D Raymarching (`VolumetricPass`)
 *  5d. Temporal Super-Resolution Upscaling + RCAS (`TemporalUpscaler`)
 *  6.  ACES / AgX / None Tonemapping to SRGB Swapchain (`tonemap.vert`, `tonemap.frag`)
 */
class LumenGIPipeline {
public:
    static constexpr uint32_t kMaxFramesInFlight = 2u;

    LumenGIPipeline() = default;
    ~LumenGIPipeline();

    LumenGIPipeline(const LumenGIPipeline&) = delete;
    LumenGIPipeline& operator=(const LumenGIPipeline&) = delete;

    [[nodiscard]] bool initialize(VulkanContext& context,
                                  vk::RenderPass swapchainRenderPass,
                                  vk::Extent2D extent);

    void cleanup(VulkanContext& context);

    bool resize(VulkanContext& context,
                vk::RenderPass swapchainRenderPass,
                vk::Extent2D extent);

    bool resize(VulkanContext& context,
                vk::RenderPass swapchainRenderPass,
                uint32_t newWidth,
                uint32_t newHeight);

    bool resize(VulkanContext& context,
                uint32_t newWidth,
                uint32_t newHeight);

    bool isInitialized() const { return m_initialized; }

    void resetTemporalHistory();
    void requestClearSurfaceCache() { m_pendingClearSurfaceCache = true; }

    // ========================================================================
    // Wave 2 GPU Feature Controls & Telemetry
    // ========================================================================

    void setGpuCullingEnabled(bool enabled);
    bool isGpuCullingEnabled() const { return m_gpuCullingEnabled; }
    GpuCullStats getGpuCullStats() const { return m_lastCullStats; }

    void setVolumetricsEnabled(bool enabled) { m_volumetricsEnabled = enabled; }
    bool isVolumetricsEnabled() const { return m_volumetricsEnabled; }

    void setMultithreadedRecording(bool enabled) { m_multithreadedRecording = enabled; }
    bool isMultithreadedRecording() const { return m_multithreadedRecording; }
    uint32_t getRecorderWorkerCount() const { return m_threadedRecorder.getWorkerCount(); }

    bool setUpscalerConfig(VulkanContext& context, const UpscalerConfig& config);
    const UpscalerConfig& getUpscalerConfig() const { return m_upscalerConfig; }
    bool isUpscalerActive() const {
        return m_upscalerConfig.backend != UpscalerBackend::None && m_temporalUpscaler.isInitialized();
    }
    UpscalerBackend getActiveUpscalerBackend() const {
        return isUpscalerActive() ? m_temporalUpscaler.getActiveBackend() : UpscalerBackend::None;
    }

    /**
     * @brief Upload GPU frustum cull candidate instances whenever scene draws change.
     */
    void updateCullInstances(VulkanContext& context, const SceneGpuBridge& bridge);

    /**
     * @brief Read back completed GPU frustum cull count for `frameSlot` after its fence completed (zero stall).
     */
    void collectCompletedCullStats(VulkanContext& context, uint32_t frameSlot);

    /**
     * @brief Query whether frustum culling can be dispatched on the async compute queue this frame.
     */
    bool canDispatchAsyncComputeCull(const VulkanContext& context, const SceneGpuBridge& bridge) const;

    /**
     * @brief Record GPU frustum culling on an async compute command buffer.
     */
    void recordAsyncComputeCull(vk::CommandBuffer computeCmd,
                                const VulkanContext& context,
                                const glm::mat4& unjitteredViewProj,
                                uint32_t frameSlot = 0u);

    /**
     * @brief Update descriptor sets when scene buffers, textures, or TLAS changed.
     */
    void updateSceneDescriptors(VulkanContext& context,
                                const SceneGpuBridge& bridge,
                                bool forceUpdateBindless = true);

    /**
     * @brief Recompile all GI & tonemap shaders from GLSL source in `shaderDir` and rebuild
     *        pipelines atomically with error recovery (preserves working pipelines if any GLSL fails).
     */
    bool reloadShadersFromSource(VulkanContext& context,
                                 const std::filesystem::path& shaderDir,
                                 std::string& outError);

    /**
     * @brief Record offscreen GI passes before swapchain pass.
     */
    void recordPreSwapchainPasses(vk::CommandBuffer cmd,
                                  VulkanContext& context,
                                  uint32_t frameSlot,
                                  SceneGpuBridge& bridge,
                                  const GpuFrameUniforms& frameUniforms,
                                  const glm::mat4& unjitteredViewProj,
                                  const LumenGISettings& settings,
                                  GpuProfiler* profiler = nullptr,
                                  bool asyncCullExecuted = false);

    /**
     * @brief Record Pass 6 (Tonemap fullscreen draw) inside the active swapchain render pass.
     */
    void recordTonemapPass(vk::CommandBuffer cmd,
                           vk::Extent2D swapchainExtent,
                           const LumenGISettings& settings,
                           GpuProfiler* profiler = nullptr,
                           uint32_t frameSlot = 0u);

    /**
     * @brief Update the 2-bit-per-instance selection state bitmask (`0=none, 1=secondary, 2=primary`).
     *        Safe to call before command recording; grows device buffers only if capacity increases.
     */
    void updateSelectionMask(VulkanContext& context,
                             const std::vector<uint32_t>& words,
                             uint32_t instanceCount,
                             bool hasAnySelected);

    /**
     * @brief Record Pass 6b (Post-Tonemap Jitter-Compensated Selection Outline & Fill Overlay)
     *        inside the active swapchain render pass immediately after `recordTonemapPass()`.
     *        Zero GPU cost (skipped completely) when selection is empty or disabled.
     */
    void recordSelectionHighlightPass(vk::CommandBuffer cmd,
                                      VulkanContext& context,
                                      vk::Extent2D swapchainExtent,
                                      uint32_t frameSlot,
                                      bool enabled,
                                      GpuProfiler* profiler = nullptr);

    // ========================================================================
    // GPU Picking (1x1 ObjectID Copy, Bitset Marquee, Hardware-RT Ray Pick)
    // ========================================================================

    bool ensureMarqueeCapacity(VulkanContext& context, uint32_t instanceCount);

    bool recordPointPickCopy(vk::CommandBuffer cmd,
                             uint32_t frameSlot,
                             float normU,
                             float normV,
                             GpuProfiler* profiler = nullptr);

    bool collectPointPickResult(VulkanContext& context,
                                uint32_t frameSlot,
                                uint32_t& outGpuInstIdPlusOne,
                                uint32_t& outTriangleIndex) const;

    bool readPointPickSync(VulkanContext& context,
                           float normU,
                           float normV,
                           uint32_t& outGpuInstIdPlusOne,
                           uint32_t& outTriangleIndex);

    bool recordMarqueePick(vk::CommandBuffer cmd,
                           uint32_t frameSlot,
                           float normU0,
                           float normV0,
                           float normU1,
                           float normV1,
                           uint32_t instanceCount,
                           uint32_t& outWordCount,
                           GpuProfiler* profiler = nullptr);

    void collectMarqueePickResult(VulkanContext& context,
                                  uint32_t frameSlot,
                                  uint32_t instanceCount,
                                  uint32_t wordCount,
                                  std::vector<uint32_t>& outGpuInstIds) const;

    bool executeMarqueePickSync(VulkanContext& context,
                                float normU0,
                                float normV0,
                                float normU1,
                                float normV1,
                                uint32_t instanceCount,
                                std::vector<uint32_t>& outGpuInstIds);

    bool canDispatchRayPick(const SceneGpuBridge& bridge, bool forceDisableRT) const;

    bool recordRayPick(vk::CommandBuffer cmd,
                       uint32_t frameSlot,
                       const glm::vec3& rayOrigin,
                       const glm::vec3& rayDir,
                       float tMin,
                       float tMax,
                       bool skipTransparentGlass,
                       const std::vector<uint32_t>& excludeGpuInstIds,
                       uint32_t instanceCount,
                       uint32_t materialCount,
                       GpuProfiler* profiler = nullptr);

    bool collectRayPickResult(VulkanContext& context,
                              uint32_t frameSlot,
                              uint32_t& outGpuInstIdPlusOne,
                              uint32_t& outTriangleIndex,
                              float& outHitT) const;

    bool executeRayPickSync(VulkanContext& context,
                            const glm::vec3& rayOrigin,
                            const glm::vec3& rayDir,
                            float tMin,
                            float tMax,
                            bool skipTransparentGlass,
                            const std::vector<uint32_t>& excludeGpuInstIds,
                            uint32_t instanceCount,
                            uint32_t materialCount,
                            uint32_t& outGpuInstIdPlusOne,
                            uint32_t& outTriangleIndex,
                            float& outHitT);

    bool hasValidCaptureFrame() const { return m_hasValidCaptureFrame; }
    glm::vec2 getLastJitterUV() const { return m_lastJitterUV; }
    uint32_t getLastInstanceCount() const { return m_lastInstanceCount; }

    /**
     * @brief Read back the latest linear HDR display image (RGBA32F, pre-tonemap, zero ImGui overlay).
     */
    bool captureLinearHDR(VulkanContext& context,
                          uint32_t& outWidth,
                          uint32_t& outHeight,
                          std::vector<float>& outRgbaFloat) const;

    /**
     * @brief Read back the latest display image tonemapped + IEC sRGB OETF encoded as RGBA8.
     */
    bool captureTonemappedRGBA8(VulkanContext& context,
                                const LumenGISettings& settings,
                                uint32_t& outWidth,
                                uint32_t& outHeight,
                                std::vector<uint8_t>& outRgba8) const;

    bool saveScreenshotPNG(VulkanContext& context,
                           const LumenGISettings& settings,
                           const std::filesystem::path& outputPath) const;

    bool saveScreenshotEXR(VulkanContext& context,
                           const std::filesystem::path& outputPath) const;

    uint32_t getAccumulatedFrameIndex() const { return m_frameCounter; }
    vk::Extent2D getExtent() const { return m_displayExtent; }
    vk::Extent2D getRenderExtent() const { return m_renderExtent; }
    vk::RenderPass getGBufferRenderPass() const { return m_gbufferRenderPass; }
    vk::PipelineLayout getGBufferPipelineLayout() const { return m_gbufferPipelineLayout; }

private:
    vk::Extent2D computeEffectiveRenderExtent(vk::Extent2D displayExt) const;

    bool createSamplers(VulkanContext& context);
    bool createSurfaceCacheBuffers(VulkanContext& context);
    bool createFrameUniformBuffers(VulkanContext& context);
    bool createCullReadbackBuffers(VulkanContext& context);
    bool createSelectionAndPickBuffers(VulkanContext& context);
    bool createDescriptorLayoutsAndPool(VulkanContext& context);
    bool createScreenSizedResources(VulkanContext& context, vk::Extent2D extent);
    void destroyScreenSizedResources(vk::Device device, VmaAllocator allocator, bool destroyRenderPass = false);
    bool createGBufferRenderPassAndFramebuffer(VulkanContext& context);
    bool createPipelines(VulkanContext& context, vk::RenderPass swapchainRenderPass);
    bool createTonemapPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass);
    bool createSelectionHighlightPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass);
    void destroyPipelines(vk::Device device);
    void destroyOwnedResources(vk::Device dev, VmaAllocator alloc) noexcept;
    void updateScreenDescriptorSets(vk::Device device);
    void updateSelectionMaskDescriptors(vk::Device device);
    void updateMarqueeDescriptors(vk::Device device);
    void updateRayPickResultDescriptors(vk::Device device);
    void syncSelectionMaskForSlot(VulkanContext& context, uint32_t slot);
    bool computeGbufferPixelCoord(float normU, float normV, uint32_t& outPx, uint32_t& outPy) const;
    bool computeGbufferRectCoords(float normU0, float normV0, float normU1, float normV1,
                                  uint32_t& outX0, uint32_t& outY0,
                                  uint32_t& outX1, uint32_t& outY1) const;

    bool createImage2D(VulkanContext& context,
                       uint32_t width, uint32_t height, uint32_t mipLevels,
                       vk::Format format,
                       vk::ImageUsageFlags usage,
                       vk::ImageAspectFlags aspect,
                       GpuImage& outImage);
    void destroyImage(vk::Device device, VmaAllocator allocator, GpuImage& img);

    vk::ShaderModule createShaderModuleFromSpirv(vk::Device device, const std::vector<uint32_t>& spirv) const;
    vk::ShaderModule loadComputeOrGraphicsShader(VulkanContext& context,
                                                 const std::string& relGlslPath,
                                                 const std::string& relSpvPath,
                                                 bool isCompute,
                                                 bool isVertex);

    vk::Device     m_device;
    VmaAllocator   m_allocator = VK_NULL_HANDLE;
    vk::RenderPass m_swapchainRenderPass;
    vk::Extent2D   m_displayExtent{0, 0};
    vk::Extent2D   m_renderExtent{0, 0};

    // Samplers
    vk::Sampler m_nearestSampler;
    vk::Sampler m_linearSampler;

    // G-Buffer (6 color incl. R32G32_UINT Object/Prim ID + 1 depth) at m_renderExtent
    GpuImage        m_gWorldPosDepth;
    GpuImage        m_gNormalRough;
    GpuImage        m_gAlbedoMetal;
    GpuImage        m_gEmissiveMatId;
    GpuImage        m_gMotionGeoNorm;
    GpuImage        m_gObjectId;
    GpuImage        m_gDepth;
    vk::RenderPass  m_gbufferRenderPass;
    vk::Framebuffer m_gbufferFramebuffer;

    // Hi-Z Depth Pyramid at m_renderExtent
    GpuImage                   m_hizPyramid;
    std::vector<vk::ImageView> m_hizMipViews;
    uint32_t                   m_hizMipLevels = 1u;

    // Lighting, Temporal History, À-Trous & Linear HDR Render Images at m_renderExtent
    GpuImage                m_directEmissive;
    GpuImage                m_rawIndirectDiff;
    GpuImage                m_rawIndirectSpec;
    std::array<GpuImage, 2> m_accumDirect;
    std::array<GpuImage, 2> m_accumDiff;
    std::array<GpuImage, 2> m_accumSpec;
    std::array<GpuImage, 2> m_historyGeo;
    std::array<GpuImage, 2> m_atrousDirect;
    std::array<GpuImage, 2> m_atrousDiff;
    std::array<GpuImage, 2> m_atrousSpec;
    std::array<GpuImage, 2> m_hdrDisplay;

    // Persistent World-Space Surface / Radiance Cache SSBOs
    VulkanBuffer                m_cacheCells;
    std::array<VulkanBuffer, 2> m_cacheTotal;
    std::array<VulkanBuffer, 2> m_cacheIndirect;

    // Per-frame-in-flight Uniform Buffers & Zero-Stall Cull Stats Readback
    std::array<UniformBuffer, kMaxFramesInFlight> m_frameUBOs;
    std::array<VulkanBuffer, kMaxFramesInFlight>  m_cullCountReadback;
    std::array<void*, kMaxFramesInFlight>         m_cullCountMapped{};
    std::array<uint32_t, kMaxFramesInFlight>      m_cullSlotTotal{};
    std::array<uint32_t, kMaxFramesInFlight>      m_cullSlotExtraVisible{};
    std::array<bool, kMaxFramesInFlight>          m_cullSlotRecorded{};

    // Selection Mask & Async/Sync Picking Buffers (ring-buffered per frame-in-flight)
    std::array<VulkanBuffer, kMaxFramesInFlight>  m_selectionMaskBuffers;
    std::array<void*, kMaxFramesInFlight>         m_selectionMaskMapped{};
    std::array<uint64_t, kMaxFramesInFlight>      m_selectionMaskSlotRev{};
    std::vector<uint32_t>                         m_selectionMaskCpuWords;
    uint64_t                                      m_selectionMaskCpuRev        = 0u;
    uint32_t                                      m_selectionMaskWordCapacity  = 0u;
    uint32_t                                      m_selectionMaskInstanceCount = 0u;
    bool                                          m_selectionHasAny            = false;

    std::array<VulkanBuffer, kMaxFramesInFlight>  m_pointPickReadback;
    std::array<void*, kMaxFramesInFlight>         m_pointPickMapped{};
    VulkanBuffer                                  m_pointPickSyncReadback;
    void*                                         m_pointPickSyncMapped = nullptr;

    std::array<VulkanBuffer, kMaxFramesInFlight>  m_marqueeGpuBitset;
    std::array<VulkanBuffer, kMaxFramesInFlight>  m_marqueeReadback;
    std::array<void*, kMaxFramesInFlight>         m_marqueeReadbackMapped{};
    uint32_t                                      m_marqueeWordCapacity = 0u;

    std::array<VulkanBuffer, kMaxFramesInFlight>  m_rayPickGpuResult;
    std::array<VulkanBuffer, kMaxFramesInFlight>  m_rayPickReadback;
    std::array<void*, kMaxFramesInFlight>         m_rayPickReadbackMapped{};

    // Wave 2 GPU Subsystems
    GpuFrustumCuller        m_frustumCuller;
    TemporalUpscaler        m_temporalUpscaler;
    ThreadedCommandRecorder m_threadedRecorder;

    UpscalerConfig m_upscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true};
    GpuCullStats   m_lastCullStats{};

    // Descriptor Pool & Layouts
    vk::DescriptorPool      m_descriptorPool;
    vk::DescriptorSetLayout m_sceneSetLayout;
    vk::DescriptorSetLayout m_hizSetLayout;
    vk::DescriptorSetLayout m_cacheSetLayout;
    vk::DescriptorSetLayout m_gatherRtSetLayout;
    vk::DescriptorSetLayout m_gatherFallbackSetLayout;
    vk::DescriptorSetLayout m_denoiseSetLayout;
    vk::DescriptorSetLayout m_atrousSetLayout;
    vk::DescriptorSetLayout m_tonemapSetLayout;
    vk::DescriptorSetLayout m_selectionHighlightSetLayout;
    vk::DescriptorSetLayout m_marqueeSetLayout;
    vk::DescriptorSetLayout m_rayPickSetLayout;

    // Descriptor Sets
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_sceneSets;
    std::vector<vk::DescriptorSet>                    m_hizSets;
    std::array<vk::DescriptorSet, 2>                  m_cacheSets;
    std::array<vk::DescriptorSet, 2>                  m_gatherRtSets;
    std::array<vk::DescriptorSet, 2>                  m_gatherFallbackSets;
    std::array<vk::DescriptorSet, 2>                  m_denoiseSets;
    std::array<std::array<vk::DescriptorSet, 4>, 2>   m_atrousSets;
    std::array<vk::DescriptorSet, 2>                  m_tonemapSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_tonemapUpscaledSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_selectionHighlightSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_marqueeSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_rayPickSets;

    // Pipeline Layouts & Pipelines
    vk::PipelineLayout m_gbufferPipelineLayout;
    vk::Pipeline       m_gbufferPipeline;

    vk::PipelineLayout m_hizPipelineLayout;
    vk::Pipeline       m_hizPipeline;

    vk::PipelineLayout m_cachePipelineLayout;
    vk::Pipeline       m_cachePipeline;

    vk::PipelineLayout m_gatherRtPipelineLayout;
    vk::Pipeline       m_gatherRtPipeline;

    vk::PipelineLayout m_gatherFallbackPipelineLayout;
    vk::Pipeline       m_gatherFallbackPipeline;

    vk::PipelineLayout m_denoisePipelineLayout;
    vk::Pipeline       m_denoisePipeline;

    vk::PipelineLayout m_atrousPipelineLayout;
    vk::Pipeline       m_atrousPipeline;

    vk::PipelineLayout m_tonemapPipelineLayout;
    vk::Pipeline       m_tonemapPipeline;

    vk::PipelineLayout m_selectionHighlightPipelineLayout;
    vk::Pipeline       m_selectionHighlightPipeline;

    vk::PipelineLayout m_marqueePipelineLayout;
    vk::Pipeline       m_marqueePipeline;

    vk::PipelineLayout m_rayPickPipelineLayout;
    vk::Pipeline       m_rayPickPipeline;

    // State
    glm::vec2 m_lastJitterUV{0.0f, 0.0f};
    uint32_t  m_lastInstanceCount = 0u;
    uint32_t m_maxBindlessTextures      = kMaxBindlessTextures;
    uint32_t m_lastWrittenBindlessCount = 0u;
    uint32_t m_frameCounter             = 0u;
    uint32_t m_lastWrittenParity        = 0u;
    uint32_t m_lastTonemapSlot          = 0u;
    bool     m_lastFrameUsedUpscaler    = false;
    bool     m_gpuCullingEnabled        = true;
    bool     m_gpuCullingUserOverridden = false;
    bool     m_volumetricsEnabled       = true;
    bool     m_multithreadedRecording   = false;
    bool     m_cullDataUploaded         = false;
    bool     m_rtPipelinesCreated       = false;
    bool     m_pendingClearSurfaceCache = true;
    bool     m_resetHistoryRequested    = true;
    bool     m_hasValidCaptureFrame     = false;
    bool     m_initialized              = false;
};

} // namespace usd_vk
