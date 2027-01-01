#pragma once

#include "render/gi/gi_types.hpp"
#include "render/gi/lumen_gi_integrator.hpp"
#include "render/gi/path_denoiser.hpp"
#include "render/gi/path_tracer_integrator.hpp"
#include "render/gi/radiance_cache.hpp"
#include "render/gi/ray_tracer_integrator.hpp"
#include "render/gi/render_backbone.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace usd_vk {

class VulkanContext;

/**
 * @brief Modular 3-Gear Physical Rendering Orchestrator (`LumenGI` / `RayTracer` / `PathTracer`).
 *
 * Composes the shared `RenderBackbone` (6-MRT storage G-Buffer, `m_gClipDepth` + `activeDepthView`,
 * Set 0 `0..12`, `TemporalUpscaler`, Picking, Tonemap, Selection Outline) with mode-scoped
 * `IRenderIntegrator` instances (`LumenGIIntegrator`, `RayTracerIntegrator`, `PathTracerIntegrator`),
 * 100% MIT `SvgfPathDenoiser` (`IPathDenoiser`), and the 2028 `IRadianceCache` socket.
 *
 * Releases mode-exclusive VRAM pools (e.g., Lumen Surface Cache + Hi-Z pyramid) immediately upon
 * switching to `RayTracer` or `PathTracer` so 10 GB / 16 GB GPUs never hold competing pools resident.
 */
class LumenGIPipeline {
public:
    static constexpr uint32_t kMaxFramesInFlight = RenderBackbone::kMaxFramesInFlight;

    LumenGIPipeline() = default;
    ~LumenGIPipeline();

    LumenGIPipeline(const LumenGIPipeline&) = delete;
    LumenGIPipeline& operator=(const LumenGIPipeline&) = delete;

