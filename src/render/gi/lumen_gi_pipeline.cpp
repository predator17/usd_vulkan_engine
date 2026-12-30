#include "render/gi/lumen_gi_pipeline.hpp"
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

constexpr uint32_t kMaxHiZMips = 8u;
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

uint32_t divUp(uint32_t a, uint32_t b) {
    return (a + b - 1u) / b;
}

void cmdImageBarrier(vk::CommandBuffer cmd, vk::Image image, vk::ImageLayout oldLayout, vk::ImageLayout newLayout,
                     vk::PipelineStageFlags srcStage, vk::PipelineStageFlags dstStage, vk::AccessFlags srcAccess,
                     vk::AccessFlags dstAccess, vk::ImageAspectFlags aspect = vk::ImageAspectFlagBits::eColor,
                     uint32_t baseMip = 0u, uint32_t mipCount = 1u) {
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

void cmdComputeMemoryBarrier(vk::CommandBuffer cmd,
                             vk::PipelineStageFlags srcStage = vk::PipelineStageFlagBits::eComputeShader,
                             vk::PipelineStageFlags dstStage = vk::PipelineStageFlagBits::eComputeShader,
                             vk::AccessFlags srcAccess = vk::AccessFlagBits::eShaderWrite,
                             vk::AccessFlags dstAccess = vk::AccessFlagBits::eShaderRead |
                                                         vk::AccessFlagBits::eShaderWrite) {
    vk::MemoryBarrier mb{};
    mb.setSrcAccessMask(srcAccess);
    mb.setDstAccessMask(dstAccess);
    cmd.pipelineBarrier(srcStage, dstStage, {}, 1, &mb, 0, nullptr, 0, nullptr);
}

// CPU-matching tonemap + exact IEC 61966-2-1 sRGB OETF for clean PNG screenshots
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

} // namespace

LumenGIPipeline::~LumenGIPipeline() {
    if (m_initialized && m_device) {
        static_cast<void>(vkDeviceWaitIdle(static_cast<VkDevice>(m_device)));
        destroyOwnedResources(m_device, m_allocator);
    }
}

vk::Extent2D LumenGIPipeline::computeEffectiveRenderExtent(vk::Extent2D displayExt) const {
    if (m_upscalerConfig.backend == UpscalerBackend::None) {
        return displayExt;
    }
    return TemporalUpscaler::computeRenderExtent(displayExt.width, displayExt.height, m_upscalerConfig.renderScale);
}

bool LumenGIPipeline::initialize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent) {
    if (m_initialized) {
        return true;
    }
    if (!context.isInitialized() || !swapchainRenderPass || extent.width == 0 || extent.height == 0) {
        SPDLOG_ERROR("LumenGIPipeline::initialize: Invalid VulkanContext, render pass, or extent");
        return false;
    }

    m_device = context.getDevice();
    m_allocator = context.getVmaAllocator();
    m_swapchainRenderPass = swapchainRenderPass;
    m_displayExtent = extent;
    m_renderExtent = computeEffectiveRenderExtent(extent);
    m_maxBindlessTextures = std::min(context.getMaxBindlessTextures(), kMaxBindlessTextures);
    m_lastWrittenBindlessCount = 0u;

    if (!m_gpuCullingUserOverridden) {
        m_gpuCullingEnabled = context.supportsDrawIndirectCount() && context.supportsDrawIndirectFirstInstance();
    }

    if (!createSamplers(context) || !createSurfaceCacheBuffers(context) || !createFrameUniformBuffers(context) ||
        !createCullReadbackBuffers(context) || !createSelectionAndPickBuffers(context) ||
        !createDescriptorLayoutsAndPool(context) || !createScreenSizedResources(context, m_renderExtent) ||
        !createPipelines(context, swapchainRenderPass)) {
        SPDLOG_ERROR("LumenGIPipeline::initialize: Failed during resource or pipeline creation");
        m_initialized = true;
        cleanup(context);
        return false;
    }

    if (!m_frustumCuller.initialize(context, 1024u, kMaxFramesInFlight)) {
        SPDLOG_WARN("LumenGIPipeline: GpuFrustumCuller init failed; GPU culling disabled");
        m_gpuCullingEnabled = false;
    }

    if (!m_temporalUpscaler.initialize(context, m_renderExtent.width, m_renderExtent.height, m_displayExtent.width,
                                       m_displayExtent.height, m_upscalerConfig)) {
        SPDLOG_WARN("LumenGIPipeline: TemporalUpscaler init failed; upscaling disabled");
        m_upscalerConfig.backend = UpscalerBackend::None;
        m_upscalerConfig.renderScale = 1.0f;
    }

    if (!m_threadedRecorder.initialize(context, kMaxFramesInFlight, 0u)) {
        SPDLOG_WARN("LumenGIPipeline: ThreadedCommandRecorder init failed; MT recording disabled");
        m_multithreadedRecording = false;
    }

    updateScreenDescriptorSets(m_device);
    m_frameCounter = 0u;
    m_lastWrittenParity = 0u;
    m_lastTonemapSlot = 0u;
    m_lastFrameUsedUpscaler = false;
    m_selectionMaskParity = 0u;
    m_selectionMaskLastResolvedRev = 0u;
    m_selectionMaskHistoryValid = false;
    m_lastFrameUsedSelectionMaskTaau = false;
    m_cullDataUploaded = false;
    m_pendingClearSurfaceCache = true;
    m_resetHistoryRequested = true;
    m_hasValidCaptureFrame = false;
    m_initialized = true;

    SPDLOG_INFO(
        "LumenGIPipeline: Initialized (render={}x{}, display={}x{}, Hi-Z mips={}, RT={}, GpuCull={}, Upscaler={})",
        m_renderExtent.width, m_renderExtent.height, m_displayExtent.width, m_displayExtent.height, m_hizMipLevels,
        m_rtPipelinesCreated ? "ON" : "OFF", m_gpuCullingEnabled ? "ON" : "OFF",
        TemporalUpscaler::getBackendName(getActiveUpscalerBackend()));
    return true;
}

void LumenGIPipeline::resetTemporalHistory() {
    m_resetHistoryRequested = true;
    m_selectionMaskHistoryValid = false;
    m_sceneDynamicCooldown = 0u;
    m_lightsChangedThisFrame = false;
    m_hasLastUnjitteredViewProj = false;
    if (m_temporalUpscaler.isInitialized()) {
        m_temporalUpscaler.resetHistory();
    }
}

void LumenGIPipeline::notifySceneDynamic(bool lightsChanged) {
    m_sceneDynamicCooldown = std::max(m_sceneDynamicCooldown, 24u);
    if (lightsChanged) {
        m_lightsChangedThisFrame = true;
    }
}

void LumenGIPipeline::setGpuCullingEnabled(bool enabled) {
    m_gpuCullingUserOverridden = true;
    m_gpuCullingEnabled = enabled;
}

bool LumenGIPipeline::setUpscalerConfig(VulkanContext& context, const UpscalerConfig& config) {
    UpscalerConfig clamped = config;
    clamped.renderScale = std::clamp(clamped.renderScale, 0.5f, 1.0f);
    clamped.sharpness = std::clamp(clamped.sharpness, 0.0f, 1.0f);

    const bool backendChanged = (clamped.backend != m_upscalerConfig.backend);
    m_upscalerConfig = clamped;

    if (!m_initialized) {
        return true;
    }

    if (m_temporalUpscaler.isInitialized()) {
        m_temporalUpscaler.setConfig(m_upscalerConfig);
    }

    const vk::Extent2D newRenderExtent = computeEffectiveRenderExtent(m_displayExtent);
    if (newRenderExtent.width != m_renderExtent.width || newRenderExtent.height != m_renderExtent.height) {
        context.waitIdle();
        destroyScreenSizedResources(m_device, m_allocator, /*destroyRenderPass=*/false);
        m_renderExtent = newRenderExtent;
        if (!createScreenSizedResources(context, m_renderExtent)) {
            SPDLOG_ERROR("LumenGIPipeline::setUpscalerConfig: Failed to recreate render targets ({}x{})",
                         m_renderExtent.width, m_renderExtent.height);
            return false;
        }
        if (m_temporalUpscaler.isInitialized()) {
            if (!m_temporalUpscaler.resize(context, m_renderExtent.width, m_renderExtent.height, m_displayExtent.width,
                                           m_displayExtent.height)) {
                SPDLOG_ERROR("LumenGIPipeline::setUpscalerConfig: Failed to resize TemporalUpscaler");
                return false;
            }
        }
        updateScreenDescriptorSets(m_device);
        m_resetHistoryRequested = true;
        m_hasValidCaptureFrame = false;
        m_lastFrameUsedUpscaler = false;
        m_selectionMaskParity = 0u;
        m_selectionMaskHistoryValid = false;
        m_lastFrameUsedSelectionMaskTaau = false;
    } else if (backendChanged) {
        resetTemporalHistory();
        m_lastFrameUsedSelectionMaskTaau = false;
    }
    return true;
}

