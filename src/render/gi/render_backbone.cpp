#include "render/gi/render_backbone.hpp"
#include "render/shader.hpp"
#include "render/shader_compiler.hpp"
#include "render/shader_loader.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/packing.hpp>
#include <spdlog/spdlog.h>
#include <stb_image_write.h>
#include <tinyexr.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace usd_vk {

namespace {

constexpr uint32_t kInitialSelectionMaskWords = 4096u; // 65,536 instances (2 bits/inst = 16 KB)
constexpr uint32_t kInitialMarqueeBitsetWords = 2048u; // 65,536 instances (1 bit/inst = 8 KB)

struct SelectionHighlightPush {
    glm::vec2 jitterUV;
    glm::vec2 invDisplaySize;
    glm::uvec2 renderSize;
    uint32_t instanceCount;
    uint32_t flags;
};
static_assert(sizeof(SelectionHighlightPush) == 32);

struct SelectionMaskTaauPush {
    glm::uvec2 renderSize;
    glm::uvec2 displaySize;
    glm::vec2 jitterUV;
    uint32_t instanceCount;
    uint32_t flags;
};
static_assert(sizeof(SelectionMaskTaauPush) == 32);

struct MarqueePush {
    glm::uvec2 rectMin;
    glm::uvec2 rectMax;
    uint32_t instanceCount;
    uint32_t wordCount;
};
static_assert(sizeof(MarqueePush) == 24);

struct RayPickPush {
    glm::vec4 rayOriginTMin;
    glm::vec4 rayDirTMax;
    uint32_t flags;
    uint32_t excludeCount;
    uint32_t instanceCount;
    uint32_t materialCount;
    uint32_t excludeIds[16];
};
static_assert(sizeof(RayPickPush) == 112);

float linearToSrgb(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    if (c <= 0.0031308f) {
        return 12.92f * c;
    }
    return 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

glm::vec3 cpuTonemapACES(glm::vec3 x) {
    x = glm::max(x, glm::vec3(0.0f));
    constexpr float a = 2.51f, b = 0.03f, c = 2.43f, d = 0.59f, e = 0.14f;
    return glm::clamp((x * (a * x + b)) / (x * (c * x + d) + e), glm::vec3(0.0f), glm::vec3(1.0f));
}

glm::vec3 cpuAgxContrast(glm::vec3 x) {
    const glm::vec3 x2 = x * x;
    const glm::vec3 x4 = x2 * x2;
    return 15.5f * x4 * x2 - 40.14f * x4 * x + 31.96f * x4 - 6.868f * x2 * x + 0.4298f * x2 + 0.1191f * x - 0.00232f;
}

glm::vec3 cpuTonemapAgX(glm::vec3 val) {
    val = glm::max(val, glm::vec3(1e-6f));
    const glm::mat3 agxMat(0.842479062253094f, 0.0423282422610123f, 0.0423756549057051f, 0.0784335999999992f,
                           0.878468636469772f, 0.0784336f, 0.0792237451477643f, 0.0791661274605434f,
                           0.879142973793104f);
    const glm::mat3 agxMatInv(1.19687900512017f, -0.0528968517574562f, -0.0529716355144438f, -0.0980208811401368f,
                              1.15190312990417f, -0.0980434501171241f, -0.0990297440797205f, -0.0989611768448433f,
                              1.15107367264116f);
    constexpr float minEv = -12.47393f;
    constexpr float maxEv = 4.026069f;

    val = agxMat * val;
    val = glm::clamp(glm::log2(glm::max(val, glm::vec3(1e-10f))), glm::vec3(minEv), glm::vec3(maxEv));
    val = (val - minEv) / (maxEv - minEv);
    val = cpuAgxContrast(val);
    val = agxMatInv * val;
    val = glm::clamp(val, glm::vec3(0.0f), glm::vec3(1.0f));
    return glm::pow(val, glm::vec3(2.2f));
}

struct PreparedDrawItem {
    DrawSubMeshCommand cmd;
    vk::Pipeline pipeline;
};

vk::AccessFlags defaultAccessForLayout(vk::ImageLayout layout, bool isSrc) {
    (void)isSrc;
    switch (layout) {
    case vk::ImageLayout::eGeneral: return vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eShaderRead;
    case vk::ImageLayout::eShaderReadOnlyOptimal: return vk::AccessFlagBits::eShaderRead;
    case vk::ImageLayout::eTransferSrcOptimal: return vk::AccessFlagBits::eTransferRead;
    case vk::ImageLayout::eTransferDstOptimal: return vk::AccessFlagBits::eTransferWrite;
    case vk::ImageLayout::eColorAttachmentOptimal: return vk::AccessFlagBits::eColorAttachmentWrite;
    case vk::ImageLayout::eUndefined:
    default: return {};
    }
}

} // namespace

RenderBackbone::~RenderBackbone() {
    if (m_initialized && m_device) {
        static_cast<void>(vkDeviceWaitIdle(static_cast<VkDevice>(m_device)));
        destroyOwnedResources(m_device, m_allocator);
    }
}

void RenderBackbone::cmdImageBarrier(vk::CommandBuffer cmd, vk::Image image, vk::ImageLayout oldLayout,
                                     vk::ImageLayout newLayout, vk::PipelineStageFlags srcStage,
                                     vk::PipelineStageFlags dstStage, vk::AccessFlags srcAccess,
                                     vk::AccessFlags dstAccess, vk::ImageAspectFlags aspect, uint32_t baseMip,
                                     uint32_t mipCount) {
    vk::ImageMemoryBarrier b{};
    b.setOldLayout(oldLayout);
    b.setNewLayout(newLayout);
    b.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    b.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    b.setImage(image);
    b.setSubresourceRange(vk::ImageSubresourceRange{aspect, baseMip, mipCount, 0, 1});
    b.setSrcAccessMask(srcAccess);
    b.setDstAccessMask(dstAccess);
    cmd.pipelineBarrier(srcStage, dstStage, {}, 0, nullptr, 0, nullptr, 1, &b);
}

void RenderBackbone::cmdComputeMemoryBarrier(vk::CommandBuffer cmd, vk::PipelineStageFlags srcStage,
                                             vk::PipelineStageFlags dstStage, vk::AccessFlags srcAccess,
                                             vk::AccessFlags dstAccess) {
    vk::MemoryBarrier mb{};
    mb.setSrcAccessMask(srcAccess);
    mb.setDstAccessMask(dstAccess);
    cmd.pipelineBarrier(srcStage, dstStage, {}, 1, &mb, 0, nullptr, 0, nullptr);
}

vk::Extent2D RenderBackbone::computeEffectiveRenderExtent(vk::Extent2D displayExt) const {
    if (m_upscalerConfig.backend == UpscalerBackend::None) {
        return displayExt;
    }
    return TemporalUpscaler::computeRenderExtent(displayExt.width, displayExt.height, m_upscalerConfig.renderScale);
}

bool RenderBackbone::initialize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent) {
    if (m_initialized) {
        return true;
    }
    if (!context.isInitialized() || !swapchainRenderPass || extent.width == 0 || extent.height == 0) {
        SPDLOG_ERROR("RenderBackbone::initialize: Invalid VulkanContext, render pass, or extent");
        return false;
    }

    m_device = context.getDevice();
    m_allocator = context.getVmaAllocator();
    m_swapchainRenderPass = swapchainRenderPass;
    m_displayExtent = extent;
    m_renderExtent = computeEffectiveRenderExtent(extent);
    m_maxBindlessTextures = std::min(context.getMaxBindlessTextures(), kMaxBindlessTextures);
    m_lastWrittenBindlessCount = 0u;
    m_rtSupported = context.supportsRayTracing();

    // Create 64-byte dummy SSBO so lumen_atrous bindings 11..12 stay valid when Lumen Surface Cache is released
    {
        GpuSurfaceCacheCell zeroCell{};
        if (!m_dummyStorageBuffer.createVma(context, sizeof(GpuSurfaceCacheCell),
                                            vk::BufferUsageFlagBits::eStorageBuffer |
                                                vk::BufferUsageFlagBits::eTransferDst,
                                            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !m_dummyStorageBuffer.uploadViaStaging(context, &zeroCell, sizeof(zeroCell), 0u)) {
            SPDLOG_ERROR("RenderBackbone::initialize: Failed to create dummy SSBO");
            m_initialized = true;
            cleanup(context);
            return false;
        }
    }

    if (!createSamplers(context) || !createFrameUniformBuffers(context) || !createCullReadbackBuffers(context) ||
        !createSelectionAndPickBuffers(context) || !createDescriptorLayoutsAndPool(context) ||
        !createScreenSizedResources(context, m_renderExtent) || !createSharedPipelines(context, swapchainRenderPass)) {
        SPDLOG_ERROR("RenderBackbone::initialize: Failed during shared resource or pipeline creation");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!m_frustumCuller.initialize(context, 1024u, kMaxFramesInFlight)) {
        SPDLOG_WARN("RenderBackbone: GpuFrustumCuller init failed; GPU culling disabled");
        m_gpuCullingEnabled = false;
    }

    if (!m_temporalUpscaler.initialize(context, m_renderExtent.width, m_renderExtent.height, m_displayExtent.width,
                                       m_displayExtent.height, m_upscalerConfig)) {
        SPDLOG_WARN("RenderBackbone: TemporalUpscaler init failed; upscaling disabled");
        m_upscalerConfig.backend = UpscalerBackend::None;
        m_upscalerConfig.renderScale = 1.0f;
    }

    if (!m_threadedRecorder.initialize(context, kMaxFramesInFlight, 0u)) {
        SPDLOG_WARN("RenderBackbone: ThreadedCommandRecorder init failed; MT recording disabled");
        m_multithreadedRecording = false;
    }

    m_sceneResourceBindings.backend = ResourceBindingBackend::DescriptorSetBindless;
    m_sceneResourceBindings.set0Layout = m_sceneSetLayout;
    m_sceneResourceBindings.set0Sets[0] = m_sceneSets[0];
    m_sceneResourceBindings.set0Sets[1] = m_sceneSets[1];
    m_sceneResourceBindings.maxBindlessTextures = m_maxBindlessTextures;
    m_sceneResourceBindings.supportsDescriptorHeap = context.supportsDescriptorHeap();
    m_sceneResourceBindings.includesRaygenStage = context.supportsRayTracingPipeline();

    updateScreenDescriptorSets(m_device);
    bindAtrousSurfaceCacheBuffers(m_device, m_dummyStorageBuffer.getBuffer(), m_dummyStorageBuffer.getBuffer(),
                                  m_dummyStorageBuffer.getBuffer());

    m_frameCounter = 0u;
    m_lastWrittenParity = 0u;
    m_lastTonemapSlot = 0u;
    m_lastFrameUsedUpscaler = false;
    m_lastFrameUsedFp32Accum = false;
    m_selectionMaskParity = 0u;
    m_selectionMaskLastResolvedRev = 0u;
    m_selectionMaskHistoryValid = false;
    m_lastFrameUsedSelectionMaskTaau = false;
    m_cullDataUploaded = false;
    m_hasValidCaptureFrame = false;
    m_initialized = true;
    return true;
}

bool RenderBackbone::setUpscalerConfig(VulkanContext& context, const UpscalerConfig& config,
                                       bool* outTargetsRecreated) {
    if (outTargetsRecreated) {
        *outTargetsRecreated = false;
    }
    UpscalerConfig clamped = config;
    clamped.renderScale = std::clamp(clamped.renderScale, 0.35f, 1.0f);
    clamped.sharpness = std::clamp(clamped.sharpness, 0.0f, 1.0f);

    const bool backendChanged = (clamped.backend != m_upscalerConfig.backend);
    const bool scaleChanged = std::abs(clamped.renderScale - m_upscalerConfig.renderScale) > 1e-3f;
    m_upscalerConfig = clamped;

    if (!m_initialized) {
        return true;
    }

    const vk::Extent2D newRenderExt = computeEffectiveRenderExtent(m_displayExtent);
    if (backendChanged || scaleChanged || newRenderExt != m_renderExtent) {
        context.waitIdle();
        m_renderExtent = newRenderExt;
        destroyScreenSizedResources(m_device, m_allocator, false);
        if (!createScreenSizedResources(context, m_renderExtent)) {
            SPDLOG_ERROR("RenderBackbone::setUpscalerConfig: Failed to recreate render targets ({}x{})",
                         m_renderExtent.width, m_renderExtent.height);
            return false;
        }
        if (m_temporalUpscaler.isInitialized()) {
            m_temporalUpscaler.setConfig(m_upscalerConfig);
            if (!m_temporalUpscaler.resize(context, m_renderExtent.width, m_renderExtent.height, m_displayExtent.width,
                                           m_displayExtent.height)) {
                SPDLOG_ERROR("RenderBackbone::setUpscalerConfig: Failed to resize TemporalUpscaler");
                return false;
            }
        }
        updateScreenDescriptorSets(m_device);
        resetTemporalHistory();
        m_hasValidCaptureFrame = false;
        if (outTargetsRecreated) {
            *outTargetsRecreated = true;
        }
    } else if (m_temporalUpscaler.isInitialized()) {
        m_temporalUpscaler.setConfig(m_upscalerConfig);
    }
    return true;
}

bool RenderBackbone::resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent) {
    if (!m_initialized || extent.width == 0 || extent.height == 0) {
        return false;
    }
    if (!swapchainRenderPass) {
        swapchainRenderPass = m_swapchainRenderPass;
    }
    if (!swapchainRenderPass) {
        return false;
    }

    context.waitIdle();

    const bool renderPassChanged = (swapchainRenderPass != m_swapchainRenderPass);
    m_swapchainRenderPass = swapchainRenderPass;
    m_displayExtent = extent;
    m_renderExtent = computeEffectiveRenderExtent(extent);

    if (renderPassChanged) {
        if (m_tonemapPipeline) {
            m_device.destroyPipeline(m_tonemapPipeline);
            m_tonemapPipeline = vk::Pipeline();
        }
        if (m_selectionHighlightPipeline) {
            m_device.destroyPipeline(m_selectionHighlightPipeline);
            m_selectionHighlightPipeline = vk::Pipeline();
        }
        if (!createTonemapPipeline(context, swapchainRenderPass) ||
            !createSelectionHighlightPipeline(context, swapchainRenderPass)) {
            return false;
        }
    }

    destroyScreenSizedResources(m_device, m_allocator, false);
    if (!createScreenSizedResources(context, m_renderExtent)) {
        return false;
    }

    if (m_temporalUpscaler.isInitialized()) {
        if (!m_temporalUpscaler.resize(context, m_renderExtent.width, m_renderExtent.height, m_displayExtent.width,
                                       m_displayExtent.height)) {
            return false;
        }
    }

    updateScreenDescriptorSets(m_device);
    resetTemporalHistory();
    m_hasValidCaptureFrame = false;
    return true;
}

void RenderBackbone::destroyOwnedResources(vk::Device dev, VmaAllocator alloc) noexcept {
    destroySharedPipelines(dev);
    destroyScreenSizedResources(dev, alloc, true);

    if (dev) {
        if (m_descriptorPool)
            dev.destroyDescriptorPool(m_descriptorPool);
        if (m_sceneSetLayout)
            dev.destroyDescriptorSetLayout(m_sceneSetLayout);
        if (m_denoiseSetLayout)
            dev.destroyDescriptorSetLayout(m_denoiseSetLayout);
        if (m_atrousSetLayout)
            dev.destroyDescriptorSetLayout(m_atrousSetLayout);
        if (m_tonemapSetLayout)
            dev.destroyDescriptorSetLayout(m_tonemapSetLayout);
        if (m_selectionHighlightSetLayout)
            dev.destroyDescriptorSetLayout(m_selectionHighlightSetLayout);
        if (m_selectionMaskTaauSetLayout)
            dev.destroyDescriptorSetLayout(m_selectionMaskTaauSetLayout);
        if (m_marqueeSetLayout)
            dev.destroyDescriptorSetLayout(m_marqueeSetLayout);
        if (m_rayPickSetLayout)
            dev.destroyDescriptorSetLayout(m_rayPickSetLayout);
        if (m_nearestSampler)
            dev.destroySampler(m_nearestSampler);
        if (m_linearSampler)
            dev.destroySampler(m_linearSampler);
    }

    m_descriptorPool = vk::DescriptorPool();
    m_sceneSetLayout = vk::DescriptorSetLayout();
    m_denoiseSetLayout = vk::DescriptorSetLayout();
    m_atrousSetLayout = vk::DescriptorSetLayout();
    m_tonemapSetLayout = vk::DescriptorSetLayout();
    m_selectionHighlightSetLayout = vk::DescriptorSetLayout();
    m_selectionMaskTaauSetLayout = vk::DescriptorSetLayout();
    m_marqueeSetLayout = vk::DescriptorSetLayout();
    m_rayPickSetLayout = vk::DescriptorSetLayout();
    m_nearestSampler = vk::Sampler();
    m_linearSampler = vk::Sampler();
    m_boundSelectionMaskTaauDepthView = vk::ImageView();
    m_sceneResourceBindings = SceneResourceBindings{};
    m_initialized = false;
}

void RenderBackbone::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    m_threadedRecorder.cleanup(context);
    m_temporalUpscaler.cleanup(context);
    m_frustumCuller.cleanup(context);

    destroyOwnedResources(context.getDevice(), context.getVmaAllocator());

    m_dummyStorageBuffer.cleanup(context);
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        m_frameUBOs[i].cleanup(context);
        m_cullCountReadback[i].cleanup(context);
        m_cullCountMapped[i] = nullptr;
        m_cullSlotRecorded[i] = false;
        m_selectionMaskBuffers[i].cleanup(context);
        m_selectionMaskMapped[i] = nullptr;
        m_selectionMaskSlotRev[i] = 0u;
        m_pointPickReadback[i].cleanup(context);
        m_pointPickMapped[i] = nullptr;
        m_marqueeGpuBitset[i].cleanup(context);
        m_marqueeReadback[i].cleanup(context);
        m_marqueeReadbackMapped[i] = nullptr;
        m_rayPickGpuResult[i].cleanup(context);
        m_rayPickReadback[i].cleanup(context);
        m_rayPickReadbackMapped[i] = nullptr;
    }
    m_pointPickSyncReadback.cleanup(context);
    m_pointPickSyncMapped = nullptr;

    m_selectionMaskCpuWords.clear();
    m_selectionMaskCpuRev = 0u;
    m_selectionMaskLastResolvedRev = 0u;
    m_selectionMaskWordCapacity = 0u;
    m_selectionMaskInstanceCount = 0u;
    m_selectionMaskParity = 0u;
    m_selectionHasAny = false;
    m_selectionMaskHistoryValid = false;
    m_lastFrameUsedSelectionMaskTaau = false;
    m_marqueeWordCapacity = 0u;

    m_device = vk::Device();
    m_allocator = VK_NULL_HANDLE;
    m_swapchainRenderPass = vk::RenderPass();
    m_cullDataUploaded = false;
    m_hasValidCaptureFrame = false;
    m_lastWrittenBindlessCount = 0u;
}

bool RenderBackbone::createSamplers(VulkanContext& context) {
    vk::Device dev = context.getDevice();

    vk::SamplerCreateInfo nearest{};
    nearest.setMagFilter(vk::Filter::eNearest);
    nearest.setMinFilter(vk::Filter::eNearest);
    nearest.setMipmapMode(vk::SamplerMipmapMode::eNearest);
    nearest.setAddressModeU(vk::SamplerAddressMode::eClampToEdge);
    nearest.setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
    nearest.setAddressModeW(vk::SamplerAddressMode::eClampToEdge);
    nearest.setMaxLod(16.0f);
    if (dev.createSampler(&nearest, nullptr, &m_nearestSampler) != vk::Result::eSuccess) {
        return false;
    }

    vk::SamplerCreateInfo linear{};
    linear.setMagFilter(vk::Filter::eLinear);
    linear.setMinFilter(vk::Filter::eLinear);
    linear.setMipmapMode(vk::SamplerMipmapMode::eLinear);
    linear.setAddressModeU(vk::SamplerAddressMode::eClampToEdge);
    linear.setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
    linear.setAddressModeW(vk::SamplerAddressMode::eClampToEdge);
    linear.setMaxLod(16.0f);
    return dev.createSampler(&linear, nullptr, &m_linearSampler) == vk::Result::eSuccess;
}

bool RenderBackbone::createFrameUniformBuffers(VulkanContext& context) {
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!m_frameUBOs[i].create(context, sizeof(GpuFrameUniforms))) {
            return false;
        }
    }
    return true;
}

