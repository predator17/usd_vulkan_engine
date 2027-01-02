#pragma once

#include "render/gi/command_pool_ring.hpp"
#include "render/gi/gi_types.hpp"
#include "render/gi/gpu_culling.hpp"
#include "render/gi/gpu_profiler.hpp"
#include "render/gi/path_denoiser.hpp"
#include "render/gi/scene_gpu_bridge.hpp"
#include "render/gi/scene_resource_bindings.hpp"
#include "render/gi/temporal_upscaler.hpp"
#include "render/vulkan_buffer.hpp"

#include <glm/glm.hpp>
#include <vk_mem_alloc.h>
#include <vulkan/vulkan.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <type_traits>
#include <vector>

namespace usd_vk {

class VulkanContext;

// ============================================================================
// Shared RT/PT Push Constant Contracts (Exact 32-byte layout verified by
// `check_spirv_contracts.py` against `src/shaders/rt/*.spv`)
// ============================================================================

struct RayTracerPushConstants {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t frameIndex = 0u;
    uint32_t rtParamsPacked = 0u;
    float aoRadius = 2.5f;
    float emissiveTotalPower = 0.0f;
    float maxTraceDist = 60.0f;
    float normalBias = 0.004f;
};
static_assert(std::is_trivially_copyable_v<RayTracerPushConstants>);
static_assert(sizeof(RayTracerPushConstants) == 32);
static_assert(offsetof(RayTracerPushConstants, width) == 0);
static_assert(offsetof(RayTracerPushConstants, height) == 4);
static_assert(offsetof(RayTracerPushConstants, frameIndex) == 8);
static_assert(offsetof(RayTracerPushConstants, rtParamsPacked) == 12);
static_assert(offsetof(RayTracerPushConstants, aoRadius) == 16);
static_assert(offsetof(RayTracerPushConstants, emissiveTotalPower) == 20);
static_assert(offsetof(RayTracerPushConstants, maxTraceDist) == 24);
static_assert(offsetof(RayTracerPushConstants, normalBias) == 28);

struct PathTracerPushConstants {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t sampleBaseIndex = 0u;
    uint32_t ptParamsPacked = 0u;
    float emissiveTotalPower = 0.0f;
    float maxTraceDist = 60.0f;
    float normalBias = 0.004f;
    float fireflyClamp = 0.0f;
};
static_assert(std::is_trivially_copyable_v<PathTracerPushConstants>);
static_assert(sizeof(PathTracerPushConstants) == 32);
static_assert(offsetof(PathTracerPushConstants, width) == 0);
static_assert(offsetof(PathTracerPushConstants, height) == 4);
static_assert(offsetof(PathTracerPushConstants, sampleBaseIndex) == 8);
static_assert(offsetof(PathTracerPushConstants, ptParamsPacked) == 12);
static_assert(offsetof(PathTracerPushConstants, emissiveTotalPower) == 16);
static_assert(offsetof(PathTracerPushConstants, maxTraceDist) == 20);
static_assert(offsetof(PathTracerPushConstants, normalBias) == 24);
static_assert(offsetof(PathTracerPushConstants, fireflyClamp) == 28);

struct PtAccumPushConstants {
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t prevSamples = 0u;
    uint32_t batchSamples = 1u;
    uint32_t flags = 0u;
    uint32_t pad0 = 0u;
    uint32_t pad1 = 0u;
    uint32_t pad2 = 0u;
};
static_assert(std::is_trivially_copyable_v<PtAccumPushConstants>);
static_assert(sizeof(PtAccumPushConstants) == 32);
static_assert(offsetof(PtAccumPushConstants, width) == 0);
static_assert(offsetof(PtAccumPushConstants, height) == 4);
static_assert(offsetof(PtAccumPushConstants, prevSamples) == 8);
static_assert(offsetof(PtAccumPushConstants, batchSamples) == 12);
static_assert(offsetof(PtAccumPushConstants, flags) == 16);

inline constexpr uint32_t kPtAccumFlagWriteSvgfRaw = 1u << 0;
inline constexpr uint32_t kPtAccumFlagWriteHdrDisp = 1u << 1;

/**
 * @brief Shared multi-gear rendering backbone extracted from monolithic `LumenGIPipeline` (Issue #36).
 *
 * Owns all mode-invariant GPU infrastructure shared across `LumenGI`, `RayTracer`, and `PathTracer`:
 *  - Global Set 0 (`0..12`: FrameUBO, Materials, Lights, Instances, SubMeshRefs, Bindless Textures,
 *    UDIMs, 2D HDRI CDF, Emissive Alias Table) behind `SceneResourceBindings`
 *  - Storage-enabled 6-MRT G-Buffer (`m_gWorldPosDepth`..`m_gObjectId`), `m_gDepth`, and storage
 *    `R32_SFLOAT` `m_gClipDepth` routed cleanly via `activeDepthView(RenderMode)`
 *  - Shared Tier-A raw lighting, FP32 progressive/temporal accumulators (`m_accum*[2]`),
 *    À-Trous scratch images, `m_hdrDisplay[2]`, and display-res `#35` selection coverage masks
 *  - Raster G-Buffer pass (indirect cull / multi-threaded / MaterialX live shaders), MIT SVGF/À-Trous
 *    compute pipelines, Volumetrics, `TemporalUpscaler` (`#6` `< 720p` floor preserved), Tonemap,
 *    Selection Highlight, GPU Picking (1x1 / Marquee / RT Ray Pick), and FP32/FP16 HDR/EXR/PNG capture.
 */
class RenderBackbone {
public:
    static constexpr uint32_t kMaxFramesInFlight = 2u;

