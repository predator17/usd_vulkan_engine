#include "render/gi/temporal_upscaler.hpp"
#include "render/shader_compiler.hpp"
#include "render/vulkan_context.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <vector>

namespace usd_vk {

namespace {

struct UpscalePushConstants {
    uint32_t renderWidth;
    uint32_t renderHeight;
    uint32_t displayWidth;
    uint32_t displayHeight;
    float    jitterPxX;
    float    jitterPxY;
    uint32_t frameIndex;
    uint32_t flags;
};

struct RcasPushConstants {
    uint32_t displayWidth;
    uint32_t displayHeight;
    float    sharpness;
    uint32_t flags;
};

static_assert(sizeof(UpscalePushConstants) == 32);
static_assert(sizeof(RcasPushConstants) == 16);

constexpr uint32_t kUpscaleFlagResetHistory   = 1u << 0;
constexpr uint32_t kUpscaleFlagBypassTemporal = 1u << 1;
constexpr uint32_t kUpscaleFlagHasCurveMask   = 1u << 2;

float haltonSequence(uint32_t index, uint32_t base) {
    float f = 1.0f;
    float r = 0.0f;
    uint32_t i = index;
    while (i > 0u) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

void cmdImageBarrier(vk::CommandBuffer cmd,
                     vk::Image image,
                     vk::ImageLayout oldLayout,
                     vk::ImageLayout newLayout,
                     vk::PipelineStageFlags srcStage,
                     vk::PipelineStageFlags dstStage,
                     vk::AccessFlags srcAccess,
                     vk::AccessFlags dstAccess)
{
    vk::ImageMemoryBarrier barrier{};
    barrier.setOldLayout(oldLayout);
    barrier.setNewLayout(newLayout);
    barrier.setSrcQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    barrier.setDstQueueFamilyIndex(VK_QUEUE_FAMILY_IGNORED);
    barrier.setImage(image);
    barrier.setSubresourceRange(vk::ImageSubresourceRange{
        vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
    barrier.setSrcAccessMask(srcAccess);
    barrier.setDstAccessMask(dstAccess);
    cmd.pipelineBarrier(srcStage, dstStage, {}, 0, nullptr, 0, nullptr, 1, &barrier);
}

std::filesystem::path resolveShaderPath(const std::string& relPath) {
    namespace fs = std::filesystem;
    std::error_code ec;

    if (fs::exists(relPath, ec) && !ec) {
        return fs::path(relPath);
    }

#ifdef TEST_SHADER_DIR
    {
        fs::path p = fs::path(TEST_SHADER_DIR) / relPath;
        if (fs::exists(p, ec) && !ec) {
            return p;
        }
        // Handle relPath starting with "shaders/"
        const std::string prefix = "shaders/";
        if (relPath.rfind(prefix, 0) == 0) {
            fs::path p2 = fs::path(TEST_SHADER_DIR) / relPath.substr(prefix.size());
            if (fs::exists(p2, ec) && !ec) {
                return p2;
            }
        }
    }
#endif

#ifdef TEST_SHADER_SOURCE_DIR
    {
        const std::string prefix = "src/shaders/";
        if (relPath.rfind(prefix, 0) == 0) {
            fs::path p = fs::path(TEST_SHADER_SOURCE_DIR) / relPath.substr(prefix.size());
            if (fs::exists(p, ec) && !ec) {
                return p;
            }
        }
    }
#endif

    fs::path cur = fs::current_path(ec);
    if (!ec) {
        for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
            fs::path candidate = cur / relPath;
            if (fs::exists(candidate, ec) && !ec) {
                return candidate;
            }
            if (cur == cur.parent_path()) {
                break;
            }
            cur = cur.parent_path();
        }
    }
    return {};
}

bool readSpirvBinary(const std::filesystem::path& path, std::vector<uint32_t>& outCode) {
    std::error_code ec;
    const uintmax_t size = std::filesystem::file_size(path, ec);
    if (ec || size == 0 || (size % sizeof(uint32_t)) != 0) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    std::vector<uint32_t> words(static_cast<size_t>(size / sizeof(uint32_t)));
    in.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(size));
    if (!in || words.empty() || words[0] != 0x07230203u) {
        return false;
    }
    outCode = std::move(words);
    return true;
}

} // namespace

// ============================================================================
// Static Backend Discovery & Halton (2, 3) Jitter Helpers
// ============================================================================

bool TemporalUpscaler::isBackendAvailable(UpscalerBackend backend) {
    switch (backend) {
        case UpscalerBackend::None:
        case UpscalerBackend::BuiltinTAAU:
            return true;
        case UpscalerBackend::DLSS:
#if defined(USD_VK_ENABLE_DLSS)
            return true;
#else
            return false;
#endif
        case UpscalerBackend::FSR:
#if defined(USD_VK_ENABLE_FSR)
            return true;
#else
            return false;
#endif
        case UpscalerBackend::XeSS:
#if defined(USD_VK_ENABLE_XESS)
            return true;
#else
            return false;
#endif
        default:
            return false;
    }
}

UpscalerBackend TemporalUpscaler::resolveEffectiveBackend(UpscalerBackend requested) {
    if (isBackendAvailable(requested)) {
        return requested;
    }
    return UpscalerBackend::BuiltinTAAU;
}

const char* TemporalUpscaler::getBackendName(UpscalerBackend backend) {
    switch (backend) {
        case UpscalerBackend::None:        return "None";
        case UpscalerBackend::BuiltinTAAU: return "BuiltinTAAU";
        case UpscalerBackend::DLSS:        return "DLSS";
        case UpscalerBackend::FSR:         return "FSR";
        case UpscalerBackend::XeSS:        return "XeSS";
        default:                           return "Unknown";
    }
}

vk::Extent2D TemporalUpscaler::computeRenderExtent(
    uint32_t displayW, uint32_t displayH, float renderScale)
{
    const float clampedScale = std::clamp(renderScale, 0.5f, 1.0f);
    const uint32_t rw = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(displayW) * clampedScale)));
    const uint32_t rh = std::max(1u, static_cast<uint32_t>(std::lround(static_cast<double>(displayH) * clampedScale)));
    return vk::Extent2D{rw, rh};
}