bool RenderBackbone::createCullReadbackBuffers(VulkanContext& context) {
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!m_cullCountReadback[i].createVma(
                context, sizeof(uint32_t), vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            return false;
        }
        VmaAllocationInfo ai{};
        vmaGetAllocationInfo(context.getVmaAllocator(), m_cullCountReadback[i].getAllocation(), &ai);
        m_cullCountMapped[i] = ai.pMappedData;
        m_cullSlotRecorded[i] = false;
        m_cullSlotTotal[i] = 0u;
        m_cullSlotExtraVisible[i] = 0u;
    }
    return true;
}

bool RenderBackbone::createSelectionAndPickBuffers(VulkanContext& context) {
    VmaAllocator alloc = context.getVmaAllocator();

    m_selectionMaskWordCapacity = kInitialSelectionMaskWords;
    const vk::DeviceSize maskBytes = static_cast<vk::DeviceSize>(m_selectionMaskWordCapacity) * sizeof(uint32_t);
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!m_selectionMaskBuffers[i].createVma(
                context, maskBytes, vk::BufferUsageFlagBits::eStorageBuffer, VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            return false;
        }
        VmaAllocationInfo ai{};
        vmaGetAllocationInfo(alloc, m_selectionMaskBuffers[i].getAllocation(), &ai);
        m_selectionMaskMapped[i] = ai.pMappedData;
        m_selectionMaskSlotRev[i] = 0u;
        if (m_selectionMaskMapped[i]) {
            std::memset(m_selectionMaskMapped[i], 0, static_cast<size_t>(maskBytes));
            (void)vmaFlushAllocation(alloc, m_selectionMaskBuffers[i].getAllocation(), 0, maskBytes);
        }
    }
    m_selectionMaskCpuWords.assign(1u, 0u);
    m_selectionMaskCpuRev = 0u;
    m_selectionMaskInstanceCount = 0u;
    m_selectionHasAny = false;

    constexpr vk::DeviceSize kPointPickBytes = sizeof(uint32_t) * 2u;
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!m_pointPickReadback[i].createVma(
                context, kPointPickBytes, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            return false;
        }
        VmaAllocationInfo ai{};
        vmaGetAllocationInfo(alloc, m_pointPickReadback[i].getAllocation(), &ai);
        m_pointPickMapped[i] = ai.pMappedData;
    }
    if (!m_pointPickSyncReadback.createVma(
            context, kPointPickBytes, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            vk::MemoryPropertyFlagBits::eHostVisible)) {
        return false;
    }
    {
        VmaAllocationInfo ai{};
        vmaGetAllocationInfo(alloc, m_pointPickSyncReadback.getAllocation(), &ai);
        m_pointPickSyncMapped = ai.pMappedData;
    }

    m_marqueeWordCapacity = kInitialMarqueeBitsetWords;
    const vk::DeviceSize marqueeBytes = static_cast<vk::DeviceSize>(m_marqueeWordCapacity) * sizeof(uint32_t);
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!m_marqueeGpuBitset[i].createVma(context, marqueeBytes,
                                             vk::BufferUsageFlagBits::eStorageBuffer |
                                                 vk::BufferUsageFlagBits::eTransferDst |
                                                 vk::BufferUsageFlagBits::eTransferSrc,
                                             VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
            return false;
        }
        if (!m_marqueeReadback[i].createVma(
                context, marqueeBytes, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            return false;
        }
        VmaAllocationInfo ai{};
        vmaGetAllocationInfo(alloc, m_marqueeReadback[i].getAllocation(), &ai);
        m_marqueeReadbackMapped[i] = ai.pMappedData;
    }

    if (context.supportsRayTracing()) {
        constexpr vk::DeviceSize kRayPickBytes = sizeof(uint32_t) * 4u;
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            if (!m_rayPickGpuResult[i].createVma(context, kRayPickBytes,
                                                 vk::BufferUsageFlagBits::eStorageBuffer |
                                                     vk::BufferUsageFlagBits::eTransferSrc,
                                                 VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
                return false;
            }
            if (!m_rayPickReadback[i].createVma(
                    context, kRayPickBytes, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                    vk::MemoryPropertyFlagBits::eHostVisible)) {
                return false;
            }
            VmaAllocationInfo ai{};
            vmaGetAllocationInfo(alloc, m_rayPickReadback[i].getAllocation(), &ai);
            m_rayPickReadbackMapped[i] = ai.pMappedData;
        }
    }

    return true;
}

bool RenderBackbone::createDescriptorLayoutsAndPool(VulkanContext& context) {
    vk::Device dev = context.getDevice();
    const bool hwRT = context.supportsRayTracing();
    const bool rtPipe = context.supportsRayTracingPipeline();

    auto makeLayout = [&](const std::vector<vk::DescriptorSetLayoutBinding>& bindings,
                          vk::DescriptorSetLayout& outLayout) -> bool {
        vk::DescriptorSetLayoutCreateInfo info{};
        info.setBindingCount(static_cast<uint32_t>(bindings.size()));
        info.setPBindings(bindings.data());
        return dev.createDescriptorSetLayout(&info, nullptr, &outLayout) == vk::Result::eSuccess;
    };

    // Set 0: Global Scene Set (0..6 shared + 7..12 2D HDRI CDF & Emissive Alias Table)
    // Strictly gate `eRaygenKHR` on `context.supportsRayTracingPipeline()` (0 validation errors on llvmpipe/MoltenVK!)
    const bool usePartiallyBound = context.supportsDescriptorBindingPartiallyBound();
    const bool useUpdateAfterBind = context.supportsDescriptorBindingSampledImageUpdateAfterBind();
    {
        vk::ShaderStageFlags allStages =
            vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute;
        vk::ShaderStageFlags fragCompStages = vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute;
        vk::ShaderStageFlags vertCompStages = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eCompute;
        vk::ShaderStageFlags compRtStages = vk::ShaderStageFlagBits::eCompute;
        if (rtPipe) {
            allStages |= vk::ShaderStageFlagBits::eRaygenKHR;
            fragCompStages |= vk::ShaderStageFlagBits::eRaygenKHR;
            vertCompStages |= vk::ShaderStageFlagBits::eRaygenKHR;
            compRtStages |= vk::ShaderStageFlagBits::eRaygenKHR;
        }

        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eUniformBuffer, 1, allStages},
            {1, vk::DescriptorType::eStorageBuffer, 1, fragCompStages},
            {2, vk::DescriptorType::eStorageBuffer, 1, fragCompStages},
            {3, vk::DescriptorType::eStorageBuffer, 1, allStages},
            {4, vk::DescriptorType::eStorageBuffer, 1, vertCompStages},
            {5, vk::DescriptorType::eCombinedImageSampler, m_maxBindlessTextures, fragCompStages},
            {6, vk::DescriptorType::eStorageBuffer, 1, fragCompStages},
            {7, vk::DescriptorType::eStorageBuffer, 1, compRtStages},
            {8, vk::DescriptorType::eStorageBuffer, 1, compRtStages},
            {9, vk::DescriptorType::eStorageBuffer, 1, compRtStages},
            {10, vk::DescriptorType::eStorageBuffer, 1, compRtStages},
            {11, vk::DescriptorType::eStorageBuffer, 1, compRtStages},
            {12, vk::DescriptorType::eStorageBuffer, 1, compRtStages},
        };

        vk::DescriptorBindingFlags bindlessFlags{};
        if (usePartiallyBound) {
            bindlessFlags |= vk::DescriptorBindingFlagBits::ePartiallyBound;
        }
        if (useUpdateAfterBind) {
            bindlessFlags |= vk::DescriptorBindingFlagBits::eUpdateAfterBind;
        }

        std::array<vk::DescriptorBindingFlags, 13> flagsArr{};
        flagsArr[5] = bindlessFlags;

        vk::DescriptorSetLayoutBindingFlagsCreateInfo flagsInfo{};
        flagsInfo.setBindingCount(static_cast<uint32_t>(flagsArr.size()));
        flagsInfo.setPBindingFlags(flagsArr.data());

        vk::DescriptorSetLayoutCreateInfo info{};
        info.setBindingCount(static_cast<uint32_t>(b.size()));
        info.setPBindings(b.data());
        if (usePartiallyBound || useUpdateAfterBind) {
            info.setPNext(&flagsInfo);
        }
        if (useUpdateAfterBind) {
            info.setFlags(vk::DescriptorSetLayoutCreateFlagBits::eUpdateAfterBindPool);
        }
        if (dev.createDescriptorSetLayout(&info, nullptr, &m_sceneSetLayout) != vk::Result::eSuccess) {
            return false;
        }
    }

    // Pass 5a: Temporal Denoise (Direct + Indirect Diffuse + Indirect Specular)
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {8, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {9, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {10, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {11, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {12, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {13, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_denoiseSetLayout))
            return false;
    }

    // Pass 5b: À-Trous Spatial Filter + Compose
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {8, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {9, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {10, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {11, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {12, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {13, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_atrousSetLayout))
            return false;
    }

    // Pass 6: Tonemap
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
        };
        if (!makeLayout(b, m_tonemapSetLayout))
            return false;
    }

    // Pass 6b: Post-Tonemap Selection Highlight Overlay
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eFragment},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment},
        };
        if (!makeLayout(b, m_selectionHighlightSetLayout))
            return false;
    }

    // Pass 5e: Display-Resolution Temporal Selection Mask Resolver (Issue #35)
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_selectionMaskTaauSetLayout))
            return false;
    }

    // Selection Marquee Compute
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_marqueeSetLayout))
            return false;
    }

    // Selection Hardware-RT Single-Ray Pick Compute
    if (hwRT) {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eAccelerationStructureKHR, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_rayPickSetLayout))
            return false;
    }

    std::vector<vk::DescriptorPoolSize> poolSizes = {
        {vk::DescriptorType::eUniformBuffer, 16},
        {vk::DescriptorType::eStorageBuffer, 160},
        {vk::DescriptorType::eCombinedImageSampler, m_maxBindlessTextures * kMaxFramesInFlight + 256},
        {vk::DescriptorType::eStorageImage, 128},
    };
    if (hwRT) {
        poolSizes.emplace_back(vk::DescriptorType::eAccelerationStructureKHR, 8u);
    }

    vk::DescriptorPoolCreateInfo poolInfo{};
    if (useUpdateAfterBind) {
        poolInfo.setFlags(vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind);
    }
    poolInfo.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size()));
    poolInfo.setPPoolSizes(poolSizes.data());
    poolInfo.setMaxSets(96);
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

    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!allocSet(m_sceneSetLayout, m_sceneSets[i]) || !allocSet(m_tonemapSetLayout, m_tonemapUpscaledSets[i]) ||
            !allocSet(m_marqueeSetLayout, m_marqueeSets[i]))
            return false;
        for (uint32_t p = 0; p < 2; ++p) {
            if (!allocSet(m_selectionHighlightSetLayout, m_selectionHighlightSets[i][p]) ||
                !allocSet(m_selectionMaskTaauSetLayout, m_selectionMaskTaauSets[i][p]))
                return false;
        }
        if (hwRT && !allocSet(m_rayPickSetLayout, m_rayPickSets[i]))
            return false;
    }

    for (uint32_t p = 0; p < 2; ++p) {
        if (!allocSet(m_denoiseSetLayout, m_denoiseSets[p]) || !allocSet(m_tonemapSetLayout, m_tonemapSets[p]))
            return false;
        for (uint32_t s = 0; s < 4; ++s) {
            if (!allocSet(m_atrousSetLayout, m_atrousSets[p][s]))
                return false;
        }
    }

    return true;
}

bool RenderBackbone::createImage2D(VulkanContext& context, uint32_t width, uint32_t height, uint32_t mipLevels,
                                   vk::Format format, vk::ImageUsageFlags usage, vk::ImageAspectFlags aspect,
                                   GpuImage& outImage) {
    vk::ImageCreateInfo ci{};
    ci.setImageType(vk::ImageType::e2D);
    ci.setExtent(vk::Extent3D{width, height, 1u});
    ci.setMipLevels(mipLevels);
    ci.setArrayLayers(1u);
    ci.setFormat(format);
    ci.setTiling(vk::ImageTiling::eOptimal);
    ci.setInitialLayout(vk::ImageLayout::eUndefined);
    ci.setUsage(usage);
    ci.setSamples(vk::SampleCountFlagBits::e1);
    ci.setSharingMode(vk::SharingMode::eExclusive);
    const VkImageCreateInfo rawCi = static_cast<VkImageCreateInfo>(ci);

    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VkImage rawImg = VK_NULL_HANDLE;
    if (vmaCreateImage(context.getVmaAllocator(), &rawCi, &ai, &rawImg, &outImage.allocation, nullptr) != VK_SUCCESS) {
        return false;
    }
    outImage.image = vk::Image(rawImg);
    outImage.format = format;
    outImage.width = width;
    outImage.height = height;
    outImage.mipLevels = mipLevels;

    vk::ImageViewCreateInfo vi{};
    vi.setImage(outImage.image);
    vi.setViewType(vk::ImageViewType::e2D);
    vi.setFormat(format);
    vi.setSubresourceRange(vk::ImageSubresourceRange{aspect, 0, mipLevels, 0, 1});
    if (context.getDevice().createImageView(&vi, nullptr, &outImage.view) != vk::Result::eSuccess) {
        destroyImage(context.getDevice(), context.getVmaAllocator(), outImage);
        return false;
    }
    return true;
}

void RenderBackbone::destroyImage(vk::Device device, VmaAllocator allocator, GpuImage& img) {
    if (device && img.view) {
        device.destroyImageView(img.view);
    }
    if (allocator != VK_NULL_HANDLE && img.image && img.allocation != VK_NULL_HANDLE) {
        vmaDestroyImage(allocator, static_cast<VkImage>(img.image), img.allocation);
    }
    img = GpuImage{};
}

