#include "render/gi/lumen_gi_integrator.hpp"
#include "render/gi/render_backbone.hpp"
#include "render/shader.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>

namespace usd_vk {

bool LumenGIIntegrator::initialize(VulkanContext& context, RenderBackbone& backbone) {
    if (m_initialized) {
        return true;
    }
    m_device = context.getDevice();
    m_allocator = context.getVmaAllocator();

    if (!createDescriptorLayoutsAndPool(context, backbone) || !createPipelines(context, backbone)) {
        cleanup(context);
        return false;
    }
    m_initialized = true;
    return true;
}

bool LumenGIIntegrator::createDescriptorLayoutsAndPool(VulkanContext& context, const RenderBackbone& /*backbone*/) {
    vk::Device dev = context.getDevice();
    const bool hwRT = context.supportsRayTracing();

    auto makeLayout = [&](const std::vector<vk::DescriptorSetLayoutBinding>& bindings,
                          vk::DescriptorSetLayout& outLayout) -> bool {
        vk::DescriptorSetLayoutCreateInfo info{};
        info.setBindingCount(static_cast<uint32_t>(bindings.size()));
        info.setPBindings(bindings.data());
        return dev.createDescriptorSetLayout(&info, nullptr, &outLayout) == vk::Result::eSuccess;
    };

    // Hi-Z Build
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_hizSetLayout))
            return false;
    }

    if (hwRT) {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eAccelerationStructureKHR, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {8, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {9, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {10, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_cacheSetLayout))
            return false;

        std::vector<vk::DescriptorSetLayoutBinding> grt = {
            {0, vk::DescriptorType::eAccelerationStructureKHR, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {8, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {9, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {10, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {11, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {12, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {13, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(grt, m_gatherRtSetLayout))
            return false;
    }

    // Fallback Gather (Non-RT)
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {11, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {12, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {13, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_gatherFallbackSetLayout))
            return false;
    }

    std::vector<vk::DescriptorPoolSize> poolSizes = {
        {vk::DescriptorType::eStorageBuffer, 32},
        {vk::DescriptorType::eCombinedImageSampler, 64},
        {vk::DescriptorType::eStorageImage, 48},
    };
    if (hwRT) {
        poolSizes.emplace_back(vk::DescriptorType::eAccelerationStructureKHR, 8u);
    }

    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size()));
    poolInfo.setPPoolSizes(poolSizes.data());
    poolInfo.setMaxSets(32);
    if (dev.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        return false;
    }

    auto allocSet = [&](vk::DescriptorSetLayout layout, vk::DescriptorSet& outSet) -> bool {
        vk::DescriptorSetAllocateInfo ai{};
        ai.setDescriptorPool(m_descriptorPool);
        ai.setDescriptorSetCount(1);
        ai.setPSetLayouts(&layout);
        return dev.allocateDescriptorSets(&ai, &outSet) == vk::Result::eSuccess;
    };

    m_hizSets.resize(kMaxHiZMips);
    for (uint32_t m = 0; m < kMaxHiZMips; ++m) {
        if (!allocSet(m_hizSetLayout, m_hizSets[m]))
            return false;
    }
    for (uint32_t p = 0; p < 2; ++p) {
        if (hwRT) {
            if (!allocSet(m_cacheSetLayout, m_cacheSets[p]) || !allocSet(m_gatherRtSetLayout, m_gatherRtSets[p]))
                return false;
        }
        if (!allocSet(m_gatherFallbackSetLayout, m_gatherFallbackSets[p]))
            return false;
    }
    return true;
}

bool LumenGIIntegrator::createPipelines(VulkanContext& context, const RenderBackbone& backbone) {
    vk::Device dev = context.getDevice();
    vk::DescriptorSetLayout sceneSetLayout = backbone.getSceneSetLayout();

    auto makeCompute = [&](const std::vector<vk::DescriptorSetLayout>& setLayouts, uint32_t pushBytes,
                           const std::string& glsl, const std::string& spv, vk::PipelineLayout& outLayout,
                           vk::Pipeline& outPipe) -> bool {
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0, pushBytes};
        vk::PipelineLayoutCreateInfo li{};
        li.setSetLayoutCount(static_cast<uint32_t>(setLayouts.size()));
        li.setPSetLayouts(setLayouts.data());
        if (pushBytes > 0) {
            li.setPushConstantRangeCount(1);
            li.setPPushConstantRanges(&pcRange);
        }
        if (dev.createPipelineLayout(&li, nullptr, &outLayout) != vk::Result::eSuccess) {
            return false;
        }
        vk::ShaderModule mod = backbone.loadComputeOrGraphicsShader(context, glsl, spv, true, false);
        if (!mod) {
            return false;
        }
        vk::ComputePipelineCreateInfo cpci{};
        cpci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"});
        cpci.setLayout(outLayout);
        auto [res, pipe] = dev.createComputePipeline(nullptr, cpci);
        dev.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess) {
            return false;
        }
        outPipe = pipe;
        return true;
    };

    if (!makeCompute({m_hizSetLayout}, 32, "src/shaders/gi/hiz_build.comp", "shaders/gi/hiz_build.comp.spv",
                     m_hizPipelineLayout, m_hizPipeline) ||
        !makeCompute({sceneSetLayout, m_gatherFallbackSetLayout}, 0, "src/shaders/gi/lumen_gather_fallback.comp",
                     "shaders/gi/lumen_gather_fallback.comp.spv", m_gatherFallbackPipelineLayout,
                     m_gatherFallbackPipeline)) {
        return false;
    }

    m_rtPipelinesCreated = false;
    if (context.supportsRayTracing()) {
        if (!makeCompute({sceneSetLayout, m_cacheSetLayout}, 16, "src/shaders/gi/surface_cache_update.comp",
                         "shaders/gi/surface_cache_update.comp.spv", m_cachePipelineLayout, m_cachePipeline) ||
            !makeCompute({sceneSetLayout, m_gatherRtSetLayout}, 0, "src/shaders/gi/lumen_gather.comp",
                         "shaders/gi/lumen_gather.comp.spv", m_gatherRtPipelineLayout, m_gatherRtPipeline)) {
            return false;
        }
        m_rtPipelinesCreated = true;
    }
    return true;
}

bool LumenGIIntegrator::createModeExclusivePools(VulkanContext& context, RenderBackbone& backbone) {
    const vk::Extent2D ext = backbone.getRenderExtent();
    const uint32_t w = ext.width;
    const uint32_t h = ext.height;
    if (w == 0u || h == 0u) {
        return false;
    }

    const vk::BufferUsageFlags ssboUsage =
        vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;
    if (!m_cacheCells.createVma(context, sizeof(GpuSurfaceCacheCell) * kSurfaceCacheCapacity, ssboUsage,
                                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
        return false;
    }
    for (uint32_t i = 0; i < 2; ++i) {
        if (!m_cacheTotal[i].createVma(context, sizeof(glm::vec4) * kSurfaceCacheCapacity, ssboUsage,
                                       VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !m_cacheIndirect[i].createVma(context, sizeof(glm::vec4) * kSurfaceCacheCapacity, ssboUsage,
                                          VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            return false;
        }
    }

    const auto compUsage =
        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    m_hizMipLevels = std::min(kMaxHiZMips, TextureManager::computeMipLevels(w, h));
    if (!backbone.createImage2D(context, w, h, m_hizMipLevels, vk::Format::eR32G32Sfloat, compUsage,
                                vk::ImageAspectFlagBits::eColor, m_hizPyramid)) {
        return false;
    }
    m_hizMipViews.resize(m_hizMipLevels);
    for (uint32_t m = 0; m < m_hizMipLevels; ++m) {
        vk::ImageViewCreateInfo vi{};
        vi.setImage(m_hizPyramid.image)
            .setViewType(vk::ImageViewType::e2D)
            .setFormat(vk::Format::eR32G32Sfloat)
            .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, m, 1, 0, 1});
        if (m_device.createImageView(&vi, nullptr, &m_hizMipViews[m]) != vk::Result::eSuccess) {
            return false;
        }
    }

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();
    cmd.fillBuffer(m_cacheCells.getBuffer(), 0, VK_WHOLE_SIZE, 0u);
    for (uint32_t i = 0; i < 2; ++i) {
        cmd.fillBuffer(m_cacheTotal[i].getBuffer(), 0, VK_WHOLE_SIZE, 0u);
        cmd.fillBuffer(m_cacheIndirect[i].getBuffer(), 0, VK_WHOLE_SIZE, 0u);
    }

    const vk::ClearColorValue zeroClear(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f});
    RenderBackbone::cmdImageBarrier(cmd, m_hizPyramid.image, vk::ImageLayout::eUndefined,
                                    vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits::eTopOfPipe,
                                    vk::PipelineStageFlagBits::eTransfer, {}, vk::AccessFlagBits::eTransferWrite,
                                    vk::ImageAspectFlagBits::eColor, 0, m_hizMipLevels);
    vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, m_hizMipLevels, 0, 1};
    cmd.clearColorImage(m_hizPyramid.image, vk::ImageLayout::eTransferDstOptimal, &zeroClear, 1, &range);
    RenderBackbone::cmdImageBarrier(cmd, m_hizPyramid.image, vk::ImageLayout::eTransferDstOptimal,
                                    vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits::eTransfer,
                                    vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eTransferWrite,
                                    vk::AccessFlagBits::eShaderRead, vk::ImageAspectFlagBits::eColor, 0,
                                    m_hizMipLevels);
    if (!cmdScope.submitAndWait()) {
        return false;
    }

    m_modeResourcesResident = true;
    m_pendingClearSurfaceCache = false;
    m_surfaceCacheAge = 0u;
    updateModeDescriptors(m_device, backbone);
    backbone.bindAtrousSurfaceCacheBuffers(m_device, m_cacheCells.getBuffer(), m_cacheTotal[0].getBuffer(),
                                           m_cacheTotal[1].getBuffer());
    return true;
}

void LumenGIIntegrator::destroyModeExclusivePools(VulkanContext& context, RenderBackbone& backbone) {
    // Rebind lumen_atrous.comp to safe 64B dummy SSBO BEFORE freeing Surface Cache buffers!
    if (m_device && backbone.getDummyStorageBuffer()) {
        backbone.bindAtrousSurfaceCacheBuffers(m_device, backbone.getDummyStorageBuffer(),
                                               backbone.getDummyStorageBuffer(), backbone.getDummyStorageBuffer());
    }
    if (m_device) {
        for (auto& mv : m_hizMipViews) {
            if (mv)
                m_device.destroyImageView(mv);
        }
    }
    m_hizMipViews.clear();
    m_hizMipLevels = 1u;
    backbone.destroyImage(m_device, m_allocator, m_hizPyramid);
    m_cacheCells.cleanup(context);
    for (uint32_t i = 0; i < 2; ++i) {
        m_cacheTotal[i].cleanup(context);
        m_cacheIndirect[i].cleanup(context);
    }
    m_modeResourcesResident = false;
    m_surfaceCacheAge = 0u;
}

bool LumenGIIntegrator::ensureModeResources(VulkanContext& context, RenderBackbone& backbone) {
    if (!m_initialized) {
        return false;
    }
    if (m_modeResourcesResident && m_hizPyramid.valid() && m_hizPyramid.width == backbone.getRenderExtent().width &&
        m_hizPyramid.height == backbone.getRenderExtent().height) {
        return true;
    }
    context.waitIdle();
    destroyModeExclusivePools(context, backbone);
    if (!createModeExclusivePools(context, backbone)) {
        destroyModeExclusivePools(context, backbone);
        return false;
    }
    SPDLOG_INFO("LumenGIIntegrator: Allocated mode-exclusive Surface Cache + Hi-Z pools ({:.1f} MiB)",
                static_cast<double>(getModeExclusiveVramBytes()) / (1024.0 * 1024.0));
    return true;
}

void LumenGIIntegrator::releaseModeResources(VulkanContext& context, RenderBackbone& backbone) {
    if (!m_modeResourcesResident) {
        return;
    }
    const uint64_t freed = getModeExclusiveVramBytes();
    context.waitIdle();
    destroyModeExclusivePools(context, backbone);
    SPDLOG_INFO("LumenGIIntegrator: Released mode-exclusive Surface Cache + Hi-Z pools ({:.1f} MiB freed)",
                static_cast<double>(freed) / (1024.0 * 1024.0));
}

uint64_t LumenGIIntegrator::getModeExclusiveVramBytes() const noexcept {
    if (!m_modeResourcesResident) {
        return 0ull;
    }
    uint64_t total = 0ull;
    if (m_cacheCells.isInitialized())
        total += static_cast<uint64_t>(m_cacheCells.getSize());
    for (uint32_t i = 0; i < 2; ++i) {
        if (m_cacheTotal[i].isInitialized())
            total += static_cast<uint64_t>(m_cacheTotal[i].getSize());
        if (m_cacheIndirect[i].isInitialized())
            total += static_cast<uint64_t>(m_cacheIndirect[i].getSize());
    }
    if (m_hizPyramid.valid()) {
        // R32G32_SFLOAT = 8 B/px * ~1.333 for mip chain
        total += (static_cast<uint64_t>(m_hizPyramid.width) * m_hizPyramid.height * 8ull * 4ull) / 3ull;
    }
    return total;
}

void LumenGIIntegrator::updateModeDescriptors(vk::Device device, const RenderBackbone& backbone) {
    if (!device || !m_modeResourcesResident) {
        return;
    }
    auto imgInfo = [&](vk::ImageView v, vk::Sampler s, vk::ImageLayout l) { return vk::DescriptorImageInfo{s, v, l}; };
    auto bufInfo = [&](vk::Buffer b) { return vk::DescriptorBufferInfo{b, 0, VK_WHOLE_SIZE}; };

    vk::Sampler nearest = backbone.getNearestSampler();
    vk::Sampler linear = backbone.getLinearSampler();

    for (uint32_t m = 0; m < m_hizMipLevels; ++m) {
        vk::DescriptorImageInfo d0 =
            imgInfo(backbone.getGDepth().view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        const uint32_t srcMipIdx = (m > 0u) ? (m - 1u) : (m_hizMipLevels > 1u ? 1u : 0u);
        vk::DescriptorImageInfo d1 = imgInfo(m_hizMipViews[srcMipIdx], vk::Sampler(), vk::ImageLayout::eGeneral);
        vk::DescriptorImageInfo d2 = imgInfo(m_hizMipViews[m], vk::Sampler(), vk::ImageLayout::eGeneral);
        std::array<vk::WriteDescriptorSet, 3> w = {
            vk::WriteDescriptorSet{m_hizSets[m], 0, 0, 1, vk::DescriptorType::eCombinedImageSampler, &d0},
            vk::WriteDescriptorSet{m_hizSets[m], 1, 0, 1, vk::DescriptorType::eStorageImage, &d1},
            vk::WriteDescriptorSet{m_hizSets[m], 2, 0, 1, vk::DescriptorType::eStorageImage, &d2},
        };
        device.updateDescriptorSets(static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
    }

    for (uint32_t p = 0; p < 2; ++p) {
        const uint32_t prev = 1u - p;
        vk::DescriptorImageInfo g0 =
            imgInfo(backbone.getGWorldPosDepth().view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g1 =
            imgInfo(backbone.getGNormalRough().view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g2 =
            imgInfo(backbone.getGAlbedoMetal().view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g3 =
            imgInfo(backbone.getGEmissiveMatId().view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g4 =
            imgInfo(backbone.getGMotionGeoNorm().view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo hz = imgInfo(m_hizPyramid.view, nearest, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo ph =
            imgInfo(backbone.getHdrDisplay(prev).view, linear, vk::ImageLayout::eShaderReadOnlyOptimal);

        vk::DescriptorImageInfo outDir =
            imgInfo(backbone.getDirectEmissive().view, vk::Sampler(), vk::ImageLayout::eGeneral);
        vk::DescriptorImageInfo outDiff =
            imgInfo(backbone.getRawIndirectDiff().view, vk::Sampler(), vk::ImageLayout::eGeneral);
        vk::DescriptorImageInfo outSpec =
            imgInfo(backbone.getRawIndirectSpec().view, vk::Sampler(), vk::ImageLayout::eGeneral);

        vk::DescriptorBufferInfo bCells = bufInfo(m_cacheCells.getBuffer());
        vk::DescriptorBufferInfo bTotPrev = bufInfo(m_cacheTotal[prev].getBuffer());
        vk::DescriptorBufferInfo bTotCurr = bufInfo(m_cacheTotal[p].getBuffer());
        vk::DescriptorBufferInfo bIndPrev = bufInfo(m_cacheIndirect[prev].getBuffer());
        vk::DescriptorBufferInfo bIndCurr = bufInfo(m_cacheIndirect[p].getBuffer());

        if (m_rtPipelinesCreated) {
            std::array<vk::WriteDescriptorSet, 10> wc = {
                vk::WriteDescriptorSet{m_cacheSets[p], 1, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g0},
                vk::WriteDescriptorSet{m_cacheSets[p], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g1},
                vk::WriteDescriptorSet{m_cacheSets[p], 3, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g2},
                vk::WriteDescriptorSet{m_cacheSets[p], 4, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g3},
                vk::WriteDescriptorSet{m_cacheSets[p], 5, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g4},
                vk::WriteDescriptorSet{m_cacheSets[p], 6, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &bCells},
                vk::WriteDescriptorSet{m_cacheSets[p], 7, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &bTotPrev},
                vk::WriteDescriptorSet{m_cacheSets[p], 8, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &bTotCurr},
                vk::WriteDescriptorSet{m_cacheSets[p], 9, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &bIndPrev},
                vk::WriteDescriptorSet{m_cacheSets[p], 10, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                       &bIndCurr},
            };
            device.updateDescriptorSets(static_cast<uint32_t>(wc.size()), wc.data(), 0, nullptr);

            std::array<vk::WriteDescriptorSet, 13> wg = {
                vk::WriteDescriptorSet{m_gatherRtSets[p], 1, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g0},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g1},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 3, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g2},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 4, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g3},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 5, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g4},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 6, 0, 1, vk::DescriptorType::eCombinedImageSampler, &hz},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 7, 0, 1, vk::DescriptorType::eCombinedImageSampler, &ph},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 8, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                       &bCells},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 9, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                       &bTotCurr},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 10, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                       &bIndCurr},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 11, 0, 1, vk::DescriptorType::eStorageImage, &outDir},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 12, 0, 1, vk::DescriptorType::eStorageImage, &outDiff},
                vk::WriteDescriptorSet{m_gatherRtSets[p], 13, 0, 1, vk::DescriptorType::eStorageImage, &outSpec},
            };
            device.updateDescriptorSets(static_cast<uint32_t>(wg.size()), wg.data(), 0, nullptr);
        }

        std::array<vk::WriteDescriptorSet, 10> wfb = {
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 1, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g0},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g1},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 3, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g2},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 4, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g3},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 5, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g4},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 6, 0, 1, vk::DescriptorType::eCombinedImageSampler, &hz},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 7, 0, 1, vk::DescriptorType::eCombinedImageSampler, &ph},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 11, 0, 1, vk::DescriptorType::eStorageImage, &outDir},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 12, 0, 1, vk::DescriptorType::eStorageImage, &outDiff},
            vk::WriteDescriptorSet{m_gatherFallbackSets[p], 13, 0, 1, vk::DescriptorType::eStorageImage, &outSpec},
        };
        device.updateDescriptorSets(static_cast<uint32_t>(wfb.size()), wfb.data(), 0, nullptr);
    }

    if (m_rtPipelinesCreated && m_lastBoundTlas) {
        vk::WriteDescriptorSetAccelerationStructureKHR asWrite{};
        asWrite.setAccelerationStructureCount(1);
        asWrite.setPAccelerationStructures(&m_lastBoundTlas);
        for (uint32_t p = 0; p < 2; ++p) {
            vk::WriteDescriptorSet wCache{};
            wCache.setDstSet(m_cacheSets[p])
                .setDstBinding(0)
                .setDescriptorCount(1)
                .setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR)
                .setPNext(&asWrite);
            vk::WriteDescriptorSet wGather{};
            wGather.setDstSet(m_gatherRtSets[p])
                .setDstBinding(0)
                .setDescriptorCount(1)
                .setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR)
                .setPNext(&asWrite);
            std::array<vk::WriteDescriptorSet, 2> w = {wCache, wGather};
            device.updateDescriptorSets(static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
        }
    }
}