bool LumenGIPipeline::resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, vk::Extent2D extent) {
    if (!m_initialized || extent.width == 0 || extent.height == 0) {
        return false;
    }

    const vk::RenderPass effectiveRenderPass = swapchainRenderPass ? swapchainRenderPass : m_swapchainRenderPass;
    if (!effectiveRenderPass) {
        SPDLOG_ERROR("LumenGIPipeline::resize: Missing swapchain render pass");
        return false;
    }

    context.waitIdle();
    destroyScreenSizedResources(m_device, m_allocator, /*destroyRenderPass=*/false);

    if (m_tonemapPipeline) {
        m_device.destroyPipeline(m_tonemapPipeline);
        m_tonemapPipeline = vk::Pipeline();
    }
    if (m_selectionHighlightPipeline) {
        m_device.destroyPipeline(m_selectionHighlightPipeline);
        m_selectionHighlightPipeline = vk::Pipeline();
    }

    m_displayExtent = extent;
    m_renderExtent = computeEffectiveRenderExtent(extent);
    m_swapchainRenderPass = effectiveRenderPass;

    if (!createScreenSizedResources(context, m_renderExtent) ||
        !createTonemapPipeline(context, m_swapchainRenderPass) ||
        !createSelectionHighlightPipeline(context, m_swapchainRenderPass)) {
        SPDLOG_ERROR("LumenGIPipeline::resize: Failed to recreate resources for {}x{} (render {}x{})",
                     m_displayExtent.width, m_displayExtent.height, m_renderExtent.width, m_renderExtent.height);
        return false;
    }

    if (m_temporalUpscaler.isInitialized()) {
        if (!m_temporalUpscaler.resize(context, m_renderExtent.width, m_renderExtent.height, m_displayExtent.width,
                                       m_displayExtent.height)) {
            SPDLOG_ERROR("LumenGIPipeline::resize: Failed to resize TemporalUpscaler");
            return false;
        }
    }

    updateScreenDescriptorSets(m_device);
    m_resetHistoryRequested = true;
    m_hasValidCaptureFrame = false;
    m_lastFrameUsedUpscaler = false;
    m_selectionMaskParity = 0u;
    m_selectionMaskHistoryValid = false;
    m_lastFrameUsedSelectionMaskTaau = false;
    return true;
}

bool LumenGIPipeline::resize(VulkanContext& context, vk::RenderPass swapchainRenderPass, uint32_t newWidth,
                             uint32_t newHeight) {
    return resize(context, swapchainRenderPass, vk::Extent2D{newWidth, newHeight});
}

bool LumenGIPipeline::resize(VulkanContext& context, uint32_t newWidth, uint32_t newHeight) {
    return resize(context, m_swapchainRenderPass, vk::Extent2D{newWidth, newHeight});
}

void LumenGIPipeline::destroyOwnedResources(vk::Device dev, VmaAllocator alloc) noexcept {
    destroyPipelines(dev);
    destroyScreenSizedResources(dev, alloc, /*destroyRenderPass=*/true);

    if (dev) {
        if (m_descriptorPool)
            dev.destroyDescriptorPool(m_descriptorPool);
        if (m_sceneSetLayout)
            dev.destroyDescriptorSetLayout(m_sceneSetLayout);
        if (m_hizSetLayout)
            dev.destroyDescriptorSetLayout(m_hizSetLayout);
        if (m_cacheSetLayout)
            dev.destroyDescriptorSetLayout(m_cacheSetLayout);
        if (m_gatherRtSetLayout)
            dev.destroyDescriptorSetLayout(m_gatherRtSetLayout);
        if (m_gatherFallbackSetLayout)
            dev.destroyDescriptorSetLayout(m_gatherFallbackSetLayout);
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
    m_hizSetLayout = vk::DescriptorSetLayout();
    m_cacheSetLayout = vk::DescriptorSetLayout();
    m_gatherRtSetLayout = vk::DescriptorSetLayout();
    m_gatherFallbackSetLayout = vk::DescriptorSetLayout();
    m_denoiseSetLayout = vk::DescriptorSetLayout();
    m_atrousSetLayout = vk::DescriptorSetLayout();
    m_tonemapSetLayout = vk::DescriptorSetLayout();
    m_selectionHighlightSetLayout = vk::DescriptorSetLayout();
    m_selectionMaskTaauSetLayout = vk::DescriptorSetLayout();
    m_marqueeSetLayout = vk::DescriptorSetLayout();
    m_rayPickSetLayout = vk::DescriptorSetLayout();
    m_nearestSampler = vk::Sampler();
    m_linearSampler = vk::Sampler();

    m_hizSets.clear();
    m_swapchainRenderPass = vk::RenderPass();
    m_device = vk::Device();
    m_allocator = VK_NULL_HANDLE;
    m_lastCullStats = GpuCullStats{};
    m_cullDataUploaded = false;
    m_lastFrameUsedUpscaler = false;
    m_hasValidCaptureFrame = false;
    m_lastWrittenBindlessCount = 0u;
    m_initialized = false;
}

void LumenGIPipeline::cleanup(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }

    vk::Device dev = context.getDevice() ? context.getDevice() : m_device;
    VmaAllocator alloc = (context.getVmaAllocator() != VK_NULL_HANDLE) ? context.getVmaAllocator() : m_allocator;

    if (context.isInitialized() && dev) {
        context.waitIdle();
    }

    m_threadedRecorder.cleanup(context);
    m_temporalUpscaler.cleanup(context);
    m_frustumCuller.cleanup(context);

    m_cacheCells.cleanup(context);
    for (auto& b : m_cacheTotal)
        b.cleanup(context);
    for (auto& b : m_cacheIndirect)
        b.cleanup(context);
    for (auto& u : m_frameUBOs)
        u.cleanup(context);
    for (auto& c : m_cullCountReadback)
        c.cleanup(context);
    m_cullCountMapped.fill(nullptr);
    m_cullSlotRecorded.fill(false);

    for (auto& b : m_selectionMaskBuffers)
        b.cleanup(context);
    m_selectionMaskMapped.fill(nullptr);
    m_selectionMaskSlotRev.fill(0u);
    m_selectionMaskCpuWords.clear();
    m_selectionMaskCpuRev = 0u;
    m_selectionMaskLastResolvedRev = 0u;
    m_selectionMaskWordCapacity = 0u;
    m_selectionMaskInstanceCount = 0u;
    m_selectionMaskParity = 0u;
    m_selectionHasAny = false;
    m_selectionMaskHistoryValid = false;
    m_lastFrameUsedSelectionMaskTaau = false;

    for (auto& b : m_pointPickReadback)
        b.cleanup(context);
    m_pointPickMapped.fill(nullptr);
    m_pointPickSyncReadback.cleanup(context);
    m_pointPickSyncMapped = nullptr;

    for (auto& b : m_marqueeGpuBitset)
        b.cleanup(context);
    for (auto& b : m_marqueeReadback)
        b.cleanup(context);
    m_marqueeReadbackMapped.fill(nullptr);
    m_marqueeWordCapacity = 0u;

    for (auto& b : m_rayPickGpuResult)
        b.cleanup(context);
    for (auto& b : m_rayPickReadback)
        b.cleanup(context);
    m_rayPickReadbackMapped.fill(nullptr);

    m_lastJitterUV = glm::vec2(0.0f);
    m_lastInstanceCount = 0u;

    destroyOwnedResources(dev, alloc);
}

bool LumenGIPipeline::createSamplers(VulkanContext& context) {
    vk::Device dev = context.getDevice();

    vk::SamplerCreateInfo nearest{};
    nearest.setMagFilter(vk::Filter::eNearest);
    nearest.setMinFilter(vk::Filter::eNearest);
    nearest.setMipmapMode(vk::SamplerMipmapMode::eNearest);
    nearest.setAddressModeU(vk::SamplerAddressMode::eClampToEdge);
    nearest.setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
    nearest.setAddressModeW(vk::SamplerAddressMode::eClampToEdge);
    nearest.setMaxLod(static_cast<float>(kMaxHiZMips));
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
    linear.setMaxLod(1.0f);
    if (dev.createSampler(&linear, nullptr, &m_linearSampler) != vk::Result::eSuccess) {
        return false;
    }
    return true;
}