bool RenderBackbone::createScreenSizedResources(VulkanContext& context, vk::Extent2D extent) {
    const uint32_t w = extent.width;
    const uint32_t h = extent.height;

    // ALL 6 G-Buffer color MRTs support eStorage so RayTracer & PathTracer write them directly!
    const auto gColorUsage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled |
                             vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferDst;
    const auto gIdUsage = gColorUsage | vk::ImageUsageFlagBits::eTransferSrc;
    const auto gDepthUsage = vk::ImageUsageFlagBits::eDepthStencilAttachment | vk::ImageUsageFlagBits::eSampled;
    const auto compUsage =
        vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
    const auto hdrUsage = compUsage | vk::ImageUsageFlagBits::eTransferSrc;

    if (!createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, gColorUsage, vk::ImageAspectFlagBits::eColor,
                       m_gWorldPosDepth) ||
        !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, gColorUsage, vk::ImageAspectFlagBits::eColor,
                       m_gNormalRough) ||
        !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, gColorUsage, vk::ImageAspectFlagBits::eColor,
                       m_gAlbedoMetal) ||
        !createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, gColorUsage, vk::ImageAspectFlagBits::eColor,
                       m_gEmissiveMatId) ||
        !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, gColorUsage, vk::ImageAspectFlagBits::eColor,
                       m_gMotionGeoNorm) ||
        !createImage2D(context, w, h, 1, vk::Format::eR32G32Uint, gIdUsage, vk::ImageAspectFlagBits::eColor,
                       m_gObjectId) ||
        !createImage2D(context, w, h, 1, vk::Format::eD32Sfloat, gDepthUsage, vk::ImageAspectFlagBits::eDepth,
                       m_gDepth) ||
        !createImage2D(context, w, h, 1, vk::Format::eR32Sfloat, compUsage, vk::ImageAspectFlagBits::eColor,
                       m_gClipDepth)) {
        return false;
    }

    if (!createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, compUsage, vk::ImageAspectFlagBits::eColor,
                       m_directEmissive) ||
        !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, compUsage, vk::ImageAspectFlagBits::eColor,
                       m_rawIndirectDiff) ||
        !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, compUsage, vk::ImageAspectFlagBits::eColor,
                       m_rawIndirectSpec)) {
        return false;
    }

    for (uint32_t i = 0; i < 2; ++i) {
        // m_accum* include eTransferSrc for unclipped IEEE-754 FP32 PathTracer EXR readback!
        if (!createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, hdrUsage, vk::ImageAspectFlagBits::eColor,
                           m_accumDirect[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, hdrUsage, vk::ImageAspectFlagBits::eColor,
                           m_accumDiff[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, hdrUsage, vk::ImageAspectFlagBits::eColor,
                           m_accumSpec[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_historyGeo[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_atrousDirect[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_atrousDiff[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_atrousSpec[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR16G16B16A16Sfloat, hdrUsage, vk::ImageAspectFlagBits::eColor,
                           m_hdrDisplay[i]) ||
            !createImage2D(context, m_displayExtent.width, m_displayExtent.height, 1, vk::Format::eR16G16B16A16Sfloat,
                           compUsage, vk::ImageAspectFlagBits::eColor, m_selectionMaskResolved[i])) {
            return false;
        }
    }

    if (!createGBufferRenderPassAndFramebuffer(context)) {
        return false;
    }

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    const vk::ClearColorValue zeroClear(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f});
    const vk::ClearColorValue zeroUintClear(std::array<uint32_t, 4>{0u, 0u, 0u, 0u});
    const vk::ClearColorValue oneDepthClear(std::array<float, 4>{1.0f, 0.0f, 0.0f, 1.0f});

    auto clearToReadOnly = [&](const GpuImage& img, const vk::ClearColorValue& cv) {
        cmdImageBarrier(cmd, img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {},
                        vk::AccessFlagBits::eTransferWrite, vk::ImageAspectFlagBits::eColor, 0, img.mipLevels);
        vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, img.mipLevels, 0, 1};
        cmd.clearColorImage(img.image, vk::ImageLayout::eTransferDstOptimal, &cv, 1, &range);
        cmdImageBarrier(cmd, img.image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead,
                        vk::ImageAspectFlagBits::eColor, 0, img.mipLevels);
    };

    clearToReadOnly(m_gWorldPosDepth, zeroClear);
    clearToReadOnly(m_gNormalRough, zeroClear);
    clearToReadOnly(m_gAlbedoMetal, zeroClear);
    clearToReadOnly(m_gEmissiveMatId, zeroClear);
    clearToReadOnly(m_gMotionGeoNorm, zeroClear);
    clearToReadOnly(m_gObjectId, zeroUintClear);
    clearToReadOnly(m_gClipDepth, oneDepthClear);

    clearToReadOnly(m_directEmissive, zeroClear);
    clearToReadOnly(m_rawIndirectDiff, zeroClear);
    clearToReadOnly(m_rawIndirectSpec, zeroClear);
    for (uint32_t i = 0; i < 2; ++i) {
        clearToReadOnly(m_accumDirect[i], zeroClear);
        clearToReadOnly(m_accumDiff[i], zeroClear);
        clearToReadOnly(m_accumSpec[i], zeroClear);
        clearToReadOnly(m_historyGeo[i], zeroClear);
        clearToReadOnly(m_atrousDirect[i], zeroClear);
        clearToReadOnly(m_atrousDiff[i], zeroClear);
        clearToReadOnly(m_atrousSpec[i], zeroClear);
        clearToReadOnly(m_hdrDisplay[i], zeroClear);
        clearToReadOnly(m_selectionMaskResolved[i], zeroClear);
    }

    m_gbufferLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    m_gClipDepthLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    m_accumLayout = {vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eShaderReadOnlyOptimal};
    m_hdrDisplayLayout = {vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eShaderReadOnlyOptimal};

    return cmdScope.submitAndWait();
}

void RenderBackbone::destroyScreenSizedResources(vk::Device device, VmaAllocator allocator, bool destroyRenderPass) {
    if (device) {
        if (m_gbufferFramebuffer)
            device.destroyFramebuffer(m_gbufferFramebuffer);
        if (destroyRenderPass && m_gbufferRenderPass)
            device.destroyRenderPass(m_gbufferRenderPass);
    }
    m_gbufferFramebuffer = vk::Framebuffer();
    if (destroyRenderPass) {
        m_gbufferRenderPass = vk::RenderPass();
    }

    destroyImage(device, allocator, m_gWorldPosDepth);
    destroyImage(device, allocator, m_gNormalRough);
    destroyImage(device, allocator, m_gAlbedoMetal);
    destroyImage(device, allocator, m_gEmissiveMatId);
    destroyImage(device, allocator, m_gMotionGeoNorm);
    destroyImage(device, allocator, m_gObjectId);
    destroyImage(device, allocator, m_gDepth);
    destroyImage(device, allocator, m_gClipDepth);
    destroyImage(device, allocator, m_directEmissive);
    destroyImage(device, allocator, m_rawIndirectDiff);
    destroyImage(device, allocator, m_rawIndirectSpec);
    for (uint32_t i = 0; i < 2; ++i) {
        destroyImage(device, allocator, m_accumDirect[i]);
        destroyImage(device, allocator, m_accumDiff[i]);
        destroyImage(device, allocator, m_accumSpec[i]);
        destroyImage(device, allocator, m_historyGeo[i]);
        destroyImage(device, allocator, m_atrousDirect[i]);
        destroyImage(device, allocator, m_atrousDiff[i]);
        destroyImage(device, allocator, m_atrousSpec[i]);
        destroyImage(device, allocator, m_hdrDisplay[i]);
        destroyImage(device, allocator, m_selectionMaskResolved[i]);
    }
    m_boundSelectionMaskTaauDepthView = vk::ImageView();
}

bool RenderBackbone::createGBufferRenderPassAndFramebuffer(VulkanContext& context) {
    vk::Device dev = context.getDevice();

    if (!m_gbufferRenderPass) {
        const std::array<vk::Format, 6> colorFormats = {
            vk::Format::eR32G32B32A32Sfloat, vk::Format::eR16G16B16A16Sfloat, vk::Format::eR16G16B16A16Sfloat,
            vk::Format::eR32G32B32A32Sfloat, vk::Format::eR16G16B16A16Sfloat, vk::Format::eR32G32Uint,
        };

        std::vector<vk::AttachmentDescription> attachments;
        attachments.reserve(7u);
        std::array<vk::AttachmentReference, 6> colorRefs{};
        for (uint32_t i = 0; i < 6; ++i) {
            attachments.emplace_back(vk::AttachmentDescriptionFlags{}, colorFormats[i], vk::SampleCountFlagBits::e1,
                                     vk::AttachmentLoadOp::eClear, vk::AttachmentStoreOp::eStore,
                                     vk::AttachmentLoadOp::eDontCare, vk::AttachmentStoreOp::eDontCare,
                                     vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal);
            colorRefs[i] = vk::AttachmentReference{i, vk::ImageLayout::eColorAttachmentOptimal};
        }

        attachments.emplace_back(vk::AttachmentDescriptionFlags{}, vk::Format::eD32Sfloat, vk::SampleCountFlagBits::e1,
                                 vk::AttachmentLoadOp::eClear, vk::AttachmentStoreOp::eStore,
                                 vk::AttachmentLoadOp::eDontCare, vk::AttachmentStoreOp::eDontCare,
                                 vk::ImageLayout::eUndefined, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::AttachmentReference depthRef{6, vk::ImageLayout::eDepthStencilAttachmentOptimal};

        vk::SubpassDescription subpass{};
        subpass.setPipelineBindPoint(vk::PipelineBindPoint::eGraphics);
        subpass.setColorAttachmentCount(static_cast<uint32_t>(colorRefs.size()));
        subpass.setPColorAttachments(colorRefs.data());
        subpass.setPDepthStencilAttachment(&depthRef);

        std::array<vk::SubpassDependency, 2> deps{};
        deps[0].setSrcSubpass(VK_SUBPASS_EXTERNAL);
        deps[0].setDstSubpass(0);
        deps[0].setSrcStageMask(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                                vk::PipelineStageFlagBits::eTransfer |
                                vk::PipelineStageFlagBits::eColorAttachmentOutput |
                                vk::PipelineStageFlagBits::eLateFragmentTests);
        deps[0].setSrcAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead |
                                 vk::AccessFlagBits::eColorAttachmentWrite |
                                 vk::AccessFlagBits::eDepthStencilAttachmentWrite);
        deps[0].setDstStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                                vk::PipelineStageFlagBits::eEarlyFragmentTests |
                                vk::PipelineStageFlagBits::eLateFragmentTests);
        deps[0].setDstAccessMask(vk::AccessFlagBits::eColorAttachmentWrite |
                                 vk::AccessFlagBits::eDepthStencilAttachmentRead |
                                 vk::AccessFlagBits::eDepthStencilAttachmentWrite);

        deps[1].setSrcSubpass(0);
        deps[1].setDstSubpass(VK_SUBPASS_EXTERNAL);
        deps[1].setSrcStageMask(vk::PipelineStageFlagBits::eColorAttachmentOutput |
                                vk::PipelineStageFlagBits::eLateFragmentTests);
        deps[1].setSrcAccessMask(vk::AccessFlagBits::eColorAttachmentWrite |
                                 vk::AccessFlagBits::eDepthStencilAttachmentWrite);
        deps[1].setDstStageMask(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                                vk::PipelineStageFlagBits::eTransfer);
        deps[1].setDstAccessMask(vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead);

        vk::RenderPassCreateInfo rpInfo{};
        rpInfo.setAttachmentCount(static_cast<uint32_t>(attachments.size()));
        rpInfo.setPAttachments(attachments.data());
        rpInfo.setSubpassCount(1);
        rpInfo.setPSubpasses(&subpass);
        rpInfo.setDependencyCount(static_cast<uint32_t>(deps.size()));
        rpInfo.setPDependencies(deps.data());

        if (dev.createRenderPass(&rpInfo, nullptr, &m_gbufferRenderPass) != vk::Result::eSuccess) {
            return false;
        }
    }

    std::array<vk::ImageView, 7> views = {
        m_gWorldPosDepth.view, m_gNormalRough.view, m_gAlbedoMetal.view, m_gEmissiveMatId.view,
        m_gMotionGeoNorm.view, m_gObjectId.view,    m_gDepth.view,
    };

    vk::FramebufferCreateInfo fbInfo{};
    fbInfo.setRenderPass(m_gbufferRenderPass);
    fbInfo.setAttachmentCount(static_cast<uint32_t>(views.size()));
    fbInfo.setPAttachments(views.data());
    fbInfo.setWidth(m_renderExtent.width);
    fbInfo.setHeight(m_renderExtent.height);
    fbInfo.setLayers(1);
    return dev.createFramebuffer(&fbInfo, nullptr, &m_gbufferFramebuffer) == vk::Result::eSuccess;
}

vk::ShaderModule RenderBackbone::createShaderModuleFromSpirv(vk::Device device,
                                                             const std::vector<uint32_t>& spirv) const {
    return usd_vk::createShaderModuleFromSpirv(device, spirv);
}

vk::ShaderModule RenderBackbone::loadComputeOrGraphicsShader(VulkanContext& context, const std::string& relGlslPath,
                                                             const std::string& relSpvPath, bool isCompute,
                                                             bool isVertex) const {
    const Shader::Stage stage =
        isCompute ? Shader::Stage::Compute : (isVertex ? Shader::Stage::Vertex : Shader::Stage::Fragment);
    return usd_vk::loadShaderModule(context.getDevice(), relGlslPath, relSpvPath, stage, "RenderBackbone");
}

vk::ShaderModule RenderBackbone::loadRayTracingShader(VulkanContext& context, const std::string& relGlslPath,
                                                      const std::string& relSpvPath) const {
    return usd_vk::loadShaderModule(context.getDevice(), relGlslPath, relSpvPath, Shader::Stage::Raygen,
                                    "RenderBackbone");
}

void RenderBackbone::transitionGBufferForStorageWrite(vk::CommandBuffer cmd, bool preserveContents,
                                                      vk::PipelineStageFlags dstStage) {
    const vk::ImageLayout prevLayout = m_gbufferLayout;
    const vk::ImageLayout oldL = preserveContents ? prevLayout : vk::ImageLayout::eUndefined;
    const vk::PipelineStageFlags srcStage =
        (prevLayout == vk::ImageLayout::eUndefined)
            ? vk::PipelineStageFlagBits::eTopOfPipe
            : (vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
               vk::PipelineStageFlagBits::eColorAttachmentOutput);
    const vk::AccessFlags srcAccess = defaultAccessForLayout(prevLayout, true);
    const vk::AccessFlags dstAccess = vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eShaderRead;

    const std::array<vk::Image, 6> imgs = {
        m_gWorldPosDepth.image, m_gNormalRough.image,   m_gAlbedoMetal.image,
        m_gEmissiveMatId.image, m_gMotionGeoNorm.image, m_gObjectId.image,
    };
    std::array<vk::ImageMemoryBarrier, 6> barriers{};
    for (size_t i = 0; i < imgs.size(); ++i) {
        barriers[i]
            .setOldLayout(oldL)
            .setNewLayout(vk::ImageLayout::eGeneral)
            .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setImage(imgs[i])
            .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
            .setSrcAccessMask(srcAccess)
            .setDstAccessMask(dstAccess);
    }
    cmd.pipelineBarrier(srcStage, dstStage, {}, 0, nullptr, 0, nullptr, static_cast<uint32_t>(barriers.size()),
                        barriers.data());
    m_gbufferLayout = vk::ImageLayout::eGeneral;
}

void RenderBackbone::transitionGBufferForShaderRead(vk::CommandBuffer cmd, vk::PipelineStageFlags srcStage) {
    if (m_gbufferLayout == vk::ImageLayout::eShaderReadOnlyOptimal) {
        return;
    }
    const std::array<vk::Image, 6> imgs = {
        m_gWorldPosDepth.image, m_gNormalRough.image,   m_gAlbedoMetal.image,
        m_gEmissiveMatId.image, m_gMotionGeoNorm.image, m_gObjectId.image,
    };
    std::array<vk::ImageMemoryBarrier, 6> barriers{};
    for (size_t i = 0; i < imgs.size(); ++i) {
        barriers[i]
            .setOldLayout(m_gbufferLayout)
            .setNewLayout(vk::ImageLayout::eShaderReadOnlyOptimal)
            .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setImage(imgs[i])
            .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
            .setSrcAccessMask(vk::AccessFlagBits::eShaderWrite)
            .setDstAccessMask(vk::AccessFlagBits::eShaderRead);
    }
    cmd.pipelineBarrier(srcStage,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader, {}, 0,
                        nullptr, 0, nullptr, static_cast<uint32_t>(barriers.size()), barriers.data());
    m_gbufferLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
}

void RenderBackbone::transitionClipDepth(vk::CommandBuffer cmd, vk::ImageLayout newLayout, bool preserveContents,
                                         vk::PipelineStageFlags srcStage, vk::PipelineStageFlags dstStage) {
    const vk::ImageLayout prevLayout = m_gClipDepthLayout;
    const vk::ImageLayout oldL = preserveContents ? prevLayout : vk::ImageLayout::eUndefined;
    if (oldL == newLayout && oldL == vk::ImageLayout::eShaderReadOnlyOptimal) {
        return;
    }
    const vk::PipelineStageFlags effSrc =
        (prevLayout == vk::ImageLayout::eUndefined) ? vk::PipelineStageFlagBits::eTopOfPipe : srcStage;
    cmdImageBarrier(cmd, m_gClipDepth.image, oldL, newLayout, effSrc, dstStage,
                    defaultAccessForLayout(prevLayout, true), defaultAccessForLayout(newLayout, false));
    m_gClipDepthLayout = newLayout;
}

void RenderBackbone::transitionAccumImages(vk::CommandBuffer cmd, uint32_t parity, vk::ImageLayout newLayout,
                                           bool preserveContents, vk::PipelineStageFlags srcStage,
                                           vk::PipelineStageFlags dstStage) {
    const uint32_t p = parity & 1u;
    const vk::ImageLayout prevLayout = m_accumLayout[p];
    const vk::ImageLayout oldL = preserveContents ? prevLayout : vk::ImageLayout::eUndefined;
    const vk::PipelineStageFlags effSrc =
        (prevLayout == vk::ImageLayout::eUndefined) ? vk::PipelineStageFlagBits::eTopOfPipe : srcStage;
    const vk::AccessFlags srcAcc = defaultAccessForLayout(prevLayout, true);
    const vk::AccessFlags dstAcc = defaultAccessForLayout(newLayout, false);

    const std::array<vk::Image, 3> imgs = {m_accumDirect[p].image, m_accumDiff[p].image, m_accumSpec[p].image};
    std::array<vk::ImageMemoryBarrier, 3> barriers{};
    for (size_t i = 0; i < imgs.size(); ++i) {
        barriers[i]
            .setOldLayout(oldL)
            .setNewLayout(newLayout)
            .setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED)
            .setImage(imgs[i])
            .setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1})
            .setSrcAccessMask(srcAcc)
            .setDstAccessMask(dstAcc);
    }
    cmd.pipelineBarrier(effSrc, dstStage, {}, 0, nullptr, 0, nullptr, static_cast<uint32_t>(barriers.size()),
                        barriers.data());
    m_accumLayout[p] = newLayout;
}

void RenderBackbone::transitionHdrDisplay(vk::CommandBuffer cmd, uint32_t parity, vk::ImageLayout newLayout,
                                          bool preserveContents, vk::PipelineStageFlags srcStage,
                                          vk::PipelineStageFlags dstStage) {
    const uint32_t p = parity & 1u;
    const vk::ImageLayout prevLayout = m_hdrDisplayLayout[p];
    const vk::ImageLayout oldL = preserveContents ? prevLayout : vk::ImageLayout::eUndefined;
    if (oldL == newLayout && oldL == vk::ImageLayout::eShaderReadOnlyOptimal) {
        return;
    }
    const vk::PipelineStageFlags effSrc =
        (prevLayout == vk::ImageLayout::eUndefined) ? vk::PipelineStageFlagBits::eTopOfPipe : srcStage;
    cmdImageBarrier(cmd, m_hdrDisplay[p].image, oldL, newLayout, effSrc, dstStage,
                    defaultAccessForLayout(prevLayout, true), defaultAccessForLayout(newLayout, false));
    m_hdrDisplayLayout[p] = newLayout;
}

bool RenderBackbone::createTonemapPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass) {
    vk::Device dev = context.getDevice();

    if (!m_tonemapPipelineLayout) {
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eFragment, 0, 16};
        vk::PipelineLayoutCreateInfo li{};
        li.setSetLayoutCount(1);
        li.setPSetLayouts(&m_tonemapSetLayout);
        li.setPushConstantRangeCount(1);
        li.setPPushConstantRanges(&pcRange);
        if (dev.createPipelineLayout(&li, nullptr, &m_tonemapPipelineLayout) != vk::Result::eSuccess) {
            return false;
        }
    }

    vk::ShaderModule vert =
        loadComputeOrGraphicsShader(context, "src/shaders/tonemap.vert", "shaders/tonemap.vert.spv", false, true);
    vk::ShaderModule frag =
        loadComputeOrGraphicsShader(context, "src/shaders/tonemap.frag", "shaders/tonemap.frag.spv", false, false);
    if (!vert || !frag) {
        if (vert)
            dev.destroyShaderModule(vert);
        if (frag)
            dev.destroyShaderModule(frag);
        return false;
    }

    std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
        vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vert, "main"},
        vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, frag, "main"},
    };
    vk::PipelineVertexInputStateCreateInfo vi{};
    vk::PipelineInputAssemblyStateCreateInfo ia{{}, vk::PrimitiveTopology::eTriangleList, VK_FALSE};
    vk::PipelineViewportStateCreateInfo vp{{}, 1, nullptr, 1, nullptr};
    std::array<vk::DynamicState, 2> dynStates = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    vk::PipelineDynamicStateCreateInfo dyn{{}, static_cast<uint32_t>(dynStates.size()), dynStates.data()};

    vk::PipelineRasterizationStateCreateInfo rast{};
    rast.setPolygonMode(vk::PolygonMode::eFill);
    rast.setCullMode(vk::CullModeFlagBits::eNone);
    rast.setFrontFace(vk::FrontFace::eCounterClockwise);
    rast.setLineWidth(1.0f);

    vk::PipelineMultisampleStateCreateInfo ms{{}, vk::SampleCountFlagBits::e1};
    vk::PipelineDepthStencilStateCreateInfo ds{};
    ds.setDepthTestEnable(VK_FALSE);
    ds.setDepthWriteEnable(VK_FALSE);

    vk::PipelineColorBlendAttachmentState cbAtt{};
    cbAtt.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
    vk::PipelineColorBlendStateCreateInfo cb{{}, VK_FALSE, vk::LogicOp::eCopy, 1, &cbAtt};

    vk::GraphicsPipelineCreateInfo pci{};
    pci.setStageCount(2);
    pci.setPStages(stages.data());
    pci.setPVertexInputState(&vi);
    pci.setPInputAssemblyState(&ia);
    pci.setPViewportState(&vp);
    pci.setPRasterizationState(&rast);
    pci.setPMultisampleState(&ms);
    pci.setPDepthStencilState(&ds);
    pci.setPColorBlendState(&cb);
    pci.setPDynamicState(&dyn);
    pci.setLayout(m_tonemapPipelineLayout);
    pci.setRenderPass(swapchainRenderPass);
    pci.setSubpass(0);

    auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
    dev.destroyShaderModule(vert);
    dev.destroyShaderModule(frag);
    if (res != vk::Result::eSuccess) {
        return false;
    }
    m_tonemapPipeline = pipe;
    return true;
}

bool RenderBackbone::createSelectionHighlightPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass) {
    vk::Device dev = context.getDevice();

    if (!m_selectionHighlightPipelineLayout) {
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eFragment, 0, sizeof(SelectionHighlightPush)};
        vk::PipelineLayoutCreateInfo li{};
        li.setSetLayoutCount(1);
        li.setPSetLayouts(&m_selectionHighlightSetLayout);
        li.setPushConstantRangeCount(1);
        li.setPPushConstantRanges(&pcRange);
        if (dev.createPipelineLayout(&li, nullptr, &m_selectionHighlightPipelineLayout) != vk::Result::eSuccess) {
            return false;
        }
    }

    vk::ShaderModule vert =
        loadComputeOrGraphicsShader(context, "src/shaders/tonemap.vert", "shaders/tonemap.vert.spv", false, true);
    vk::ShaderModule frag = loadComputeOrGraphicsShader(context, "src/shaders/selection_highlight.frag",
                                                        "shaders/selection_highlight.frag.spv", false, false);
    if (!vert || !frag) {
        if (vert)
            dev.destroyShaderModule(vert);
        if (frag)
            dev.destroyShaderModule(frag);
        return false;
    }

    std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
        vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vert, "main"},
        vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, frag, "main"},
    };
    vk::PipelineVertexInputStateCreateInfo vi{};
    vk::PipelineInputAssemblyStateCreateInfo ia{{}, vk::PrimitiveTopology::eTriangleList, VK_FALSE};
    vk::PipelineViewportStateCreateInfo vp{{}, 1, nullptr, 1, nullptr};
    std::array<vk::DynamicState, 2> dynStates = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
    vk::PipelineDynamicStateCreateInfo dyn{{}, static_cast<uint32_t>(dynStates.size()), dynStates.data()};

    vk::PipelineRasterizationStateCreateInfo rast{};
    rast.setPolygonMode(vk::PolygonMode::eFill);
    rast.setCullMode(vk::CullModeFlagBits::eNone);
    rast.setFrontFace(vk::FrontFace::eCounterClockwise);
    rast.setLineWidth(1.0f);

    vk::PipelineMultisampleStateCreateInfo ms{{}, vk::SampleCountFlagBits::e1};
    vk::PipelineDepthStencilStateCreateInfo ds{};
    ds.setDepthTestEnable(VK_FALSE);
    ds.setDepthWriteEnable(VK_FALSE);

    vk::PipelineColorBlendAttachmentState cbAtt{};
    cbAtt.setBlendEnable(VK_TRUE);
    cbAtt.setSrcColorBlendFactor(vk::BlendFactor::eSrcAlpha);
    cbAtt.setDstColorBlendFactor(vk::BlendFactor::eOneMinusSrcAlpha);
    cbAtt.setColorBlendOp(vk::BlendOp::eAdd);
    cbAtt.setSrcAlphaBlendFactor(vk::BlendFactor::eOne);
    cbAtt.setDstAlphaBlendFactor(vk::BlendFactor::eOneMinusSrcAlpha);
    cbAtt.setAlphaBlendOp(vk::BlendOp::eAdd);
    cbAtt.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
    vk::PipelineColorBlendStateCreateInfo cb{{}, VK_FALSE, vk::LogicOp::eCopy, 1, &cbAtt};

    vk::GraphicsPipelineCreateInfo pci{};
    pci.setStageCount(2);
    pci.setPStages(stages.data());
    pci.setPVertexInputState(&vi);
    pci.setPInputAssemblyState(&ia);
    pci.setPViewportState(&vp);
    pci.setPRasterizationState(&rast);
    pci.setPMultisampleState(&ms);
    pci.setPDepthStencilState(&ds);
    pci.setPColorBlendState(&cb);
    pci.setPDynamicState(&dyn);
    pci.setLayout(m_selectionHighlightPipelineLayout);
    pci.setRenderPass(swapchainRenderPass);
    pci.setSubpass(0);

    auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
    dev.destroyShaderModule(vert);
    dev.destroyShaderModule(frag);
    if (res != vk::Result::eSuccess) {
        return false;
    }
    m_selectionHighlightPipeline = pipe;
    return true;
}

