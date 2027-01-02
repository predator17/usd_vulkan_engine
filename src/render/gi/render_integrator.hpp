#pragma once

#include "render/gi/gi_types.hpp"

#include <glm/glm.hpp>
#include <vulkan/vulkan.hpp>

#include <cstdint>
#include <filesystem>
#include <string>

namespace usd_vk {

class VulkanContext;
class RenderBackbone;
class SceneGpuBridge;
class GpuProfiler;
class IPathDenoiser;

/**
 * @brief Per-frame execution context passed from `LumenGIPipeline` / `RenderBackbone`
 *        into the active `IRenderIntegrator` (`LumenGIIntegrator`, `RayTracerIntegrator`,
 *        or `PathTracerIntegrator`).
 */
struct IntegratorFrameContext {
    uint32_t frameSlot = 0u;
    uint32_t parity = 0u;
    SceneGpuBridge* bridge = nullptr;
    const GpuFrameUniforms* frameUniforms = nullptr;
    glm::mat4 unjitteredViewProj{1.0f};
    const LumenGISettings* settings = nullptr;
    GpuProfiler* profiler = nullptr;
    IPathDenoiser* denoiser = nullptr;
    bool useRT = false;
    bool asyncCullExecuted = false;
    bool cameraOrGiChanged = false;
    bool sceneDynamic = false;
    bool lightsChanged = false;
    bool animationPlaying = false;
    bool resetHistory = false;
};

/**
 * @brief Modular per-mode lighting integrator interface (Issue #36).
 *
 * Each lighting gear owns its mode-exclusive GPU memory pools (e.g., Lumen Surface Cache
 * + Hi-Z pyramid vs. RayTracer / PathTracer pipelines & SER SBT) and releases them cleanly
 * via `releaseModeResources()` when switching modes so 10 GB / 16 GB GPUs never hold
 * multiple integrators' pools resident simultaneously.
 */
class IRenderIntegrator {
public:
    virtual ~IRenderIntegrator() = default;

    [[nodiscard]] virtual RenderMode mode() const noexcept = 0;
    [[nodiscard]] virtual const char* name() const noexcept = 0;

    [[nodiscard]] virtual bool initialize(VulkanContext& context, RenderBackbone& backbone) = 0;
    [[nodiscard]] virtual bool ensureModeResources(VulkanContext& context, RenderBackbone& backbone) = 0;
    virtual void releaseModeResources(VulkanContext& context, RenderBackbone& backbone) = 0;
    [[nodiscard]] virtual uint64_t getModeExclusiveVramBytes() const noexcept = 0;

    virtual void onResize(VulkanContext& context, RenderBackbone& backbone) = 0;
    virtual void onSceneDescriptorsUpdated(VulkanContext& context, const RenderBackbone& backbone,
                                           const SceneGpuBridge& bridge) = 0;
    [[nodiscard]] virtual bool reloadShaders(VulkanContext& context, RenderBackbone& backbone,
                                             const std::filesystem::path& shaderDir, std::string& outError) = 0;

    virtual void recordPass(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                            const IntegratorFrameContext& frameCtx) = 0;

    virtual void cleanup(VulkanContext& context) = 0;
};

} // namespace usd_vk