glm::vec2 TemporalUpscaler::computeJitterPixels(uint32_t frameIndex) {
    // 1-based 16-phase Halton (2, 3) sequence centered in [-0.5, +0.5] pixels
    const uint32_t phase = (frameIndex % kJitterPhaseCount) + 1u;
    return glm::vec2(
        haltonSequence(phase, 2u) - 0.5f,
        haltonSequence(phase, 3u) - 0.5f);
}

glm::vec2 TemporalUpscaler::computeJitterNDC(
    uint32_t frameIndex, uint32_t renderW, uint32_t renderH)
{
    if (renderW == 0u || renderH == 0u) {
        return glm::vec2(0.0f);
    }
    const glm::vec2 px = computeJitterPixels(frameIndex);
    return glm::vec2(
        (2.0f * px.x) / static_cast<float>(renderW),
        (2.0f * px.y) / static_cast<float>(renderH));
}

// ============================================================================
// Lifecycle & Resource Management
// ============================================================================

TemporalUpscaler::~TemporalUpscaler() {
    if (m_initialized) {
        destroyAllInternal();
    }
}

bool TemporalUpscaler::initialize(VulkanContext& ctx,
                                  uint32_t renderW,
                                  uint32_t renderH,
                                  uint32_t displayW,
                                  uint32_t displayH,
                                  const UpscalerConfig& config)
{
    if (m_initialized) {
        cleanup(ctx);
    }
    if (!ctx.isInitialized() || !ctx.getDevice() || ctx.getVmaAllocator() == VK_NULL_HANDLE) {
        SPDLOG_ERROR("TemporalUpscaler::initialize: VulkanContext is not initialized");
        return false;
    }
    if (renderW == 0u || renderH == 0u || displayW == 0u || displayH == 0u) {
        SPDLOG_ERROR("TemporalUpscaler::initialize: Invalid dimensions ({}x{} -> {}x{})",
                     renderW, renderH, displayW, displayH);
        return false;
    }

    m_device        = ctx.getDevice();
    m_allocator     = ctx.getVmaAllocator();
    m_renderExtent  = vk::Extent2D{renderW, renderH};
    m_displayExtent = vk::Extent2D{displayW, displayH};
    setConfig(config);

    if (!createSamplers() ||
        !createDescriptors() ||
        !createPipelines(ctx) ||
        !createDisplayImages(ctx, displayW, displayH)) {
        SPDLOG_ERROR("TemporalUpscaler::initialize: Resource creation failed");
        destroyAllInternal();
        return false;
    }

    updateRcasDescriptorSets();

    m_historyParity       = 0u;
    m_dispatchSerial      = 0u;
    m_historyResetPending = true;
    m_lastOutputImage     = m_config.enableRCAS ? m_rcasOutput.image : m_history[0].image;
    m_lastOutputView      = m_config.enableRCAS ? m_rcasOutput.view : m_history[0].view;
    m_initialized         = true;

    SPDLOG_INFO("TemporalUpscaler: Initialized ({} -> {}x{} to {}x{}, RCAS={})",
                getBackendName(m_activeBackend),
                renderW, renderH, displayW, displayH,
                m_config.enableRCAS ? "on" : "off");
    return true;
}