bool LumenGIPipeline::createSurfaceCacheBuffers(VulkanContext& context) {
    const vk::BufferUsageFlags usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst;

    if (!m_cacheCells.createVma(context, sizeof(GpuSurfaceCacheCell) * kSurfaceCacheCapacity, usage,
                                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
        return false;
    }
    for (uint32_t i = 0; i < 2; ++i) {
        if (!m_cacheTotal[i].createVma(context, sizeof(glm::vec4) * kSurfaceCacheCapacity, usage,
                                       VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE) ||
            !m_cacheIndirect[i].createVma(context, sizeof(glm::vec4) * kSurfaceCacheCapacity, usage,
                                          VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE)) {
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
    return cmdScope.submitAndWait();
}

bool LumenGIPipeline::createFrameUniformBuffers(VulkanContext& context) {
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (!m_frameUBOs[i].create(context, sizeof(GpuFrameUniforms))) {
            return false;
        }
    }
    return true;
}

bool LumenGIPipeline::createCullReadbackBuffers(VulkanContext& context) {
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

bool LumenGIPipeline::createSelectionAndPickBuffers(VulkanContext& context) {
    VmaAllocator alloc = context.getVmaAllocator();

    // 1. 2-bit-per-instance selection state SSBOs (persistently mapped, ring-buffered per frame-in-flight)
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

    // 2. 1x1 G-Buffer Object/Prim ID readback buffers (8 bytes = uvec2)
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

    // 3. Bitset marquee SSBOs + host-visible readback buffers (initial 65,536 instances = 8 KB)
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

    // 4. Hardware-RT single-ray pick output & readback buffers (16 bytes = uvec4)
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

bool LumenGIPipeline::createDescriptorLayoutsAndPool(VulkanContext& context) {
    vk::Device dev = context.getDevice();
    const bool hwRT = context.supportsRayTracing();

    auto makeLayout = [&](const std::vector<vk::DescriptorSetLayoutBinding>& bindings,
                          vk::DescriptorSetLayout& outLayout) -> bool {
        vk::DescriptorSetLayoutCreateInfo info{};
        info.setBindingCount(static_cast<uint32_t>(bindings.size()));
        info.setPBindings(bindings.data());
        return dev.createDescriptorSetLayout(&info, nullptr, &outLayout) == vk::Result::eSuccess;
    };

    // Set 0: Global Scene Set (UBO + Materials + Lights + Instances + SubMeshRefs + Bindless Textures + UDIM Table)
    const bool usePartiallyBound = context.supportsDescriptorBindingPartiallyBound();
    const bool useUpdateAfterBind = context.supportsDescriptorBindingSampledImageUpdateAfterBind();
    {
        const auto allStages =
            vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute;
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eUniformBuffer, 1, allStages},
            {1, vk::DescriptorType::eStorageBuffer, 1,
             vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageBuffer, 1,
             vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eStorageBuffer, 1, allStages},
            {4, vk::DescriptorType::eStorageBuffer, 1,
             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eCombinedImageSampler, m_maxBindlessTextures,
             vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eStorageBuffer, 1,
             vk::ShaderStageFlagBits::eFragment | vk::ShaderStageFlagBits::eCompute},
        };

        vk::DescriptorBindingFlags bindlessFlags{};
        if (usePartiallyBound) {
            bindlessFlags |= vk::DescriptorBindingFlagBits::ePartiallyBound;
        }
        if (useUpdateAfterBind) {
            bindlessFlags |= vk::DescriptorBindingFlagBits::eUpdateAfterBind;
        }

        std::array<vk::DescriptorBindingFlags, 7> flagsArr = {
            vk::DescriptorBindingFlags{}, vk::DescriptorBindingFlags{}, vk::DescriptorBindingFlags{},
            vk::DescriptorBindingFlags{}, vk::DescriptorBindingFlags{}, bindlessFlags,
            vk::DescriptorBindingFlags{},
        };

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

    // Pass 2: Hi-Z Build
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_hizSetLayout))
            return false;
    }

    // Pass 3 & 4a: RT Surface Cache & Gather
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

    // Pass 4b: Fallback Gather (Non-RT)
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

    // Pass 5b: À-Trous Spatial Filter (Direct + Diff + Spec) + Compose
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

    // Pass 6b: Post-Tonemap Selection Highlight Overlay (gObjectId + selectionMaskWords + resolvedSelectionMask)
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

    // Selection Marquee Compute (gObjectId + lock-free per-instance hit bitset SSBO)
    {
        std::vector<vk::DescriptorSetLayoutBinding> b = {
            {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        };
        if (!makeLayout(b, m_marqueeSetLayout))
            return false;
    }

    // Selection Hardware-RT Single-Ray Pick Compute (topLevelAS + uvec4 result SSBO)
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
        {vk::DescriptorType::eStorageBuffer, 128},
        {vk::DescriptorType::eCombinedImageSampler, m_maxBindlessTextures * kMaxFramesInFlight + 360},
        {vk::DescriptorType::eStorageImage, 160},
    };
    if (hwRT) {
        poolSizes.emplace_back(vk::DescriptorType::eAccelerationStructureKHR, 24u);
    }

    vk::DescriptorPoolCreateInfo poolInfo{};
    if (useUpdateAfterBind) {
        poolInfo.setFlags(vk::DescriptorPoolCreateFlagBits::eUpdateAfterBind);
    }
    poolInfo.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size()));
    poolInfo.setPPoolSizes(poolSizes.data());
    poolInfo.setMaxSets(128);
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
        if (!allocSet(m_sceneSetLayout, m_sceneSets[i]))
            return false;
        if (!allocSet(m_tonemapSetLayout, m_tonemapUpscaledSets[i]))
            return false;
        for (uint32_t p = 0; p < 2; ++p) {
            if (!allocSet(m_selectionHighlightSetLayout, m_selectionHighlightSets[i][p]))
                return false;
            if (!allocSet(m_selectionMaskTaauSetLayout, m_selectionMaskTaauSets[i][p]))
                return false;
        }
        if (!allocSet(m_marqueeSetLayout, m_marqueeSets[i]))
            return false;
        if (hwRT) {
            if (!allocSet(m_rayPickSetLayout, m_rayPickSets[i]))
                return false;
        }
    }
    m_hizSets.resize(kMaxHiZMips);
    for (uint32_t m = 0; m < kMaxHiZMips; ++m) {
        if (!allocSet(m_hizSetLayout, m_hizSets[m]))
            return false;
    }
    for (uint32_t p = 0; p < 2; ++p) {
        if (hwRT) {
            if (!allocSet(m_cacheSetLayout, m_cacheSets[p]))
                return false;
            if (!allocSet(m_gatherRtSetLayout, m_gatherRtSets[p]))
                return false;
        }
        if (!allocSet(m_gatherFallbackSetLayout, m_gatherFallbackSets[p]))
            return false;
        if (!allocSet(m_denoiseSetLayout, m_denoiseSets[p]))
            return false;
        for (uint32_t s = 0; s < 4; ++s) {
            if (!allocSet(m_atrousSetLayout, m_atrousSets[p][s]))
                return false;
        }
        if (!allocSet(m_tonemapSetLayout, m_tonemapSets[p]))
            return false;
    }

    return true;
}

bool LumenGIPipeline::createImage2D(VulkanContext& context, uint32_t width, uint32_t height, uint32_t mipLevels,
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

void LumenGIPipeline::destroyImage(vk::Device device, VmaAllocator allocator, GpuImage& img) {
    if (device && img.view) {
        device.destroyImageView(img.view);
    }
    if (allocator != VK_NULL_HANDLE && img.image && img.allocation != VK_NULL_HANDLE) {
        vmaDestroyImage(allocator, static_cast<VkImage>(img.image), img.allocation);
    }
    img = GpuImage{};
}

bool LumenGIPipeline::createScreenSizedResources(VulkanContext& context, vk::Extent2D extent) {
    const uint32_t w = extent.width;
    const uint32_t h = extent.height;

    const auto gColorUsage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled;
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
                       m_gDepth)) {
        return false;
    }

    m_hizMipLevels = std::min(kMaxHiZMips, TextureManager::computeMipLevels(w, h));
    if (!createImage2D(context, w, h, m_hizMipLevels, vk::Format::eR32G32Sfloat, compUsage,
                       vk::ImageAspectFlagBits::eColor, m_hizPyramid)) {
        return false;
    }
    m_hizMipViews.resize(m_hizMipLevels);
    for (uint32_t m = 0; m < m_hizMipLevels; ++m) {
        vk::ImageViewCreateInfo vi{};
        vi.setImage(m_hizPyramid.image);
        vi.setViewType(vk::ImageViewType::e2D);
        vi.setFormat(vk::Format::eR32G32Sfloat);
        vi.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, m, 1, 0, 1});
        if (m_device.createImageView(&vi, nullptr, &m_hizMipViews[m]) != vk::Result::eSuccess) {
            return false;
        }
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
        if (!createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_accumDirect[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_accumDiff[i]) ||
            !createImage2D(context, w, h, 1, vk::Format::eR32G32B32A32Sfloat, compUsage,
                           vk::ImageAspectFlagBits::eColor, m_accumSpec[i]) ||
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
    auto clearToReadOnly = [&](const GpuImage& img) {
        cmdImageBarrier(cmd, img.image, vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer, {},
                        vk::AccessFlagBits::eTransferWrite, vk::ImageAspectFlagBits::eColor, 0, img.mipLevels);
        vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, img.mipLevels, 0, 1};
        cmd.clearColorImage(img.image, vk::ImageLayout::eTransferDstOptimal, &zeroClear, 1, &range);
        cmdImageBarrier(cmd, img.image, vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead,
                        vk::ImageAspectFlagBits::eColor, 0, img.mipLevels);
    };

    clearToReadOnly(m_hizPyramid);
    clearToReadOnly(m_directEmissive);
    clearToReadOnly(m_rawIndirectDiff);
    clearToReadOnly(m_rawIndirectSpec);
    for (uint32_t i = 0; i < 2; ++i) {
        clearToReadOnly(m_accumDirect[i]);
        clearToReadOnly(m_accumDiff[i]);
        clearToReadOnly(m_accumSpec[i]);
        clearToReadOnly(m_historyGeo[i]);
        clearToReadOnly(m_atrousDirect[i]);
        clearToReadOnly(m_atrousDiff[i]);
        clearToReadOnly(m_atrousSpec[i]);
        clearToReadOnly(m_hdrDisplay[i]);
        clearToReadOnly(m_selectionMaskResolved[i]);
    }

    return cmdScope.submitAndWait();
}

