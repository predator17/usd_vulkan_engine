#include "render/gi/lumen_gi_pipeline.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace usd_vk {

LumenGIPipeline::~LumenGIPipeline() {
    if (m_initialized && m_context != nullptr && m_context->isInitialized()) {
        try {
            cleanup(*m_context);
        } catch (...) {
            m_initialized = false;
            m_context = nullptr;
        }
    }
}

bool LumenGIPipeline::initialize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent) {
    if (m_initialized) {
        return true;
    }
    m_context = &context;

    if (!m_gpuCullingUserOverridden) {
        m_backbone.setGpuCullingEnabled(context.supportsDrawIndirectCount() &&
                                        context.supportsDrawIndirectFirstInstance());
    }

    if (!m_backbone.initialize(context, swapchainRenderPass, extent)) {
        return false;
    }

    if (!m_lumenIntegrator.initialize(context, m_backbone) || !m_rayTracerIntegrator.initialize(context, m_backbone) ||
        !m_pathTracerIntegrator.initialize(context, m_backbone)) {
        SPDLOG_ERROR("LumenGIPipeline::initialize: Failed to initialize modular integrators");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    // Activate LumenGI mode-exclusive pools initially (released automatically on switch to RayTracer/PathTracer)
    if (!m_lumenIntegrator.ensureModeResources(context, m_backbone)) {
        SPDLOG_ERROR("LumenGIPipeline::initialize: Failed to allocate initial LumenGI mode resources");
        m_initialized = true;
        cleanup(context);
        return false;
    }
    m_activeIntegrator = &m_lumenIntegrator;

    m_resetHistoryRequested = true;
    m_lightsChangedThisFrame = false;
    m_sceneDynamicCooldown = 0u;
    m_hasLastUnjitteredViewProj = false;
    m_warnedRtFallback = false;
    m_initialized = true;

    SPDLOG_INFO(
        "LumenGIPipeline: Initialized 3-gear backbone (render={}x{}, display={}x{}, RT={}, HwSER={}, "
        "GpuCull={}, Upscaler={})",
        m_backbone.getRenderExtent().width, m_backbone.getRenderExtent().height, m_backbone.getDisplayExtent().width,
        m_backbone.getDisplayExtent().height, m_backbone.supportsRayTracing() ? "ON" : "OFF",
        m_pathTracerIntegrator.isHardwareSERReady() ? "ON" : "OFF", m_backbone.isGpuCullingEnabled() ? "ON" : "OFF",
        TemporalUpscaler::getBackendName(m_backbone.getActiveUpscalerBackend()));
    return true;
}

void LumenGIPipeline::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    m_radianceCache.cleanup(context);
    m_svgfDenoiser.cleanup(context, m_backbone);
    m_pathTracerIntegrator.cleanup(context);
    m_rayTracerIntegrator.cleanup(context);
    m_lumenIntegrator.cleanup(context);
    m_backbone.cleanup(context);

    m_activeIntegrator = nullptr;
    m_context = nullptr;
    m_initialized = false;
}

bool LumenGIPipeline::resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent) {
    if (!m_initialized) {
        return false;
    }
    if (!m_backbone.resize(context, swapchainRenderPass, extent)) {
        return false;
    }
    m_lumenIntegrator.onResize(context, m_backbone);
    m_rayTracerIntegrator.onResize(context, m_backbone);
    m_pathTracerIntegrator.onResize(context, m_backbone);
    m_svgfDenoiser.onResize(context, m_backbone);
    resetTemporalHistory();
    return true;
}

bool LumenGIPipeline::resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, uint32_t newWidth,
                             uint32_t newHeight) {
    return resize(context, swapchainRenderPass, vk::Extent2D{newWidth, newHeight});
}

bool LumenGIPipeline::resize(VulkanContext& context, uint32_t newWidth, uint32_t newHeight) {
    return resize(context, vk::RenderPass(), vk::Extent2D{newWidth, newHeight});
}

bool LumenGIPipeline::setUpscalerConfig(VulkanContext& context, const UpscalerConfig& config) {
    bool targetsRecreated = false;
    if (!m_backbone.setUpscalerConfig(context, config, &targetsRecreated)) {
        return false;
    }
    if (m_initialized && targetsRecreated) {
        m_lumenIntegrator.onResize(context, m_backbone);
        m_rayTracerIntegrator.onResize(context, m_backbone);
        m_pathTracerIntegrator.onResize(context, m_backbone);
        m_svgfDenoiser.onResize(context, m_backbone);
        resetTemporalHistory();
    }
    return true;
}