bool TemporalUpscaler::resize(VulkanContext& ctx,
                              uint32_t renderW,
                              uint32_t renderH,
                              uint32_t displayW,
                              uint32_t displayH)
{
    if (!m_initialized) {
        return initialize(ctx, renderW, renderH, displayW, displayH, m_config);
    }
    if (renderW == 0u || renderH == 0u || displayW == 0u || displayH == 0u) {
        return false;
    }

    const bool displayChanged =
        (displayW != m_displayExtent.width) || (displayH != m_displayExtent.height);

    m_renderExtent = vk::Extent2D{renderW, renderH};
    if (!displayChanged) {
        resetHistory();
        return true;
    }

    ctx.waitIdle();
    destroyDisplayImages();

    m_displayExtent = vk::Extent2D{displayW, displayH};
    if (!createDisplayImages(ctx, displayW, displayH)) {
        SPDLOG_ERROR("TemporalUpscaler::resize: Failed to recreate {}x{} display targets",
                     displayW, displayH);
        return false;
    }

    updateRcasDescriptorSets();
    m_historyParity       = 0u;
    m_historyResetPending = true;
    m_lastOutputImage     = m_config.enableRCAS ? m_rcasOutput.image : m_history[0].image;
    m_lastOutputView      = m_config.enableRCAS ? m_rcasOutput.view : m_history[0].view;
    return true;
}

void TemporalUpscaler::resetHistory() {
    m_historyResetPending = true;
}

void TemporalUpscaler::setConfig(const UpscalerConfig& config) {
    m_config             = config;
    m_config.renderScale = std::clamp(m_config.renderScale, 0.5f, 1.0f);
    m_config.sharpness   = std::clamp(m_config.sharpness, 0.0f, 1.0f);

    const UpscalerBackend resolved = resolveEffectiveBackend(m_config.backend);
    if (resolved != m_config.backend) {
        SPDLOG_WARN("TemporalUpscaler: Requested backend '{}' unavailable; falling back to '{}'",
                    getBackendName(m_config.backend), getBackendName(resolved));
    }
    if (resolved != m_activeBackend) {
        m_activeBackend = resolved;
        m_historyResetPending = true;
    }
}

bool TemporalUpscaler::createSamplers() {
    vk::SamplerCreateInfo linear{};
    linear.setMagFilter(vk::Filter::eLinear);
    linear.setMinFilter(vk::Filter::eLinear);
    linear.setMipmapMode(vk::SamplerMipmapMode::eNearest);
    linear.setAddressModeU(vk::SamplerAddressMode::eClampToEdge);
    linear.setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
    linear.setAddressModeW(vk::SamplerAddressMode::eClampToEdge);
    linear.setMinLod(0.0f);
    linear.setMaxLod(0.0f);
    if (m_device.createSampler(&linear, nullptr, &m_linearSampler) != vk::Result::eSuccess) {
        return false;
    }

    vk::SamplerCreateInfo nearest{};
    nearest.setMagFilter(vk::Filter::eNearest);
    nearest.setMinFilter(vk::Filter::eNearest);
    nearest.setMipmapMode(vk::SamplerMipmapMode::eNearest);
    nearest.setAddressModeU(vk::SamplerAddressMode::eClampToEdge);
    nearest.setAddressModeV(vk::SamplerAddressMode::eClampToEdge);
    nearest.setAddressModeW(vk::SamplerAddressMode::eClampToEdge);
    nearest.setMinLod(0.0f);
    nearest.setMaxLod(0.0f);
    return m_device.createSampler(&nearest, nullptr, &m_nearestSampler) == vk::Result::eSuccess;
}

