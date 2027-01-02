#pragma once

#include "render/gi/render_integrator.hpp"
#include "render/vulkan_buffer.hpp"

#include <vulkan/vulkan.hpp>

#include <array>
#include <cstdint>

namespace usd_vk {

/**
 * @brief Phase 2A Unbiased Progressive Path Tracer (`RenderMode::PathTracer`) with
 *        Single-Source Cross-Vendor Hardware SER Fast-Path (`VK_EXT_ray_tracing_invocation_reorder` v2).
 *
 * Key properties:
 *  - Shares 100% of `rt/path_tracer_core.glsl`, `rt/rt_hit_eval.glsl`, `rt/rt_light_sampling.glsl`,
 *    `rt/hair_bcsdf.glsl`, and `openpbr_bsdf.glsl` between:
 *      - `rt/path_tracer.comp` (compute fallback: RTX 3080 Ampere / RDNA 2-3)
 *      - `rt/path_tracer.rgen` (1-record RayGen-only SBT with `reorderThreadEXT`, strictly activated
 *        when `VulkanContext::hasHardwareSER() && VulkanContext::supportsRayTracingPipeline()`)
 *  - Reuses `RenderBackbone`'s existing FP32 `R32G32B32A32_SFLOAT` `m_accumDirect/Diff/Spec[2]`
 *    (0 extra VRAM, exact Tier-A separation, unclipped IEEE-754 FP32 `--exr-out`).
 *  - Locks the 6-MRT G-Buffer + `m_gClipDepth` to Sample 0's unjittered pixel-center primary ray
 *    during stationary accumulation (`#9`/`#35` zero selection/contour boiling).
 *  - Delivers live MIT SVGF denoised preview while moving, clean unbiased FP32 progressive convergence
 *    when paused, and mandatory laptop thermal idle-sleep once `accumulatedSamples >= maxAccumulatedSamples`.
 */
class PathTracerIntegrator final : public IRenderIntegrator {
public:
    PathTracerIntegrator() = default;
    ~PathTracerIntegrator() override = default;

    [[nodiscard]] RenderMode mode() const noexcept override { return RenderMode::PathTracer; }
    [[nodiscard]] const char* name() const noexcept override { return "PathTracer"; }

    [[nodiscard]] bool initialize(VulkanContext& context, RenderBackbone& backbone) override;
    [[nodiscard]] bool ensureModeResources(VulkanContext& context, RenderBackbone& backbone) override;
    void releaseModeResources(VulkanContext& context, RenderBackbone& backbone) override;
    [[nodiscard]] uint64_t getModeExclusiveVramBytes() const noexcept override;

    void onResize(VulkanContext& context, RenderBackbone& backbone) override;
    void onSceneDescriptorsUpdated(VulkanContext& context, const RenderBackbone& backbone,
                                   const SceneGpuBridge& bridge) override;
    [[nodiscard]] bool reloadShaders(VulkanContext& context, RenderBackbone& backbone,
                                     const std::filesystem::path& shaderDir, std::string& outError) override;

    void recordPass(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                    const IntegratorFrameContext& frameCtx) override;

    void cleanup(VulkanContext& context) override;

    void resetAccumulation() noexcept;

    /// Diagnostic MIS estimator selector for anti-loophole variance tests:
    ///   0 = NEE + Veach MIS (default production unbiased)
    ///   1 = BSDF-only (unbiased, no NEE)
    ///   2 = NEE-only (unbiased, no MIS on non-delta bounces)
    void setMisTestMode(uint32_t misMode) noexcept;
    [[nodiscard]] uint32_t getMisTestMode() const noexcept { return m_misTestMode; }

    [[nodiscard]] bool isReadyForHardwareRT() const noexcept {
        return m_initialized && m_ptCompPipeline && m_ptAccumPipeline && static_cast<bool>(m_lastBoundTlas);
    }
    [[nodiscard]] bool isHardwareSERReady() const noexcept { return m_serPipelineReady; }
    [[nodiscard]] bool wasHardwareSERUsedLastFrame() const noexcept { return m_lastFrameUsedSER; }