void LumenGIPipeline::setGpuCullingEnabled(bool enabled) {
    m_gpuCullingUserOverridden = true;
    m_backbone.setGpuCullingEnabled(enabled);
}

void LumenGIPipeline::resetTemporalHistory() {
    m_resetHistoryRequested = true;
    m_sceneDynamicCooldown = 0u;
    m_lightsChangedThisFrame = false;
    m_hasLastUnjitteredViewProj = false;
    m_backbone.resetTemporalHistory();
    m_pathTracerIntegrator.resetAccumulation();
}

void LumenGIPipeline::resetPathTracerAccumulation() {
    m_pathTracerIntegrator.resetAccumulation();
    m_resetHistoryRequested = true;
}

void LumenGIPipeline::notifySceneDynamic(bool lightsChanged) {
    m_sceneDynamicCooldown = std::max(m_sceneDynamicCooldown, 24u);
    if (lightsChanged) {
        m_lightsChangedThisFrame = true;
    }
    m_pathTracerIntegrator.resetAccumulation();
}

void LumenGIPipeline::requestClearSurfaceCache() {
    m_lumenIntegrator.requestClearSurfaceCache();
    m_pathTracerIntegrator.resetAccumulation();
}

void LumenGIPipeline::updateSceneDescriptors(VulkanContext& context, const SceneGpuBridge& bridge,
                                             bool forceUpdateBindless) {
    if (!m_initialized || !bridge.isInitialized() || context.isDeviceLost()) {
        return;
    }
    m_backbone.updateSceneDescriptors(context, bridge, forceUpdateBindless);
    m_lumenIntegrator.onSceneDescriptorsUpdated(context, m_backbone, bridge);
    m_rayTracerIntegrator.onSceneDescriptorsUpdated(context, m_backbone, bridge);
    m_pathTracerIntegrator.onSceneDescriptorsUpdated(context, m_backbone, bridge);
}

bool LumenGIPipeline::reloadShadersFromSource(VulkanContext& context, const std::filesystem::path& shaderDir,
                                              std::string& outError) {
    if (!m_initialized) {
        outError = "LumenGIPipeline is not initialized";
        return false;
    }
    if (!m_backbone.reloadSharedShadersFromSource(context, shaderDir, outError) ||
        !m_lumenIntegrator.reloadShaders(context, m_backbone, shaderDir, outError) ||
        !m_rayTracerIntegrator.reloadShaders(context, m_backbone, shaderDir, outError) ||
        !m_pathTracerIntegrator.reloadShaders(context, m_backbone, shaderDir, outError)) {
        return false;
    }
    resetTemporalHistory();
    requestClearSurfaceCache();
    outError.clear();
    return true;
}

uint64_t LumenGIPipeline::getModeExclusiveVramBytes() const noexcept {
    return m_lumenIntegrator.getModeExclusiveVramBytes() + m_rayTracerIntegrator.getModeExclusiveVramBytes() +
           m_pathTracerIntegrator.getModeExclusiveVramBytes() + m_svgfDenoiser.getGuideBufferVramBytes();
}

IRenderIntegrator* LumenGIPipeline::resolveIntegratorForMode(RenderMode requestedMode, bool canUseHardwareRT) {
    if (requestedMode == RenderMode::RayTracer) {
        if (canUseHardwareRT && m_rayTracerIntegrator.isReadyForHardwareRT()) {
            return &m_rayTracerIntegrator;
        }
        if (!m_warnedRtFallback) {
            SPDLOG_WARN("LumenGIPipeline: Hardware RT unavailable for RayTracer mode; falling back to non-RT gear");
            m_warnedRtFallback = true;
        }
        return &m_lumenIntegrator;
    }
    if (requestedMode == RenderMode::PathTracer) {
        if (canUseHardwareRT && m_pathTracerIntegrator.isReadyForHardwareRT()) {
            return &m_pathTracerIntegrator;
        }
        if (!m_warnedRtFallback) {
            SPDLOG_WARN("LumenGIPipeline: Hardware RT unavailable for PathTracer mode; falling back to non-RT gear");
            m_warnedRtFallback = true;
        }
        return &m_lumenIntegrator;
    }
    return &m_lumenIntegrator;
}