bool TemporalUpscaler::createDescriptors() {
    // Upscale pass descriptor set layout (Set 0):
    //   0: inputColorHDR (sampler2D)
    //   1: depth (sampler2D)
    //   2: motionVectors (sampler2D)
    //   3: historyColor (sampler2D)
    //   4: outputColor (storage image rgba16f)
    //   5: emissiveMatId (sampler2D, nearest — carries bit 23 curve mask in .a)
    const std::array<vk::DescriptorSetLayoutBinding, 6> upscaleBindings = {{
        {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {2, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {3, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {4, vk::DescriptorType::eStorageImage,         1, vk::ShaderStageFlagBits::eCompute},
        {5, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
    }};
    vk::DescriptorSetLayoutCreateInfo upscaleLayoutInfo{};
    upscaleLayoutInfo.setBindingCount(static_cast<uint32_t>(upscaleBindings.size()));
    upscaleLayoutInfo.setPBindings(upscaleBindings.data());
    if (m_device.createDescriptorSetLayout(&upscaleLayoutInfo, nullptr, &m_upscaleSetLayout) != vk::Result::eSuccess) {
        return false;
    }

    // RCAS pass descriptor set layout (Set 0):
    //   0: upscaledColor (sampler2D)
    //   1: sharpenedOutput (storage image rgba16f)
    const std::array<vk::DescriptorSetLayoutBinding, 2> rcasBindings = {{
        {0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eCompute},
        {1, vk::DescriptorType::eStorageImage,         1, vk::ShaderStageFlagBits::eCompute},
    }};
    vk::DescriptorSetLayoutCreateInfo rcasLayoutInfo{};
    rcasLayoutInfo.setBindingCount(static_cast<uint32_t>(rcasBindings.size()));
    rcasLayoutInfo.setPBindings(rcasBindings.data());
    if (m_device.createDescriptorSetLayout(&rcasLayoutInfo, nullptr, &m_rcasSetLayout) != vk::Result::eSuccess) {
        return false;
    }

    const std::array<vk::DescriptorPoolSize, 2> poolSizes = {{
        {vk::DescriptorType::eCombinedImageSampler, kDescriptorRingSize * 5u + 4u},
        {vk::DescriptorType::eStorageImage,         kDescriptorRingSize + 4u},
    }};
    vk::DescriptorPoolCreateInfo poolInfo{};
    poolInfo.setMaxSets(kDescriptorRingSize + 4u);
    poolInfo.setPoolSizeCount(static_cast<uint32_t>(poolSizes.size()));
    poolInfo.setPPoolSizes(poolSizes.data());
    if (m_device.createDescriptorPool(&poolInfo, nullptr, &m_descriptorPool) != vk::Result::eSuccess) {
        return false;
    }

    for (uint32_t i = 0; i < kDescriptorRingSize; ++i) {
        vk::DescriptorSetAllocateInfo ai{};
        ai.setDescriptorPool(m_descriptorPool);
        ai.setDescriptorSetCount(1);
        ai.setPSetLayouts(&m_upscaleSetLayout);
        if (m_device.allocateDescriptorSets(&ai, &m_upscaleSets[i]) != vk::Result::eSuccess) {
            return false;
        }
    }

    for (uint32_t i = 0; i < 2u; ++i) {
        vk::DescriptorSetAllocateInfo ai{};
        ai.setDescriptorPool(m_descriptorPool);
        ai.setDescriptorSetCount(1);
        ai.setPSetLayouts(&m_rcasSetLayout);
        if (m_device.allocateDescriptorSets(&ai, &m_rcasSets[i]) != vk::Result::eSuccess) {
            return false;
        }
    }

    return true;
}

vk::ShaderModule TemporalUpscaler::loadComputeShader(const std::string& relGlslPath,
                                                     const std::string& relSpvPath) const
{
    std::vector<uint32_t> spirv;
    if (const auto spvPath = resolveShaderPath(relSpvPath); !spvPath.empty()) {
        readSpirvBinary(spvPath, spirv);
    }

    if (spirv.empty()) {
        const auto glslPath = resolveShaderPath(relGlslPath);
        if (glslPath.empty()) {
            SPDLOG_ERROR("TemporalUpscaler: Could not locate shader '{}' or '{}'",
                         relSpvPath, relGlslPath);
            return vk::ShaderModule();
        }
        auto compiled = ShaderCompiler::compileGLSLFile(glslPath.string(), Shader::Stage::Compute, {}, false);
        if (!compiled.success) {
            SPDLOG_ERROR("TemporalUpscaler: Failed to compile '{}': {}",
                         glslPath.string(), compiled.errorMessage);
            return vk::ShaderModule();
        }
        spirv = std::move(compiled.spirvCode);
    }

    vk::ShaderModuleCreateInfo ci{};
    ci.setCodeSize(spirv.size() * sizeof(uint32_t));
    ci.setPCode(spirv.data());

    vk::ShaderModule mod;
    if (m_device.createShaderModule(&ci, nullptr, &mod) != vk::Result::eSuccess) {
        return vk::ShaderModule();
    }
    return mod;
}

bool TemporalUpscaler::createPipelines(VulkanContext& /*ctx*/) {
    // 1. Temporal Upscale pipeline
    {
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0, sizeof(UpscalePushConstants)};
        vk::PipelineLayoutCreateInfo li{};
        li.setSetLayoutCount(1);
        li.setPSetLayouts(&m_upscaleSetLayout);
        li.setPushConstantRangeCount(1);
        li.setPPushConstantRanges(&pcRange);
        if (m_device.createPipelineLayout(&li, nullptr, &m_upscalePipelineLayout) != vk::Result::eSuccess) {
            return false;
        }

        vk::ShaderModule mod = loadComputeShader(
            "src/shaders/gi/temporal_upscale.comp",
            "shaders/gi/temporal_upscale.comp.spv");
        if (!mod) {
            return false;
        }

        vk::ComputePipelineCreateInfo ci{};
        ci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"});
        ci.setLayout(m_upscalePipelineLayout);
        auto [res, pipe] = m_device.createComputePipeline(nullptr, ci);
        m_device.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess || !pipe) {
            return false;
        }
        m_upscalePipeline = pipe;
    }

    // 2. RCAS Sharpening pipeline
    {
        vk::PushConstantRange pcRange{vk::ShaderStageFlagBits::eCompute, 0, sizeof(RcasPushConstants)};
        vk::PipelineLayoutCreateInfo li{};
        li.setSetLayoutCount(1);
        li.setPSetLayouts(&m_rcasSetLayout);
        li.setPushConstantRangeCount(1);
        li.setPPushConstantRanges(&pcRange);
        if (m_device.createPipelineLayout(&li, nullptr, &m_rcasPipelineLayout) != vk::Result::eSuccess) {
            return false;
        }

        vk::ShaderModule mod = loadComputeShader(
            "src/shaders/gi/temporal_rcas.comp",
            "shaders/gi/temporal_rcas.comp.spv");
        if (!mod) {
            return false;
        }

        vk::ComputePipelineCreateInfo ci{};
        ci.setStage(vk::PipelineShaderStageCreateInfo{{}, vk::ShaderStageFlagBits::eCompute, mod, "main"});
        ci.setLayout(m_rcasPipelineLayout);
        auto [res, pipe] = m_device.createComputePipeline(nullptr, ci);
        m_device.destroyShaderModule(mod);
        if (res != vk::Result::eSuccess || !pipe) {
            return false;
        }
        m_rcasPipeline = pipe;
    }

    return true;
}

bool TemporalUpscaler::createImage2D(uint32_t width, uint32_t height, InternalImage& outImg) {
    VkImageCreateInfo ci{};
    ci.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType     = VK_IMAGE_TYPE_2D;
    ci.extent        = {width, height, 1};
    ci.mipLevels     = 1;
    ci.arrayLayers   = 1;
    ci.format        = VK_FORMAT_R16G16B16A16_SFLOAT;
    ci.tiling        = VK_IMAGE_TILING_OPTIMAL;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    ci.usage         = VK_IMAGE_USAGE_STORAGE_BIT |
                       VK_IMAGE_USAGE_SAMPLED_BIT |
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                       VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ci.samples       = VK_SAMPLE_COUNT_1_BIT;
    ci.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VkImage rawImg = VK_NULL_HANDLE;
    if (vmaCreateImage(m_allocator, &ci, &ai, &rawImg, &outImg.allocation, nullptr) != VK_SUCCESS) {
        return false;
    }
    outImg.image  = vk::Image(rawImg);
    outImg.width  = width;
    outImg.height = height;

    vk::ImageViewCreateInfo vi{};
    vi.setImage(outImg.image);
    vi.setViewType(vk::ImageViewType::e2D);
    vi.setFormat(vk::Format::eR16G16B16A16Sfloat);
    vi.setSubresourceRange(vk::ImageSubresourceRange{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1});
    if (m_device.createImageView(&vi, nullptr, &outImg.view) != vk::Result::eSuccess) {
        destroyImage2D(outImg);
        return false;
    }
    return true;
}

void TemporalUpscaler::destroyImage2D(InternalImage& img) {
    if (m_device && img.view) {
        m_device.destroyImageView(img.view);
    }
    if (m_allocator != VK_NULL_HANDLE && img.image && img.allocation != VK_NULL_HANDLE) {
        vmaDestroyImage(m_allocator, static_cast<VkImage>(img.image), img.allocation);
    }
    img = InternalImage{};
}

bool TemporalUpscaler::createDisplayImages(VulkanContext& ctx, uint32_t displayW, uint32_t displayH) {
    if (!createImage2D(displayW, displayH, m_history[0]) ||
        !createImage2D(displayW, displayH, m_history[1]) ||
        !createImage2D(displayW, displayH, m_rcasOutput)) {
        destroyDisplayImages();
        return false;
    }

    // Clear all 3 display-resolution images to zero and transition to eShaderReadOnlyOptimal
    vk::CommandBuffer cmd = ctx.beginSingleTimeCommands();
    if (!cmd) {
        destroyDisplayImages();
        return false;
    }

    const vk::ClearColorValue zeroClear(std::array<float, 4>{0.0f, 0.0f, 0.0f, 0.0f});
    const vk::ImageSubresourceRange range{vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};

    auto initImage = [&](const InternalImage& img) {
        cmdImageBarrier(cmd, img.image,
                        vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
                        vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer,
                        {}, vk::AccessFlagBits::eTransferWrite);
        cmd.clearColorImage(img.image, vk::ImageLayout::eTransferDstOptimal, &zeroClear, 1, &range);
        cmdImageBarrier(cmd, img.image,
                        vk::ImageLayout::eTransferDstOptimal, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                        vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead);
    };

    initImage(m_history[0]);
    initImage(m_history[1]);
    initImage(m_rcasOutput);

    if (!ctx.endSingleTimeCommands(cmd)) {
        destroyDisplayImages();
        return false;
    }
    return true;
}

void TemporalUpscaler::destroyDisplayImages() {
    destroyImage2D(m_history[0]);
    destroyImage2D(m_history[1]);
    destroyImage2D(m_rcasOutput);
    m_lastOutputImage = vk::Image();
    m_lastOutputView  = vk::ImageView();
}

void TemporalUpscaler::updateRcasDescriptorSets() {
    for (uint32_t i = 0; i < 2u; ++i) {
        vk::DescriptorImageInfo inInfo{
            m_nearestSampler, m_history[i].view, vk::ImageLayout::eShaderReadOnlyOptimal};
        vk::DescriptorImageInfo outInfo{
            vk::Sampler(), m_rcasOutput.view, vk::ImageLayout::eGeneral};

        std::array<vk::WriteDescriptorSet, 2> writes{};
        writes[0].setDstSet(m_rcasSets[i]);
        writes[0].setDstBinding(0);
        writes[0].setDescriptorCount(1);
        writes[0].setDescriptorType(vk::DescriptorType::eCombinedImageSampler);
        writes[0].setPImageInfo(&inInfo);

        writes[1].setDstSet(m_rcasSets[i]);
        writes[1].setDstBinding(1);
        writes[1].setDescriptorCount(1);
        writes[1].setDescriptorType(vk::DescriptorType::eStorageImage);
        writes[1].setPImageInfo(&outInfo);

        m_device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
    }
}

void TemporalUpscaler::recordUpscale(vk::CommandBuffer cmd,
                                     vk::ImageView inputColorHDR,
                                     vk::ImageView depthView,
                                     vk::ImageView motionVectorsView,
                                     uint32_t frameIndex,
                                     float sharpness,
                                     vk::ImageView emissiveMatIdView)
{
    if (!m_initialized || !cmd || !inputColorHDR || !depthView || !motionVectorsView) {
        return;
    }

    const uint32_t prevIdx = m_historyParity;
    const uint32_t currIdx = 1u - m_historyParity;
    const uint32_t ringIdx = (m_dispatchSerial++) % kDescriptorRingSize;

    const bool hasCurveMask = static_cast<bool>(emissiveMatIdView);
    const vk::ImageView curveMaskView = hasCurveMask ? emissiveMatIdView : motionVectorsView;

    // Update current ring descriptor set with caller's input views + ping-pong history views
    const std::array<vk::DescriptorImageInfo, 6> imgInfos = {{
        {m_linearSampler,  inputColorHDR,           vk::ImageLayout::eShaderReadOnlyOptimal},
        {m_nearestSampler, depthView,               vk::ImageLayout::eShaderReadOnlyOptimal},
        {m_nearestSampler, motionVectorsView,       vk::ImageLayout::eShaderReadOnlyOptimal},
        {m_linearSampler,  m_history[prevIdx].view, vk::ImageLayout::eShaderReadOnlyOptimal},
        {vk::Sampler(),    m_history[currIdx].view, vk::ImageLayout::eGeneral},
        {m_nearestSampler, curveMaskView,           vk::ImageLayout::eShaderReadOnlyOptimal},
    }};

    std::array<vk::WriteDescriptorSet, 6> writes{};
    for (uint32_t b = 0; b < 6u; ++b) {
        writes[b].setDstSet(m_upscaleSets[ringIdx]);
        writes[b].setDstBinding(b);
        writes[b].setDescriptorCount(1);
        writes[b].setDescriptorType(b == 4u ? vk::DescriptorType::eStorageImage
                                            : vk::DescriptorType::eCombinedImageSampler);
        writes[b].setPImageInfo(&imgInfos[b]);
    }
    m_device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);

    // 1. Transition destination history image -> eGeneral for compute write
    cmdImageBarrier(cmd, m_history[currIdx].image,
                    vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader,
                    vk::PipelineStageFlagBits::eComputeShader,
                    vk::AccessFlagBits::eShaderRead,
                    vk::AccessFlagBits::eShaderWrite);

    // 2. Dispatch Temporal Super-Resolution Upscale compute shader
    const glm::vec2 jitterPx = computeJitterPixels(frameIndex);
    uint32_t flags = 0u;
    if (m_historyResetPending || frameIndex == 0u) {
        flags |= kUpscaleFlagResetHistory;
    }
    if (m_activeBackend == UpscalerBackend::None) {
        flags |= kUpscaleFlagBypassTemporal;
    }
    if (hasCurveMask) {
        flags |= kUpscaleFlagHasCurveMask;
    }

    const UpscalePushConstants upPush{
        m_renderExtent.width,
        m_renderExtent.height,
        m_displayExtent.width,
        m_displayExtent.height,
        jitterPx.x,
        jitterPx.y,
        frameIndex,
        flags
    };

    const uint32_t gx = (m_displayExtent.width + 7u) / 8u;
    const uint32_t gy = (m_displayExtent.height + 7u) / 8u;

    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_upscalePipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_upscalePipelineLayout,
                           0, 1, &m_upscaleSets[ringIdx], 0, nullptr);
    cmd.pushConstants(m_upscalePipelineLayout, vk::ShaderStageFlagBits::eCompute,
                      0, sizeof(UpscalePushConstants), &upPush);
    cmd.dispatch(gx, gy, 1u);

    // 3. Transition written history image -> eShaderReadOnlyOptimal
    cmdImageBarrier(cmd, m_history[currIdx].image,
                    vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                    vk::PipelineStageFlagBits::eComputeShader,
                    vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                        vk::PipelineStageFlagBits::eTransfer,
                    vk::AccessFlagBits::eShaderWrite,
                    vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead);

    // 4. Optional FidelityFX-style RCAS sharpening pass
    if (m_config.enableRCAS) {
        cmdImageBarrier(cmd, m_rcasOutput.image,
                        vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eTransfer,
                        vk::PipelineStageFlagBits::eComputeShader,
                        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
                        vk::AccessFlagBits::eShaderWrite);

        const RcasPushConstants rcasPush{
            m_displayExtent.width,
            m_displayExtent.height,
            std::clamp(sharpness, 0.0f, 1.0f),
            0u
        };

        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, m_rcasPipeline);
        cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, m_rcasPipelineLayout,
                               0, 1, &m_rcasSets[currIdx], 0, nullptr);
        cmd.pushConstants(m_rcasPipelineLayout, vk::ShaderStageFlagBits::eCompute,
                          0, sizeof(RcasPushConstants), &rcasPush);
        cmd.dispatch(gx, gy, 1u);

        cmdImageBarrier(cmd, m_rcasOutput.image,
                        vk::ImageLayout::eGeneral, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits::eComputeShader,
                        vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eFragmentShader |
                            vk::PipelineStageFlagBits::eTransfer,
                        vk::AccessFlagBits::eShaderWrite,
                        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead);

        m_lastOutputImage = m_rcasOutput.image;
        m_lastOutputView  = m_rcasOutput.view;
    } else {
        m_lastOutputImage = m_history[currIdx].image;
        m_lastOutputView  = m_history[currIdx].view;
    }

    m_historyParity       = currIdx;
    m_historyResetPending = false;
}