bool RenderBackbone::createSharedPipelines(VulkanContext& context, vk::RenderPass swapchainRenderPass) {
    vk::Device dev = context.getDevice();

    // 1. G-Buffer Graphics Pipeline
    {
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eVertex, 0, 16};
        vk::PipelineLayoutCreateInfo li{};
        li.setSetLayoutCount(1);
        li.setPSetLayouts(&m_sceneSetLayout);
        li.setPushConstantRangeCount(1);
        li.setPPushConstantRanges(&pcRange);
        if (dev.createPipelineLayout(&li, nullptr, &m_gbufferPipelineLayout) != vk::Result::eSuccess) {
            return false;
        }

        vk::ShaderModule vert =
            loadComputeOrGraphicsShader(context, "src/shaders/gbuffer.vert", "shaders/gbuffer.vert.spv", false, true);
        vk::ShaderModule frag =
            loadComputeOrGraphicsShader(context, "src/shaders/gbuffer.frag", "shaders/gbuffer.frag.spv", false, false);
        if (!vert || !frag) {
            if (vert)
                dev.destroyShaderModule(vert);
            if (frag)
                dev.destroyShaderModule(frag);
            return false;
        }

        vk::VertexInputBindingDescription binding{0, sizeof(GpuVertex), vk::VertexInputRate::eVertex};
        std::array<vk::VertexInputAttributeDescription, 4> attribs = {
            vk::VertexInputAttributeDescription{0, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, posU)},
            vk::VertexInputAttributeDescription{1, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, normalV)},
            vk::VertexInputAttributeDescription{2, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, tangent)},
            vk::VertexInputAttributeDescription{3, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, colorPad)},
        };
        std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vert, "main"},
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, frag, "main"},
        };

        vk::PipelineVertexInputStateCreateInfo vi{
            {}, 1, &binding, static_cast<uint32_t>(attribs.size()), attribs.data()};
        vk::PipelineInputAssemblyStateCreateInfo ia{{}, vk::PrimitiveTopology::eTriangleList, VK_FALSE};
        vk::PipelineViewportStateCreateInfo vp{{}, 1, nullptr, 1, nullptr};
        std::array<vk::DynamicState, 2> dynStates = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        vk::PipelineDynamicStateCreateInfo dyn{{}, static_cast<uint32_t>(dynStates.size()), dynStates.data()};

        vk::PipelineRasterizationStateCreateInfo rast{};
        rast.setPolygonMode(vk::PolygonMode::eFill);
        rast.setCullMode(vk::CullModeFlagBits::eNone);
        rast.setFrontFace(vk::FrontFace::eCounterClockwise);
        rast.setLineWidth(1.0f);

        vk::PipelineMultisampleStateCreateInfo ms{{}, vk::SampleCountFlagBits::e1};
        vk::PipelineDepthStencilStateCreateInfo ds{};
        ds.setDepthTestEnable(VK_TRUE);
        ds.setDepthWriteEnable(VK_TRUE);
        ds.setDepthCompareOp(vk::CompareOp::eLessOrEqual);

        std::array<vk::PipelineColorBlendAttachmentState, 6> cbAtts{};
        for (auto& a : cbAtts) {
            a.setBlendEnable(VK_FALSE);
            a.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
        }
        vk::PipelineColorBlendStateCreateInfo cb{
            {}, VK_FALSE, vk::LogicOp::eCopy, static_cast<uint32_t>(cbAtts.size()), cbAtts.data()};

        vk::GraphicsPipelineCreateInfo pci{};
        pci.setStageCount(2);
        pci.setPStages(stages.data());
        pci.setPVertexInputState(&vi);
        pci.setPInputAssemblyState(&ia);
        pci.setPViewportState(&vp);
        pci.setPRasterizationState(&rast);
        pci.setPMultisampleState(&ms);
        pci.setPDepthStencilState(&ds);
        pci.setPColorBlendState(&cb);
        pci.setPDynamicState(&dyn);
        pci.setLayout(m_gbufferPipelineLayout);
        pci.setRenderPass(m_gbufferRenderPass);
        pci.setSubpass(0);

        auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
        dev.destroyShaderModule(vert);
        dev.destroyShaderModule(frag);
        if (res != vk::Result::eSuccess)
            return false;
        m_gbufferPipeline = pipe;
    }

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
        vk::ShaderModule mod = loadComputeOrGraphicsShader(context, glsl, spv, true, false);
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

    if (m_rtSupported) {
        if (!makeCompute({m_sceneSetLayout, m_rayPickSetLayout}, sizeof(RayPickPush),
                         "src/shaders/gi/selection_ray_pick.comp", "shaders/gi/selection_ray_pick.comp.spv",
                         m_rayPickPipelineLayout, m_rayPickPipeline)) {
            return false;
        }
    }

    if (!makeCompute({m_marqueeSetLayout}, sizeof(MarqueePush), "src/shaders/gi/selection_marquee.comp",
                     "shaders/gi/selection_marquee.comp.spv", m_marqueePipelineLayout, m_marqueePipeline) ||
        !makeCompute({m_selectionMaskTaauSetLayout}, sizeof(SelectionMaskTaauPush),
                     "src/shaders/gi/selection_mask_taau.comp", "shaders/gi/selection_mask_taau.comp.spv",
                     m_selectionMaskTaauPipelineLayout, m_selectionMaskTaauPipeline) ||
        !makeCompute({m_sceneSetLayout, m_denoiseSetLayout}, 0, "src/shaders/gi/lumen_denoise.comp",
                     "shaders/gi/lumen_denoise.comp.spv", m_denoisePipelineLayout, m_denoisePipeline) ||
        !makeCompute({m_sceneSetLayout, m_atrousSetLayout}, 16, "src/shaders/gi/lumen_atrous.comp",
                     "shaders/gi/lumen_atrous.comp.spv", m_atrousPipelineLayout, m_atrousPipeline)) {
        return false;
    }

    return createTonemapPipeline(context, swapchainRenderPass) &&
           createSelectionHighlightPipeline(context, swapchainRenderPass);
}

void RenderBackbone::destroySharedPipelines(vk::Device device) {
    if (!device)
        return;
    auto dp = [&](vk::Pipeline& p) {
        if (p) {
            device.destroyPipeline(p);
            p = vk::Pipeline();
        }
    };
    auto dpl = [&](vk::PipelineLayout& l) {
        if (l) {
            device.destroyPipelineLayout(l);
            l = vk::PipelineLayout();
        }
    };

    dp(m_gbufferPipeline);
    dpl(m_gbufferPipelineLayout);
    dp(m_denoisePipeline);
    dpl(m_denoisePipelineLayout);
    dp(m_atrousPipeline);
    dpl(m_atrousPipelineLayout);
    dp(m_tonemapPipeline);
    dpl(m_tonemapPipelineLayout);
    dp(m_selectionHighlightPipeline);
    dpl(m_selectionHighlightPipelineLayout);
    dp(m_selectionMaskTaauPipeline);
    dpl(m_selectionMaskTaauPipelineLayout);
    dp(m_marqueePipeline);
    dpl(m_marqueePipelineLayout);
    dp(m_rayPickPipeline);
    dpl(m_rayPickPipelineLayout);
}

void RenderBackbone::bindAtrousSurfaceCacheBuffers(vk::Device device, vk::Buffer cacheCells, vk::Buffer cacheTotal0,
                                                   vk::Buffer cacheTotal1) {
    if (!device || !cacheCells) {
        return;
    }
    const std::array<vk::Buffer, 2> totBufs = {cacheTotal0 ? cacheTotal0 : cacheCells,
                                               cacheTotal1 ? cacheTotal1 : cacheCells};
    vk::DescriptorBufferInfo bCells{cacheCells, 0, VK_WHOLE_SIZE};
    for (uint32_t p = 0; p < 2; ++p) {
        vk::DescriptorBufferInfo bTot{totBufs[p], 0, VK_WHOLE_SIZE};
        for (uint32_t pass = 0; pass < 4; ++pass) {
            std::array<vk::WriteDescriptorSet, 2> w = {
                vk::WriteDescriptorSet{m_atrousSets[p][pass], 11, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                       &bCells},
                vk::WriteDescriptorSet{m_atrousSets[p][pass], 12, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                       &bTot},
            };
            device.updateDescriptorSets(static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
        }
    }
}

void RenderBackbone::syncSelectionMaskTaauDepthView(vk::Device device, vk::ImageView depthView) {
    if (!device || !depthView || depthView == m_boundSelectionMaskTaauDepthView) {
        return;
    }
    vk::DescriptorImageInfo depthInfo{m_nearestSampler, depthView, vk::ImageLayout::eShaderReadOnlyOptimal};
    for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
        for (uint32_t p = 0; p < 2; ++p) {
            if (!m_selectionMaskTaauSets[f][p]) {
                continue;
            }
            vk::WriteDescriptorSet w{
                m_selectionMaskTaauSets[f][p], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler, &depthInfo};
            device.updateDescriptorSets(1, &w, 0, nullptr);
        }
    }
    m_boundSelectionMaskTaauDepthView = depthView;
}