    [[nodiscard]] bool initialize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent);
    void cleanup(VulkanContext& context);

    bool resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent);
    bool resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, uint32_t newWidth, uint32_t newHeight);
    bool resize(VulkanContext& context, uint32_t newWidth, uint32_t newHeight);

    bool isInitialized() const { return m_initialized; }

    void resetTemporalHistory();
    void resetPathTracerAccumulation();
    void notifySceneDynamic(bool lightsChanged);
    void requestClearSurfaceCache();
    void setAnimationPlaying(bool playing) noexcept { m_animationPlaying = playing; }
    void setPtMisTestMode(uint32_t misMode) noexcept { m_pathTracerIntegrator.setMisTestMode(misMode); }

    // ========================================================================
    // Wave 2 GPU Feature Controls & Telemetry
    // ========================================================================

    void setGpuCullingEnabled(bool enabled);
    bool isGpuCullingEnabled() const { return m_backbone.isGpuCullingEnabled(); }
    GpuCullStats getGpuCullStats() const { return m_backbone.getGpuCullStats(); }

    void setVolumetricsEnabled(bool enabled) { m_backbone.setVolumetricsEnabled(enabled); }
    bool isVolumetricsEnabled() const { return m_backbone.isVolumetricsEnabled(); }

    void setMultithreadedRecording(bool enabled) { m_backbone.setMultithreadedRecording(enabled); }
    bool isMultithreadedRecording() const { return m_backbone.isMultithreadedRecording(); }
    uint32_t getRecorderWorkerCount() const { return m_backbone.getRecorderWorkerCount(); }

    bool setUpscalerConfig(VulkanContext& context, const UpscalerConfig& config);
    const UpscalerConfig& getUpscalerConfig() const { return m_backbone.getUpscalerConfig(); }
    bool isUpscalerActive() const { return m_backbone.isUpscalerActive(); }
    UpscalerBackend getActiveUpscalerBackend() const { return m_backbone.getActiveUpscalerBackend(); }

    void stageCullInstances(VulkanContext& context, const SceneGpuBridge& bridge) {
        m_backbone.stageCullInstances(context, bridge);
    }
    void updateCullInstances(VulkanContext& context, const SceneGpuBridge& bridge) {
        m_backbone.stageCullInstances(context, bridge);
    }
    void collectCompletedCullStats(VulkanContext& context, uint32_t frameSlot) {
        m_backbone.collectCompletedCullStats(context, frameSlot);
    }
    bool canDispatchAsyncComputeCull(const VulkanContext& context, const SceneGpuBridge& bridge) const {
        return m_backbone.canDispatchAsyncComputeCull(context, bridge);
    }
    void recordAsyncComputeCull(vk::CommandBuffer computeCmd, const VulkanContext& context,
                                const glm::mat4& unjitteredViewProj, uint32_t frameSlot = 0u) {
        m_backbone.recordAsyncComputeCull(computeCmd, context, unjitteredViewProj, frameSlot);
    }
    void invalidateCullSlot(uint32_t frameSlot) { m_backbone.invalidateCullSlot(frameSlot); }

    void updateSceneDescriptors(VulkanContext& context, const SceneGpuBridge& bridge, bool forceUpdateBindless = true);

    bool reloadShadersFromSource(VulkanContext& context, const std::filesystem::path& shaderDir, std::string& outError);

    void recordPreSwapchainPasses(vk::CommandBuffer cmd, VulkanContext& context, uint32_t frameSlot,
                                  SceneGpuBridge& bridge, const GpuFrameUniforms& frameUniforms,
                                  const glm::mat4& unjitteredViewProj, const LumenGISettings& settings,
                                  GpuProfiler* profiler = nullptr, bool asyncCullExecuted = false);

    void recordTonemapPass(vk::CommandBuffer cmd, vk::Extent2D swapchainExtent, const LumenGISettings& settings,
                           GpuProfiler* profiler = nullptr, uint32_t frameSlot = 0u) {
        m_backbone.recordTonemapPass(cmd, swapchainExtent, settings, profiler, frameSlot);
    }

    void updateSelectionMask(VulkanContext& context, const std::vector<uint32_t>& words, uint32_t instanceCount,
                             bool hasAnySelected) {
        m_backbone.updateSelectionMask(context, words, instanceCount, hasAnySelected);
    }
    void setSelectionOutlineEnabled(bool enabled) { m_backbone.setSelectionOutlineEnabled(enabled); }
    bool isSelectionOutlineEnabled() const { return m_backbone.isSelectionOutlineEnabled(); }
    void recordSelectionHighlightPass(vk::CommandBuffer cmd, VulkanContext& context, vk::Extent2D swapchainExtent,
                                      uint32_t frameSlot, bool enabled, GpuProfiler* profiler = nullptr) {
        m_backbone.recordSelectionHighlightPass(cmd, context, swapchainExtent, frameSlot, enabled, profiler);
    }

    // ========================================================================
    // GPU Picking
    // ========================================================================

    bool ensureMarqueeCapacity(VulkanContext& context, uint32_t instanceCount) {
        return m_backbone.ensureMarqueeCapacity(context, instanceCount);
    }
    bool recordPointPickCopy(vk::CommandBuffer cmd, uint32_t frameSlot, float normU, float normV,
                             GpuProfiler* profiler = nullptr) {
        return m_backbone.recordPointPickCopy(cmd, frameSlot, normU, normV, profiler);
    }
    bool collectPointPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
                                uint32_t& outTriangleIndex) const {
        return m_backbone.collectPointPickResult(context, frameSlot, outGpuInstIdPlusOne, outTriangleIndex);
    }
    bool readPointPickSync(VulkanContext& context, float normU, float normV, uint32_t& outGpuInstIdPlusOne,
                           uint32_t& outTriangleIndex) {
        return m_backbone.readPointPickSync(context, normU, normV, outGpuInstIdPlusOne, outTriangleIndex);
    }
    bool recordMarqueePick(vk::CommandBuffer cmd, uint32_t frameSlot, float normU0, float normV0, float normU1,
                           float normV1, uint32_t instanceCount, uint32_t& outWordCount,
                           GpuProfiler* profiler = nullptr) {
        return m_backbone.recordMarqueePick(cmd, frameSlot, normU0, normV0, normU1, normV1, instanceCount, outWordCount,
                                            profiler);
    }
    void collectMarqueePickResult(VulkanContext& context, uint32_t frameSlot, uint32_t instanceCount,
                                  uint32_t wordCount, std::vector<uint32_t>& outGpuInstIds) const {
        m_backbone.collectMarqueePickResult(context, frameSlot, instanceCount, wordCount, outGpuInstIds);
    }
    bool executeMarqueePickSync(VulkanContext& context, float normU0, float normV0, float normU1, float normV1,
                                uint32_t instanceCount, std::vector<uint32_t>& outGpuInstIds) {
        return m_backbone.executeMarqueePickSync(context, normU0, normV0, normU1, normV1, instanceCount, outGpuInstIds);
    }
    bool canDispatchRayPick(const SceneGpuBridge& bridge, bool forceDisableRT) const {
        return m_backbone.canDispatchRayPick(bridge, forceDisableRT);
    }
    bool recordRayPick(vk::CommandBuffer cmd, uint32_t frameSlot, const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                       float tMin, float tMax, bool skipTransparentGlass,
                       const std::vector<uint32_t>& excludeGpuInstIds, uint32_t instanceCount, uint32_t materialCount,
                       GpuProfiler* profiler = nullptr) {
        return m_backbone.recordRayPick(cmd, frameSlot, rayOrigin, rayDir, tMin, tMax, skipTransparentGlass,
                                        excludeGpuInstIds, instanceCount, materialCount, profiler);
    }
    bool collectRayPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
                              uint32_t& outTriangleIndex, float& outHitT) const {
        return m_backbone.collectRayPickResult(context, frameSlot, outGpuInstIdPlusOne, outTriangleIndex, outHitT);
    }
    bool executeRayPickSync(VulkanContext& context, const glm::vec3& rayOrigin, const glm::vec3& rayDir, float tMin,
                            float tMax, bool skipTransparentGlass, const std::vector<uint32_t>& excludeGpuInstIds,
                            uint32_t instanceCount, uint32_t materialCount, uint32_t& outGpuInstIdPlusOne,
                            uint32_t& outTriangleIndex, float& outHitT) {
        return m_backbone.executeRayPickSync(context, rayOrigin, rayDir, tMin, tMax, skipTransparentGlass,
                                             excludeGpuInstIds, instanceCount, materialCount, outGpuInstIdPlusOne,
                                             outTriangleIndex, outHitT);
    }

    // ========================================================================
    // Capture & RT/PT Telemetry Accessors
    // ========================================================================

    bool hasValidCaptureFrame() const { return m_backbone.hasValidCaptureFrame(); }
    glm::vec2 getLastJitterUV() const { return m_backbone.getLastJitterUV(); }
    uint32_t getLastInstanceCount() const { return m_backbone.getLastInstanceCount(); }

    bool captureLinearHDR(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                          std::vector<float>& outRgbaFloat) const {
        return m_backbone.captureLinearHDR(context, outWidth, outHeight, outRgbaFloat);
    }
    bool capturePathTracerTierAFp32(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                    std::vector<float>& outDirect, std::vector<float>& outIndirectDiff,
                                    std::vector<float>& outIndirectSpec) const {
        return m_backbone.capturePathTracerTierAFp32(context, outWidth, outHeight, outDirect, outIndirectDiff,
                                                     outIndirectSpec);
    }
    bool captureTonemappedRGBA8(VulkanContext& context, const LumenGISettings& settings, uint32_t& outWidth,
                                uint32_t& outHeight, std::vector<uint8_t>& outRgba8) const {
        return m_backbone.captureTonemappedRGBA8(context, settings, outWidth, outHeight, outRgba8);
    }
    bool saveScreenshotPNG(VulkanContext& context, const LumenGISettings& settings,
                           const std::filesystem::path& outputPath) const {
        return m_backbone.saveScreenshotPNG(context, settings, outputPath);
    }
    bool saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const {
        return m_backbone.saveScreenshotEXR(context, outputPath);
    }

    uint32_t getAccumulatedFrameIndex() const { return m_backbone.getFrameCounter(); }
    vk::Extent2D getExtent() const { return m_backbone.getDisplayExtent(); }
    vk::Extent2D getRenderExtent() const { return m_backbone.getRenderExtent(); }
    vk::RenderPass getGBufferRenderPass() const { return m_backbone.getGBufferRenderPass(); }
    vk::PipelineLayout getGBufferPipelineLayout() const { return m_backbone.getGBufferPipelineLayout(); }
    vk::ImageView getActiveDepthView() const { return m_backbone.getLastActiveDepthView(); }

    uint32_t getPtAccumulatedSamples() const noexcept { return m_pathTracerIntegrator.getAccumulatedSamples(); }
    uint64_t getPtDispatchCount() const noexcept { return m_pathTracerIntegrator.getTotalDispatchCount(); }
    bool isPtConvergedIdle() const noexcept { return m_pathTracerIntegrator.isConvergedIdle(); }
    bool isHardwareSERActive() const noexcept { return m_pathTracerIntegrator.wasHardwareSERUsedLastFrame(); }
    bool isHardwareSERReady() const noexcept { return m_pathTracerIntegrator.isHardwareSERReady(); }
    bool enableSerPipelineForTest(VulkanContext& context) {
        return m_pathTracerIntegrator.enableSerPipelineForTest(context, m_backbone);
    }
    uint64_t getModeExclusiveVramBytes() const noexcept;
    bool isLumenModeResourcesResident() const noexcept { return m_lumenIntegrator.isModeResourcesResident(); }

    RenderBackbone& getBackbone() noexcept { return m_backbone; }
    const RenderBackbone& getBackbone() const noexcept { return m_backbone; }
    SvgfPathDenoiser& getPathDenoiser() noexcept { return m_svgfDenoiser; }
    const SvgfPathDenoiser& getPathDenoiser() const noexcept { return m_svgfDenoiser; }
    IRadianceCache& getRadianceCache() noexcept { return m_radianceCache; }

private:
    IRenderIntegrator* resolveIntegratorForMode(RenderMode requestedMode, bool canUseHardwareRT);

    RenderBackbone m_backbone;
    LumenGIIntegrator m_lumenIntegrator;
    RayTracerIntegrator m_rayTracerIntegrator;
    PathTracerIntegrator m_pathTracerIntegrator;
    SvgfPathDenoiser m_svgfDenoiser;
    NullRadianceCache m_radianceCache;

    IRenderIntegrator* m_activeIntegrator = nullptr;
    bool m_gpuCullingUserOverridden = false;
    bool m_resetHistoryRequested = true;
    bool m_lightsChangedThisFrame = false;
    bool m_animationPlaying = false;
    bool m_warnedRtFallback = false;
    uint32_t m_sceneDynamicCooldown = 0u;
    glm::mat4 m_lastUnjitteredViewProj{1.0f};
    bool m_hasLastUnjitteredViewProj = false;
    glm::vec4 m_lastGiParams0{0.0f};
    float m_lastBounceGain = 0.0f;
    uint32_t m_lastGiFlagsMask = 0u;
    VulkanContext* m_context = nullptr;
    bool m_initialized = false;
};

} // namespace usd_vk