void LumenGIPipeline::recordPreSwapchainPasses(vk::CommandBuffer cmd, VulkanContext& context, uint32_t frameSlot,
                                               SceneGpuBridge& bridge, const GpuFrameUniforms& frameUniforms,
                                               const glm::mat4& unjitteredViewProj, const LumenGISettings& settings,
                                               GpuProfiler* profiler, bool asyncCullExecuted) {
    if (!m_initialized) {
        return;
    }

    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    const uint32_t parity = m_backbone.getFrameCounter() & 1u;
    const bool useRT = m_backbone.supportsRayTracing() && !settings.forceDisableRT && bridge.isRayTracingActive() &&
                       bridge.getAccelStructures().hasValidTLAS();

    // 1. Mode-scoped VRAM transition (frees competing mode pools before activating new mode!)
    IRenderIntegrator* targetIntegrator = resolveIntegratorForMode(settings.renderMode, useRT);
    if (targetIntegrator != m_activeIntegrator) {
        if (m_activeIntegrator) {
            m_activeIntegrator->releaseModeResources(context, m_backbone);
        }
        if (targetIntegrator->ensureModeResources(context, m_backbone)) {
            m_activeIntegrator = targetIntegrator;
            m_activeIntegrator->onSceneDescriptorsUpdated(context, m_backbone, bridge);
            resetTemporalHistory();
        } else {
            SPDLOG_ERROR("LumenGIPipeline: Failed to activate mode '{}'; reverting to LumenGI",
                         targetIntegrator->name());
            (void)m_lumenIntegrator.ensureModeResources(context, m_backbone);
            m_activeIntegrator = &m_lumenIntegrator;
        }
    }

    // 2. Detect unjittered camera motion or GI parameter changes cleanly (immune to Halton jitter!)
    bool cameraOrGiChanged = false;
    const uint32_t curGiFlagsMask =
        (useRT ? kFrameFlagRTActive : 0u) |
        (frameUniforms.flags.z & (kFrameFlagSSGIEnabled | kFrameFlagCacheEnabled | kFrameFlagDenoiseEnabled));
    if (m_hasLastUnjitteredViewProj && !m_resetHistoryRequested) {
        float maxMatDiff = 0.0f;
        for (int col = 0; col < 4; ++col) {
            const glm::vec4 d = glm::abs(unjitteredViewProj[col] - m_lastUnjitteredViewProj[col]);
            maxMatDiff = std::max(maxMatDiff, std::max(std::max(d.x, d.y), std::max(d.z, d.w)));
        }
        const bool giParamsChanged = (glm::length(frameUniforms.giParams0 - m_lastGiParams0) > 1e-5f) ||
                                     (std::abs(frameUniforms.giParams1.y - m_lastBounceGain) > 1e-5f) ||
                                     (curGiFlagsMask != m_lastGiFlagsMask);
        if (maxMatDiff > 1e-5f || giParamsChanged) {
            cameraOrGiChanged = true;
            m_sceneDynamicCooldown = std::max(m_sceneDynamicCooldown, 24u);
        }
    }
    if (m_resetHistoryRequested) {
        m_sceneDynamicCooldown = 0u;
        m_lightsChangedThisFrame = false;
    }
    const bool sceneDynamic = (m_sceneDynamicCooldown > 0u) || cameraOrGiChanged;
    const bool lightsChangedNow = m_lightsChangedThisFrame;
    const bool isPathTracerActive = (m_activeIntegrator == &m_pathTracerIntegrator);

    // Resolve effective RenderMode BEFORE uploading FrameUBO so non-RT fallbacks from
    // RayTracer / PathTracer cleanly route both shader logic and activeDepthView to LumenGI (m_gDepth).
    RenderMode effectiveMode = settings.renderMode;
    if (m_activeIntegrator == &m_rayTracerIntegrator) {
        effectiveMode = RenderMode::RayTracer;
    } else if (isPathTracerActive) {
        effectiveMode = RenderMode::PathTracer;
    } else if (settings.renderMode == RenderMode::RayTracer || settings.renderMode == RenderMode::PathTracer) {
        effectiveMode = RenderMode::LumenGI;
    }
    LumenGISettings effectiveSettings = settings;
    effectiveSettings.renderMode = effectiveMode;

    // When PathTracer transitions from stationary FP32 progressive radiance accumulation into live-motion
    // SVGF denoising, force a 1-frame SVGF temporal history reset so lumen_denoise.comp never blends
    // un-demodulated progressive radiance with demodulated SVGF irradiance!
    const bool ptIsLiveMotion = cameraOrGiChanged || lightsChangedNow || m_animationPlaying;
    const bool ptEnteringLiveSvgf = isPathTracerActive && m_pathTracerIntegrator.lastFrameUsedFp32Progressive() &&
                                    ptIsLiveMotion && (settings.ptDenoiserMode == PathDenoiserMode::SvgfAtrous);
    const bool effectiveResetHistory = m_resetHistoryRequested || ptEnteringLiveSvgf;

    // 3. Upload FrameUBO
    GpuFrameUniforms ubo = frameUniforms;
    ubo.counts.w = m_backbone.getFrameCounter();
    ubo.flags.x = static_cast<uint32_t>(effectiveMode);
    if (effectiveResetHistory)
        ubo.flags.z |= kFrameFlagResetHistory;
    if (useRT)
        ubo.flags.z |= kFrameFlagRTActive;
    else
        ubo.flags.z &= ~kFrameFlagRTActive;
    if (sceneDynamic)
        ubo.flags.z |= kFrameFlagSceneDynamic;
    else
        ubo.flags.z &= ~kFrameFlagSceneDynamic;
    if (lightsChangedNow)
        ubo.flags.z |= kFrameFlagLightsChanged;
    else
        ubo.flags.z &= ~kFrameFlagLightsChanged;
    m_backbone.uploadFrameUniforms(context, slot, ubo);

    // 4. Pass 0a: Batched Scene Staging Copies + GPU Skinning + Dynamic BLAS/TLAS
    if (bridge.hasPendingFrameUpdates()) {
        if (profiler)
            profiler->beginScope(cmd, slot, "SceneSync");
        bridge.recordPendingFrameUpdates(cmd, context, slot);
        if (profiler)
            profiler->endScope(cmd, slot, "SceneSync");
    }

    // 5. Execute active IRenderIntegrator (Stage 1 Physical RT/PT + Stage 2 Denoiser)
    IntegratorFrameContext frameCtx{};
    frameCtx.frameSlot = slot;
    frameCtx.parity = parity;
    frameCtx.bridge = &bridge;
    frameCtx.frameUniforms = &ubo;
    frameCtx.unjitteredViewProj = unjitteredViewProj;
    frameCtx.settings = &effectiveSettings;
    frameCtx.profiler = profiler;
    frameCtx.denoiser = &m_svgfDenoiser;
    frameCtx.useRT = useRT;
    frameCtx.asyncCullExecuted = asyncCullExecuted;
    frameCtx.cameraOrGiChanged = cameraOrGiChanged;
    frameCtx.sceneDynamic = sceneDynamic;
    frameCtx.lightsChanged = lightsChangedNow;
    frameCtx.animationPlaying = m_animationPlaying;
    frameCtx.resetHistory = effectiveResetHistory;

    m_radianceCache.setPaused(isPathTracerActive && !sceneDynamic && !m_animationPlaying);

    m_activeIntegrator->recordPass(cmd, context, m_backbone, frameCtx);

    // If PathTracer hit its mandatory thermal idle-sleep cap, present the cached converged image at ~0% GPU!
    if (isPathTracerActive && m_pathTracerIntegrator.lastFrameSkippedForThermalIdle()) {
        m_lastUnjitteredViewProj = unjitteredViewProj;
        m_hasLastUnjitteredViewProj = true;
        m_lastGiParams0 = frameUniforms.giParams0;
        m_lastBounceGain = frameUniforms.giParams1.y;
        m_lastGiFlagsMask = curGiFlagsMask;
        m_lightsChangedThisFrame = false;
        m_resetHistoryRequested = false;
        return;
    }

    const uint32_t outputParity = isPathTracerActive ? m_pathTracerIntegrator.getLastActiveParity() : parity;

    // 6. Post-lighting passes (Volumetrics + TemporalUpscaler + Display-Res Selection Mask TAAU routed via activeDepthView)
    m_backbone.recordPostLightingPasses(cmd, context, slot, outputParity, bridge, ubo, frameUniforms, effectiveSettings,
                                        sceneDynamic, lightsChangedNow, effectiveResetHistory,
                                        /*hdrAlreadyReadOnly=*/false, profiler);

    const bool usedFp32Accum = isPathTracerActive && m_pathTracerIntegrator.lastFrameUsedFp32Progressive();
    m_backbone.setFrameStatePostRecord(effectiveMode, outputParity, usedFp32Accum, settings.debugView,
                                       glm::vec2(frameUniforms.jitterParams.x, frameUniforms.jitterParams.y),
                                       bridge.getInstanceCount());

    m_lastUnjitteredViewProj = unjitteredViewProj;
    m_hasLastUnjitteredViewProj = true;
    m_lastGiParams0 = frameUniforms.giParams0;
    m_lastBounceGain = frameUniforms.giParams1.y;
    m_lastGiFlagsMask = curGiFlagsMask;
    if (m_sceneDynamicCooldown > 0u) {
        --m_sceneDynamicCooldown;
    }
    m_lightsChangedThisFrame = false;
    m_resetHistoryRequested = false;
    m_backbone.incrementFrameCounter();
}

} // namespace usd_vk