void RenderBackbone::updateScreenDescriptorSets(vk::Device device) {
    auto imgInfo = [&](vk::ImageView v, vk::Sampler s, vk::ImageLayout l) { return vk::DescriptorImageInfo{s, v, l}; };

    for (uint32_t p = 0; p < 2; ++p) {
        const uint32_t prev = 1u - p;

        vk::DescriptorImageInfo g0 =
            imgInfo(m_gWorldPosDepth.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g1 =
            imgInfo(m_gNormalRough.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g2 =
            imgInfo(m_gAlbedoMetal.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g3 =
            imgInfo(m_gEmissiveMatId.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g4 =
            imgInfo(m_gMotionGeoNorm.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);

        {
            vk::DescriptorImageInfo rawDir =
                imgInfo(m_directEmissive.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo rawD =
                imgInfo(m_rawIndirectDiff.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo rawS =
                imgInfo(m_rawIndirectSpec.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo prevDir =
                imgInfo(m_accumDirect[prev].view, m_linearSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo prevD =
                imgInfo(m_accumDiff[prev].view, m_linearSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo prevS =
                imgInfo(m_accumSpec[prev].view, m_linearSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo prevG =
                imgInfo(m_historyGeo[prev].view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::DescriptorImageInfo dstDir = imgInfo(m_accumDirect[p].view, vk::Sampler(), vk::ImageLayout::eGeneral);
            vk::DescriptorImageInfo dstD = imgInfo(m_accumDiff[p].view, vk::Sampler(), vk::ImageLayout::eGeneral);
            vk::DescriptorImageInfo dstS = imgInfo(m_accumSpec[p].view, vk::Sampler(), vk::ImageLayout::eGeneral);
            vk::DescriptorImageInfo dstG = imgInfo(m_historyGeo[p].view, vk::Sampler(), vk::ImageLayout::eGeneral);

            std::array<vk::WriteDescriptorSet, 14> wd = {
                vk::WriteDescriptorSet{m_denoiseSets[p], 0, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g0},
                vk::WriteDescriptorSet{m_denoiseSets[p], 1, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g3},
                vk::WriteDescriptorSet{m_denoiseSets[p], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler, &g4},
                vk::WriteDescriptorSet{m_denoiseSets[p], 3, 0, 1, vk::DescriptorType::eCombinedImageSampler, &rawD},
                vk::WriteDescriptorSet{m_denoiseSets[p], 4, 0, 1, vk::DescriptorType::eCombinedImageSampler, &rawS},
                vk::WriteDescriptorSet{m_denoiseSets[p], 5, 0, 1, vk::DescriptorType::eCombinedImageSampler, &prevD},
                vk::WriteDescriptorSet{m_denoiseSets[p], 6, 0, 1, vk::DescriptorType::eCombinedImageSampler, &prevS},
                vk::WriteDescriptorSet{m_denoiseSets[p], 7, 0, 1, vk::DescriptorType::eCombinedImageSampler, &prevG},
                vk::WriteDescriptorSet{m_denoiseSets[p], 8, 0, 1, vk::DescriptorType::eStorageImage, &dstD},
                vk::WriteDescriptorSet{m_denoiseSets[p], 9, 0, 1, vk::DescriptorType::eStorageImage, &dstS},
                vk::WriteDescriptorSet{m_denoiseSets[p], 10, 0, 1, vk::DescriptorType::eStorageImage, &dstG},
                vk::WriteDescriptorSet{m_denoiseSets[p], 11, 0, 1, vk::DescriptorType::eCombinedImageSampler, &rawDir},
                vk::WriteDescriptorSet{m_denoiseSets[p], 12, 0, 1, vk::DescriptorType::eCombinedImageSampler, &prevDir},
                vk::WriteDescriptorSet{m_denoiseSets[p], 13, 0, 1, vk::DescriptorType::eStorageImage, &dstDir},
            };
            device.updateDescriptorSets(static_cast<uint32_t>(wd.size()), wd.data(), 0, nullptr);
        }

        {
            vk::DescriptorImageInfo finalHdr = imgInfo(m_hdrDisplay[p].view, vk::Sampler(), vk::ImageLayout::eGeneral);

            const std::array<vk::ImageView, 4> srcDirV = {m_accumDirect[p].view, m_atrousDirect[0].view,
                                                          m_atrousDirect[1].view, m_atrousDirect[0].view};
            const std::array<vk::ImageView, 4> srcDiffV = {m_accumDiff[p].view, m_atrousDiff[0].view,
                                                           m_atrousDiff[1].view, m_atrousDiff[0].view};
            const std::array<vk::ImageView, 4> srcSpecV = {m_accumSpec[p].view, m_atrousSpec[0].view,
                                                           m_atrousSpec[1].view, m_atrousSpec[0].view};
            const std::array<vk::ImageView, 4> dstDirV = {m_atrousDirect[0].view, m_atrousDirect[1].view,
                                                          m_atrousDirect[0].view, m_atrousDirect[1].view};
            const std::array<vk::ImageView, 4> dstDiffV = {m_atrousDiff[0].view, m_atrousDiff[1].view,
                                                           m_atrousDiff[0].view, m_atrousDiff[1].view};
            const std::array<vk::ImageView, 4> dstSpecV = {m_atrousSpec[0].view, m_atrousSpec[1].view,
                                                           m_atrousSpec[0].view, m_atrousSpec[1].view};

            for (uint32_t pass = 0; pass < 4; ++pass) {
                vk::DescriptorImageInfo sDir =
                    imgInfo(srcDirV[pass], m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
                vk::DescriptorImageInfo sD =
                    imgInfo(srcDiffV[pass], m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
                vk::DescriptorImageInfo sS =
                    imgInfo(srcSpecV[pass], m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
                vk::DescriptorImageInfo dDir = imgInfo(dstDirV[pass], vk::Sampler(), vk::ImageLayout::eGeneral);
                vk::DescriptorImageInfo dD = imgInfo(dstDiffV[pass], vk::Sampler(), vk::ImageLayout::eGeneral);
                vk::DescriptorImageInfo dS = imgInfo(dstSpecV[pass], vk::Sampler(), vk::ImageLayout::eGeneral);

                std::array<vk::WriteDescriptorSet, 12> wa = {
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 0, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &g0},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 1, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &g1},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &g2},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 3, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &g3},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 4, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &g4},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 5, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &sDir},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 6, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &sD},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 7, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                           &sS},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 8, 0, 1, vk::DescriptorType::eStorageImage, &dD},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 9, 0, 1, vk::DescriptorType::eStorageImage, &dS},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 10, 0, 1, vk::DescriptorType::eStorageImage,
                                           &finalHdr},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 13, 0, 1, vk::DescriptorType::eStorageImage, &dDir},
                };
                device.updateDescriptorSets(static_cast<uint32_t>(wa.size()), wa.data(), 0, nullptr);
            }
        }

        {
            vk::DescriptorImageInfo hdrIn =
                imgInfo(m_hdrDisplay[p].view, m_linearSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
            vk::WriteDescriptorSet wt{m_tonemapSets[p], 0, 0, 1, vk::DescriptorType::eCombinedImageSampler, &hdrIn};
            device.updateDescriptorSets(1, &wt, 0, nullptr);
        }
    }

    updateSelectionMaskDescriptors(device);
    updateMarqueeDescriptors(device);
    updateRayPickResultDescriptors(device);
}

void RenderBackbone::updateSelectionMaskDescriptors(vk::Device device) {
    if (!device || !m_gObjectId.valid() || !m_gDepth.valid() || !m_gMotionGeoNorm.valid() ||
        !m_selectionMaskResolved[0].valid() || !m_selectionMaskResolved[1].valid()) {
        return;
    }
    const vk::ImageView depthView = activeDepthView(m_lastRenderedMode);
    vk::DescriptorImageInfo objIdInfo{m_nearestSampler, m_gObjectId.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorImageInfo depthInfo{m_nearestSampler, depthView, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorImageInfo motionInfo{m_nearestSampler, m_gMotionGeoNorm.view,
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
    for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
        if (!m_selectionMaskBuffers[f].isInitialized()) {
            continue;
        }
        vk::DescriptorBufferInfo maskBuf{m_selectionMaskBuffers[f].getBuffer(), 0, VK_WHOLE_SIZE};
        for (uint32_t p = 0; p < 2; ++p) {
            const uint32_t prev = 1u - p;
            vk::DescriptorImageInfo resolvedReadInfo{m_linearSampler, m_selectionMaskResolved[p].view,
                                                     vk::ImageLayout::eShaderReadOnlyOptimal};
            vk::DescriptorImageInfo prevMaskInfo{m_linearSampler, m_selectionMaskResolved[prev].view,
                                                 vk::ImageLayout::eShaderReadOnlyOptimal};
            vk::DescriptorImageInfo currMaskWriteInfo{vk::Sampler(), m_selectionMaskResolved[p].view,
                                                      vk::ImageLayout::eGeneral};
            if (m_selectionHighlightSets[f][p]) {
                std::array<vk::WriteDescriptorSet, 3> wh = {
                    vk::WriteDescriptorSet{m_selectionHighlightSets[f][p], 0, 0, 1,
                                           vk::DescriptorType::eCombinedImageSampler, &objIdInfo},
                    vk::WriteDescriptorSet{m_selectionHighlightSets[f][p], 1, 0, 1, vk::DescriptorType::eStorageBuffer,
                                           nullptr, &maskBuf},
                    vk::WriteDescriptorSet{m_selectionHighlightSets[f][p], 2, 0, 1,
                                           vk::DescriptorType::eCombinedImageSampler, &resolvedReadInfo},
                };
                device.updateDescriptorSets(static_cast<uint32_t>(wh.size()), wh.data(), 0, nullptr);
            }
            if (m_selectionMaskTaauSets[f][p]) {
                std::array<vk::WriteDescriptorSet, 6> wt = {
                    vk::WriteDescriptorSet{m_selectionMaskTaauSets[f][p], 0, 0, 1,
                                           vk::DescriptorType::eCombinedImageSampler, &objIdInfo},
                    vk::WriteDescriptorSet{m_selectionMaskTaauSets[f][p], 1, 0, 1, vk::DescriptorType::eStorageBuffer,
                                           nullptr, &maskBuf},
                    vk::WriteDescriptorSet{m_selectionMaskTaauSets[f][p], 2, 0, 1,
                                           vk::DescriptorType::eCombinedImageSampler, &depthInfo},
                    vk::WriteDescriptorSet{m_selectionMaskTaauSets[f][p], 3, 0, 1,
                                           vk::DescriptorType::eCombinedImageSampler, &motionInfo},
                    vk::WriteDescriptorSet{m_selectionMaskTaauSets[f][p], 4, 0, 1,
                                           vk::DescriptorType::eCombinedImageSampler, &prevMaskInfo},
                    vk::WriteDescriptorSet{m_selectionMaskTaauSets[f][p], 5, 0, 1, vk::DescriptorType::eStorageImage,
                                           &currMaskWriteInfo},
                };
                device.updateDescriptorSets(static_cast<uint32_t>(wt.size()), wt.data(), 0, nullptr);
            }
        }
    }
    m_boundSelectionMaskTaauDepthView = depthView;
}

void RenderBackbone::updateMarqueeDescriptors(vk::Device device) {
    if (!device || !m_gObjectId.valid()) {
        return;
    }
    vk::DescriptorImageInfo objIdInfo{m_nearestSampler, m_gObjectId.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
        if (!m_marqueeSets[f] || !m_marqueeGpuBitset[f].isInitialized()) {
            continue;
        }
        vk::DescriptorBufferInfo bitBuf{m_marqueeGpuBitset[f].getBuffer(), 0, VK_WHOLE_SIZE};
        std::array<vk::WriteDescriptorSet, 2> w = {
            vk::WriteDescriptorSet{m_marqueeSets[f], 0, 0, 1, vk::DescriptorType::eCombinedImageSampler, &objIdInfo},
            vk::WriteDescriptorSet{m_marqueeSets[f], 1, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &bitBuf},
        };
        device.updateDescriptorSets(static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
    }
}

void RenderBackbone::updateRayPickResultDescriptors(vk::Device device) {
    if (!device || !m_rtSupported) {
        return;
    }
    for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
        if (!m_rayPickSets[f] || !m_rayPickGpuResult[f].isInitialized()) {
            continue;
        }
        vk::DescriptorBufferInfo resBuf{m_rayPickGpuResult[f].getBuffer(), 0, VK_WHOLE_SIZE};
        vk::WriteDescriptorSet w{m_rayPickSets[f], 1, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr, &resBuf};
        device.updateDescriptorSets(1, &w, 0, nullptr);
    }
}

void RenderBackbone::updateSceneDescriptors(VulkanContext& context, const SceneGpuBridge& bridge,
                                            bool forceUpdateBindless) {
    if (!m_initialized || !bridge.isInitialized() || context.isDeviceLost()) {
        return;
    }

    vk::Device dev = context.getDevice();
    const bool usePartiallyBound = context.supportsDescriptorBindingPartiallyBound();
    const uint32_t currentTexCount =
        std::min(static_cast<uint32_t>(bridge.getTextureManager().getTextureCount()), m_maxBindlessTextures);
    const uint32_t targetWriteCount =
        usePartiallyBound ? std::min(std::max(currentTexCount, m_lastWrittenBindlessCount), m_maxBindlessTextures)
                          : m_maxBindlessTextures;
    const bool needBindlessWrite =
        forceUpdateBindless || (m_lastWrittenBindlessCount == 0u) || (currentTexCount != m_lastWrittenBindlessCount);

    std::vector<vk::DescriptorImageInfo> texInfos;
    if (needBindlessWrite) {
        texInfos =
            bridge.getTextureManager().getDescriptorImageInfos(std::max(targetWriteCount, 1u), m_maxBindlessTextures);
        m_lastWrittenBindlessCount = currentTexCount;
    }

    vk::DescriptorBufferInfo matBuf{bridge.getMaterialBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo lightBuf{bridge.getLightBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo instBuf{bridge.getInstanceBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo subBuf{bridge.getSubMeshRefBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo udimBuf{bridge.getUdimTableBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo cdfHdrBuf{bridge.getEnvCdfHeaderBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo cdfMargBuf{bridge.getEnvMarginalCdfBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo cdfCondBuf{bridge.getEnvCondCdfBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo cdfPdfBuf{bridge.getEnvPdfTableBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo emTriBuf{bridge.getEmissiveTriBuffer(), 0, VK_WHOLE_SIZE};
    vk::DescriptorBufferInfo emAliasBuf{bridge.getEmissiveAliasBuffer(), 0, VK_WHOLE_SIZE};

    for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
        vk::DescriptorBufferInfo uboBuf{m_frameUBOs[f].getBuffer(), 0, sizeof(GpuFrameUniforms)};
        std::vector<vk::WriteDescriptorSet> writes;
        writes.reserve(13u);
        writes.emplace_back(m_sceneSets[f], 0u, 0u, 1u, vk::DescriptorType::eUniformBuffer, nullptr, &uboBuf);
        writes.emplace_back(m_sceneSets[f], 1u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &matBuf);
        writes.emplace_back(m_sceneSets[f], 2u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &lightBuf);
        writes.emplace_back(m_sceneSets[f], 3u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &instBuf);
        writes.emplace_back(m_sceneSets[f], 4u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &subBuf);
        if (needBindlessWrite && !texInfos.empty()) {
            writes.emplace_back(m_sceneSets[f], 5u, 0u, static_cast<uint32_t>(texInfos.size()),
                                vk::DescriptorType::eCombinedImageSampler, texInfos.data());
        }
        writes.emplace_back(m_sceneSets[f], 6u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &udimBuf);
        writes.emplace_back(m_sceneSets[f], 7u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &cdfHdrBuf);
        writes.emplace_back(m_sceneSets[f], 8u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &cdfMargBuf);
        writes.emplace_back(m_sceneSets[f], 9u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &cdfCondBuf);
        writes.emplace_back(m_sceneSets[f], 10u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &cdfPdfBuf);
        writes.emplace_back(m_sceneSets[f], 11u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &emTriBuf);
        writes.emplace_back(m_sceneSets[f], 12u, 0u, 1u, vk::DescriptorType::eStorageBuffer, nullptr, &emAliasBuf);
        dev.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }

    if (m_rtSupported && bridge.getAccelStructures().hasValidTLAS()) {
        vk::AccelerationStructureKHR tlas = bridge.getAccelStructures().getTLAS();
        vk::WriteDescriptorSetAccelerationStructureKHR asWrite{};
        asWrite.setAccelerationStructureCount(1);
        asWrite.setPAccelerationStructures(&tlas);

        for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
            if (!m_rayPickSets[f]) {
                continue;
            }
            vk::WriteDescriptorSet wRayPick{};
            wRayPick.setDstSet(m_rayPickSets[f]);
            wRayPick.setDstBinding(0);
            wRayPick.setDescriptorCount(1);
            wRayPick.setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR);
            wRayPick.setPNext(&asWrite);
            dev.updateDescriptorSets(1, &wRayPick, 0, nullptr);
        }
    }
}

void RenderBackbone::uploadFrameUniforms(VulkanContext& context, uint32_t slot, const GpuFrameUniforms& ubo) {
    m_frameUBOs[slot % kMaxFramesInFlight].setData(context, &ubo, sizeof(GpuFrameUniforms));
}

void RenderBackbone::recordRasterGBufferPass(vk::CommandBuffer cmd, VulkanContext& context, uint32_t slot,
                                             SceneGpuBridge& bridge, const glm::mat4& unjitteredViewProj,
                                             GpuProfiler* profiler, bool asyncCullExecuted) {
    auto beginScope = [&](std::string_view name) {
        if (profiler)
            profiler->beginScope(cmd, slot, name);
    };
    auto endScope = [&](std::string_view name) {
        if (profiler)
            profiler->endScope(cmd, slot, name);
    };

    const auto& prototypes = bridge.getPrototypes();
    const auto& draws = bridge.getDrawCommands();
    const bool liveMtlx = bridge.isMaterialXLiveShadersEnabled();

    const bool useIndirectDraw = m_gpuCullingEnabled && !m_multithreadedRecording && m_cullDataUploaded &&
                                 context.supportsDrawIndirectCount() && context.supportsDrawIndirectFirstInstance() &&
                                 m_frustumCuller.isInitialized() && bridge.hasMergedGeometry() &&
                                 m_frustumCuller.getInstanceCount() > 0u;

    const auto frustumPlanes = GpuFrustumCuller::extractFrustumPlanes(unjitteredViewProj);

    std::vector<PreparedDrawItem> mtlxDirectDraws;
    if (useIndirectDraw && liveMtlx) {
        for (const auto& dc : draws) {
            if (dc.prototypeId >= prototypes.size() || !prototypes[dc.prototypeId].valid) {
                continue;
            }
            if (!bridge.hasLiveMaterialXShader(dc.materialIndex)) {
                continue;
            }
            if (dc.hasValidBounds && !dc.isSkinned &&
                !GpuFrustumCuller::isAabbVisible(frustumPlanes, dc.worldBoundsMin, dc.worldBoundsMax)) {
                continue;
            }
            vk::Pipeline p = bridge.getMaterialGBufferPipeline(context, dc.materialIndex, m_gbufferRenderPass,
                                                               m_gbufferPipelineLayout);
            mtlxDirectDraws.push_back(PreparedDrawItem{dc, p ? p : m_gbufferPipeline});
        }
    }

    if (useIndirectDraw) {
        if (!asyncCullExecuted) {
            beginScope("Culling");
            m_frustumCuller.recordCull(cmd, unjitteredViewProj, /*enableCulling=*/true, slot);
            endScope("Culling");
        }

        vk::BufferCopy countCopy{0u, 0u, sizeof(uint32_t)};
        cmd.copyBuffer(m_frustumCuller.getDrawCountBuffer(slot), m_cullCountReadback[slot].getBuffer(), 1u, &countCopy);

        m_cullSlotTotal[slot] = static_cast<uint32_t>(draws.size());
        m_cullSlotExtraVisible[slot] = static_cast<uint32_t>(mtlxDirectDraws.size());
        m_cullSlotRecorded[slot] = true;

        if (m_lastCullStats.totalInstances != m_cullSlotTotal[slot] && m_frameCounter == 0u) {
            uint32_t estVis = 0u;
            for (const auto& dc : draws) {
                if (!dc.hasValidBounds || dc.isSkinned ||
                    GpuFrustumCuller::isAabbVisible(frustumPlanes, dc.worldBoundsMin, dc.worldBoundsMax)) {
                    ++estVis;
                }
            }
            m_lastCullStats.totalInstances = static_cast<uint32_t>(draws.size());
            m_lastCullStats.visibleInstances = estVis;
            m_lastCullStats.culledInstances = m_lastCullStats.totalInstances - estVis;
        }
    }

    beginScope("GBuffer");

    std::array<vk::ClearValue, 7> clears{};
    for (uint32_t i = 0; i < 5; ++i) {
        clears[i].color = vk::ClearColorValue(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f});
    }
    clears[5].color = vk::ClearColorValue(std::array<uint32_t, 4>{0u, 0u, 0u, 0u});
    clears[6].depthStencil = vk::ClearDepthStencilValue{1.0f, 0u};

    vk::RenderPassBeginInfo rpbi{};
    rpbi.setRenderPass(m_gbufferRenderPass);
    rpbi.setFramebuffer(m_gbufferFramebuffer);
    rpbi.setRenderArea(vk::Rect2D{{0, 0}, m_renderExtent});
    rpbi.setClearValueCount(static_cast<uint32_t>(clears.size()));
    rpbi.setPClearValues(clears.data());

    if (m_multithreadedRecording && m_threadedRecorder.isInitialized() && !draws.empty()) {
        std::vector<PreparedDrawItem> prepared;
        prepared.reserve(draws.size());
        for (const auto& dc : draws) {
            if (dc.prototypeId >= prototypes.size() || !prototypes[dc.prototypeId].valid) {
                continue;
            }
            if (m_gpuCullingEnabled && dc.hasValidBounds && !dc.isSkinned &&
                !GpuFrustumCuller::isAabbVisible(frustumPlanes, dc.worldBoundsMin, dc.worldBoundsMax)) {
                continue;
            }
            vk::Pipeline pipe = m_gbufferPipeline;
            if (liveMtlx) {
                if (vk::Pipeline custom = bridge.getMaterialGBufferPipeline(
                        context, dc.materialIndex, m_gbufferRenderPass, m_gbufferPipelineLayout)) {
                    pipe = custom;
                }
            }
            prepared.push_back(PreparedDrawItem{dc, pipe});
        }

        m_lastCullStats.totalInstances = static_cast<uint32_t>(draws.size());
        m_lastCullStats.visibleInstances = static_cast<uint32_t>(prepared.size());
        m_lastCullStats.culledInstances = m_lastCullStats.totalInstances - m_lastCullStats.visibleInstances;

        if (!prepared.empty()) {
            const uint32_t totalItems = static_cast<uint32_t>(prepared.size());
            const uint32_t batchCount = std::min(totalItems, m_threadedRecorder.getWorkerCount() * 2u);
            const uint32_t basePerBatch = totalItems / batchCount;
            const uint32_t remPerBatch = totalItems % batchCount;

            vk::CommandBufferInheritanceInfo inherit{};
            inherit.setRenderPass(m_gbufferRenderPass);
            inherit.setSubpass(0u);
            inherit.setFramebuffer(m_gbufferFramebuffer);

            const vk::Viewport vp{
                0.0f, 0.0f, static_cast<float>(m_renderExtent.width), static_cast<float>(m_renderExtent.height),
                0.0f, 1.0f};
            const vk::Rect2D scissor{{0, 0}, m_renderExtent};
            const vk::DescriptorSet sceneSet = m_sceneSets[slot];

            std::vector<vk::CommandBuffer> secondaries = m_threadedRecorder.recordParallel(
                slot, inherit, batchCount, [&](vk::CommandBuffer secCmd, uint32_t batchIdx, uint32_t /*workerIdx*/) {
                    const uint32_t start = batchIdx * basePerBatch + std::min(batchIdx, remPerBatch);
                    const uint32_t count = basePerBatch + (batchIdx < remPerBatch ? 1u : 0u);
                    if (count == 0u) {
                        return;
                    }
                    secCmd.setViewport(0, 1, &vp);
                    secCmd.setScissor(0, 1, &scissor);
                    secCmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, m_gbufferPipelineLayout, 0, 1,
                                              &sceneSet, 0, nullptr);
                    if (bridge.hasMergedGeometry()) {
                        vk::Buffer mergedVb[] = {bridge.getMergedVertexBuffer()};
                        vk::DeviceSize zeroOff[] = {0};
                        secCmd.bindVertexBuffers(0, 1, mergedVb, zeroOff);
                        secCmd.bindIndexBuffer(bridge.getMergedIndexBuffer(), 0, vk::IndexType::eUint32);

                        vk::Pipeline boundPipe;
                        for (uint32_t idx = start; idx < start + count; ++idx) {
                            const auto& item = prepared[idx];
                            if (item.pipeline != boundPipe) {
                                secCmd.bindPipeline(vk::PipelineBindPoint::eGraphics, item.pipeline);
                                boundPipe = item.pipeline;
                            }
                            const auto& proto = prototypes[item.cmd.prototypeId];
                            const std::array<uint32_t, 4> pc = {item.cmd.instanceId, item.cmd.materialIndex, 0u,
                                                                item.cmd.indexOffset / 3u};
                            secCmd.pushConstants(m_gbufferPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0,
                                                 sizeof(pc), pc.data());
                            secCmd.drawIndexed(item.cmd.indexCount, 1, proto.mergedIndexOffset + item.cmd.indexOffset,
                                               static_cast<int32_t>(proto.mergedVertexOffset), 0);
                        }
                    }
                });

            cmd.beginRenderPass(rpbi, vk::SubpassContents::eSecondaryCommandBuffers);
            if (!secondaries.empty()) {
                cmd.executeCommands(secondaries);
            }
            cmd.endRenderPass();
        } else {
            cmd.beginRenderPass(rpbi, vk::SubpassContents::eInline);
            cmd.endRenderPass();
        }
    } else {
        cmd.beginRenderPass(rpbi, vk::SubpassContents::eInline);

        vk::Viewport vp{0.0f, 0.0f, static_cast<float>(m_renderExtent.width), static_cast<float>(m_renderExtent.height),
                        0.0f, 1.0f};
        vk::Rect2D scissor{{0, 0}, m_renderExtent};
        cmd.setViewport(0, 1, &vp);
        cmd.setScissor(0, 1, &scissor);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, m_gbufferPipelineLayout, 0, 1, &m_sceneSets[slot], 0,
                               nullptr);

        if (useIndirectDraw) {
            cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, m_gbufferPipeline);
            vk::Buffer mergedVb[] = {bridge.getMergedVertexBuffer()};
            vk::DeviceSize zeroOff[] = {0};
            cmd.bindVertexBuffers(0, 1, mergedVb, zeroOff);
            cmd.bindIndexBuffer(bridge.getMergedIndexBuffer(), 0, vk::IndexType::eUint32);

            const std::array<uint32_t, 4> indirectPc = {0u, 0u, 1u, 0u};
            cmd.pushConstants(m_gbufferPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0, sizeof(indirectPc),
                              indirectPc.data());
            cmd.drawIndexedIndirectCount(m_frustumCuller.getIndirectBuffer(slot), 0u,
                                         m_frustumCuller.getDrawCountBuffer(slot), 0u,
                                         m_frustumCuller.getMaxDrawCount(), sizeof(VkDrawIndexedIndirectCommand));

            if (!mtlxDirectDraws.empty()) {
                vk::Pipeline boundPipe = m_gbufferPipeline;
                for (const auto& item : mtlxDirectDraws) {
                    if (item.pipeline != boundPipe) {
                        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, item.pipeline);
                        boundPipe = item.pipeline;
                    }
                    const auto& proto = prototypes[item.cmd.prototypeId];
                    const std::array<uint32_t, 4> pc = {item.cmd.instanceId, item.cmd.materialIndex, 0u,
                                                        item.cmd.indexOffset / 3u};
                    cmd.pushConstants(m_gbufferPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0, sizeof(pc),
                                      pc.data());
                    cmd.drawIndexed(item.cmd.indexCount, 1, proto.mergedIndexOffset + item.cmd.indexOffset,
                                    static_cast<int32_t>(proto.mergedVertexOffset), 0);
                }
            }
        } else {
            uint32_t drawnCount = 0u;
            if (bridge.hasMergedGeometry()) {
                vk::Buffer mergedVb[] = {bridge.getMergedVertexBuffer()};
                vk::DeviceSize zeroOff[] = {0};
                cmd.bindVertexBuffers(0, 1, mergedVb, zeroOff);
                cmd.bindIndexBuffer(bridge.getMergedIndexBuffer(), 0, vk::IndexType::eUint32);

                vk::Pipeline boundPipe;
                for (const auto& dc : draws) {
                    if (dc.prototypeId >= prototypes.size() || !prototypes[dc.prototypeId].valid) {
                        continue;
                    }
                    vk::Pipeline targetPipe = m_gbufferPipeline;
                    if (liveMtlx) {
                        if (vk::Pipeline custom = bridge.getMaterialGBufferPipeline(
                                context, dc.materialIndex, m_gbufferRenderPass, m_gbufferPipelineLayout)) {
                            targetPipe = custom;
                        }
                    }
                    if (targetPipe != boundPipe) {
                        cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, targetPipe);
                        boundPipe = targetPipe;
                    }
                    const auto& proto = prototypes[dc.prototypeId];
                    const std::array<uint32_t, 4> pc = {dc.instanceId, dc.materialIndex, 0u, dc.indexOffset / 3u};
                    cmd.pushConstants(m_gbufferPipelineLayout, vk::ShaderStageFlagBits::eVertex, 0, sizeof(pc),
                                      pc.data());
                    cmd.drawIndexed(dc.indexCount, 1, proto.mergedIndexOffset + dc.indexOffset,
                                    static_cast<int32_t>(proto.mergedVertexOffset), 0);
                    ++drawnCount;
                }
            }
            m_lastCullStats.totalInstances = static_cast<uint32_t>(draws.size());
            m_lastCullStats.visibleInstances = drawnCount;
            m_lastCullStats.culledInstances = 0u;
        }
        cmd.endRenderPass();
    }

    m_gbufferLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
    endScope("GBuffer");
}

void RenderBackbone::recordDenoiseAndAtrousPasses(vk::CommandBuffer cmd, uint32_t slot, uint32_t parity,
                                                  const LumenGISettings& /*settings*/, GpuProfiler* profiler) {
    const uint32_t p = parity & 1u;
    const uint32_t prev = 1u - p;

    if (profiler)
        profiler->beginScope(cmd, slot, "Denoise");

    // Ensure previous parity's accumulators are in eShaderReadOnlyOptimal (critical after PathTracer switch!)
    if (m_accumLayout[prev] != vk::ImageLayout::eShaderReadOnlyOptimal) {
        transitionAccumImages(cmd, prev, vk::ImageLayout::eShaderReadOnlyOptimal, /*preserveContents=*/true,
                              vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader);
    }

    // Pass 5a: Temporal Reprojection & Accumulation (Direct + Diff + Spec)
    transitionAccumImages(cmd, p, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                          vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader);
    cmdImageBarrier(cmd, m_historyGeo[p].image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                    vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eShaderRead, vk::AccessFlagBits::eShaderWrite);

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_denoisePipeline);
    std::array<vk::DescriptorSet, 2> denoiseSets = {m_sceneSets[slot], m_denoiseSets[p]};
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_denoisePipelineLayout, 0, 2, denoiseSets.data(), 0,
                           nullptr);
    cmd.dispatch(divUp(m_renderExtent.width, 8u), divUp(m_renderExtent.height, 8u), 1u);

    transitionAccumImages(cmd, p, vk::ImageLayout::eShaderReadOnlyOptimal, /*preserveContents=*/true,
                          vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader);
    cmdImageBarrier(cmd, m_historyGeo[p].image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);

    // Pass 5b: 4-Pass Edge-Stopping À-Trous Spatial Filter (steps 1,2,4,8) + Final Linear HDR Compose
    transitionHdrDisplay(cmd, p, vk::ImageLayout::eGeneral, /*preserveContents=*/false,
                         vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                         vk::PipelineStageFlagBits::eComputeShader);

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_atrousPipeline);
    const std::array<int32_t, 4> stepSizes = {1, 2, 4, 8};

    auto makeColorBarrier = [](vk::Image image, vk::ImageLayout oldLayout, vk::ImageLayout newLayout,
                               vk::AccessFlags srcAccess, vk::AccessFlags dstAccess) {
        vk::ImageMemoryBarrier b{};
        b.setOldLayout(oldLayout);
        b.setNewLayout(newLayout);
        b.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
        b.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
        b.setImage(image);
        b.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
        b.setSrcAccessMask(srcAccess);
        b.setDstAccessMask(dstAccess);
        return b;
    };

    for (uint32_t pass = 0; pass < 4; ++pass) {
        const uint32_t dstIdx = pass & 1u;
        const bool isFinalPass = (pass == 3u);

        const std::array<vk::ImageMemoryBarrier, 4> preBarriers = {
            makeColorBarrier(m_atrousDirect[dstIdx].image, vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::ImageLayout::eGeneral, vk::AccessFlagBits::eShaderRead,
                             vk::AccessFlagBits::eShaderWrite),
            makeColorBarrier(m_atrousDiff[dstIdx].image, vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::ImageLayout::eGeneral, vk::AccessFlagBits::eShaderRead,
                             vk::AccessFlagBits::eShaderWrite),
            makeColorBarrier(m_atrousSpec[dstIdx].image, vk::ImageLayout::eShaderReadOnlyOptimal,
                             vk::ImageLayout::eGeneral, vk::AccessFlagBits::eShaderRead,
                             vk::AccessFlagBits::eShaderWrite),
            makeColorBarrier(m_hdrDisplay[p].image, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral,
                             vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderWrite),
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader, {}, 0,
                            nullptr, 0, nullptr, (pass > 0u) ? 4u : 3u, preBarriers.data());

        std::array<vk::DescriptorSet, 2> sets = {m_sceneSets[slot], m_atrousSets[p][pass]};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_atrousPipelineLayout, 0, 2, sets.data(), 0, nullptr);
        const std::array<int32_t, 4> pc = {stepSizes[pass], isFinalPass ? 1 : 0, 0, 0};
        cmd.pushConstants(m_atrousPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), pc.data());
        cmd.dispatch(divUp(m_renderExtent.width, 8u), divUp(m_renderExtent.height, 8u), 1u);

        const std::array<vk::ImageMemoryBarrier, 3> postBarriers = {
            makeColorBarrier(m_atrousDirect[dstIdx].image, vk::ImageLayout::eGeneral,
                             vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits::eShaderWrite,
                             vk::AccessFlagBits::eShaderRead),
            makeColorBarrier(m_atrousDiff[dstIdx].image, vk::ImageLayout::eGeneral,
                             vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits::eShaderWrite,
                             vk::AccessFlagBits::eShaderRead),
            makeColorBarrier(m_atrousSpec[dstIdx].image, vk::ImageLayout::eGeneral,
                             vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits::eShaderWrite,
                             vk::AccessFlagBits::eShaderRead),
        };
        cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader, {}, 0,
                            nullptr, 0, nullptr, static_cast<uint32_t>(postBarriers.size()), postBarriers.data());
    }

    if (profiler)
        profiler->endScope(cmd, slot, "Denoise");
}