void LumenGIIntegrator::updateTlasDescriptors(vk::Device device, const SceneGpuBridge& bridge) {
    if (!device || !m_rtPipelinesCreated || !bridge.getAccelStructures().hasValidTLAS()) {
        return;
    }
    vk::AccelerationStructureKHR tlas = bridge.getAccelStructures().getTLAS();
    m_lastBoundTlas = tlas;
    vk::WriteDescriptorSetAccelerationStructureKHR asWrite{};
    asWrite.setAccelerationStructureCount(1);
    asWrite.setPAccelerationStructures(&tlas);
    for (uint32_t p = 0; p < 2; ++p) {
        vk::WriteDescriptorSet wCache{};
        wCache.setDstSet(m_cacheSets[p])
            .setDstBinding(0)
            .setDescriptorCount(1)
            .setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR)
            .setPNext(&asWrite);
        vk::WriteDescriptorSet wGather{};
        wGather.setDstSet(m_gatherRtSets[p])
            .setDstBinding(0)
            .setDescriptorCount(1)
            .setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR)
            .setPNext(&asWrite);
        std::array<vk::WriteDescriptorSet, 2> w = {wCache, wGather};
        device.updateDescriptorSets(static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
    }
}

void LumenGIIntegrator::onResize(VulkanContext& context, RenderBackbone& backbone) {
    if (!m_initialized || !m_modeResourcesResident) {
        return;
    }
    context.waitIdle();
    destroyModeExclusivePools(context, backbone);
    (void)createModeExclusivePools(context, backbone);
}