    RenderBackbone() = default;
    ~RenderBackbone();

    RenderBackbone(const RenderBackbone&) = delete;
    RenderBackbone& operator=(const RenderBackbone&) = delete;

    [[nodiscard]] bool initialize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent);
    void cleanup(VulkanContext& context);

    [[nodiscard]] bool resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent);
    [[nodiscard]] bool setUpscalerConfig(VulkanContext& context, const UpscalerConfig& config,
                                         bool* outTargetsRecreated = nullptr);

    [[nodiscard]] bool isInitialized() const noexcept { return m_initialized; }

    // ========================================================================
    // Shared Vulkan Utilities for Integrators & Denoisers
    // ========================================================================

    static uint32_t divUp(uint32_t n, uint32_t d) noexcept { return (n + d - 1u) / d; }

    static void cmdImageBarrier(vk::CommandBuffer cmd, vk::Image image, vk::ImageLayout oldLayout,
                                vk::ImageLayout newLayout, vk::PipelineStageFlags srcStage,
                                vk::PipelineStageFlags dstStage, vk::AccessFlags srcAccess, vk::AccessFlags dstAccess,
                                vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor, uint32_t baseMip = 0,
                                uint32_t mipCount = 1);

    static void cmdComputeMemoryBarrier(vk::CommandBuffer cmd,
                                        vk::PipelineStageFlags srcStage = vk::PipelineStageFlagBits::eComputeShader,
                                        vk::PipelineStageFlags dstStage = vk::PipelineStageFlagBits::eComputeShader,
                                        vk::AccessFlags srcAccess = vk::AccessFlagBits::eShaderWrite,
                                        vk::AccessFlags dstAccess = vk::AccessFlagBits::eShaderRead |
                                                                    vk::AccessFlagBits::eShaderWrite);

    [[nodiscard]] bool createImage2D(VulkanContext& context, uint32_t width, uint32_t height, uint32_t mipLevels,
                                     vk::Format format, vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect,
                                     GpuImage& outImage);
    void destroyImage(vk::Device device, VmaAllocator allocator, GpuImage& img);

    [[nodiscard]] vk::ShaderModule createShaderModuleFromSpirv(vk::Device device,
                                                               const std::vector<uint32_t>& spirv) const;
    [[nodiscard]] vk::ShaderModule loadComputeOrGraphicsShader(VulkanContext& context, const std::string& relGlslPath,
                                                               const std::string& relSpvPath, bool isCompute,
                                                               bool isVertex) const;
    [[nodiscard]] vk::ShaderModule loadRayTracingShader(VulkanContext& context, const std::string& relGlslPath,
                                                        const std::string& relSpvPath) const;

    // ========================================================================
    // Tracked Image Layout Transitions (Zero Validation / Sync-Val Hazards)
    // ========================================================================

    void transitionGBufferForStorageWrite(vk::CommandBuffer cmd, bool preserveContents,
                                          vk::PipelineStageFlags dstStage);
    void transitionGBufferForShaderRead(vk::CommandBuffer cmd, vk::PipelineStageFlags srcStage);
    void markGBufferRenderedToShaderReadOnly() noexcept { m_gbufferLayout = vk::ImageLayout::eShaderReadOnlyOptimal; }

    void transitionClipDepth(vk::CommandBuffer cmd, vk::ImageLayout newLayout, bool preserveContents,
                             vk::PipelineStageFlags srcStage, vk::PipelineStageFlags dstStage);
    void transitionAccumImages(vk::CommandBuffer cmd, uint32_t parity, vk::ImageLayout newLayout, bool preserveContents,
                               vk::PipelineStageFlags srcStage, vk::PipelineStageFlags dstStage);
    void transitionHdrDisplay(vk::CommandBuffer cmd, uint32_t parity, vk::ImageLayout newLayout, bool preserveContents,
                              vk::PipelineStageFlags srcStage, vk::PipelineStageFlags dstStage);

    // ========================================================================
    // Active Depth Routing & Mode-Exclusive Buffer Hook
    // ========================================================================

    [[nodiscard]] vk::ImageView activeDepthView(RenderMode mode) const noexcept {
        if (mode == RenderMode::RayTracer || mode == RenderMode::PathTracer) {
            return m_gClipDepth.view;
        }
        return m_gDepth.view;
    }

    [[nodiscard]] vk::ImageView getLastActiveDepthView() const noexcept { return activeDepthView(m_lastRenderedMode); }

    /// Update `lumen_atrous.comp` Set 1 bindings 11 & 12 to point at active Surface Cache OR safe 64B dummy SSBO.
    void bindAtrousSurfaceCacheBuffers(vk::Device device, vk::Buffer cacheCells, vk::Buffer cacheTotal0,
                                       vk::Buffer cacheTotal1);

    /// Rebind `selection_mask_taau.comp` depth binding (binding 2) whenever `activeDepthView` switches mode/resize.
    void syncSelectionMaskTaauDepthView(vk::Device device, vk::ImageView depthView);

    // ========================================================================
    // Scene Descriptors, Uniforms & Shared Passes
    // ========================================================================

    void updateSceneDescriptors(VulkanContext& context, const SceneGpuBridge& bridge, bool forceUpdateBindless = true);
    void uploadFrameUniforms(VulkanContext& context, uint32_t slot, const GpuFrameUniforms& ubo);

    void recordRasterGBufferPass(vk::CommandBuffer cmd, VulkanContext& context, uint32_t slot, SceneGpuBridge& bridge,
                                 const glm::mat4& unjitteredViewProj, GpuProfiler* profiler, bool asyncCullExecuted);

    void recordDenoiseAndAtrousPasses(vk::CommandBuffer cmd, uint32_t slot, uint32_t parity,
                                      const LumenGISettings& settings, GpuProfiler* profiler);

    void recordPostLightingPasses(vk::CommandBuffer cmd, VulkanContext& context, uint32_t slot, uint32_t parity,
                                  SceneGpuBridge& bridge, const GpuFrameUniforms& ubo,
                                  const GpuFrameUniforms& frameUniforms, const LumenGISettings& settings,
                                  bool sceneDynamic, bool lightsChangedNow, bool resetHistory, bool hdrAlreadyReadOnly,
                                  GpuProfiler* profiler);

    void recordTonemapPass(vk::CommandBuffer cmd, vk::Extent2D swapchainExtent, const LumenGISettings& settings,
                           GpuProfiler* profiler = nullptr, uint32_t frameSlot = 0u);

    // ========================================================================
    // Wave 2 Controls, Culling, Selection & Picking
    // ========================================================================

    void setGpuCullingEnabled(bool enabled);
    [[nodiscard]] bool isGpuCullingEnabled() const noexcept { return m_gpuCullingEnabled; }
    [[nodiscard]] GpuCullStats getGpuCullStats() const noexcept { return m_lastCullStats; }

    void setVolumetricsEnabled(bool enabled) noexcept { m_volumetricsEnabled = enabled; }
    [[nodiscard]] bool isVolumetricsEnabled() const noexcept { return m_volumetricsEnabled; }

    void setMultithreadedRecording(bool enabled) noexcept { m_multithreadedRecording = enabled; }
    [[nodiscard]] bool isMultithreadedRecording() const noexcept { return m_multithreadedRecording; }
    [[nodiscard]] uint32_t getRecorderWorkerCount() const { return m_threadedRecorder.getWorkerCount(); }

    [[nodiscard]] const UpscalerConfig& getUpscalerConfig() const noexcept { return m_upscalerConfig; }
    [[nodiscard]] bool isUpscalerActive() const noexcept {
        return m_upscalerConfig.backend != UpscalerBackend::None && m_temporalUpscaler.isInitialized();
    }
    [[nodiscard]] UpscalerBackend getActiveUpscalerBackend() const noexcept {
        return isUpscalerActive() ? m_temporalUpscaler.getActiveBackend() : UpscalerBackend::None;
    }

    void stageCullInstances(VulkanContext& context, const SceneGpuBridge& bridge);
    void collectCompletedCullStats(VulkanContext& context, uint32_t frameSlot);
    [[nodiscard]] bool canDispatchAsyncComputeCull(const VulkanContext& context, const SceneGpuBridge& bridge) const;
    void recordAsyncComputeCull(vk::CommandBuffer computeCmd, const VulkanContext& context,
                                const glm::mat4& unjitteredViewProj, uint32_t frameSlot = 0u);
    void invalidateCullSlot(uint32_t frameSlot);

    void updateSelectionMask(VulkanContext& context, const std::vector<uint32_t>& words, uint32_t instanceCount,
                             bool hasAnySelected);
    void setSelectionOutlineEnabled(bool enabled) noexcept { m_selectionOutlineEnabled = enabled; }
    [[nodiscard]] bool isSelectionOutlineEnabled() const noexcept { return m_selectionOutlineEnabled; }
    void recordSelectionHighlightPass(vk::CommandBuffer cmd, VulkanContext& context, vk::Extent2D swapchainExtent,
                                      uint32_t frameSlot, bool enabled, GpuProfiler* profiler = nullptr);

    bool ensureMarqueeCapacity(VulkanContext& context, uint32_t instanceCount);
    bool recordPointPickCopy(vk::CommandBuffer cmd, uint32_t frameSlot, float normU, float normV,
                             GpuProfiler* profiler = nullptr);
    bool collectPointPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
                                uint32_t& outTriangleIndex) const;
    bool readPointPickSync(VulkanContext& context, float normU, float normV, uint32_t& outGpuInstIdPlusOne,
                           uint32_t& outTriangleIndex);
    bool recordMarqueePick(vk::CommandBuffer cmd, uint32_t frameSlot, float normU0, float normV0, float normU1,
                           float normV1, uint32_t instanceCount, uint32_t& outWordCount,
                           GpuProfiler* profiler = nullptr);
    void collectMarqueePickResult(VulkanContext& context, uint32_t frameSlot, uint32_t instanceCount,
                                  uint32_t wordCount, std::vector<uint32_t>& outGpuInstIds) const;
    bool executeMarqueePickSync(VulkanContext& context, float normU0, float normV0, float normU1, float normV1,
                                uint32_t instanceCount, std::vector<uint32_t>& outGpuInstIds);
    bool canDispatchRayPick(const SceneGpuBridge& bridge, bool forceDisableRT) const;
    bool recordRayPick(vk::CommandBuffer cmd, uint32_t frameSlot, const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                       float tMin, float tMax, bool skipTransparentGlass,
                       const std::vector<uint32_t>& excludeGpuInstIds, uint32_t instanceCount, uint32_t materialCount,
                       GpuProfiler* profiler = nullptr);
    bool collectRayPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
                              uint32_t& outTriangleIndex, float& outHitT) const;
    bool executeRayPickSync(VulkanContext& context, const glm::vec3& rayOrigin, const glm::vec3& rayDir, float tMin,
                            float tMax, bool skipTransparentGlass, const std::vector<uint32_t>& excludeGpuInstIds,
                            uint32_t instanceCount, uint32_t materialCount, uint32_t& outGpuInstIdPlusOne,
                            uint32_t& outTriangleIndex, float& outHitT);

    // ========================================================================
    // Capture & Shader Hot-Reload
    // ========================================================================

    bool reloadSharedShadersFromSource(VulkanContext& context, const std::filesystem::path& shaderDir,
                                       std::string& outError);

    bool captureLinearHDR(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                          std::vector<float>& outRgbaFloat) const;
    bool capturePathTracerTierAFp32(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                    std::vector<float>& outDirect, std::vector<float>& outIndirectDiff,
                                    std::vector<float>& outIndirectSpec) const;
    bool captureTonemappedRGBA8(VulkanContext& context, const LumenGISettings& settings, uint32_t& outWidth,
                                uint32_t& outHeight, std::vector<uint8_t>& outRgba8) const;
    bool saveScreenshotPNG(VulkanContext& context, const LumenGISettings& settings,
                           const std::filesystem::path& outputPath) const;
    bool saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const;

    // ========================================================================
    // Accessors for Integrators & Facade
    // ========================================================================

    [[nodiscard]] vk::Device getDevice() const noexcept { return m_device; }
    [[nodiscard]] VmaAllocator getAllocator() const noexcept { return m_allocator; }
    [[nodiscard]] vk::Extent2D getDisplayExtent() const noexcept { return m_displayExtent; }
    [[nodiscard]] vk::Extent2D getRenderExtent() const noexcept { return m_renderExtent; }
    [[nodiscard]] vk::RenderPass getGBufferRenderPass() const noexcept { return m_gbufferRenderPass; }
    [[nodiscard]] vk::PipelineLayout getGBufferPipelineLayout() const noexcept { return m_gbufferPipelineLayout; }
    [[nodiscard]] vk::Sampler getNearestSampler() const noexcept { return m_nearestSampler; }
    [[nodiscard]] vk::Sampler getLinearSampler() const noexcept { return m_linearSampler; }

    [[nodiscard]] const SceneResourceBindings& getSceneResourceBindings() const noexcept {
        return m_sceneResourceBindings;
    }
    [[nodiscard]] vk::DescriptorSetLayout getSceneSetLayout() const noexcept { return m_sceneSetLayout; }
    [[nodiscard]] vk::DescriptorSet getSceneSet(uint32_t slot) const noexcept {
        return m_sceneSets[slot % kMaxFramesInFlight];
    }

    [[nodiscard]] const GpuImage& getGWorldPosDepth() const noexcept { return m_gWorldPosDepth; }
    [[nodiscard]] const GpuImage& getGNormalRough() const noexcept { return m_gNormalRough; }
    [[nodiscard]] const GpuImage& getGAlbedoMetal() const noexcept { return m_gAlbedoMetal; }
    [[nodiscard]] const GpuImage& getGEmissiveMatId() const noexcept { return m_gEmissiveMatId; }
    [[nodiscard]] const GpuImage& getGMotionGeoNorm() const noexcept { return m_gMotionGeoNorm; }
    [[nodiscard]] const GpuImage& getGObjectId() const noexcept { return m_gObjectId; }
    [[nodiscard]] const GpuImage& getGDepth() const noexcept { return m_gDepth; }
    [[nodiscard]] const GpuImage& getGClipDepth() const noexcept { return m_gClipDepth; }

    [[nodiscard]] const GpuImage& getDirectEmissive() const noexcept { return m_directEmissive; }
    [[nodiscard]] const GpuImage& getRawIndirectDiff() const noexcept { return m_rawIndirectDiff; }
    [[nodiscard]] const GpuImage& getRawIndirectSpec() const noexcept { return m_rawIndirectSpec; }
    [[nodiscard]] const GpuImage& getAccumDirect(uint32_t p) const noexcept { return m_accumDirect[p & 1u]; }
    [[nodiscard]] const GpuImage& getAccumDiff(uint32_t p) const noexcept { return m_accumDiff[p & 1u]; }
    [[nodiscard]] const GpuImage& getAccumSpec(uint32_t p) const noexcept { return m_accumSpec[p & 1u]; }
    [[nodiscard]] const GpuImage& getHistoryGeo(uint32_t p) const noexcept { return m_historyGeo[p & 1u]; }
    [[nodiscard]] const GpuImage& getHdrDisplay(uint32_t p) const noexcept { return m_hdrDisplay[p & 1u]; }

    [[nodiscard]] vk::Buffer getDummyStorageBuffer() const noexcept { return m_dummyStorageBuffer.getBuffer(); }

    void resetTemporalHistory();
    void setFrameStatePostRecord(RenderMode mode, uint32_t parity, bool usedFp32Accum, DebugView debugView,
                                 glm::vec2 jitterUV, uint32_t instanceCount);
    [[nodiscard]] uint32_t getFrameCounter() const noexcept { return m_frameCounter; }
    void incrementFrameCounter() noexcept { ++m_frameCounter; }
    [[nodiscard]] bool hasValidCaptureFrame() const noexcept { return m_hasValidCaptureFrame; }
    [[nodiscard]] glm::vec2 getLastJitterUV() const noexcept { return m_lastJitterUV; }
    [[nodiscard]] uint32_t getLastInstanceCount() const noexcept { return m_lastInstanceCount; }
    [[nodiscard]] uint32_t getLastWrittenParity() const noexcept { return m_lastWrittenParity; }
    [[nodiscard]] RenderMode getLastRenderedMode() const noexcept { return m_lastRenderedMode; }
    [[nodiscard]] bool supportsRayTracing() const noexcept { return m_rtSupported; }