void RenderBackbone::recordPostLightingPasses(vk::CommandBuffer cmd, VulkanContext& context, uint32_t slot,
                                              uint32_t parity, SceneGpuBridge& bridge, const GpuFrameUniforms& ubo,
                                              const GpuFrameUniforms& frameUniforms, const LumenGISettings& settings,
                                              bool sceneDynamic, bool lightsChangedNow, bool resetHistory,
                                              bool hdrAlreadyReadOnly, GpuProfiler* profiler) {
    const uint32_t p = parity & 1u;
    const vk::ImageView depthView = activeDepthView(settings.renderMode);

    auto beginScope = [&](std::string_view name) {
        if (profiler)
            profiler->beginScope(cmd, slot, name);
    };
    auto endScope = [&](std::string_view name) {
        if (profiler)
            profiler->endScope(cmd, slot, name);
    };

    // Pass 5c: Depth-Aware Volumetric 3D Raymarching (routed via activeDepthView!)
    m_lastFrameHadVolumetrics = false;
    if (m_volumetricsEnabled && bridge.hasActiveVolumes() && settings.debugView == DebugView::Final &&
        !hdrAlreadyReadOnly) {
        beginScope("Volumetrics");
        cmdComputeMemoryBarrier(cmd);
        const glm::mat4 invViewProj = ubo.invView * ubo.invProj;
        bridge.recordVolumetrics(cmd, m_hdrDisplay[p].view, depthView, invViewProj, glm::vec3(ubo.cameraPosTime),
                                 m_renderExtent.width, m_renderExtent.height, m_frameCounter);
        m_lastFrameHadVolumetrics = true;
        endScope("Volumetrics");
    }

    transitionHdrDisplay(cmd, p, vk::ImageLayout::eShaderReadOnlyOptimal, /*preserveContents=*/true,
                         vk::PipelineStageFlagBits::eComputeShader,
                         vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader);

    // Pass 5d: Temporal Super-Resolution Upscaling + RCAS (preserving #6 < 720p floor & activeDepthView!)
    if (isUpscalerActive()) {
        beginScope("Upscale");
        if (settings.debugView != m_lastDebugView) {
            m_temporalUpscaler.resetHistory();
        }
        // Stationary progressive PathTracer owns exact 1/N FP32 accumulation & unjittered Sample-0 lock;
        // bypass temporal EMA / Halton un-jitter so spatial upscaling stays unbiased and wobble-free!
        const bool stationaryPt = (settings.renderMode == RenderMode::PathTracer && !sceneDynamic && !lightsChangedNow);
        const bool bypassTemporal = (settings.debugView == DebugView::MotionVectors) || stationaryPt;
        m_temporalUpscaler.recordUpscale(cmd, m_hdrDisplay[p].view, depthView, m_gMotionGeoNorm.view, m_frameCounter,
                                         m_upscalerConfig.sharpness, m_gEmissiveMatId.view, bypassTemporal,
                                         sceneDynamic, lightsChangedNow);

        vk::DescriptorImageInfo upInfo{m_linearSampler, m_temporalUpscaler.getOutputImageView(),
                                       vk::ImageLayout::eShaderReadOnlyOptimal};
        vk::WriteDescriptorSet wt{
            m_tonemapUpscaledSets[slot], 0, 0, 1, vk::DescriptorType::eCombinedImageSampler, &upInfo};
        m_device.updateDescriptorSets(1, &wt, 0, nullptr);

        m_lastFrameUsedUpscaler = true;
        m_lastTonemapSlot = slot;
        endScope("Upscale");
    } else {
        m_lastFrameUsedUpscaler = false;
    }

    // Pass 5e: Display-Resolution Temporal Selection Mask Resolver (Issue #35 routed via activeDepthView!)
    const bool runSelectionMaskTaau = isUpscalerActive() && m_selectionMaskTaauPipeline && m_selectionOutlineEnabled &&
                                      m_selectionHasAny && m_selectionMaskInstanceCount > 0u &&
                                      m_selectionMaskResolved[0].valid() && m_selectionMaskResolved[1].valid();
    if (runSelectionMaskTaau) {
        syncSelectionMaskTaauDepthView(m_device, depthView);
        syncSelectionMaskForSlot(context, slot);
        const uint32_t writeParity = 1u - m_selectionMaskParity;
        const bool resetMaskHistory =
            resetHistory || !m_selectionMaskHistoryValid || (m_selectionMaskLastResolvedRev != m_selectionMaskCpuRev);

        beginScope("SelectionMaskTAAU");
        cmdImageBarrier(cmd, m_selectionMaskResolved[writeParity].image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                        vk::AccessFlagBits::eShaderWrite);

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_selectionMaskTaauPipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_selectionMaskTaauPipelineLayout, 0, 1,
                               &m_selectionMaskTaauSets[slot][writeParity], 0, nullptr);

        SelectionMaskTaauPush maskPc{};
        maskPc.renderSize = glm::uvec2(m_renderExtent.width, m_renderExtent.height);
        maskPc.displaySize = glm::uvec2(m_displayExtent.width, m_displayExtent.height);
        maskPc.jitterUV = glm::vec2(frameUniforms.jitterParams.x, frameUniforms.jitterParams.y);
        maskPc.instanceCount = m_selectionMaskInstanceCount;
        maskPc.flags = (resetMaskHistory ? 1u : 0u) | (sceneDynamic ? 2u : 0u);
        cmd.pushConstants(m_selectionMaskTaauPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(maskPc),
                          &maskPc);
        cmd.dispatch(divUp(m_displayExtent.width, 8u), divUp(m_displayExtent.height, 8u), 1u);

        cmdImageBarrier(cmd, m_selectionMaskResolved[writeParity].image, vk::ImageLayout::eGeneral,
                        vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits::eComputeShader,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
        endScope("SelectionMaskTAAU");

        m_selectionMaskParity = writeParity;
        m_selectionMaskLastResolvedRev = m_selectionMaskCpuRev;
        m_selectionMaskHistoryValid = true;
        m_lastFrameUsedSelectionMaskTaau = true;
    } else {
        m_selectionMaskHistoryValid = false;
        m_lastFrameUsedSelectionMaskTaau = false;
    }
}

void RenderBackbone::recordTonemapPass(vk::CommandBuffer cmd, vk::Extent2D swapchainExtent,
                                       const LumenGISettings& settings, GpuProfiler* profiler, uint32_t frameSlot) {
    if (!m_initialized || !m_tonemapPipeline) {
        return;
    }
    if (profiler)
        profiler->beginScope(cmd, frameSlot, "Tonemap");

    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, m_tonemapPipeline);

    vk::Viewport vp{0.0f, 0.0f, static_cast<float>(swapchainExtent.width), static_cast<float>(swapchainExtent.height),
                    0.0f, 1.0f};
    vk::Rect2D scissor{{0, 0}, swapchainExtent};
    cmd.setViewport(0, 1, &vp);
    cmd.setScissor(0, 1, &scissor);

    const vk::DescriptorSet activeTonemapSet =
        m_lastFrameUsedUpscaler ? m_tonemapUpscaledSets[m_lastTonemapSlot] : m_tonemapSets[m_lastWrittenParity];
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, m_tonemapPipelineLayout, 0, 1, &activeTonemapSet, 0,
                           nullptr);

    struct TonemapPush {
        float exposure;
        uint32_t tonemapMode;
        uint32_t debugView;
        uint32_t pad;
    } pc{settings.exposure, static_cast<uint32_t>(settings.tonemapMode), static_cast<uint32_t>(settings.debugView), 0u};
    cmd.pushConstants(m_tonemapPipelineLayout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
    cmd.draw(3, 1, 0, 0);

    if (profiler)
        profiler->endScope(cmd, frameSlot, "Tonemap");
}

void RenderBackbone::setGpuCullingEnabled(bool enabled) {
    m_gpuCullingEnabled = enabled;
}

void RenderBackbone::stageCullInstances(VulkanContext& context, const SceneGpuBridge& bridge) {
    if (!m_initialized || !m_frustumCuller.isInitialized()) {
        return;
    }
    const std::vector<GpuCullInstance> cullInsts =
        bridge.buildStandardCullInstances(bridge.isMaterialXLiveShadersEnabled());
    m_frustumCuller.stageInstances(context, cullInsts);
    m_cullDataUploaded = true;
}

void RenderBackbone::collectCompletedCullStats(VulkanContext& context, uint32_t frameSlot) {
    if (!m_initialized) {
        return;
    }
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_cullSlotRecorded[slot] || !m_cullCountMapped[slot]) {
        return;
    }

    (void)vmaInvalidateAllocation(context.getVmaAllocator(), m_cullCountReadback[slot].getAllocation(), 0,
                                  sizeof(uint32_t));
    uint32_t gpuVisible = 0u;
    std::memcpy(&gpuVisible, m_cullCountMapped[slot], sizeof(uint32_t));

    const uint32_t total = m_cullSlotTotal[slot];
    const uint32_t visible = std::min(gpuVisible + m_cullSlotExtraVisible[slot], total);
    m_lastCullStats.totalInstances = total;
    m_lastCullStats.visibleInstances = visible;
    m_lastCullStats.culledInstances = total - visible;
    m_cullSlotRecorded[slot] = false;
}

bool RenderBackbone::canDispatchAsyncComputeCull(const VulkanContext& context, const SceneGpuBridge& bridge) const {
    return m_initialized && m_gpuCullingEnabled && !m_multithreadedRecording && m_cullDataUploaded &&
           context.supportsDrawIndirectCount() && context.supportsDrawIndirectFirstInstance() &&
           m_frustumCuller.isInitialized() && m_frustumCuller.getInstanceCount() > 0u && bridge.hasMergedGeometry();
}

void RenderBackbone::recordAsyncComputeCull(vk::CommandBuffer computeCmd, const VulkanContext& /*context*/,
                                            const glm::mat4& unjitteredViewProj, uint32_t frameSlot) {
    if (!m_initialized || !computeCmd || !m_frustumCuller.isInitialized()) {
        return;
    }
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    m_frustumCuller.recordCull(computeCmd, unjitteredViewProj, /*enableCulling=*/true, slot);
}

void RenderBackbone::invalidateCullSlot(uint32_t frameSlot) {
    if (!m_initialized || !m_frustumCuller.isInitialized()) {
        return;
    }
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    m_frustumCuller.invalidateSlotUpload(slot);
    m_cullSlotRecorded[slot] = false;
}

void RenderBackbone::resetTemporalHistory() {
    m_selectionMaskHistoryValid = false;
    if (m_temporalUpscaler.isInitialized()) {
        m_temporalUpscaler.resetHistory();
    }
}

void RenderBackbone::setFrameStatePostRecord(RenderMode mode, uint32_t parity, bool usedFp32Accum, DebugView debugView,
                                             glm::vec2 jitterUV, uint32_t instanceCount) {
    m_lastRenderedMode = mode;
    m_lastWrittenParity = parity & 1u;
    m_lastFrameUsedFp32Accum = usedFp32Accum;
    m_lastDebugView = debugView;
    m_lastJitterUV = jitterUV;
    m_lastInstanceCount = instanceCount;
    m_hasValidCaptureFrame = true;
}

void RenderBackbone::updateSelectionMask(VulkanContext& context, const std::vector<uint32_t>& words,
                                         uint32_t instanceCount, bool hasAnySelected) {
    if (!m_initialized) {
        return;
    }

    const uint32_t neededWords = std::max<uint32_t>(static_cast<uint32_t>(words.size()), 1u);
    if (neededWords > m_selectionMaskWordCapacity) {
        context.waitIdle();
        uint32_t newCap = std::max(m_selectionMaskWordCapacity, kInitialSelectionMaskWords);
        while (newCap < neededWords) {
            newCap *= 2u;
        }
        const vk::DeviceSize newBytes = static_cast<vk::DeviceSize>(newCap) * sizeof(uint32_t);
        VmaAllocator alloc = context.getVmaAllocator();
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            m_selectionMaskBuffers[i].cleanup(context);
            m_selectionMaskMapped[i] = nullptr;
            m_selectionMaskSlotRev[i] = 0u;
            if (!m_selectionMaskBuffers[i].createVma(
                    context, newBytes, vk::BufferUsageFlagBits::eStorageBuffer, VMA_MEMORY_USAGE_AUTO,
                    VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                    vk::MemoryPropertyFlagBits::eHostVisible)) {
                SPDLOG_ERROR("RenderBackbone: Failed to grow selection mask buffer to {} words", newCap);
                return;
            }
            VmaAllocationInfo ai{};
            vmaGetAllocationInfo(alloc, m_selectionMaskBuffers[i].getAllocation(), &ai);
            m_selectionMaskMapped[i] = ai.pMappedData;
        }
        m_selectionMaskWordCapacity = newCap;
        updateSelectionMaskDescriptors(m_device);
    }

    m_selectionMaskCpuWords.assign(neededWords, 0u);
    if (!words.empty()) {
        std::memcpy(m_selectionMaskCpuWords.data(), words.data(), words.size() * sizeof(uint32_t));
    }
    m_selectionMaskInstanceCount = instanceCount;
    m_selectionHasAny = hasAnySelected;
    ++m_selectionMaskCpuRev;
}

void RenderBackbone::syncSelectionMaskForSlot(VulkanContext& context, uint32_t slot) {
    if (slot >= kMaxFramesInFlight || !m_selectionMaskMapped[slot]) {
        return;
    }
    if (m_selectionMaskSlotRev[slot] == m_selectionMaskCpuRev) {
        return;
    }
    const size_t wordCount = std::min<size_t>(m_selectionMaskCpuWords.size(), m_selectionMaskWordCapacity);
    const vk::DeviceSize copyBytes = static_cast<vk::DeviceSize>(wordCount) * sizeof(uint32_t);
    if (copyBytes > 0u) {
        std::memcpy(m_selectionMaskMapped[slot], m_selectionMaskCpuWords.data(), static_cast<size_t>(copyBytes));
        (void)vmaFlushAllocation(context.getVmaAllocator(), m_selectionMaskBuffers[slot].getAllocation(), 0u,
                                 copyBytes);
    }
    m_selectionMaskSlotRev[slot] = m_selectionMaskCpuRev;
}

void RenderBackbone::recordSelectionHighlightPass(vk::CommandBuffer cmd, VulkanContext& context,
                                                  vk::Extent2D swapchainExtent, uint32_t frameSlot, bool enabled,
                                                  GpuProfiler* profiler) {
    if (!m_initialized || !m_hasValidCaptureFrame || !m_selectionHighlightPipeline || !enabled || !m_selectionHasAny ||
        m_selectionMaskInstanceCount == 0u || swapchainExtent.width == 0u || swapchainExtent.height == 0u) {
        return;
    }

    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    syncSelectionMaskForSlot(context, slot);

    if (profiler)
        profiler->beginScope(cmd, slot, "SelectionHighlight");

    cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, m_selectionHighlightPipeline);

    vk::Viewport vp{0.0f, 0.0f, static_cast<float>(swapchainExtent.width), static_cast<float>(swapchainExtent.height),
                    0.0f, 1.0f};
    vk::Rect2D scissor{{0, 0}, swapchainExtent};
    cmd.setViewport(0, 1, &vp);
    cmd.setScissor(0, 1, &scissor);

    cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, m_selectionHighlightPipelineLayout, 0, 1,
                           &m_selectionHighlightSets[slot][m_selectionMaskParity], 0, nullptr);

    const bool useResolvedMask = m_lastFrameUsedSelectionMaskTaau && m_selectionMaskHistoryValid &&
                                 (m_selectionMaskLastResolvedRev == m_selectionMaskCpuRev);

    SelectionHighlightPush pc{};
    pc.jitterUV = m_lastJitterUV;
    pc.invDisplaySize =
        glm::vec2(1.0f / static_cast<float>(swapchainExtent.width), 1.0f / static_cast<float>(swapchainExtent.height));
    pc.renderSize = glm::uvec2(m_renderExtent.width, m_renderExtent.height);
    pc.instanceCount = m_selectionMaskInstanceCount;
    pc.flags = 1u | (useResolvedMask ? 2u : 0u);

    cmd.pushConstants(m_selectionHighlightPipelineLayout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
    cmd.draw(3, 1, 0, 0);

    if (profiler)
        profiler->endScope(cmd, slot, "SelectionHighlight");
}

