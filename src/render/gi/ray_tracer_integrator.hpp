#pragma once

#include "render/gi/render_integrator.hpp"

#include <vulkan/vulkan.hpp>

#include <cstdint>

namespace usd_vk {

/**
 * @brief Phase 1 Authentic Real-Time Hardware-RT Ray Tracer (`RenderMode::RayTracer`).
 *
 * Pure hardware-RT primary rays (`rt/ray_tracer.comp`) writing all 6 G-Buffer MRTs +
 * storage `R32_SFLOAT` `m_gClipDepth`, soft area shadows (`shadowLink` + glass transmittance),
 * true multi-bounce GGX specular/coat reflections, multi-bounce Snell + `MediumStack[4]`
 * Beer-Lambert refractive glass, and RTAO x DomeLight IBL (zero Surface Cache, zero Hi-Z SSGI).
 * Feeds `SvgfPathDenoiser` via exact Tier-A separated channels.
 */
class RayTracerIntegrator final : public IRenderIntegrator {
public:
    RayTracerIntegrator() = default;
    ~RayTracerIntegrator() override = default;

    [[nodiscard]] RenderMode mode() const noexcept override { return RenderMode::RayTracer; }
    [[nodiscard]] const char* name() const noexcept override { return "RayTracer"; }

    [[nodiscard]] bool initialize(VulkanContext& context, RenderBackbone& backbone) override;
    [[nodiscard]] bool ensureModeResources(VulkanContext& context, RenderBackbone& backbone) override;
    void releaseModeResources(VulkanContext& context, RenderBackbone& backbone) override;
    [[nodiscard]] uint64_t getModeExclusiveVramBytes() const noexcept override { return 0ull; }

    void onResize(VulkanContext& context, RenderBackbone& backbone) override;
    void onSceneDescriptorsUpdated(VulkanContext& context, const RenderBackbone& backbone,
                                   const SceneGpuBridge& bridge) override;
    [[nodiscard]] bool reloadShaders(VulkanContext& context, RenderBackbone& backbone,
                                     const std::filesystem::path& shaderDir, std::string& outError) override;

    void recordPass(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                    const IntegratorFrameContext& frameCtx) override;

    void cleanup(VulkanContext& context) override;

    [[nodiscard]] bool isReadyForHardwareRT() const noexcept {
        return m_initialized && m_rtPipeline && m_rtSet && static_cast<bool>(m_lastBoundTlas);
    }

private:
    bool createDescriptorsAndPipeline(VulkanContext& context, const RenderBackbone& backbone);
    void updateScreenDescriptors(vk::Device device, const RenderBackbone& backbone);
    void updateTlasDescriptor(vk::Device device, const SceneGpuBridge& bridge);

    vk::Device m_device;
    bool m_initialized = false;
    bool m_rtSupported = false;
    vk::AccelerationStructureKHR m_lastBoundTlas;

    vk::DescriptorPool m_descriptorPool;
    vk::DescriptorSetLayout m_rtSetLayout;
    vk::DescriptorSet m_rtSet;
    vk::PipelineLayout m_rtPipelineLayout;
    vk::Pipeline m_rtPipeline;
};

} // namespace usd_vk