private:
    vk::Extent2D computeEffectiveRenderExtent(vk::Extent2D displayExt) const;

    bool createSamplers(VulkanContext& context);
    bool createFrameUniformBuffers(VulkanContext& context);
    bool createCullReadbackBuffers(VulkanContext& context);
    bool createSelectionAndPickBuffers(VulkanContext& context);
    bool createDescriptorLayoutsAndPool(VulkanContext& context);
    bool createScreenSizedResources(VulkanContext& context, vk::Extent2D extent);
    void destroyScreenSizedResources(vk::Device device, VmaAllocator allocator, bool destroyRenderPass = false);
    bool createGBufferRenderPassAndFramebuffer(VulkanContext& context);
    bool createSharedPipelines(VulkanContext& context, vk::RenderPass swapchainRenderPass);
    bool createTonemapPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass);
    bool createSelectionHighlightPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass);
    void destroySharedPipelines(vk::Device device);
    void destroyOwnedResources(vk::Device dev, VmaAllocator alloc) noexcept;
    void updateScreenDescriptorSets(vk::Device device);
    void updateSelectionMaskDescriptors(vk::Device device);
    void updateMarqueeDescriptors(vk::Device device);
    void updateRayPickResultDescriptors(vk::Device device);
    void syncSelectionMaskForSlot(VulkanContext& context, uint32_t slot);
    bool computeGbufferPixelCoord(float normU, float normV, uint32_t& outPx, uint32_t& outPy) const;
    bool computeGbufferRectCoords(float normU0, float normV0, float normU1, float normV1, uint32_t& outX0,
                                  uint32_t& outY0, uint32_t& outX1, uint32_t& outY1) const;

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    vk::RenderPass m_swapchainRenderPass;
    vk::Extent2D m_displayExtent{0, 0};
    vk::Extent2D m_renderExtent{0, 0};

    vk::Sampler m_nearestSampler;
    vk::Sampler m_linearSampler;

    // 6-MRT G-Buffer (ALL storage-enabled!) + D32F raster depth + R32F RT clip depth
    GpuImage m_gWorldPosDepth;
    GpuImage m_gNormalRough;
    GpuImage m_gAlbedoMetal;
    GpuImage m_gEmissiveMatId;
    GpuImage m_gMotionGeoNorm;
    GpuImage m_gObjectId;
    GpuImage m_gDepth;
    GpuImage m_gClipDepth;
    vk::RenderPass m_gbufferRenderPass;
    vk::Framebuffer m_gbufferFramebuffer;

    // Shared Tier-A raw lighting, FP32 progressive/temporal accumulators, À-Trous & HDR Display
    GpuImage m_directEmissive;
    GpuImage m_rawIndirectDiff;
    GpuImage m_rawIndirectSpec;
    std::array<GpuImage, 2> m_accumDirect;
    std::array<GpuImage, 2> m_accumDiff;
    std::array<GpuImage, 2> m_accumSpec;
    std::array<GpuImage, 2> m_historyGeo;
    std::array<GpuImage, 2> m_atrousDirect;
    std::array<GpuImage, 2> m_atrousDiff;
    std::array<GpuImage, 2> m_atrousSpec;
    std::array<GpuImage, 2> m_hdrDisplay;
    std::array<GpuImage, 2> m_selectionMaskResolved;

    // Explicit tracked image layouts across arbitrary mode switches (0 Sync-Val / Validation hazards!)
    vk::ImageLayout m_gbufferLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageLayout m_gClipDepthLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    std::array<vk::ImageLayout, 2> m_accumLayout = {vk::ImageLayout::eShaderReadOnlyOptimal,
                                                    vk::ImageLayout::eShaderReadOnlyOptimal};
    std::array<vk::ImageLayout, 2> m_hdrDisplayLayout = {vk::ImageLayout::eShaderReadOnlyOptimal,
                                                         vk::ImageLayout::eShaderReadOnlyOptimal};

    // Tiny 64-byte dummy SSBO bound to lumen_atrous.comp bindings 11..12 when Lumen Surface Cache is released
    VulkanBuffer m_dummyStorageBuffer;

    // Per-frame-in-flight Uniform Buffers & Zero-Stall Cull Stats Readback
    std::array<UniformBuffer, kMaxFramesInFlight> m_frameUBOs;
    std::array<VulkanBuffer, kMaxFramesInFlight> m_cullCountReadback;
    std::array<void*, kMaxFramesInFlight> m_cullCountMapped{};
    std::array<uint32_t, kMaxFramesInFlight> m_cullSlotTotal{};
    std::array<uint32_t, kMaxFramesInFlight> m_cullSlotExtraVisible{};
    std::array<bool, kMaxFramesInFlight> m_cullSlotRecorded{};

    // Selection Mask & Async/Sync Picking Buffers
    std::array<VulkanBuffer, kMaxFramesInFlight> m_selectionMaskBuffers;
    std::array<void*, kMaxFramesInFlight> m_selectionMaskMapped{};
    std::array<uint64_t, kMaxFramesInFlight> m_selectionMaskSlotRev{};
    std::vector<uint32_t> m_selectionMaskCpuWords;
    uint64_t m_selectionMaskCpuRev = 0u;
    uint64_t m_selectionMaskLastResolvedRev = 0u;
    uint32_t m_selectionMaskWordCapacity = 0u;
    uint32_t m_selectionMaskInstanceCount = 0u;
    uint32_t m_selectionMaskParity = 0u;
    bool m_selectionHasAny = false;
    bool m_selectionOutlineEnabled = true;
    bool m_selectionMaskHistoryValid = false;
    bool m_lastFrameUsedSelectionMaskTaau = false;
    vk::ImageView m_boundSelectionMaskTaauDepthView;

    std::array<VulkanBuffer, kMaxFramesInFlight> m_pointPickReadback;
    std::array<void*, kMaxFramesInFlight> m_pointPickMapped{};
    VulkanBuffer m_pointPickSyncReadback;
    void* m_pointPickSyncMapped = nullptr;

    std::array<VulkanBuffer, kMaxFramesInFlight> m_marqueeGpuBitset;
    std::array<VulkanBuffer, kMaxFramesInFlight> m_marqueeReadback;
    std::array<void*, kMaxFramesInFlight> m_marqueeReadbackMapped{};
    uint32_t m_marqueeWordCapacity = 0u;

    std::array<VulkanBuffer, kMaxFramesInFlight> m_rayPickGpuResult;
    std::array<VulkanBuffer, kMaxFramesInFlight> m_rayPickReadback;
    std::array<void*, kMaxFramesInFlight> m_rayPickReadbackMapped{};

    // Wave 2 Subsystems
    GpuFrustumCuller m_frustumCuller;
    TemporalUpscaler m_temporalUpscaler;
    ThreadedCommandRecorder m_threadedRecorder;
    UpscalerConfig m_upscalerConfig{UpscalerBackend::None, 1.0f, 0.25f, true};
    GpuCullStats m_lastCullStats{};

    // Shared Descriptor Pool & Layouts (Set 0 + Denoise + Atrous + Tonemap + Selection + Picking)
    vk::DescriptorPool m_descriptorPool;
    vk::DescriptorSetLayout m_sceneSetLayout;
    vk::DescriptorSetLayout m_denoiseSetLayout;
    vk::DescriptorSetLayout m_atrousSetLayout;
    vk::DescriptorSetLayout m_tonemapSetLayout;
    vk::DescriptorSetLayout m_selectionHighlightSetLayout;
    vk::DescriptorSetLayout m_selectionMaskTaauSetLayout;
    vk::DescriptorSetLayout m_marqueeSetLayout;
    vk::DescriptorSetLayout m_rayPickSetLayout;

    SceneResourceBindings m_sceneResourceBindings{};
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_sceneSets;
    std::array<vk::DescriptorSet, 2> m_denoiseSets;
    std::array<std::array<vk::DescriptorSet, 4>, 2> m_atrousSets;
    std::array<vk::DescriptorSet, 2> m_tonemapSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_tonemapUpscaledSets;
    std::array<std::array<vk::DescriptorSet, 2>, kMaxFramesInFlight> m_selectionHighlightSets;
    std::array<std::array<vk::DescriptorSet, 2>, kMaxFramesInFlight> m_selectionMaskTaauSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_marqueeSets;
    std::array<vk::DescriptorSet, kMaxFramesInFlight> m_rayPickSets;

    // Shared Pipelines
    vk::PipelineLayout m_gbufferPipelineLayout;
    vk::Pipeline m_gbufferPipeline;
    vk::PipelineLayout m_denoisePipelineLayout;
    vk::Pipeline m_denoisePipeline;
    vk::PipelineLayout m_atrousPipelineLayout;
    vk::Pipeline m_atrousPipeline;
    vk::PipelineLayout m_tonemapPipelineLayout;
    vk::Pipeline m_tonemapPipeline;
    vk::PipelineLayout m_selectionHighlightPipelineLayout;
    vk::Pipeline m_selectionHighlightPipeline;
    vk::PipelineLayout m_selectionMaskTaauPipelineLayout;
    vk::Pipeline m_selectionMaskTaauPipeline;
    vk::PipelineLayout m_marqueePipelineLayout;
    vk::Pipeline m_marqueePipeline;
    vk::PipelineLayout m_rayPickPipelineLayout;
    vk::Pipeline m_rayPickPipeline;

    uint32_t m_maxBindlessTextures = kMaxBindlessTextures;
    uint32_t m_lastWrittenBindlessCount = 0u;
    uint32_t m_frameCounter = 0u;
    uint32_t m_lastWrittenParity = 0u;
    uint32_t m_lastTonemapSlot = 0u;
    uint32_t m_lastInstanceCount = 0u;
    glm::vec2 m_lastJitterUV{0.0f, 0.0f};
    DebugView m_lastDebugView = DebugView::Final;
    RenderMode m_lastRenderedMode = RenderMode::LumenGI;
    bool m_lastFrameUsedUpscaler = false;
    bool m_lastFrameUsedFp32Accum = false;
    bool m_lastFrameHadVolumetrics = false;
    bool m_hasValidCaptureFrame = false;
    bool m_gpuCullingEnabled = true;
    bool m_volumetricsEnabled = true;
    bool m_multithreadedRecording = false;
    bool m_cullDataUploaded = false;
    bool m_rtSupported = false;
    bool m_initialized = false;
};

} // namespace usd_vk