void LumenGIIntegrator::onSceneDescriptorsUpdated(VulkanContext& context, const RenderBackbone& /*backbone*/,
                                                  const SceneGpuBridge& bridge) {
    if (!m_initialized) {
        return;
    }
    updateTlasDescriptors(context.getDevice(), bridge);
}

bool LumenGIIntegrator::reloadShaders(VulkanContext& context, RenderBackbone& backbone,
                                      const std::filesystem::path& shaderDir, std::string& outError) {
    if (!m_initialized || !m_device) {
        return true;
    }
    const std::vector<std::string> includeDirs = {shaderDir.string()};
    auto compile = [&](const std::string& relFile, std::vector<uint32_t>& outSpv) -> bool {
        auto res =
            ShaderCompiler::compileGLSLFile((shaderDir / relFile).string(), Shader::Stage::Compute, includeDirs, false);
        if (!res.success) {
            outError = relFile + ": " + res.errorMessage;
            return false;
        }
        outSpv = std::move(res.spirvCode);
        return true;
    };

    std::vector<uint32_t> hizSpv, fbSpv, cacheSpv, gatherRtSpv;
    if (!compile("gi/hiz_build.comp", hizSpv) || !compile("gi/lumen_gather_fallback.comp", fbSpv)) {
        return false;
    }
    if (m_rtPipelinesCreated) {
        if (!compile("gi/surface_cache_update.comp", cacheSpv) || !compile("gi/lumen_gather.comp", gatherRtSpv)) {
            return false;
        }
    }

    std::vector<vk::Pipeline> created;
    auto rollback = [&]() {
        for (auto p : created) {
            if (p)
                m_device.destroyPipeline(p);
        }
    };
    auto rebuild = [&](vk::PipelineLayout layout, const std::vector<uint32_t>& spv, vk::Pipeline& outPipe) -> bool {
        vk::ShaderModule mod = backbone.createShaderModuleFromSpirv(m_device, spv);
        if (!mod)
            return false;
        vk::ComputePipelineCreateInfo ci{};
        ci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"});
        ci.setLayout(layout);
        auto [res, pipe] = m_device.createComputePipeline(nullptr, ci);
        m_device.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess || !pipe)
            return false;
        outPipe = pipe;
        created.push_back(pipe);
        return true;
    };

    vk::Pipeline newHiz, newFb, newCache, newRt;
    if (!rebuild(m_hizPipelineLayout, hizSpv, newHiz) || !rebuild(m_gatherFallbackPipelineLayout, fbSpv, newFb)) {
        rollback();
        outError = "Failed to rebuild LumenGI compute pipelines";
        return false;
    }
    if (m_rtPipelinesCreated && (!rebuild(m_cachePipelineLayout, cacheSpv, newCache) ||
                                 !rebuild(m_gatherRtPipelineLayout, gatherRtSpv, newRt))) {
        rollback();
        outError = "Failed to rebuild LumenGI RT compute pipelines";
        return false;
    }

    context.waitIdle();
    auto swapP = [&](vk::Pipeline& dst, vk::Pipeline src) {
        if (dst)
            m_device.destroyPipeline(dst);
        dst = src;
    };
    swapP(m_hizPipeline, newHiz);
    swapP(m_gatherFallbackPipeline, newFb);
    if (m_rtPipelinesCreated) {
        swapP(m_cachePipeline, newCache);
        swapP(m_gatherRtPipeline, newRt);
    }
    requestClearSurfaceCache();
    return true;
}