bool RenderBackbone::computeGbufferPixelCoord(float normU, float normV, uint32_t& outPx, uint32_t& outPy) const {
    if (!m_initialized || m_renderExtent.width == 0u || m_renderExtent.height == 0u || !std::isfinite(normU) ||
        !std::isfinite(normV)) {
        return false;
    }
    const float compU = std::clamp(normU - m_lastJitterUV.x, 0.0f, 1.0f);
    const float compV = std::clamp(normV - m_lastJitterUV.y, 0.0f, 1.0f);
    outPx = std::min(static_cast<uint32_t>(std::floor(compU * static_cast<float>(m_renderExtent.width))),
                     m_renderExtent.width - 1u);
    outPy = std::min(static_cast<uint32_t>(std::floor(compV * static_cast<float>(m_renderExtent.height))),
                     m_renderExtent.height - 1u);
    return true;
}

bool RenderBackbone::computeGbufferRectCoords(float normU0, float normV0, float normU1, float normV1, uint32_t& outX0,
                                              uint32_t& outY0, uint32_t& outX1, uint32_t& outY1) const {
    if (!m_initialized || m_renderExtent.width == 0u || m_renderExtent.height == 0u || !std::isfinite(normU0) ||
        !std::isfinite(normV0) || !std::isfinite(normU1) || !std::isfinite(normV1)) {
        return false;
    }
    const float uMin = std::min(normU0, normU1);
    const float uMax = std::max(normU0, normU1);
    const float vMin = std::min(normV0, normV1);
    const float vMax = std::max(normV0, normV1);
    if (uMax < 0.0f || uMin > 1.0f || vMax < 0.0f || vMin > 1.0f) {
        return false;
    }

    const float cU0 = std::clamp(std::clamp(uMin, 0.0f, 1.0f) - m_lastJitterUV.x, 0.0f, 1.0f);
    const float cV0 = std::clamp(std::clamp(vMin, 0.0f, 1.0f) - m_lastJitterUV.y, 0.0f, 1.0f);
    const float cU1 = std::clamp(std::clamp(uMax, 0.0f, 1.0f) - m_lastJitterUV.x, 0.0f, 1.0f);
    const float cV1 = std::clamp(std::clamp(vMax, 0.0f, 1.0f) - m_lastJitterUV.y, 0.0f, 1.0f);

    const float rw = static_cast<float>(m_renderExtent.width);
    const float rh = static_cast<float>(m_renderExtent.height);
    outX0 = std::min(static_cast<uint32_t>(std::floor(cU0 * rw)), m_renderExtent.width - 1u);
    outY0 = std::min(static_cast<uint32_t>(std::floor(cV0 * rh)), m_renderExtent.height - 1u);
    outX1 = std::min(static_cast<uint32_t>(std::floor(cU1 * rw)), m_renderExtent.width - 1u);
    outY1 = std::min(static_cast<uint32_t>(std::floor(cV1 * rh)), m_renderExtent.height - 1u);
    if (outX1 < outX0)
        std::swap(outX0, outX1);
    if (outY1 < outY0)
        std::swap(outY0, outY1);
    return true;
}

bool RenderBackbone::recordPointPickCopy(vk::CommandBuffer cmd, uint32_t frameSlot, float normU, float normV,
                                         GpuProfiler* profiler) {
    if (!m_initialized || !m_hasValidCaptureFrame || !m_gObjectId.valid()) {
        return false;
    }
    uint32_t px = 0u, py = 0u;
    if (!computeGbufferPixelCoord(normU, normV, px, py)) {
        return false;
    }
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_pointPickReadback[slot].isInitialized()) {
        return false;
    }

    if (profiler)
        profiler->beginScope(cmd, slot, "PickCopy");

    cmdImageBarrier(
        cmd, m_gObjectId.image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eTransferSrcOptimal,
        vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader |
            vk::PipelineStageFlagBits::eComputeShader,
        vk::PipelineStageFlagBits::eTransfer,
        vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderRead, vk::AccessFlagBits::eTransferRead);

    vk::BufferImageCopy region{};
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1});
    region.setImageOffset(vk::Offset3D{static_cast<int32_t>(px), static_cast<int32_t>(py), 0});
    region.setImageExtent(vk::Extent3D{1u, 1u, 1u});
    cmd.copyImageToBuffer(m_gObjectId.image, vk::ImageLayout::eTransferSrcOptimal,
                          m_pointPickReadback[slot].getBuffer(), 1u, &region);

    cmdImageBarrier(cmd, m_gObjectId.image, vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits::eTransfer,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eTransferRead, vk::AccessFlagBits::eShaderRead);

    if (profiler)
        profiler->endScope(cmd, slot, "PickCopy");
    return true;
}

bool RenderBackbone::collectPointPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
                                            uint32_t& outTriangleIndex) const {
    outGpuInstIdPlusOne = 0u;
    outTriangleIndex = 0u;
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_initialized || !m_pointPickMapped[slot]) {
        return false;
    }
    (void)vmaInvalidateAllocation(context.getVmaAllocator(), m_pointPickReadback[slot].getAllocation(), 0u,
                                  sizeof(uint32_t) * 2u);
    std::array<uint32_t, 2> raw{0u, 0u};
    std::memcpy(raw.data(), m_pointPickMapped[slot], sizeof(raw));
    outGpuInstIdPlusOne = raw[0];
    outTriangleIndex = raw[1];
    return true;
}

bool RenderBackbone::readPointPickSync(VulkanContext& context, float normU, float normV, uint32_t& outGpuInstIdPlusOne,
                                       uint32_t& outTriangleIndex) {
    outGpuInstIdPlusOne = 0u;
    outTriangleIndex = 0u;
    if (!m_initialized || !m_hasValidCaptureFrame || !m_gObjectId.valid() || !m_pointPickSyncMapped) {
        return false;
    }
    uint32_t px = 0u, py = 0u;
    if (!computeGbufferPixelCoord(normU, normV, px, py)) {
        return false;
    }

    context.waitIdle();
    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    cmdImageBarrier(
        cmd, m_gObjectId.image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eTransferSrcOptimal,
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
        vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eShaderRead, vk::AccessFlagBits::eTransferRead);

    vk::BufferImageCopy region{};
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1});
    region.setImageOffset(vk::Offset3D{static_cast<int32_t>(px), static_cast<int32_t>(py), 0});
    region.setImageExtent(vk::Extent3D{1u, 1u, 1u});
    cmd.copyImageToBuffer(m_gObjectId.image, vk::ImageLayout::eTransferSrcOptimal, m_pointPickSyncReadback.getBuffer(),
                          1u, &region);

    cmdImageBarrier(cmd, m_gObjectId.image, vk::ImageLayout::eTransferSrcOptimal,
                    vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits::eTransfer,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eTransferRead, vk::AccessFlagBits::eShaderRead);

    if (!cmdScope.submitAndWait()) {
        return false;
    }

    (void)vmaInvalidateAllocation(context.getVmaAllocator(), m_pointPickSyncReadback.getAllocation(), 0u,
                                  sizeof(uint32_t) * 2u);
    std::array<uint32_t, 2> raw{0u, 0u};
    std::memcpy(raw.data(), m_pointPickSyncMapped, sizeof(raw));
    outGpuInstIdPlusOne = raw[0];
    outTriangleIndex = raw[1];
    return true;
}

bool RenderBackbone::ensureMarqueeCapacity(VulkanContext& context, uint32_t instanceCount) {
    if (!m_initialized) {
        return false;
    }
    const uint32_t neededWords = std::max<uint32_t>((instanceCount + 31u) / 32u, 1u);
    if (neededWords <= m_marqueeWordCapacity) {
        return true;
    }

    context.waitIdle();
    uint32_t newCap = std::max(m_marqueeWordCapacity, kInitialMarqueeBitsetWords);
    while (newCap < neededWords) {
        newCap *= 2u;
    }

    const vk::DeviceSize newBytes = static_cast<vk::DeviceSize>(newCap) * sizeof(uint32_t);
    VmaAllocator alloc = context.getVmaAllocator();
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        m_marqueeGpuBitset[i].cleanup(context);
        m_marqueeReadback[i].cleanup(context);
        m_marqueeReadbackMapped[i] = nullptr;

        if (!m_marqueeGpuBitset[i].createVma(context, newBytes,
                                             vk::BufferUsageFlagBits::eStorageBuffer |
                                                 vk::BufferUsageFlagBits::eTransferDst |
                                                 vk::BufferUsageFlagBits::eTransferSrc,
                                             VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !m_marqueeReadback[i].createVma(
                context, newBytes, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            return false;
        }
        VmaAllocationInfo ai{};
        vmaGetAllocationInfo(alloc, m_marqueeReadback[i].getAllocation(), &ai);
        m_marqueeReadbackMapped[i] = ai.pMappedData;
    }

    m_marqueeWordCapacity = newCap;
    updateMarqueeDescriptors(m_device);
    return true;
}

bool RenderBackbone::recordMarqueePick(vk::CommandBuffer cmd, uint32_t frameSlot, float normU0, float normV0,
                                       float normU1, float normV1, uint32_t instanceCount, uint32_t& outWordCount,
                                       GpuProfiler* profiler) {
    outWordCount = 0u;
    if (!m_initialized || !m_hasValidCaptureFrame || !m_marqueePipeline || !m_gObjectId.valid() ||
        instanceCount == 0u) {
        return false;
    }
    uint32_t x0 = 0u, y0 = 0u, x1 = 0u, y1 = 0u;
    if (!computeGbufferRectCoords(normU0, normV0, normU1, normV1, x0, y0, x1, y1)) {
        return false;
    }

    const uint32_t wordCount =
        std::min<uint32_t>(std::max<uint32_t>((instanceCount + 31u) / 32u, 1u), m_marqueeWordCapacity);
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_marqueeGpuBitset[slot].isInitialized() || !m_marqueeReadback[slot].isInitialized()) {
        return false;
    }

    const vk::DeviceSize bitsetBytes = static_cast<vk::DeviceSize>(wordCount) * sizeof(uint32_t);
    if (profiler)
        profiler->beginScope(cmd, slot, "MarqueePick");

    cmd.fillBuffer(m_marqueeGpuBitset[slot].getBuffer(), 0u, bitsetBytes, 0u);
    cmdComputeMemoryBarrier(cmd, vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
                            vk::AccessFlagBits::eTransferWrite,
                            vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_marqueePipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_marqueePipelineLayout, 0, 1, &m_marqueeSets[slot], 0,
                           nullptr);

    MarqueePush pc{};
    pc.rectMin = glm::uvec2(x0, y0);
    pc.rectMax = glm::uvec2(x1, y1);
    pc.instanceCount = instanceCount;
    pc.wordCount = wordCount;
    cmd.pushConstants(m_marqueePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
    cmd.dispatch(divUp(x1 - x0 + 1u, 8u), divUp(y1 - y0 + 1u, 8u), 1u);

    cmdComputeMemoryBarrier(cmd, vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer,
                            vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eTransferRead);

    vk::BufferCopy copyRegion{0u, 0u, bitsetBytes};
    cmd.copyBuffer(m_marqueeGpuBitset[slot].getBuffer(), m_marqueeReadback[slot].getBuffer(), 1u, &copyRegion);

    if (profiler)
        profiler->endScope(cmd, slot, "MarqueePick");
    outWordCount = wordCount;
    return true;
}

void RenderBackbone::collectMarqueePickResult(VulkanContext& context, uint32_t frameSlot, uint32_t instanceCount,
                                              uint32_t wordCount, std::vector<uint32_t>& outGpuInstIds) const {
    outGpuInstIds.clear();
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_initialized || !m_marqueeReadbackMapped[slot] || wordCount == 0u || instanceCount == 0u) {
        return;
    }

    const uint32_t safeWords = std::min(wordCount, m_marqueeWordCapacity);
    const vk::DeviceSize bytes = static_cast<vk::DeviceSize>(safeWords) * sizeof(uint32_t);
    (void)vmaInvalidateAllocation(context.getVmaAllocator(), m_marqueeReadback[slot].getAllocation(), 0u, bytes);

    const auto* words = static_cast<const uint32_t*>(m_marqueeReadbackMapped[slot]);
    for (uint32_t wi = 0u; wi < safeWords; ++wi) {
        uint32_t w = words[wi];
        while (w != 0u) {
            const uint32_t bit = static_cast<uint32_t>(std::countr_zero(w));
            const uint32_t gpuInstId = (wi << 5u) | bit;
            if (gpuInstId < instanceCount) {
                outGpuInstIds.push_back(gpuInstId);
            }
            w &= (w - 1u);
        }
    }
}

bool RenderBackbone::executeMarqueePickSync(VulkanContext& context, float normU0, float normV0, float normU1,
                                            float normV1, uint32_t instanceCount,
                                            std::vector<uint32_t>& outGpuInstIds) {
    outGpuInstIds.clear();
    if (!m_initialized || !m_hasValidCaptureFrame || instanceCount == 0u ||
        !ensureMarqueeCapacity(context, instanceCount)) {
        return false;
    }
    context.waitIdle();
    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        return false;
    }
    uint32_t wordCount = 0u;
    if (!recordMarqueePick(cmdScope.get(), 0u, normU0, normV0, normU1, normV1, instanceCount, wordCount, nullptr)) {
        cmdScope.discard();
        return false;
    }
    if (!cmdScope.submitAndWait()) {
        return false;
    }
    collectMarqueePickResult(context, 0u, instanceCount, wordCount, outGpuInstIds);
    return true;
}

bool RenderBackbone::canDispatchRayPick(const SceneGpuBridge& bridge, bool forceDisableRT) const {
    return m_initialized && m_rtSupported && static_cast<bool>(m_rayPickPipeline) && !forceDisableRT &&
           bridge.isRayTracingActive() && bridge.getAccelStructures().hasValidTLAS() && bridge.getInstanceCount() > 0u;
}

bool RenderBackbone::recordRayPick(vk::CommandBuffer cmd, uint32_t frameSlot, const glm::vec3& rayOrigin,
                                   const glm::vec3& rayDir, float tMin, float tMax, bool skipTransparentGlass,
                                   const std::vector<uint32_t>& excludeGpuInstIds, uint32_t instanceCount,
                                   uint32_t materialCount, GpuProfiler* profiler) {
    if (!m_initialized || !m_rtSupported || !m_rayPickPipeline || instanceCount == 0u) {
        return false;
    }
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_rayPickGpuResult[slot].isInitialized() || !m_rayPickReadback[slot].isInitialized()) {
        return false;
    }

    if (profiler)
        profiler->beginScope(cmd, slot, "RayPick");

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_rayPickPipeline);
    std::array<vk::DescriptorSet, 2> sets = {m_sceneSets[slot], m_rayPickSets[slot]};
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_rayPickPipelineLayout, 0,
                           static_cast<uint32_t>(sets.size()), sets.data(), 0, nullptr);

    RayPickPush pc{};
    pc.rayOriginTMin = glm::vec4(rayOrigin, std::max(tMin, 1e-4f));
    pc.rayDirTMax = glm::vec4(rayDir, std::max(tMax, 1e-3f));
    pc.flags = skipTransparentGlass ? 1u : 0u;
    pc.excludeCount = std::min<uint32_t>(static_cast<uint32_t>(excludeGpuInstIds.size()), 16u);
    pc.instanceCount = instanceCount;
    pc.materialCount = std::max(materialCount, 1u);
    for (uint32_t i = 0u; i < pc.excludeCount; ++i) {
        pc.excludeIds[i] = excludeGpuInstIds[i];
    }

    cmd.pushConstants(m_rayPickPipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
    cmd.dispatch(1u, 1u, 1u);

    cmdComputeMemoryBarrier(cmd, vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer,
                            vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eTransferRead);

    vk::BufferCopy copyRegion{0u, 0u, sizeof(uint32_t) * 4u};
    cmd.copyBuffer(m_rayPickGpuResult[slot].getBuffer(), m_rayPickReadback[slot].getBuffer(), 1u, &copyRegion);

    if (profiler)
        profiler->endScope(cmd, slot, "RayPick");
    return true;
}

bool RenderBackbone::collectRayPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
                                          uint32_t& outTriangleIndex, float& outHitT) const {
    outGpuInstIdPlusOne = 0u;
    outTriangleIndex = 0u;
    outHitT = 0.0f;
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    if (!m_initialized || !m_rayPickReadbackMapped[slot]) {
        return false;
    }

    (void)vmaInvalidateAllocation(context.getVmaAllocator(), m_rayPickReadback[slot].getAllocation(), 0u,
                                  sizeof(uint32_t) * 4u);
    std::array<uint32_t, 4> raw{0u, 0u, 0u, 0u};
    std::memcpy(raw.data(), m_rayPickReadbackMapped[slot], sizeof(raw));
    if (raw[3] == 0u || raw[0] == 0u) {
        return true;
    }
    outGpuInstIdPlusOne = raw[0];
    outTriangleIndex = raw[1];
    std::memcpy(&outHitT, &raw[2], sizeof(float));
    return true;
}

bool RenderBackbone::executeRayPickSync(VulkanContext& context, const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                                        float tMin, float tMax, bool skipTransparentGlass,
                                        const std::vector<uint32_t>& excludeGpuInstIds, uint32_t instanceCount,
                                        uint32_t materialCount, uint32_t& outGpuInstIdPlusOne,
                                        uint32_t& outTriangleIndex, float& outHitT) {
    outGpuInstIdPlusOne = 0u;
    outTriangleIndex = 0u;
    outHitT = 0.0f;
    if (!m_initialized || !m_rtSupported || !m_rayPickPipeline || instanceCount == 0u) {
        return false;
    }
    context.waitIdle();
    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        return false;
    }
    if (!recordRayPick(cmdScope.get(), 0u, rayOrigin, rayDir, tMin, tMax, skipTransparentGlass, excludeGpuInstIds,
                       instanceCount, materialCount, nullptr)) {
        cmdScope.discard();
        return false;
    }
    if (!cmdScope.submitAndWait()) {
        return false;
    }
    return collectRayPickResult(context, 0u, outGpuInstIdPlusOne, outTriangleIndex, outHitT);
}