void LumenGIPipeline::destroyScreenSizedResources(vk::Device device, VmaAllocator allocator, bool destroyRenderPass) {
    if (device) {
        if (m_gbufferFramebuffer)
            device.destroyFramebuffer(m_gbufferFramebuffer);
        if (destroyRenderPass && m_gbufferRenderPass)
            device.destroyRenderPass(m_gbufferRenderPass);
        for (auto& mv : m_hizMipViews) {
            if (mv)
                device.destroyImageView(mv);
        }
    }
    m_gbufferFramebuffer = vk::Framebuffer();
    if (destroyRenderPass) {
        m_gbufferRenderPass = vk::RenderPass();
    }
    m_hizMipViews.clear();

    destroyImage(device, allocator, m_gWorldPosDepth);
    destroyImage(device, allocator, m_gNormalRough);
    destroyImage(device, allocator, m_gAlbedoMetal);
    destroyImage(device, allocator, m_gEmissiveMatId);
    destroyImage(device, allocator, m_gMotionGeoNorm);
    destroyImage(device, allocator, m_gObjectId);
    destroyImage(device, allocator, m_gDepth);
    destroyImage(device, allocator, m_hizPyramid);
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
}

bool LumenGIPipeline::createGBufferRenderPassAndFramebuffer(VulkanContext& context) {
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

vk::ShaderModule LumenGIPipeline::createShaderModuleFromSpirv(vk::Device device,
                                                              const std::vector<uint32_t>& spirv) const {
    return usd_vk::createShaderModuleFromSpirv(device, spirv);
}

vk::ShaderModule LumenGIPipeline::loadComputeOrGraphicsShader(VulkanContext& context, const std::string& relGlslPath,
                                                              const std::string& relSpvPath, bool isCompute,
                                                              bool isVertex) {
    const Shader::Stage stage =
        isCompute ? Shader::Stage::Compute : (isVertex ? Shader::Stage::Vertex : Shader::Stage::Fragment);
    return usd_vk::loadShaderModule(context.getDevice(), relGlslPath, relSpvPath, stage, "LumenGIPipeline");
}

bool LumenGIPipeline::createTonemapPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass) {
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

bool LumenGIPipeline::createSelectionHighlightPipeline(VulkanContext& context, vk::RenderPass swapchainRenderPass) {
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

bool LumenGIPipeline::createPipelines(VulkanContext& context, vk::RenderPass swapchainRenderPass) {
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

    if (!makeCompute({m_hizSetLayout}, 32, "src/shaders/gi/hiz_build.comp", "shaders/gi/hiz_build.comp.spv",
                     m_hizPipelineLayout, m_hizPipeline)) {
        return false;
    }

    m_rtPipelinesCreated = false;
    if (context.supportsRayTracing()) {
        if (!makeCompute({m_sceneSetLayout, m_cacheSetLayout}, 16, "src/shaders/gi/surface_cache_update.comp",
                         "shaders/gi/surface_cache_update.comp.spv", m_cachePipelineLayout, m_cachePipeline)) {
            return false;
        }
        if (!makeCompute({m_sceneSetLayout, m_gatherRtSetLayout}, 0, "src/shaders/gi/lumen_gather.comp",
                         "shaders/gi/lumen_gather.comp.spv", m_gatherRtPipelineLayout, m_gatherRtPipeline)) {
            return false;
        }
        if (!makeCompute({m_sceneSetLayout, m_rayPickSetLayout}, sizeof(RayPickPush),
                         "src/shaders/gi/selection_ray_pick.comp", "shaders/gi/selection_ray_pick.comp.spv",
                         m_rayPickPipelineLayout, m_rayPickPipeline)) {
            return false;
        }
        m_rtPipelinesCreated = true;
    }

    if (!makeCompute({m_marqueeSetLayout}, sizeof(MarqueePush), "src/shaders/gi/selection_marquee.comp",
                     "shaders/gi/selection_marquee.comp.spv", m_marqueePipelineLayout, m_marqueePipeline)) {
        return false;
    }

    if (!makeCompute({m_selectionMaskTaauSetLayout}, sizeof(SelectionMaskTaauPush),
                     "src/shaders/gi/selection_mask_taau.comp", "shaders/gi/selection_mask_taau.comp.spv",
                     m_selectionMaskTaauPipelineLayout, m_selectionMaskTaauPipeline)) {
        return false;
    }

    if (!makeCompute({m_sceneSetLayout, m_gatherFallbackSetLayout}, 0, "src/shaders/gi/lumen_gather_fallback.comp",
                     "shaders/gi/lumen_gather_fallback.comp.spv", m_gatherFallbackPipelineLayout,
                     m_gatherFallbackPipeline)) {
        return false;
    }

    if (!makeCompute({m_sceneSetLayout, m_denoiseSetLayout}, 0, "src/shaders/gi/lumen_denoise.comp",
                     "shaders/gi/lumen_denoise.comp.spv", m_denoisePipelineLayout, m_denoisePipeline)) {
        return false;
    }

    if (!makeCompute({m_sceneSetLayout, m_atrousSetLayout}, 16, "src/shaders/gi/lumen_atrous.comp",
                     "shaders/gi/lumen_atrous.comp.spv", m_atrousPipelineLayout, m_atrousPipeline)) {
        return false;
    }

    return createTonemapPipeline(context, swapchainRenderPass) &&
           createSelectionHighlightPipeline(context, swapchainRenderPass);
}

bool LumenGIPipeline::reloadShadersFromSource(VulkanContext& context, const std::filesystem::path& shaderDir,
                                              std::string& outError) {
    if (!m_initialized || !m_device) {
        outError = "LumenGIPipeline is not initialized";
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

    // Compile EVERY stage first BEFORE touching any live Vulkan pipeline (atomic error recovery!)
    std::vector<uint32_t> gbVert, gbFrag, hizComp, cacheComp, gatherRtComp, gatherFbComp, denoiseComp, atrousComp,
        tmVert, tmFrag, selHlFrag, selMaskTaauComp, marqueeComp, rayPickComp;
    if (!compile("gbuffer.vert", Shader::Stage::Vertex, gbVert) ||
        !compile("gbuffer.frag", Shader::Stage::Fragment, gbFrag) ||
        !compile("gi/hiz_build.comp", Shader::Stage::Compute, hizComp) ||
        !compile("gi/lumen_gather_fallback.comp", Shader::Stage::Compute, gatherFbComp) ||
        !compile("gi/lumen_denoise.comp", Shader::Stage::Compute, denoiseComp) ||
        !compile("gi/lumen_atrous.comp", Shader::Stage::Compute, atrousComp) ||
        !compile("tonemap.vert", Shader::Stage::Vertex, tmVert) ||
        !compile("tonemap.frag", Shader::Stage::Fragment, tmFrag) ||
        !compile("selection_highlight.frag", Shader::Stage::Fragment, selHlFrag) ||
        !compile("gi/selection_mask_taau.comp", Shader::Stage::Compute, selMaskTaauComp) ||
        !compile("gi/selection_marquee.comp", Shader::Stage::Compute, marqueeComp)) {
        return false;
    }
    if (m_rtPipelinesCreated) {
        if (!compile("gi/surface_cache_update.comp", Shader::Stage::Compute, cacheComp) ||
            !compile("gi/lumen_gather.comp", Shader::Stage::Compute, gatherRtComp) ||
            !compile("gi/selection_ray_pick.comp", Shader::Stage::Compute, rayPickComp)) {
            return false;
        }
    }

    // Build replacement pipelines while keeping existing pipelines untouched until all succeed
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

    vk::Pipeline newGbuf, newHiz, newCache, newGatherRt, newGatherFb, newDenoise, newAtrous, newTonemap, newSelHl,
        newSelMaskTaau, newMarquee, newRayPick;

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
        dev.destroyShaderModule(vMod);
        dev.destroyShaderModule(fMod);
        if (res != vk::Result::eSuccess || !pipe) {
            outError = "Failed to rebuild G-Buffer pipeline";
            return false;
        }
        newGbuf = pipe;
        newPipes.push_back(pipe);
    }

    if (!rebuildCompute(m_hizPipelineLayout, hizComp, newHiz) ||
        !rebuildCompute(m_gatherFallbackPipelineLayout, gatherFbComp, newGatherFb) ||
        !rebuildCompute(m_denoisePipelineLayout, denoiseComp, newDenoise) ||
        !rebuildCompute(m_atrousPipelineLayout, atrousComp, newAtrous) ||
        !rebuildCompute(m_selectionMaskTaauPipelineLayout, selMaskTaauComp, newSelMaskTaau) ||
        !rebuildCompute(m_marqueePipelineLayout, marqueeComp, newMarquee)) {
        destroyNew();
        outError = "Failed to rebuild GI compute pipelines";
        return false;
    }

    if (m_rtPipelinesCreated) {
        if (!rebuildCompute(m_cachePipelineLayout, cacheComp, newCache) ||
            !rebuildCompute(m_gatherRtPipelineLayout, gatherRtComp, newGatherRt) ||
            !rebuildCompute(m_rayPickPipelineLayout, rayPickComp, newRayPick)) {
            destroyNew();
            outError = "Failed to rebuild RT compute pipelines";
            return false;
        }
    }

    // Tonemap
    {
        vk::ShaderModule vMod = createShaderModuleFromSpirv(dev, tmVert);
        vk::ShaderModule fMod = createShaderModuleFromSpirv(dev, tmFrag);
        if (!vMod || !fMod) {
            if (vMod)
                dev.destroyShaderModule(vMod);
            if (fMod)
                dev.destroyShaderModule(fMod);
            destroyNew();
            outError = "Failed to create tonemap shader modules";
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
        pci.setRenderPass(m_swapchainRenderPass);
        pci.setSubpass(0);
        auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
        dev.destroyShaderModule(vMod);
        dev.destroyShaderModule(fMod);
        if (res != vk::Result::eSuccess || !pipe) {
            destroyNew();
            outError = "Failed to rebuild tonemap pipeline";
            return false;
        }
        newTonemap = pipe;
        newPipes.push_back(pipe);
    }

    // Selection Highlight Overlay
    {
        vk::ShaderModule vMod = createShaderModuleFromSpirv(dev, tmVert);
        vk::ShaderModule fMod = createShaderModuleFromSpirv(dev, selHlFrag);
        if (!vMod || !fMod) {
            if (vMod)
                dev.destroyShaderModule(vMod);
            if (fMod)
                dev.destroyShaderModule(fMod);
            destroyNew();
            outError = "Failed to create selection highlight shader modules";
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
        pci.setRenderPass(m_swapchainRenderPass);
        pci.setSubpass(0);
        auto [res, pipe] = dev.createGraphicsPipeline(nullptr, pci);
        dev.destroyShaderModule(vMod);
        dev.destroyShaderModule(fMod);
        if (res != vk::Result::eSuccess || !pipe) {
            destroyNew();
            outError = "Failed to rebuild selection highlight pipeline";
            return false;
        }
        newSelHl = pipe;
        newPipes.push_back(pipe);
    }

    // All new pipelines succeeded -> waitIdle, swap cleanly, destroy old pipelines
    context.waitIdle();
    auto swapPipe = [&](vk::Pipeline& dst, vk::Pipeline src) {
        if (dst)
            dev.destroyPipeline(dst);
        dst = src;
    };
    swapPipe(m_gbufferPipeline, newGbuf);
    swapPipe(m_hizPipeline, newHiz);
    swapPipe(m_gatherFallbackPipeline, newGatherFb);
    swapPipe(m_denoisePipeline, newDenoise);
    swapPipe(m_atrousPipeline, newAtrous);
    swapPipe(m_tonemapPipeline, newTonemap);
    swapPipe(m_selectionHighlightPipeline, newSelHl);
    swapPipe(m_selectionMaskTaauPipeline, newSelMaskTaau);
    swapPipe(m_marqueePipeline, newMarquee);
    if (m_rtPipelinesCreated) {
        swapPipe(m_cachePipeline, newCache);
        swapPipe(m_gatherRtPipeline, newGatherRt);
        swapPipe(m_rayPickPipeline, newRayPick);
    }

    resetTemporalHistory();
    requestClearSurfaceCache();
    outError.clear();
    return true;
}

void LumenGIPipeline::destroyPipelines(vk::Device device) {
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
    dp(m_hizPipeline);
    dpl(m_hizPipelineLayout);
    dp(m_cachePipeline);
    dpl(m_cachePipelineLayout);
    dp(m_gatherRtPipeline);
    dpl(m_gatherRtPipelineLayout);
    dp(m_gatherFallbackPipeline);
    dpl(m_gatherFallbackPipelineLayout);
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
    m_rtPipelinesCreated = false;
}

void LumenGIPipeline::updateScreenDescriptorSets(vk::Device device) {
    auto imgInfo = [&](vk::ImageView v, vk::Sampler s, vk::ImageLayout l) { return vk::DescriptorImageInfo{s, v, l}; };
    auto bufInfo = [&](vk::Buffer b) { return vk::DescriptorBufferInfo{b, 0, VK_WHOLE_SIZE}; };

    for (uint32_t m = 0; m < m_hizMipLevels; ++m) {
        vk::DescriptorImageInfo d0 = imgInfo(m_gDepth.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        // On mip 0, hiz_build.comp reads srcDepthTex and returns early without sampling srcMipImg.
        // Bind a disjoint mip view (mip 1 when available) to binding 1 so bindings 1 and 2 never alias mip 0.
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
            imgInfo(m_gWorldPosDepth.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g1 =
            imgInfo(m_gNormalRough.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g2 =
            imgInfo(m_gAlbedoMetal.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g3 =
            imgInfo(m_gEmissiveMatId.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo g4 =
            imgInfo(m_gMotionGeoNorm.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo hz =
            imgInfo(m_hizPyramid.view, m_nearestSampler, vk::ImageLayout::eShaderReadOnlyOptimal);
        vk::DescriptorImageInfo ph =
            imgInfo(m_hdrDisplay[prev].view, m_linearSampler, vk::ImageLayout::eShaderReadOnlyOptimal);

        vk::DescriptorImageInfo outDir = imgInfo(m_directEmissive.view, vk::Sampler(), vk::ImageLayout::eGeneral);
        vk::DescriptorImageInfo outDiff = imgInfo(m_rawIndirectDiff.view, vk::Sampler(), vk::ImageLayout::eGeneral);
        vk::DescriptorImageInfo outSpec = imgInfo(m_rawIndirectSpec.view, vk::Sampler(), vk::ImageLayout::eGeneral);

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

        {
            std::array<vk::WriteDescriptorSet, 10> wfb = {
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 1, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &g0},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 2, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &g1},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 3, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &g2},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 4, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &g3},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 5, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &g4},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 6, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &hz},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 7, 0, 1, vk::DescriptorType::eCombinedImageSampler,
                                       &ph},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 11, 0, 1, vk::DescriptorType::eStorageImage, &outDir},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 12, 0, 1, vk::DescriptorType::eStorageImage, &outDiff},
                vk::WriteDescriptorSet{m_gatherFallbackSets[p], 13, 0, 1, vk::DescriptorType::eStorageImage, &outSpec},
            };
            device.updateDescriptorSets(static_cast<uint32_t>(wfb.size()), wfb.data(), 0, nullptr);
        }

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

                std::array<vk::WriteDescriptorSet, 14> wa = {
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
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 11, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                           &bCells},
                    vk::WriteDescriptorSet{m_atrousSets[p][pass], 12, 0, 1, vk::DescriptorType::eStorageBuffer, nullptr,
                                           &bTotCurr},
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

void LumenGIPipeline::updateSelectionMaskDescriptors(vk::Device device) {
    if (!device || !m_gObjectId.valid() || !m_gDepth.valid() || !m_gMotionGeoNorm.valid() ||
        !m_selectionMaskResolved[0].valid() || !m_selectionMaskResolved[1].valid()) {
        return;
    }
    vk::DescriptorImageInfo objIdInfo{m_nearestSampler, m_gObjectId.view, vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::DescriptorImageInfo depthInfo{m_nearestSampler, m_gDepth.view, vk::ImageLayout::eShaderReadOnlyOptimal};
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
}

void LumenGIPipeline::updateMarqueeDescriptors(vk::Device device) {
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

void LumenGIPipeline::updateRayPickResultDescriptors(vk::Device device) {
    if (!device || !m_rtPipelinesCreated) {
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

void LumenGIPipeline::stageCullInstances(VulkanContext& context, const SceneGpuBridge& bridge) {
    if (!m_initialized || !m_frustumCuller.isInitialized()) {
        return;
    }
    const std::vector<GpuCullInstance> cullInsts =
        bridge.buildStandardCullInstances(bridge.isMaterialXLiveShadersEnabled());
    m_frustumCuller.stageInstances(context, cullInsts);
    m_cullDataUploaded = true;
}

void LumenGIPipeline::updateCullInstances(VulkanContext& context, const SceneGpuBridge& bridge) {
    stageCullInstances(context, bridge);
}

void LumenGIPipeline::collectCompletedCullStats(VulkanContext& context, uint32_t frameSlot) {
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

bool LumenGIPipeline::canDispatchAsyncComputeCull(const VulkanContext& context, const SceneGpuBridge& bridge) const {
    return m_initialized && m_gpuCullingEnabled && !m_multithreadedRecording && m_cullDataUploaded &&
           context.supportsDrawIndirectCount() && context.supportsDrawIndirectFirstInstance() &&
           m_frustumCuller.isInitialized() && m_frustumCuller.getInstanceCount() > 0u && bridge.hasMergedGeometry();
}

void LumenGIPipeline::recordAsyncComputeCull(vk::CommandBuffer computeCmd, const VulkanContext& context,
                                             const glm::mat4& unjitteredViewProj, uint32_t frameSlot) {
    (void)context;
    if (!m_initialized || !computeCmd || !m_frustumCuller.isInitialized()) {
        return;
    }

    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    // GpuFrustumCuller indirect/count buffers are ring-buffered per frame-in-flight and use
    // VK_SHARING_MODE_CONCURRENT when a dedicated compute queue exists; cross-queue visibility
    // is guaranteed by the timeline semaphore signal -> wait between compute and graphics queues.
    m_frustumCuller.recordCull(computeCmd, unjitteredViewProj, /*enableCulling=*/true, slot);
}

void LumenGIPipeline::invalidateCullSlot(uint32_t frameSlot) {
    if (!m_initialized || !m_frustumCuller.isInitialized()) {
        return;
    }
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    m_frustumCuller.invalidateSlotUpload(slot);
    m_cullSlotRecorded[slot] = false;
}

void LumenGIPipeline::updateSceneDescriptors(VulkanContext& context, const SceneGpuBridge& bridge,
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

    for (uint32_t f = 0; f < kMaxFramesInFlight; ++f) {
        vk::DescriptorBufferInfo uboBuf{m_frameUBOs[f].getBuffer(), 0, sizeof(GpuFrameUniforms)};
        std::vector<vk::WriteDescriptorSet> writes;
        writes.reserve(7u);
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
        dev.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }

    if (m_rtPipelinesCreated && bridge.getAccelStructures().hasValidTLAS()) {
        vk::AccelerationStructureKHR tlas = bridge.getAccelStructures().getTLAS();
        vk::WriteDescriptorSetAccelerationStructureKHR asWrite{};
        asWrite.setAccelerationStructureCount(1);
        asWrite.setPAccelerationStructures(&tlas);

        for (uint32_t p = 0; p < 2; ++p) {
            vk::WriteDescriptorSet wCache{};
            wCache.setDstSet(m_cacheSets[p]);
            wCache.setDstBinding(0);
            wCache.setDescriptorCount(1);
            wCache.setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR);
            wCache.setPNext(&asWrite);

            vk::WriteDescriptorSet wGather{};
            wGather.setDstSet(m_gatherRtSets[p]);
            wGather.setDstBinding(0);
            wGather.setDescriptorCount(1);
            wGather.setDescriptorType(vk::DescriptorType::eAccelerationStructureKHR);
            wGather.setPNext(&asWrite);

            std::array<vk::WriteDescriptorSet, 2> w = {wCache, wGather};
            dev.updateDescriptorSets(static_cast<uint32_t>(w.size()), w.data(), 0, nullptr);
        }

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

void LumenGIPipeline::recordPreSwapchainPasses(vk::CommandBuffer cmd, VulkanContext& context, uint32_t frameSlot,
                                               SceneGpuBridge& bridge, const GpuFrameUniforms& frameUniforms,
                                               const glm::mat4& unjitteredViewProj, const LumenGISettings& settings,
                                               GpuProfiler* profiler, bool asyncCullExecuted) {
    if (!m_initialized) {
        return;
    }

    auto beginScope = [&](std::string_view name) {
        if (profiler)
            profiler->beginScope(cmd, frameSlot, name);
    };
    auto endScope = [&](std::string_view name) {
        if (profiler)
            profiler->endScope(cmd, frameSlot, name);
    };

    const uint32_t parity = m_frameCounter & 1u;
    const uint32_t slot = frameSlot % kMaxFramesInFlight;
    const bool useRT = m_rtPipelinesCreated && !settings.forceDisableRT && bridge.isRayTracingActive() &&
                       bridge.getAccelStructures().hasValidTLAS();

    // Detect unjittered camera motion or GI parameter changes cleanly (immune to TAAU Halton jitter!)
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

    GpuFrameUniforms ubo = frameUniforms;
    ubo.counts.w = m_frameCounter;
    if (m_resetHistoryRequested) {
        ubo.flags.z |= kFrameFlagResetHistory;
    }
    if (useRT) {
        ubo.flags.z |= kFrameFlagRTActive;
    } else {
        ubo.flags.z &= ~kFrameFlagRTActive;
    }
    if (sceneDynamic) {
        ubo.flags.z |= kFrameFlagSceneDynamic;
    } else {
        ubo.flags.z &= ~kFrameFlagSceneDynamic;
    }
    if (lightsChangedNow) {
        ubo.flags.z |= kFrameFlagLightsChanged;
    } else {
        ubo.flags.z &= ~kFrameFlagLightsChanged;
    }
    m_frameUBOs[slot].setData(context, &ubo, sizeof(GpuFrameUniforms));

    // ========================================================================
    // Pass 0a: Batched Scene Staging Copies + GPU Skinning + Dynamic BLAS/TLAS
    // ========================================================================
    if (bridge.hasPendingFrameUpdates()) {
        beginScope("SceneSync");
        bridge.recordPendingFrameUpdates(cmd, context, slot);
        endScope("SceneSync");
    }

    // ========================================================================
    // Pass 0b: GPU Frustum Culling + Indirect Compaction
    // ========================================================================
    const auto& prototypes = bridge.getPrototypes();
    const auto& draws = bridge.getDrawCommands();
    const bool liveMtlx = bridge.isMaterialXLiveShadersEnabled();

    const bool useIndirectDraw = m_gpuCullingEnabled && !m_multithreadedRecording && m_cullDataUploaded &&
                                 context.supportsDrawIndirectCount() && context.supportsDrawIndirectFirstInstance() &&
                                 m_frustumCuller.isInitialized() && bridge.hasMergedGeometry() &&
                                 m_frustumCuller.getInstanceCount() > 0u;

    const auto frustumPlanes = GpuFrustumCuller::extractFrustumPlanes(unjitteredViewProj);

    // Pre-resolve any live MaterialX G-Buffer draws outside worker threads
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

        // Zero-stall copy of compacted draw count for host telemetry readback after frame fence
        vk::BufferCopy countCopy{0u, 0u, sizeof(uint32_t)};
        cmd.copyBuffer(m_frustumCuller.getDrawCountBuffer(slot), m_cullCountReadback[slot].getBuffer(), 1u, &countCopy);

        m_cullSlotTotal[slot] = static_cast<uint32_t>(draws.size());
        m_cullSlotExtraVisible[slot] = static_cast<uint32_t>(mtlxDirectDraws.size());
        m_cullSlotRecorded[slot] = true;

        // Seed immediate stats on frame 0 before first GPU fence readback completes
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

    // ========================================================================
    // Pass 1: Deferred G-Buffer + Motion Vectors
    // ========================================================================
    {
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
            // Pre-resolve pipelines & visibility on main thread (zero contention in workers)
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
                    slot, inherit, batchCount,
                    [&](vk::CommandBuffer secCmd, uint32_t batchIdx, uint32_t /*workerIdx*/) {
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
                                secCmd.drawIndexed(item.cmd.indexCount, 1,
                                                   proto.mergedIndexOffset + item.cmd.indexOffset,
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

            vk::Viewport vp{
                0.0f, 0.0f, static_cast<float>(m_renderExtent.width), static_cast<float>(m_renderExtent.height),
                0.0f, 1.0f};
            vk::Rect2D scissor{{0, 0}, m_renderExtent};
            cmd.setViewport(0, 1, &vp);
            cmd.setScissor(0, 1, &scissor);

            cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, m_gbufferPipelineLayout, 0, 1, &m_sceneSets[slot],
                                   0, nullptr);

            if (useIndirectDraw) {
                // Single GPU-culled indirect multi-draw for all standard-pipeline submeshes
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

                // Draw live compiled MaterialX procedural G-Buffer submeshes with their specialized pipelines
                // (reuses already-bound unified merged VB/IB with per-prototype offsets!)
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
                // Direct draw path (when GPU culling is disabled or device lacks drawIndirectCount)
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

        endScope("GBuffer");
    }

    // ========================================================================
    // Pass 2: Hi-Z Min/Max Depth Pyramid
    // ========================================================================
    {
        beginScope("HiZ");

        cmdImageBarrier(cmd, m_hizPyramid.image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                        vk::AccessFlagBits::eShaderRead,
                        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite,
                        vk::ImageAspectFlagBits::eColor, 0, m_hizMipLevels);

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_hizPipeline);

        uint32_t prevW = m_renderExtent.width;
        uint32_t prevH = m_renderExtent.height;
        for (uint32_t mip = 0; mip < m_hizMipLevels; ++mip) {
            const uint32_t dstW = std::max(1u, m_renderExtent.width >> mip);
            const uint32_t dstH = std::max(1u, m_renderExtent.height >> mip);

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
            cmd.dispatch(divUp(dstW, 8u), divUp(dstH, 8u), 1u);

            if (mip + 1u < m_hizMipLevels) {
                cmdComputeMemoryBarrier(cmd);
            }
            prevW = dstW;
            prevH = dstH;
        }

        cmdImageBarrier(cmd, m_hizPyramid.image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                        vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead,
                        vk::ImageAspectFlagBits::eColor, 0, m_hizMipLevels);

        endScope("HiZ");
    }

    // ========================================================================
    // Pass 3: World-Space Surface / Radiance Cache (Hardware RT only)
    // ========================================================================
    if (m_pendingClearSurfaceCache) {
        cmd.fillBuffer(m_cacheCells.getBuffer(), 0, VK_WHOLE_SIZE, 0u);
        for (uint32_t i = 0; i < 2; ++i) {
            cmd.fillBuffer(m_cacheTotal[i].getBuffer(), 0, VK_WHOLE_SIZE, 0u);
            cmd.fillBuffer(m_cacheIndirect[i].getBuffer(), 0, VK_WHOLE_SIZE, 0u);
        }
        cmdComputeMemoryBarrier(cmd, vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader,
                                vk::AccessFlagBits::eTransferWrite,
                                vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite);
        m_pendingClearSurfaceCache = false;
        m_surfaceCacheAge = 0u;
    }

    if (useRT && settings.enableSurfaceCache && settings.renderMode == RenderMode::LumenGI) {
        beginScope("SurfaceCache");

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_cachePipeline);
        std::array<vk::DescriptorSet, 2> sets = {m_sceneSets[slot], m_cacheSets[parity]};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_cachePipelineLayout, 0, 2, sets.data(), 0, nullptr);

        // Stride=2 deterministic 4-phase scan guarantees 100% G-Buffer pixel coverage every 4 frames
        // (zero frame-40 late pops or visible cell evictions). Split Pass 3a into deterministic
        // claim (0) -> atomicMin voxel-center rank (2) -> unique-winner payload write (3) ->
        // barriered 1/4 sub-grid off-screen discovery rays (4) to eliminate warp races (RC-33.2b)!
        constexpr uint32_t kSeedStride = 2u;
        const uint32_t gridW = divUp(m_renderExtent.width, kSeedStride);
        const uint32_t gridH = divUp(m_renderExtent.height, kSeedStride);
        const uint32_t gridGroups = divUp(gridW * gridH, 64u);
        const uint32_t subW = divUp(gridW, 2u);
        const uint32_t subH = divUp(gridH, 2u);
        const uint32_t subGroups = divUp(subW * subH, 64u);

        const std::array<uint32_t, 4> pcClaim = {0u, kSeedStride, m_renderExtent.width, m_renderExtent.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcClaim), pcClaim.data());
        // On initial 4-phase seeding (age < 4), run 4 lightweight claim passes so up to 4-way simultaneous
        // linear-probe bucket collisions all settle on the exact same frame -> 100% deterministic SurfaceCache!
        const uint32_t claimPasses = (m_surfaceCacheAge < 4u) ? 4u : 1u;
        for (uint32_t cp = 0u; cp < claimPasses; ++cp) {
            cmd.dispatch(gridGroups, 1u, 1u);
            cmdComputeMemoryBarrier(cmd);
        }

        const std::array<uint32_t, 4> pcElect = {2u, kSeedStride, m_renderExtent.width, m_renderExtent.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcElect), pcElect.data());
        cmd.dispatch(gridGroups, 1u, 1u);
        cmdComputeMemoryBarrier(cmd);

        const std::array<uint32_t, 4> pcWrite = {3u, kSeedStride, m_renderExtent.width, m_renderExtent.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcWrite), pcWrite.data());
        cmd.dispatch(gridGroups, 1u, 1u);
        cmdComputeMemoryBarrier(cmd);

        // Wait until all 4 deterministic stride=2 G-Buffer phases (frames 0..3) have seeded 100% of
        // visible pixels before shooting off-screen discovery rays so discovery rays never race against
        // not-yet-scanned visible G-Buffer voxels (RC-33.2b)!
        if (m_surfaceCacheAge >= 4u) {
            const std::array<uint32_t, 4> pcDiscover = {4u, kSeedStride, m_renderExtent.width, m_renderExtent.height};
            cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcDiscover),
                              pcDiscover.data());
            cmd.dispatch(subGroups, 1u, 1u);
            cmdComputeMemoryBarrier(cmd);
        }

        const std::array<uint32_t, 4> pcUpdate = {1u, kSeedStride, m_renderExtent.width, m_renderExtent.height};
        cmd.pushConstants(m_cachePipelineLayout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pcUpdate),
                          pcUpdate.data());
        cmd.dispatch(divUp(kSurfaceCacheCapacity, 64u), 1u, 1u);

        cmdComputeMemoryBarrier(cmd);
        ++m_surfaceCacheAge;
        endScope("SurfaceCache");
    }

    // ========================================================================
    // Pass 4: Hybrid Direct + SSGI/SSR + Hardware RT (or Fallback) Final Gather
    // ========================================================================
    {
        beginScope("LumenGather");

        for (const auto* img : {&m_directEmissive, &m_rawIndirectDiff, &m_rawIndirectSpec}) {
            cmdImageBarrier(cmd, img->image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                            vk::AccessFlagBits::eShaderRead, vk::AccessFlagBits::eShaderWrite);
        }

        if (useRT) {
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_gatherRtPipeline);
            std::array<vk::DescriptorSet, 2> sets = {m_sceneSets[slot], m_gatherRtSets[parity]};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_gatherRtPipelineLayout, 0, 2, sets.data(), 0,
                                   nullptr);
        } else {
            cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_gatherFallbackPipeline);
            std::array<vk::DescriptorSet, 2> sets = {m_sceneSets[slot], m_gatherFallbackSets[parity]};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_gatherFallbackPipelineLayout, 0, 2, sets.data(),
                                   0, nullptr);
        }

        cmd.dispatch(divUp(m_renderExtent.width, 8u), divUp(m_renderExtent.height, 8u), 1u);

        for (const auto* img : {&m_directEmissive, &m_rawIndirectDiff, &m_rawIndirectSpec}) {
            cmdImageBarrier(cmd, img->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                            vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
        }

        endScope("LumenGather");
    }

    // ========================================================================
    // Pass 5: Spatiotemporal Denoise + 3-Pass À-Trous + Final Linear HDR Compose
    // ========================================================================
    {
        beginScope("Denoise");

        // Pass 5a: Temporal Reprojection & Accumulation (Direct + Diff + Spec)
        for (const auto* img :
             {&m_accumDirect[parity], &m_accumDiff[parity], &m_accumSpec[parity], &m_historyGeo[parity]}) {
            cmdImageBarrier(cmd, img->image, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                            vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                            vk::AccessFlagBits::eShaderRead, vk::AccessFlagBits::eShaderWrite);
        }

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_denoisePipeline);
        std::array<vk::DescriptorSet, 2> denoiseSets = {m_sceneSets[slot], m_denoiseSets[parity]};
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_denoisePipelineLayout, 0, 2, denoiseSets.data(), 0,
                               nullptr);
        cmd.dispatch(divUp(m_renderExtent.width, 8u), divUp(m_renderExtent.height, 8u), 1u);

        for (const auto* img :
             {&m_accumDirect[parity], &m_accumDiff[parity], &m_accumSpec[parity], &m_historyGeo[parity]}) {
            cmdImageBarrier(cmd, img->image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                            vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);
        }

        // Pass 5b: 4-Pass Edge-Stopping À-Trous Spatial Filter (steps 1,2,4,8) + Final Linear HDR Compose
        cmdImageBarrier(cmd, m_hdrDisplay[parity].image, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                        vk::PipelineStageFlagBits::eComputeShader, vk::AccessFlagBits::eShaderRead,
                        vk::AccessFlagBits::eShaderWrite);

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

            // Batch ping-pong image transitions; passes 1..3 also include an in-layout eGeneral -> eGeneral
            // write-after-write barrier on m_hdrDisplay[parity] (statically bound to Set 1 binding 10 on all
            // 4 passes, dynamically written only when isFinalPass == 1) in the same vkCmdPipelineBarrier.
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
                makeColorBarrier(m_hdrDisplay[parity].image, vk::ImageLayout::eGeneral, vk::ImageLayout::eGeneral,
                                 vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderWrite),
            };
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                                {}, 0, nullptr, 0, nullptr, (pass > 0u) ? 4u : 3u, preBarriers.data());

            std::array<vk::DescriptorSet, 2> sets = {m_sceneSets[slot], m_atrousSets[parity][pass]};
            cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_atrousPipelineLayout, 0, 2, sets.data(), 0,
                                   nullptr);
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
            cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eComputeShader,
                                {}, 0, nullptr, 0, nullptr, static_cast<uint32_t>(postBarriers.size()),
                                postBarriers.data());
        }

        endScope("Denoise");
    }

    // ========================================================================
    // Pass 5c: Depth-Aware Volumetric 3D Raymarching (into m_hdrDisplay[parity] in eGeneral)
    // ========================================================================
    if (m_volumetricsEnabled && bridge.hasActiveVolumes() && settings.debugView == DebugView::Final) {
        beginScope("Volumetrics");
        cmdComputeMemoryBarrier(cmd);
        const glm::mat4 invViewProj = ubo.invView * ubo.invProj;
        bridge.recordVolumetrics(cmd, m_hdrDisplay[parity].view, m_gDepth.view, invViewProj,
                                 glm::vec3(ubo.cameraPosTime), m_renderExtent.width, m_renderExtent.height,
                                 m_frameCounter);
        endScope("Volumetrics");
    }

    cmdImageBarrier(cmd, m_hdrDisplay[parity].image, vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eComputeShader,
                    vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eShaderWrite, vk::AccessFlagBits::eShaderRead);

    // ========================================================================
    // Pass 5d: Temporal Super-Resolution Upscaling + RCAS (Render -> Display Extent)
    // ========================================================================
    if (isUpscalerActive()) {
        beginScope("Upscale");
        if (settings.debugView != m_lastDebugView) {
            m_temporalUpscaler.resetHistory();
        }
        // Instantaneous MotionVectors diagnostic view MUST bypass temporal accumulation & RCAS
        // so pausing animation drops velocity to exact 0.000000 on frame 1 with zero TAAU ghosts (RC-NEW-2).
        const bool bypassTemporal = (settings.debugView == DebugView::MotionVectors);
        m_temporalUpscaler.recordUpscale(cmd, m_hdrDisplay[parity].view, m_gDepth.view, m_gMotionGeoNorm.view,
                                         m_frameCounter, m_upscalerConfig.sharpness, m_gEmissiveMatId.view,
                                         bypassTemporal, sceneDynamic, lightsChangedNow);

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

    // ========================================================================
    // Pass 5e: Display-Resolution Temporal Selection Mask Resolver (Issue #35)
    //          Runs ONLY when TAAU is active AND a selection outline is enabled (0.00 ms idle/Native!)
    // ========================================================================
    const bool runSelectionMaskTaau = isUpscalerActive() && m_selectionMaskTaauPipeline && m_selectionOutlineEnabled &&
                                      m_selectionHasAny && m_selectionMaskInstanceCount > 0u &&
                                      m_selectionMaskResolved[0].valid() && m_selectionMaskResolved[1].valid();
    if (runSelectionMaskTaau) {
        syncSelectionMaskForSlot(context, slot);
        const uint32_t writeParity = 1u - m_selectionMaskParity;
        const bool resetMaskHistory = m_resetHistoryRequested || !m_selectionMaskHistoryValid ||
                                      (m_selectionMaskLastResolvedRev != m_selectionMaskCpuRev);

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

    m_lastDebugView = settings.debugView;
    m_lastUnjitteredViewProj = unjitteredViewProj;
    m_hasLastUnjitteredViewProj = true;
    m_lastGiParams0 = frameUniforms.giParams0;
    m_lastBounceGain = frameUniforms.giParams1.y;
    m_lastGiFlagsMask = curGiFlagsMask;
    if (m_sceneDynamicCooldown > 0u) {
        --m_sceneDynamicCooldown;
    }
    m_lightsChangedThisFrame = false;
    m_lastJitterUV = glm::vec2(frameUniforms.jitterParams.x, frameUniforms.jitterParams.y);
    m_lastInstanceCount = bridge.getInstanceCount();
    m_lastWrittenParity = parity;
    m_hasValidCaptureFrame = true;
    m_resetHistoryRequested = false;
    ++m_frameCounter;
}

void LumenGIPipeline::recordTonemapPass(vk::CommandBuffer cmd, vk::Extent2D swapchainExtent,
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

void LumenGIPipeline::updateSelectionMask(VulkanContext& context, const std::vector<uint32_t>& words,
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
                SPDLOG_ERROR("LumenGIPipeline: Failed to grow selection mask buffer to {} words", newCap);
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

void LumenGIPipeline::syncSelectionMaskForSlot(VulkanContext& context, uint32_t slot) {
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

void LumenGIPipeline::recordSelectionHighlightPass(vk::CommandBuffer cmd, VulkanContext& context,
                                                   vk::Extent2D swapchainExtent, uint32_t frameSlot, bool enabled,
                                                   GpuProfiler* profiler) {
    // Skip completely when empty or disabled -> 0.00 ms GPU cost when idle!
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
    pc.flags = 1u | (useResolvedMask ? 2u : 0u); // bit 0 = fill tint, bit 1 = display-res TAAU resolved mask

    cmd.pushConstants(m_selectionHighlightPipelineLayout, vk::ShaderStageFlagBits::eFragment, 0, sizeof(pc), &pc);
    cmd.draw(3, 1, 0, 0);

    if (profiler)
        profiler->endScope(cmd, slot, "SelectionHighlight");
}

bool LumenGIPipeline::computeGbufferPixelCoord(float normU, float normV, uint32_t& outPx, uint32_t& outPy) const {
    if (!m_initialized || m_renderExtent.width == 0u || m_renderExtent.height == 0u) {
        return false;
    }
    if (!std::isfinite(normU) || !std::isfinite(normV)) {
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

bool LumenGIPipeline::computeGbufferRectCoords(float normU0, float normV0, float normU1, float normV1, uint32_t& outX0,
                                               uint32_t& outY0, uint32_t& outX1, uint32_t& outY1) const {
    if (!m_initialized || m_renderExtent.width == 0u || m_renderExtent.height == 0u) {
        return false;
    }
    if (!std::isfinite(normU0) || !std::isfinite(normV0) || !std::isfinite(normU1) || !std::isfinite(normV1)) {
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

bool LumenGIPipeline::recordPointPickCopy(vk::CommandBuffer cmd, uint32_t frameSlot, float normU, float normV,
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

bool LumenGIPipeline::collectPointPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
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

bool LumenGIPipeline::readPointPickSync(VulkanContext& context, float normU, float normV, uint32_t& outGpuInstIdPlusOne,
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

bool LumenGIPipeline::ensureMarqueeCapacity(VulkanContext& context, uint32_t instanceCount) {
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
            SPDLOG_ERROR("LumenGIPipeline: Failed to grow marquee bitset buffers to {} words", newCap);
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

bool LumenGIPipeline::recordMarqueePick(vk::CommandBuffer cmd, uint32_t frameSlot, float normU0, float normV0,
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

void LumenGIPipeline::collectMarqueePickResult(VulkanContext& context, uint32_t frameSlot, uint32_t instanceCount,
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

bool LumenGIPipeline::executeMarqueePickSync(VulkanContext& context, float normU0, float normV0, float normU1,
                                             float normV1, uint32_t instanceCount,
                                             std::vector<uint32_t>& outGpuInstIds) {
    outGpuInstIds.clear();
    if (!m_initialized || !m_hasValidCaptureFrame || instanceCount == 0u) {
        return false;
    }
    if (!ensureMarqueeCapacity(context, instanceCount)) {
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

bool LumenGIPipeline::canDispatchRayPick(const SceneGpuBridge& bridge, bool forceDisableRT) const {
    return m_initialized && m_rtPipelinesCreated && static_cast<bool>(m_rayPickPipeline) && !forceDisableRT &&
           bridge.isRayTracingActive() && bridge.getAccelStructures().hasValidTLAS() && bridge.getInstanceCount() > 0u;
}

bool LumenGIPipeline::recordRayPick(vk::CommandBuffer cmd, uint32_t frameSlot, const glm::vec3& rayOrigin,
                                    const glm::vec3& rayDir, float tMin, float tMax, bool skipTransparentGlass,
                                    const std::vector<uint32_t>& excludeGpuInstIds, uint32_t instanceCount,
                                    uint32_t materialCount, GpuProfiler* profiler) {
    if (!m_initialized || !m_rtPipelinesCreated || !m_rayPickPipeline || instanceCount == 0u) {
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

bool LumenGIPipeline::collectRayPickResult(VulkanContext& context, uint32_t frameSlot, uint32_t& outGpuInstIdPlusOne,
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
        return true; // Valid miss
    }
    outGpuInstIdPlusOne = raw[0];
    outTriangleIndex = raw[1];
    std::memcpy(&outHitT, &raw[2], sizeof(float));
    return true;
}

bool LumenGIPipeline::executeRayPickSync(VulkanContext& context, const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                                         float tMin, float tMax, bool skipTransparentGlass,
                                         const std::vector<uint32_t>& excludeGpuInstIds, uint32_t instanceCount,
                                         uint32_t materialCount, uint32_t& outGpuInstIdPlusOne,
                                         uint32_t& outTriangleIndex, float& outHitT) {
    outGpuInstIdPlusOne = 0u;
    outTriangleIndex = 0u;
    outHitT = 0.0f;
    if (!m_initialized || !m_rtPipelinesCreated || !m_rayPickPipeline || instanceCount == 0u) {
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

bool LumenGIPipeline::captureLinearHDR(VulkanContext& context, uint32_t& outWidth, uint32_t& outHeight,
                                       std::vector<float>& outRgbaFloat) const {
    if (!m_initialized || !m_hasValidCaptureFrame) {
        return false;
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

bool LumenGIPipeline::captureTonemappedRGBA8(VulkanContext& context, const LumenGISettings& settings,
                                             uint32_t& outWidth, uint32_t& outHeight,
                                             std::vector<uint8_t>& outRgba8) const {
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

bool LumenGIPipeline::saveScreenshotPNG(VulkanContext& context, const LumenGISettings& settings,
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
        SPDLOG_ERROR("LumenGIPipeline: stbi_write_png failed for '{}'", outputPath.string());
        return false;
    }
    SPDLOG_INFO("LumenGIPipeline: Saved PNG screenshot '{}' ({}x{})", outputPath.string(), w, h);
    return true;
}

bool LumenGIPipeline::saveScreenshotEXR(VulkanContext& context, const std::filesystem::path& outputPath) const {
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
        SPDLOG_ERROR("LumenGIPipeline: SaveEXR failed for '{}': {}", outputPath.string(), err ? err : "unknown error");
        if (err) {
            FreeEXRErrorMessage(err);
        }
        return false;
    }
    SPDLOG_INFO("LumenGIPipeline: Saved linear HDR EXR '{}' ({}x{})", outputPath.string(), w, h);
    return true;
}

} // namespace usd_vk