void LumenGIIntegrator::recordPass(vk::CommandBuffer cmd, VulkanContext& context, RenderBackbone& backbone,
                                   const IntegratorFrameContext& frameCtx) {
    if (!m_initialized || !m_modeResourcesResident || !frameCtx.bridge || !frameCtx.settings) {
        return;
    }

    const uint32_t slot = frameCtx.frameSlot;
    const uint32_t parity = frameCtx.parity & 1u;
    const vk::Extent2D ext = backbone.getRenderExtent();
    const LumenGISettings& settings = *frameCtx.settings;
    GpuProfiler* profiler = frameCtx.profiler;

    auto beginScope = [&](std::string_view name) {
        if (profiler)
            profiler->beginScope(cmd, slot, name);
    };
    auto endScope = [&](std::string_view name) {
        if (profiler)
            profiler->endScope(cmd, slot, name);
    };

    // Pass 1: Deferred Raster G-Buffer
    backbone.recordRasterGBufferPass(cmd, context, slot, *frameCtx.bridge, frameCtx.unjitteredViewProj, profiler,
                                     frameCtx.asyncCullExecuted);

    // Pass 2: Hi-Z Min/Max Depth Pyramid
    {
        beginScope("HiZ");
        RenderBackbone::cmdImageBarrier(cmd, m_hizPyramid.image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                        vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eComputeShader,
                                        vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                                        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
                                        vk::ImageAspectFlagBits::eColor, 0, m_hizMipLevels);

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_hizPipeline);
        uint32_t prevW = ext.width;
        uint32_t prevH = ext.height;
        for (uint32_t mip = 0; mip < m_hizMipLevels; ++mip) {
            const uint32_t dstW = std::max(1u, ext.width >> mip);
            const uint32_t dstH = std::max(1u, ext.height >> mip);
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_hizPipelineLayout, 0, 1, &m_hizSets[mip], 0,
                                   nullptr);
            const std::array<int32_t, 8> pc = {static_cast<int32_t>(dstW),
                                               static_cast<int32_t>(dstH),
                                               static_cast<int32_t>(mip),
                                               0,
                                               static_cast<int32_t>(prevW),
                                               static_cast<int32_t>(prevH),
                                               0,
                                               0};
            cmd.pushConstants(m_hizPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), pc.data());
            cmd.dispatch(RenderBackbone::divUp(dstW, 8u), RenderBackbone::divUp(dstH, 8u), 1u);
            if (mip + 1u < m_hizMipLevels) {
                RenderBackbone::cmdComputeMemoryBarrier(cmd);
            }
            prevW = dstW;
            prevH = dstH;
        }

        RenderBackbone::cmdImageBarrier(
            cmd, m_hizPyramid.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
            vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
            vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead, vk::ImageAspectFlagBits::eColor, 0,
            m_hizMipLevels);
        endScope("HiZ");
    }

    // Pass 3: Persistent World-Space Surface / Radiance Cache
    if (m_pendingClearSurfaceCache) {
        cmd.fillBuffer(m_cacheCells.getBuffer(), 0, VK_WHOLE_SIZE, 0u);
        for (uint32_t i = 0; i < 2; ++i) {
            cmd.fillBuffer(m_cacheTotal[i].getBuffer(), 0, VK_WHOLE_SIZE, 0u);
            cmd.fillBuffer(m_cacheIndirect[i].getBuffer(), 0, VK_WHOLE_SIZE, 0u);
        }
        RenderBackbone::cmdComputeMemoryBarrier(
            cmd, vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
            vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
        m_pendingClearSurfaceCache = false;
        m_surfaceCacheAge = 0u;
    }

    const bool useRT = m_rtPipelinesCreated && frameCtx.useRT;
    const vk::DescriptorSet sceneSet = backbone.getSceneSet(slot);

    if (useRT && settings.enableSurfaceCache && settings.renderMode == RenderMode::LumenGI) {
        beginScope("SurfaceCache");
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_cachePipeline);
        std::array<vk::DescriptorSet, 2> sets = {sceneSet, m_cacheSets[parity]};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_cachePipelineLayout, 0, 2, sets.data(), 0, nullptr);

        constexpr uint32_t kSeedStride = 2u;
        const uint32_t gridW = RenderBackbone::divUp(ext.width, kSeedStride);
        const uint32_t gridH = RenderBackbone::divUp(ext.height, kSeedStride);
        const uint32_t gridGroups = RenderBackbone::divUp(gridW * gridH, 64u);
        const uint32_t subW = RenderBackbone::divUp(gridW, 2u);
        const uint32_t subH = RenderBackbone::divUp(gridH, 2u);
        const uint32_t subGroups = RenderBackbone::divUp(subW * subH, 64u);

        const std::array<uint32_t, 4> pcClaim = {0u, kSeedStride, ext.width, ext.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcClaim), pcClaim.data());
        const uint32_t claimPasses = (m_surfaceCacheAge < 4u) ? 4u : 1u;
        for (uint32_t cp = 0u; cp < claimPasses; ++cp) {
            cmd.dispatch(gridGroups, 1u, 1u);
            RenderBackbone::cmdComputeMemoryBarrier(cmd);
        }

        const std::array<uint32_t, 4> pcElect = {2u, kSeedStride, ext.width, ext.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcElect), pcElect.data());
        cmd.dispatch(gridGroups, 1u, 1u);
        RenderBackbone::cmdComputeMemoryBarrier(cmd);

        const std::array<uint32_t, 4> pcWrite = {3u, kSeedStride, ext.width, ext.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcWrite), pcWrite.data());
        cmd.dispatch(gridGroups, 1u, 1u);
        RenderBackbone::cmdComputeMemoryBarrier(cmd);

        if (m_surfaceCacheAge >= 4u) {
            const std::array<uint32_t, 4> pcDiscover = {4u, kSeedStride, ext.width, ext.height};
            cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcDiscover),
                              pcDiscover.data());
            cmd.dispatch(subGroups, 1u, 1u);
            RenderBackbone::cmdComputeMemoryBarrier(cmd);
        }

        const std::array<uint32_t, 4> pcUpdate = {1u, kSeedStride, ext.width, ext.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcUpdate),
                          pcUpdate.data());
        cmd.dispatch(RenderBackbone::divUp(kSurfaceCacheCapacity, 64u), 1u, 1u);
        RenderBackbone::cmdComputeMemoryBarrier(cmd);
        ++m_surfaceCacheAge;
        endScope("SurfaceCache");
    }

    // Pass 4: Hybrid Direct + SSGI/SSR + Hardware RT (or Fallback) Final Gather
    {
        beginScope("LumenGather");
        for (const auto* img :
             {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
            RenderBackbone::cmdImageBarrier(cmd, img->image, vk::ImageLayout::eShaderReadOnlyOptimal,
                                            vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits::eComputeShader,
                                            vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                                            vk::AccessFlagBits::eShaderWrite);
        }

        if (useRT) {
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_gatherRtPipeline);
            std::array<vk::DescriptorSet, 2> sets = {sceneSet, m_gatherRtSets[parity]};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_gatherRtPipelineLayout, 0, 2, sets.data(), 0,
                                   nullptr);
        } else {
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_gatherFallbackPipeline);
            std::array<vk::DescriptorSet, 2> sets = {sceneSet, m_gatherFallbackSets[parity]};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_gatherFallbackPipelineLayout, 0, 2, sets.data(),
                                   0, nullptr);
        }

        cmd.dispatch(RenderBackbone::divUp(ext.width, 8u), RenderBackbone::divUp(ext.height, 8u), 1u);

        for (const auto* img :
             {&backbone.getDirectEmissive(), &backbone.getRawIndirectDiff(), &backbone.getRawIndirectSpec()}) {
            RenderBackbone::cmdImageBarrier(
                cmd, img->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
        }
        endScope("LumenGather");
    }

    // Pass 5: MIT SVGF / À-Trous Denoise + Compose
    if (frameCtx.denoiser) {
        frameCtx.denoiser->recordDenoise(cmd, context, backbone, slot, parity, settings, profiler);
    } else {
        backbone.recordDenoiseAndAtrousPasses(cmd, slot, parity, settings, profiler);
    }
}