bool RenderBackbone::reloadSharedShadersFromSource(VulkanContext& context, const std::filesystem::path& shaderDir,
                                                   std::string& outError) {
    if (!m_initialized || !m_device) {
        outError = "RenderBackbone is not initialized";
        return false;
    }

    const std::vector<std::string> includeDirs = {shaderDir.string()};
    auto compile = [&](const std::string& relFile, Shader::Stage stage, std::vector<uint32_t>& outSpv) -> bool {
        const std::filesystem::path p = shaderDir / relFile;
        auto res = ShaderCompiler::compileGLSLFile(p.string(), stage, includeDirs, false);
        if (!res.success) {
            outError = relFile + ": " + res.errorMessage;
            return false;
        }
        outSpv = std::move(res.spirvCode);
        return true;
    };

    std::vector<uint32_t> gbVert, gbFrag, denoiseComp, atrousComp, tmVert, tmFrag, selHlFrag, selMaskTaauComp,
        marqueeComp, rayPickComp;
    if (!compile("gbuffer.vert", Shader::Stage::Vertex, gbVert) ||
        !compile("gbuffer.frag", Shader::Stage::Fragment, gbFrag) ||
        !compile("gi/lumen_denoise.comp", Shader::Stage::Compute, denoiseComp) ||
        !compile("gi/lumen_atrous.comp", Shader::Stage::Compute, atrousComp) ||
        !compile("tonemap.vert", Shader::Stage::Vertex, tmVert) ||
        !compile("tonemap.frag", Shader::Stage::Fragment, tmFrag) ||
        !compile("selection_highlight.frag", Shader::Stage::Fragment, selHlFrag) ||
        !compile("gi/selection_mask_taau.comp", Shader::Stage::Compute, selMaskTaauComp) ||
        !compile("gi/selection_marquee.comp", Shader::Stage::Compute, marqueeComp)) {
        return false;
    }
    if (m_rtSupported) {
        if (!compile("gi/selection_ray_pick.comp", Shader::Stage::Compute, rayPickComp)) {
            return false;
        }
    }

    vk::Device dev = m_device;
    std::vector<vk::Pipeline> newPipes;
    auto destroyNew = [&]() {
        for (auto p : newPipes) {
            if (p)
                dev.destroyPipeline(p);
        }
        newPipes.clear();
    };
    auto rebuildCompute = [&](vk::PipelineLayout layout, const std::vector<uint32_t>& spv,
                              vk::Pipeline& outPipe) -> bool {
        vk::ShaderModule mod = createShaderModuleFromSpirv(dev, spv);
        if (!mod)
            return false;
        vk::ComputePipelineCreateInfo ci{};
        ci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"});
        ci.setLayout(layout);
        auto [res, pipe] = dev.createComputePipeline(nullptr, ci);
        dev.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess || !pipe)
            return false;
        outPipe = pipe;
        newPipes.push_back(pipe);
        return true;
    };

    vk::Pipeline newGbuf, newDenoise, newAtrous, newTonemap, newSelHl, newSelMaskTaau, newMarquee, newRayPick;

    // G-Buffer
    {
        vk::ShaderModule vMod = createShaderModuleFromSpirv(dev, gbVert);
        vk::ShaderModule fMod = createShaderModuleFromSpirv(dev, gbFrag);
        if (!vMod || !fMod) {
            if (vMod)
                dev.destroyShaderModule(vMod);
            if (fMod)
                dev.destroyShaderModule(fMod);
            outError = "Failed to create G-Buffer shader modules";
            return false;
        }
        vk::VertexInputBindingDescription binding{0, sizeof(GpuVertex), vk::VertexInputRate::eVertex};
        std::array<vk::VertexInputAttributeDescription, 4> attribs = {
            vk::VertexInputAttributeDescription{0, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, posU)},
            vk::VertexInputAttributeDescription{1, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, normalV)},
            vk::VertexInputAttributeDescription{2, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, tangent)},
            vk::VertexInputAttributeDescription{3, 0, vk::Format::eR32G32B32A32Sfloat, offsetof(GpuVertex, colorPad)},
        };
        std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vMod, "main"},
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, fMod, "main"},
        };
        vk::PipelineVertexInputStateCreateInfo vi{
            {}, 1, &binding, static_cast<uint32_t>(attribs.size()), attribs.data()};
        vk::PipelineInputAssemblyStateCreateInfo ia{{}, vk::PrimitiveTopology::eTriangleList, VK_FALSE};
        vk::PipelineViewportStateCreateInfo vp{{}, 1, nullptr, 1, nullptr};
        std::array<vk::DynamicState, 2> dynStates = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        vk::PipelineDynamicStateCreateInfo dyn{{}, static_cast<uint32_t>(dynStates.size()), dynStates.data()};
        vk::PipelineRasterizationStateCreateInfo rast{};
        rast.setPolygonMode(vk::PolygonMode::eFill);
        rast.setCullMode(vk::CullModeFlagBits::eNone);
        rast.setFrontFace(vk::FrontFace::eCounterClockwise);
        rast.setLineWidth(1.0f);
        vk::PipelineMultisampleStateCreateInfo ms{{}, vk::SampleCountFlagBits::e1};
        vk::PipelineDepthStencilStateCreateInfo ds{};
        ds.setDepthTestEnable(VK_TRUE);
        ds.setDepthWriteEnable(VK_TRUE);
        ds.setDepthCompareOp(vk::CompareOp::eLessOrEqual);
        std::array<vk::PipelineColorBlendAttachmentState, 6> cbAtts{};
        for (auto& a : cbAtts) {
            a.setBlendEnable(VK_FALSE);
            a.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
        }
        vk::PipelineColorBlendStateCreateInfo cb{
            {}, VK_FALSE, vk::LogicOp::eCopy, static_cast<uint32_t>(cbAtts.size()), cbAtts.data()};
        vk::GraphicsPipelineCreateInfo pci{};
        pci.setStageCount(2)
            .setPStages(stages.data())
            .setPVertexInputState(&vi)
            .setPInputAssemblyState(&ia)
            .setPViewportState(&vp)
            .setPRasterizationState(&rast)
            .setPMultisampleState(&ms)
            .setPDepthStencilState(&ds)
            .setPColorBlendState(&cb)
            .setPDynamicState(&dyn)
            .setLayout(m_gbufferPipelineLayout)
            .setRenderPass(m_gbufferRenderPass)
            .setSubpass(0);
        auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
        dev.destroyShaderModule(vMod);
        dev.destroyShaderModule(fMod);
        if (res != vk::Result::eSuccess || !pipe) {
            outError = "Failed to rebuild G-Buffer pipeline";
            return false;
        }
        newGbuf = pipe;
        newPipes.push_back(pipe);
    }

    if (!rebuildCompute(m_denoisePipelineLayout, denoiseComp, newDenoise) ||
        !rebuildCompute(m_atrousPipelineLayout, atrousComp, newAtrous) ||
        !rebuildCompute(m_selectionMaskTaauPipelineLayout, selMaskTaauComp, newSelMaskTaau) ||
        !rebuildCompute(m_marqueePipelineLayout, marqueeComp, newMarquee)) {
        destroyNew();
        outError = "Failed to rebuild shared compute pipelines";
        return false;
    }
    if (m_rtSupported && !rebuildCompute(m_rayPickPipelineLayout, rayPickComp, newRayPick)) {
        destroyNew();
        outError = "Failed to rebuild RayPick pipeline";
        return false;
    }

    auto buildFullscreenGfx = [&](const std::vector<uint32_t>& vSpv, const std::vector<uint32_t>& fSpv,
                                  vk::PipelineLayout layout, bool alphaBlend, vk::Pipeline& outPipe) -> bool {
        vk::ShaderModule vMod = createShaderModuleFromSpirv(dev, vSpv);
        vk::ShaderModule fMod = createShaderModuleFromSpirv(dev, fSpv);
        if (!vMod || !fMod) {
            if (vMod)
                dev.destroyShaderModule(vMod);
            if (fMod)
                dev.destroyShaderModule(fMod);
            return false;
        }
        std::array<vk::PipelineShaderStageCreateInfo, 2> stages = {
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eVertex, vMod, "main"},
            vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eFragment, fMod, "main"},
        };
        vk::PipelineVertexInputStateCreateInfo vi{};
        vk::PipelineInputAssemblyStateCreateInfo ia{{}, vk::PrimitiveTopology::eTriangleList, VK_FALSE};
        vk::PipelineViewportStateCreateInfo vp{{}, 1, nullptr, 1, nullptr};
        std::array<vk::DynamicState, 2> dynStates = {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
        vk::PipelineDynamicStateCreateInfo dyn{{}, static_cast<uint32_t>(dynStates.size()), dynStates.data()};
        vk::PipelineRasterizationStateCreateInfo rast{};
        rast.setPolygonMode(vk::PolygonMode::eFill)
            .setCullMode(vk::CullModeFlagBits::eNone)
            .setFrontFace(vk::FrontFace::eCounterClockwise)
            .setLineWidth(1.0f);
        vk::PipelineMultisampleStateCreateInfo ms{{}, vk::SampleCountFlagBits::e1};
        vk::PipelineDepthStencilStateCreateInfo ds{};
        vk::PipelineColorBlendAttachmentState cbAtt{};
        if (alphaBlend) {
            cbAtt.setBlendEnable(VK_TRUE)
                .setSrcColorBlendFactor(vk::BlendFactor::eSrcAlpha)
                .setDstColorBlendFactor(vk::BlendFactor::eOneMinusSrcAlpha)
                .setColorBlendOp(vk::BlendOp::eAdd)
                .setSrcAlphaBlendFactor(vk::BlendFactor::eOne)
                .setDstAlphaBlendFactor(vk::BlendFactor::eOneMinusSrcAlpha)
                .setAlphaBlendOp(vk::BlendOp::eAdd);
        }
        cbAtt.setColorWriteMask(vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                                vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA);
        vk::PipelineColorBlendStateCreateInfo cb{{}, VK_FALSE, vk::LogicOp::eCopy, 1, &cbAtt};
        vk::GraphicsPipelineCreateInfo pci{};
        pci.setStageCount(2)
            .setPStages(stages.data())
            .setPVertexInputState(&vi)
            .setPInputAssemblyState(&ia)
            .setPViewportState(&vp)
            .setPRasterizationState(&rast)
            .setPMultisampleState(&ms)
            .setPDepthStencilState(&ds)
            .setPColorBlendState(&cb)
            .setPDynamicState(&dyn)
            .setLayout(layout)
            .setRenderPass(m_swapchainRenderPass)
            .setSubpass(0);
        auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
        dev.destroyShaderModule(vMod);
        dev.destroyShaderModule(fMod);
        if (res != vk::Result::eSuccess || !pipe)
            return false;
        outPipe = pipe;
        newPipes.push_back(pipe);
        return true;
    };

    if (!buildFullscreenGfx(tmVert, tmFrag, m_tonemapPipelineLayout, false, newTonemap) ||
        !buildFullscreenGfx(tmVert, selHlFrag, m_selectionHighlightPipelineLayout, true, newSelHl)) {
        destroyNew();
        outError = "Failed to rebuild tonemap / selection highlight pipelines";
        return false;
    }

    context.waitIdle();
    auto swapPipe = [&](vk::Pipeline& dst, vk::Pipeline src) {
        if (dst)
            dev.destroyPipeline(dst);
        dst = src;
    };
    swapPipe(m_gbufferPipeline, newGbuf);
    swapPipe(m_denoisePipeline, newDenoise);
    swapPipe(m_atrousPipeline, newAtrous);
    swapPipe(m_tonemapPipeline, newTonemap);
    swapPipe(m_selectionHighlightPipeline, newSelHl);
    swapPipe(m_selectionMaskTaauPipeline, newSelMaskTaau);
    swapPipe(m_marqueePipeline, newMarquee);
    if (m_rtSupported) {
        swapPipe(m_rayPickPipeline, newRayPick);
    }
    return true;
}

bool RenderBackbone::capturePathTracerTierAFp32(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                                std::vector<float>& outDirect, std::vector<float>& outIndirectDiff,
                                                std::vector<float>& outIndirectSpec) const {
    if (!m_initialized || !m_hasValidCaptureFrame) {
        return false;
    }
    const uint32_t p = m_lastWrittenParity & 1u;
    const GpuImage& imgDir = m_accumDirect[p];
    const GpuImage& imgDiff = m_accumDiff[p];
    const GpuImage& imgSpec = m_accumSpec[p];
    if (!imgDir.valid() || !imgDiff.valid() || !imgSpec.valid()) {
        return false;
    }

    const uint32_t w = imgDir.width;
    const uint32_t h = imgDir.height;
    const size_t pxCount = static_cast<size_t>(w) * h;
    const vk::DeviceSize sliceBytes = pxCount * 4u * sizeof(float);

    context.waitIdle();

    VulkanBuffer staging;
    if (!staging.createVma(context, sliceBytes * 3u, vk::BufferUsageFlagBits::eTransferDst,
                           VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                           VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                           vk::MemoryPropertyFlagBits::eHostVisible)) {
        return false;
    }

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        staging.cleanup(context);
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    const vk::ImageLayout curLayout = m_accumLayout[p];
    const std::array<vk::Image, 3> imgs = {imgDir.image, imgDiff.image, imgSpec.image};
    for (uint32_t i = 0; i < 3u; ++i) {
        cmdImageBarrier(cmd, imgs[i], curLayout, vk::ImageLayout::eTransferSrcOptimal,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::PipelineStageFlagBits::eTransfer, defaultAccessForLayout(curLayout, true),
                        vk::AccessFlagBits::eTransferRead);
        vk::BufferImageCopy region{};
        region.setBufferOffset(static_cast<vk::DeviceSize>(i) * sliceBytes);
        region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1});
        region.setImageExtent(vk::Extent3D{w, h, 1});
        cmd.copyImageToBuffer(imgs[i], vk::ImageLayout::eTransferSrcOptimal, staging.getBuffer(), 1, &region);
        cmdImageBarrier(cmd, imgs[i], vk::ImageLayout::eTransferSrcOptimal, curLayout,
                        vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eTransferRead, defaultAccessForLayout(curLayout, false));
    }

    if (!cmdScope.submitAndWait()) {
        staging.cleanup(context);
        return false;
    }

    (void)vmaInvalidateAllocation(context.getVmaAllocator(), staging.getAllocation(), 0u, sliceBytes * 3u);
    const auto* fp = static_cast<const float*>(staging.getMappedData());
    if (!fp) {
        staging.cleanup(context);
        return false;
    }

    outWidth = w;
    outHeight = h;
    outDirect.assign(fp, fp + pxCount * 4u);
    outIndirectDiff.assign(fp + pxCount * 4u, fp + pxCount * 8u);
    outIndirectSpec.assign(fp + pxCount * 8u, fp + pxCount * 12u);
    staging.cleanup(context);
    return true;
}

bool RenderBackbone::captureLinearHDR(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                      std::vector<float>& outRgbaFloat) const {
    if (!m_initialized || !m_hasValidCaptureFrame) {
        return false;
    }

    // Unclipped IEEE-754 FP32 PathTracer progressive readback directly from m_accum*[parity] (no FP16 65504 cap!)
    // Skip when volumetrics were composited into m_hdrDisplay so 3D volumes are preserved in native EXR/PNG captures.
    if (m_lastRenderedMode == RenderMode::PathTracer && m_lastFrameUsedFp32Accum &&
        m_lastDebugView == DebugView::Final && !m_lastFrameUsedUpscaler && !m_lastFrameHadVolumetrics) {
        std::vector<float> dir, diff, spec;
        if (capturePathTracerTierAFp32(context, outWidth, outHeight, dir, diff, spec)) {
            const size_t pxCount = static_cast<size_t>(outWidth) * outHeight;
            outRgbaFloat.resize(pxCount * 4u);
            for (size_t p = 0; p < pxCount; ++p) {
                for (size_t c = 0; c < 3u; ++c) {
                    const float sum = dir[p * 4u + c] + diff[p * 4u + c] + spec[p * 4u + c];
                    outRgbaFloat[p * 4u + c] = std::isfinite(sum) ? sum : 0.0f;
                }
                outRgbaFloat[p * 4u + 3u] = 1.0f;
            }
            return true;
        }
    }

    vk::Image srcVkImage;
    uint32_t w = 0u;
    uint32_t h = 0u;
    if (m_lastFrameUsedUpscaler && m_temporalUpscaler.isInitialized() && m_temporalUpscaler.getOutputImage()) {
        srcVkImage = m_temporalUpscaler.getOutputImage();
        w = m_temporalUpscaler.getDisplayExtent().width;
        h = m_temporalUpscaler.getDisplayExtent().height;
    } else {
        const GpuImage& srcImg = m_hdrDisplay[m_lastWrittenParity];
        if (!srcImg.valid()) {
            return false;
        }
        srcVkImage = srcImg.image;
        w = srcImg.width;
        h = srcImg.height;
    }

    if (!srcVkImage || w == 0u || h == 0u) {
        return false;
    }

    context.waitIdle();

    const size_t pixelCount = static_cast<size_t>(w) * h;
    const vk::DeviceSize byteSize = pixelCount * 4u * sizeof(uint16_t);

    VulkanBuffer staging;
    if (!staging.createVma(context, byteSize, vk::BufferUsageFlagBits::eTransferDst, VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                           VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                           vk::MemoryPropertyFlagBits::eHostVisible)) {
        return false;
    }

    auto cmdScope = context.acquireSingleTimeCommands();
    if (!cmdScope) {
        staging.cleanup(context);
        return false;
    }
    vk::CommandBuffer cmd = cmdScope.get();

    cmdImageBarrier(cmd, srcVkImage, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eTransferSrcOptimal,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                    vk::PipelineStageFlagBits::eTransfer, vk::AccessFlagBits::eShaderRead,
                    vk::AccessFlagBits::eTransferRead);

    vk::BufferImageCopy region{};
    region.setImageSubresource(vk::ImageSubresourceLayers{vk::ImageAspectFlagBits::eColor, 0, 0, 1});
    region.setImageExtent(vk::Extent3D{w, h, 1});
    cmd.copyImageToBuffer(srcVkImage, vk::ImageLayout::eTransferSrcOptimal, staging.getBuffer(), 1, &region);

    cmdImageBarrier(cmd, srcVkImage, vk::ImageLayout::eTransferSrcOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eTransfer,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eTransferRead, vk::AccessFlagBits::eShaderRead);

    if (!cmdScope.submitAndWait()) {
        staging.cleanup(context);
        return false;
    }

    VmaAllocationInfo allocInfo{};
    vmaGetAllocationInfo(context.getVmaAllocator(), staging.getAllocation(), &allocInfo);
    vmaInvalidateAllocation(context.getVmaAllocator(), staging.getAllocation(), 0, byteSize);

    const auto* halfData = static_cast<const uint16_t*>(allocInfo.pMappedData);
    if (!halfData) {
        staging.cleanup(context);
        return false;
    }

    outWidth = w;
    outHeight = h;
    outRgbaFloat.resize(pixelCount * 4u);
    for (size_t i = 0; i < pixelCount * 4u; ++i) {
        const float val = glm::unpackHalf1x16(halfData[i]);
        outRgbaFloat[i] = std::isfinite(val) ? val : 0.0f;
    }

    staging.cleanup(context);
    return true;
}

bool RenderBackbone::captureTonemappedRGBA8(VulkanContext& context, const LumenGISettings& settings, uint32_t& outWidth,
                                            uint32_t& outHeight, std::vector<uint8_t>& outRgba8) const {
    std::vector<float> hdr;
    if (!captureLinearHDR(context, outWidth, outHeight, hdr)) {
        return false;
    }

    const size_t pixelCount = static_cast<size_t>(outWidth) * outHeight;
    outRgba8.resize(pixelCount * 4u);

    const bool isDiagnostic = settings.debugView == DebugView::Albedo || settings.debugView == DebugView::Normals ||
                              settings.debugView == DebugView::RoughnessMetallic ||
                              settings.debugView == DebugView::MotionVectors;

    const float exposure = std::clamp(settings.exposure, 1e-5f, 1000.0f);

    for (size_t p = 0; p < pixelCount; ++p) {
        glm::vec3 c(hdr[p * 4u + 0], hdr[p * 4u + 1], hdr[p * 4u + 2]);
        glm::vec3 ldr;
        if (isDiagnostic) {
            ldr = glm::clamp(c, glm::vec3(0.0f), glm::vec3(1.0f));
        } else {
            const glm::vec3 exposed = glm::max(c, glm::vec3(0.0f)) * exposure;
            if (settings.tonemapMode == TonemapMode::ACES) {
                ldr = cpuTonemapACES(exposed);
            } else if (settings.tonemapMode == TonemapMode::AgX) {
                ldr = cpuTonemapAgX(exposed);
            } else {
                ldr = glm::clamp(exposed, glm::vec3(0.0f), glm::vec3(1.0f));
            }
        }
        outRgba8[p * 4u + 0] = static_cast<uint8_t>(std::clamp(linearToSrgb(ldr.r) * 255.0f + 0.5f, 0.0f, 255.0f));
        outRgba8[p * 4u + 1] = static_cast<uint8_t>(std::clamp(linearToSrgb(ldr.g) * 255.0f + 0.5f, 0.0f, 255.0f));
        outRgba8[p * 4u + 2] = static_cast<uint8_t>(std::clamp(linearToSrgb(ldr.b) * 255.0f + 0.5f, 0.0f, 255.0f));
        outRgba8[p * 4u + 3] = 255u;
    }
    return true;
}

bool RenderBackbone::saveScreenshotPNG(VulkanContext& context, const LumenGISettings& settings,
                                       const std::filesystem::path& outputPath) const {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> rgba8;
    if (!captureTonemappedRGBA8(context, settings, w, h, rgba8)) {
        return false;
    }
    if (outputPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outputPath.parent_path(), ec);
    }
    const int ok = stbi_write_png(outputPath.string().c_str(), static_cast<int>(w), static_cast<int>(h), 4,
                                  rgba8.data(), static_cast<int>(w * 4u));
    if (ok == 0) {
        SPDLOG_ERROR("RenderBackbone: stbi_write_png failed for '{}'", outputPath.string());
        return false;
    }
    SPDLOG_INFO("RenderBackbone: Saved PNG screenshot '{}' ({}x{})", outputPath.string(), w, h);
    return true;
}

bool RenderBackbone::saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const {
    uint32_t w = 0, h = 0;
    std::vector<float> rgba;
    if (!captureLinearHDR(context, w, h, rgba)) {
        return false;
    }
    if (outputPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outputPath.parent_path(), ec);
    }
    const char* err = nullptr;
    const int ret =
        SaveEXR(rgba.data(), static_cast<int>(w), static_cast<int>(h), 4, 0, outputPath.string().c_str(), &err);
    if (ret != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("RenderBackbone: SaveEXR failed for '{}': {}", outputPath.string(), err ? err : "unknown error");
        if (err) {
            FreeEXRErrorMessage(err);
        }
        return false;
    }
    SPDLOG_INFO("RenderBackbone: Saved linear HDR EXR '{}' ({}x{})", outputPath.string(), w, h);
    return true;
}

} // namespace usd_vk
