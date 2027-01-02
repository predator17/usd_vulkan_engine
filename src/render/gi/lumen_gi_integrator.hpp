#pragma once

#include "render/gi/path_denoiser.hpp"
#include "render/gi/render_integrator.hpp"
#include "render/vulkan_buffer.hpp"

#include <vulkan/vulkan.hpp>

#include <array>
#include <cstdint>
#include <vector>

namespace usd_vk {

/**
 * @brief Hybrid Hardware-RT Lumen-Style Global Illumination Integrator (`RenderMode::LumenGI`,
 *        also serving `OpenPBR`, `Solid`, `Wireframe`, and non-RT fallback).
 *
 * Owns mode-exclusive GPU memory pools:
 *  - Persistent World-Space Surface Cache SSBOs (`m_cacheCells`, `m_cacheTotal[2]`, `m_cacheIndirect[2]`)
 *  - Hi-Z Min/Max Depth Pyramid (`m_hizPyramid`, `m_hizMipViews`)
 *  - Hi-Z, Surface Cache, Gather-RT, and Gather-Fallback compute pipelines & descriptor sets
 *
 * Releasing these resources via `releaseModeResources()` when switching to `RayTracer` or
 * `PathTracer` reclaims ~36+ MiB of VRAM immediately while keeping `RenderBackbone`'s
 * `lumen_atrous.comp` safely bound to the 64-byte dummy SSBO.
 */
class LumenGIIntegrator final : public IRenderIntegrator {
public:
    static constexpr uint32_t kMaxHiZMips = 8u;

    LumenGIIntegrator() = default;
    ~LumenGIIntegrator() override = default;

    [[nodiscard]] RenderMode mode() const noexcept override { return RenderMode::LumenGI; }
    [[nodiscard]] const char* name() const noexcept override { return "LumenGI"; }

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

    void requestClearSurfaceCache() noexcept { m_pendingClearSurfaceCache = true; }
    [[nodiscard]] bool isModeResourcesResident() const noexcept { return m_modeResourcesResident; }

private:
    bool createDescriptorLayoutsAndPool(VulkanContext& context, const RenderBackbone& backbone);
    bool createPipelines(VulkanContext& context, const RenderBackbone& backbone);
    bool createModeExclusivePools(VulkanContext& context, RenderBackbone& backbone);
    void destroyModeExclusivePools(VulkanContext& context, RenderBackbone& backbone);
    void updateModeDescriptors(vk::Device device, const RenderBackbone& backbone);
    void updateTlasDescriptors(vk::Device device, const SceneGpuBridge& bridge);

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    bool m_rtPipelinesCreated = false;
    bool m_initialized = false;
    bool m_modeResourcesResident = false;
    bool m_pendingClearSurfaceCache = true;
    uint32_t m_surfaceCacheAge = 0u;
    vk::AccelerationStructureKHR m_lastBoundTlas;

    // Mode-exclusive pools (freed when switching to RayTracer or PathTracer!)
    GpuImage m_hizPyramid;
    std::vector<vk::ImageView> m_hizMipViews;
    uint32_t m_hizMipLevels = 1u;

    VulkanBuffer m_cacheCells;
    std::array<VulkanBuffer, 2> m_cacheTotal;
    std::array<VulkanBuffer, 2> m_cacheIndirect;

    // Descriptors & Pipelines
    vk::DescriptorPool m_descriptorPool;
    vk::DescriptorSetLayout m_hizSetLayout;
    vk::DescriptorSetLayout m_cacheSetLayout;
    vk::DescriptorSetLayout m_gatherRtSetLayout;
    vk::DescriptorSetLayout m_gatherFallbackSetLayout;

    std::vector<vk::DescriptorSet> m_hizSets;
    std::array<vk::DescriptorSet, 2> m_cacheSets;
    std::array<vk::DescriptorSet, 2> m_gatherRtSets;
    std::array<vk::DescriptorSet, 2> m_gatherFallbackSets;

    vk::PipelineLayout m_hizPipelineLayout;
    vk::Pipeline m_hizPipeline;
    vk::PipelineLayout m_cachePipelineLayout;
    vk::Pipeline m_cachePipeline;
    vk::PipelineLayout m_gatherRtPipelineLayout;
    vk::Pipeline m_gatherRtPipeline;
    vk::PipelineLayout m_gatherFallbackPipelineLayout;
    vk::Pipeline m_gatherFallbackPipeline;
};

} // namespace usd_vk
