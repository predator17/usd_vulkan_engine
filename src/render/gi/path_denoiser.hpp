#pragma once

#include "render/gi/gi_types.hpp"

#include <vk_mem_alloc.h>
#include <vulkan/vulkan.hpp>

#include <cstdint>

namespace usd_vk {

class VulkanContext;
class RenderBackbone;
class GpuProfiler;

struct GpuImage {
    vk::Image image;
    VmaAllocation allocation = VK_NULL_HANDLE;
    vk::ImageView view;
    vk::Format format = vk::Format::eUndefined;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t mipLevels = 1;

    bool valid() const { return static_cast<bool>(image) && allocation != VK_NULL_HANDLE && static_cast<bool>(view); }
};

/**
 * @brief Lazy on-demand AI/NRD denoiser guide buffers (Phase 2B #37 socket).
 *
 * Strictly allocates **0 bytes** until an opt-in AI/NRD denoiser explicitly calls
 * `ensureAllocated()`, keeping 100% MIT default SVGF VRAM footprint at zero overhead.
 */
struct AiDenoiserGuideBuffers {
    GpuImage diffuseAlbedo;
    GpuImage specularAlbedo;
    GpuImage normalRoughness;
    GpuImage motionVectors25D;
    GpuImage primaryHitDistances;
    GpuImage specularMotionVectors;
    GpuImage reactiveMask;
    GpuImage noisyBeauty;

    bool allocated = false;
    uint64_t totalBytes = 0ull;

    [[nodiscard]] bool ensureAllocated(VulkanContext& context, RenderBackbone& backbone, vk::Extent2D extent);
    void release(VulkanContext& context, RenderBackbone& backbone);
    [[nodiscard]] uint64_t getAllocatedBytes() const noexcept { return totalBytes; }
};

/**
 * @brief Abstract path/RT denoiser interface (Issue #36).
 *
 * Ships with 100% MIT `SvgfPathDenoiser` as default; reserves exact guide-buffer
 * contracts for future opt-in dynamic AI denoisers (DLSS 4.5 RR / OIDN / NRD in #37).
 */
class IPathDenoiser {
public:
    virtual ~IPathDenoiser() = default;

    [[nodiscard]] virtual PathDenoiserMode mode() const noexcept = 0;
    [[nodiscard]] virtual const char* name() const noexcept = 0;
    [[nodiscard]] virtual bool requiresAiGuideBuffers() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getGuideBufferVramBytes() const noexcept = 0;

    virtual void recordDenoise(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                               uint32_t frameSlot, uint32_t parity, const LumenGISettings& settings,
                               GpuProfiler* profiler) = 0;

    virtual void onResize(VulkanContext& context, RenderBackbone& backbone) = 0;
    virtual void cleanup(VulkanContext& context, RenderBackbone& backbone) = 0;
};

/**
 * @brief 100% MIT Spatiotemporal SVGF + 4-Pass Edge-Stopping À-Trous Denoiser.
 *
 * Preserves exact Tier-A separation (`directEmissive`, `indirectDiffuse`, `indirectSpecular`)
 * across `LumenGI`, `RayTracer`, and live-motion `PathTracer`.
 */
class SvgfPathDenoiser final : public IPathDenoiser {
public:
    SvgfPathDenoiser() = default;
    ~SvgfPathDenoiser() override = default;

    [[nodiscard]] PathDenoiserMode mode() const noexcept override { return PathDenoiserMode::SvgfAtrous; }
    [[nodiscard]] const char* name() const noexcept override { return "MIT SVGF / A-Trous"; }
    [[nodiscard]] bool requiresAiGuideBuffers() const noexcept override { return false; }
    [[nodiscard]] uint64_t getGuideBufferVramBytes() const noexcept override { return m_aiGuides.getAllocatedBytes(); }

    void recordDenoise(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone, uint32_t frameSlot,
                       uint32_t parity, const LumenGISettings& settings, GpuProfiler* profiler) override;

    void onResize(VulkanContext& context, RenderBackbone& backbone) override;
    void cleanup(VulkanContext& context, RenderBackbone& backbone) override;

    // Exposed strictly for testing & #37 opt-in AI guide allocation lifecycle
    [[nodiscard]] AiDenoiserGuideBuffers& getAiGuideBuffers() noexcept { return m_aiGuides; }
    [[nodiscard]] const AiDenoiserGuideBuffers& getAiGuideBuffers() const noexcept { return m_aiGuides; }

private:
    AiDenoiserGuideBuffers m_aiGuides{};
};

} // namespace usd_vk