    /// Test-only helper to construct and exercise the 1-record Hardware SER `.rgen` pipeline
    /// on GPUs that expose `VK_EXT_ray_tracing_invocation_reorder` (even with `NONE_EXT` hint,
    /// e.g. RTX 3080 Ampere) for `.rgen` vs `.comp` radiometric bit-parity verification.
    [[nodiscard]] bool enableSerPipelineForTest(VulkanContext& context, const RenderBackbone& backbone);
    [[nodiscard]] uint32_t getAccumulatedSamples() const noexcept { return m_accumulatedSamples; }
    [[nodiscard]] uint64_t getTotalDispatchCount() const noexcept { return m_totalDispatchCount; }
    [[nodiscard]] bool isConvergedIdle() const noexcept { return m_convergedIdle; }
    [[nodiscard]] bool lastFrameSkippedForThermalIdle() const noexcept { return m_lastFrameSkippedForThermalIdle; }
    [[nodiscard]] bool lastFrameUsedFp32Progressive() const noexcept { return m_lastFrameUsedFp32Progressive; }
    [[nodiscard]] uint32_t getLastActiveParity() const noexcept { return m_lastActiveParity; }

private:
    bool createDescriptorsAndPipelines(VulkanContext& context, const RenderBackbone& backbone);
    bool createHardwareSerPipelineAndSbt(VulkanContext& context, const RenderBackbone& backbone,
                                         const std::vector<uint32_t>* overrideSpirv = nullptr);
    void destroyHardwareSerResources(VulkanContext& context);
    void updateScreenDescriptors(vk::Device device, const RenderBackbone& backbone);
    void updateTlasDescriptors(vk::Device device, const SceneGpuBridge& bridge);
    uint64_t computePtSettingsHash(const LumenGISettings& settings) const noexcept;

    vk::Device m_device;
    bool m_initialized = false;
    bool m_rtSupported = false;
    bool m_rtPipelineSupported = false;
    bool m_hwSerSupported = false;
    bool m_serPipelineReady = false;
    vk::AccelerationStructureKHR m_lastBoundTlas;

    vk::DescriptorPool m_descriptorPool;
    vk::DescriptorSetLayout m_ptSetLayout;
    vk::DescriptorSetLayout m_accumSetLayout;
    std::array<vk::DescriptorSet, 2> m_ptSets;
    std::array<vk::DescriptorSet, 2> m_accumSets;

    vk::PipelineLayout m_ptCompPipelineLayout;
    vk::Pipeline m_ptCompPipeline;
    vk::PipelineLayout m_ptAccumPipelineLayout;
    vk::Pipeline m_ptAccumPipeline;

    // 1-record Hardware SER RayGen-only RT pipeline (created ONLY when hasHardwareSER() == true)
    vk::PipelineLayout m_ptSerPipelineLayout;
    vk::Pipeline m_ptSerPipeline;
    VulkanBuffer m_ptSerSbtBuffer;
    VkStridedDeviceAddressRegionKHR m_serRaygenRegion{};
    PFN_vkCreateRayTracingPipelinesKHR m_pfnCreateRayTracingPipelinesKHR = nullptr;
    PFN_vkGetRayTracingShaderGroupHandlesKHR m_pfnGetRayTracingShaderGroupHandlesKHR = nullptr;
    PFN_vkCmdTraceRaysKHR m_pfnCmdTraceRaysKHR = nullptr;

    // Progressive accumulation & mandatory laptop thermal idle-sleep state
    uint32_t m_accumulatedSamples = 0u;
    uint64_t m_totalDispatchCount = 0ull;
    uint32_t m_lastActiveParity = 0u;
    uint32_t m_misTestMode = 0u;
    uint64_t m_lastPtSettingsHash = 0ull;
    DebugView m_lastDebugView = DebugView::Final;
    bool m_hasConvergedFrame = false;
    bool m_convergedIdle = false;
    bool m_lastFrameSkippedForThermalIdle = false;
    bool m_lastFrameUsedFp32Progressive = false;
    bool m_lastFrameUsedSER = false;
};

} // namespace usd_vk