void TemporalUpscaler::destroyAllInternal() {
    destroyDisplayImages();

    if (m_device) {
        if (m_upscalePipeline)       m_device.destroyPipeline(m_upscalePipeline);
        if (m_upscalePipelineLayout) m_device.destroyPipelineLayout(m_upscalePipelineLayout);
        if (m_rcasPipeline)          m_device.destroyPipeline(m_rcasPipeline);
        if (m_rcasPipelineLayout)    m_device.destroyPipelineLayout(m_rcasPipelineLayout);
        if (m_descriptorPool)        m_device.destroyDescriptorPool(m_descriptorPool);
        if (m_upscaleSetLayout)      m_device.destroyDescriptorSetLayout(m_upscaleSetLayout);
        if (m_rcasSetLayout)         m_device.destroyDescriptorSetLayout(m_rcasSetLayout);
        if (m_linearSampler)         m_device.destroySampler(m_linearSampler);
        if (m_nearestSampler)        m_device.destroySampler(m_nearestSampler);
    }

    m_upscalePipeline       = vk::Pipeline();
    m_upscalePipelineLayout = vk::PipelineLayout();
    m_rcasPipeline          = vk::Pipeline();
    m_rcasPipelineLayout    = vk::PipelineLayout();
    m_descriptorPool        = vk::DescriptorPool();
    m_upscaleSetLayout      = vk::DescriptorSetLayout();
    m_rcasSetLayout         = vk::DescriptorSetLayout();
    m_linearSampler         = vk::Sampler();
    m_nearestSampler        = vk::Sampler();
    m_device                = vk::Device();
    m_allocator             = VK_NULL_HANDLE;
    m_renderExtent          = vk::Extent2D{0, 0};
    m_displayExtent         = vk::Extent2D{0, 0};
    m_historyParity         = 0u;
    m_dispatchSerial        = 0u;
    m_historyResetPending   = true;
    m_initialized           = false;
}

void TemporalUpscaler::cleanup(VulkanContext& ctx) {
    if (ctx.isInitialized() && ctx.getDevice()) {
        ctx.waitIdle();
    }
    destroyAllInternal();
}

} // namespace usd_vk