void LumenGIIntegrator::cleanup(VulkanContext& context) {
    if (!m_initialized && !m_device) {
        return;
    }
    vk::Device dev = m_device ? m_device : context.getDevice();
    VmaAllocator alloc = (m_allocator != VK_NULL_HANDLE) ? m_allocator : context.getVmaAllocator();
    if (dev) {
        for (auto& mv : m_hizMipViews) {
            if (mv)
                dev.destroyImageView(mv);
        }
        m_hizMipViews.clear();
        if (m_hizPyramid.view)
            dev.destroyImageView(m_hizPyramid.view);
        if (alloc != VK_NULL_HANDLE && m_hizPyramid.image && m_hizPyramid.allocation != VK_NULL_HANDLE) {
            vmaDestroyImage(alloc, static_cast<VkImage>(m_hizPyramid.image), m_hizPyramid.allocation);
        }
        m_hizPyramid = GpuImage{};

        auto dp = [&](vk::Pipeline& p) {
            if (p) {
                dev.destroyPipeline(p);
                p = vk::Pipeline();
            }
        };
        auto dpl = [&](vk::PipelineLayout& l) {
            if (l) {
                dev.destroyPipelineLayout(l);
                l = vk::PipelineLayout();
            }
        };
        dp(m_hizPipeline);
        dpl(m_hizPipelineLayout);
        dp(m_cachePipeline);
        dpl(m_cachePipelineLayout);
        dp(m_gatherRtPipeline);
        dpl(m_gatherRtPipelineLayout);
        dp(m_gatherFallbackPipeline);
        dpl(m_gatherFallbackPipelineLayout);

        if (m_descriptorPool)
            dev.destroyDescriptorPool(m_descriptorPool);
        if (m_hizSetLayout)
            dev.destroyDescriptorSetLayout(m_hizSetLayout);
        if (m_cacheSetLayout)
            dev.destroyDescriptorSetLayout(m_cacheSetLayout);
        if (m_gatherRtSetLayout)
            dev.destroyDescriptorSetLayout(m_gatherRtSetLayout);
        if (m_gatherFallbackSetLayout)
            dev.destroyDescriptorSetLayout(m_gatherFallbackSetLayout);
    }

    m_cacheCells.cleanup(context);
    for (uint32_t i = 0; i < 2; ++i) {
        m_cacheTotal[i].cleanup(context);
        m_cacheIndirect[i].cleanup(context);
    }

    m_descriptorPool = vk::DescriptorPool();
    m_hizSetLayout = vk::DescriptorSetLayout();
    m_cacheSetLayout = vk::DescriptorSetLayout();
    m_gatherRtSetLayout = vk::DescriptorSetLayout();
    m_gatherFallbackSetLayout = vk::DescriptorSetLayout();
    m_hizSets.clear();
    m_lastBoundTlas = vk::AccelerationStructureKHR();
    m_device = vk::Device();
    m_allocator = VK_NULL_HANDLE;
    m_rtPipelinesCreated = false;
    m_modeResourcesResident = false;
    m_initialized = false;
}

} // namespace usd_vk
