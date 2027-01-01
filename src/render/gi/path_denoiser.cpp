#include "render/gi/path_denoiser.hpp"
#include "render/gi/render_backbone.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

namespace usd_vk {

bool AiDenoiserGuideBuffers::ensureAllocated(VulkanContext& context, RenderBackbone& backbone, vk::Extent2D extent) {
    if (extent.width == 0u || extent.height == 0u) {
        return false;
    }
    if (allocated && diffuseAlbedo.valid() && diffuseAlbedo.width == extent.width &&
        diffuseAlbedo.height == extent.height) {
        return true;
    }

    release(context, backbone);

    const uint32_t w = extent.width;
    const uint32_t h = extent.height;
    const auto usage =
        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;

    const bool ok = backbone.createImage2D(context, w, h, 1u, vk::Format::eR16G16B16A16Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, diffuseAlbedo) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR16G16B16A16Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, specularAlbedo) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR16G16B16A16Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, normalRoughness) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR16G16B16A16Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, motionVectors25D) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR32Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, primaryHitDistances) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR16G16Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, specularMotionVectors) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR8Unorm, usage,
                                           vk::ImageAspectFlagBits::eColor, reactiveMask) &&
                    backbone.createImage2D(context, w, h, 1u, vk::Format::eR16G16B16A16Sfloat, usage,
                                           vk::ImageAspectFlagBits::eColor, noisyBeauty);

    if (!ok) {
        release(context, backbone);
        return false;
    }

    const uint64_t px = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
    // 5 x RGBA16F (8 B) + 1 x R32F (4 B) + 1 x RG16F (4 B) + 1 x R8 (1 B) = 49 B/px
    totalBytes = px * 49ull;
    allocated = true;
    SPDLOG_INFO("AiDenoiserGuideBuffers: Lazily allocated {}x{} guide buffers ({:.1f} MiB)", w, h,
                static_cast<double>(totalBytes) / (1024.0 * 1024.0));
    return true;
}

void AiDenoiserGuideBuffers::release(VulkanContext& context, RenderBackbone& backbone) {
    vk::Device dev = context.getDevice();
    VmaAllocator alloc = context.getVmaAllocator();
    backbone.destroyImage(dev, alloc, diffuseAlbedo);
    backbone.destroyImage(dev, alloc, specularAlbedo);
    backbone.destroyImage(dev, alloc, normalRoughness);
    backbone.destroyImage(dev, alloc, motionVectors25D);
    backbone.destroyImage(dev, alloc, primaryHitDistances);
    backbone.destroyImage(dev, alloc, specularMotionVectors);
    backbone.destroyImage(dev, alloc, reactiveMask);
    backbone.destroyImage(dev, alloc, noisyBeauty);
    allocated = false;
    totalBytes = 0ull;
}

void SvgfPathDenoiser::recordDenoise(vk::CommandBuffer cmd, VulkanContext& /*context*/, RenderBackbone& backbone,
                                     uint32_t frameSlot, uint32_t parity, const LumenGISettings& settings,
                                     GpuProfiler* profiler) {
    backbone.recordDenoiseAndAtrousPasses(cmd, frameSlot, parity, settings, profiler);
}

void SvgfPathDenoiser::onResize(VulkanContext& context, RenderBackbone& backbone) {
    if (m_aiGuides.allocated) {
        (void)m_aiGuides.ensureAllocated(context, backbone, backbone.getRenderExtent());
    }
}

void SvgfPathDenoiser::cleanup(VulkanContext& context, RenderBackbone& backbone) {
    m_aiGuides.release(context, backbone);
}

} // namespace usd_vk
