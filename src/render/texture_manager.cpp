#include "render/texture_manager.hpp"
#include "render/vulkan_buffer.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/packing.hpp>
#include <spdlog/spdlog.h>
#include <stb_image.h>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace usd_vk {

namespace {

std::string toLowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool isExrFile(const std::filesystem::path& path) {
    const std::string ext = toLowerCopy(path.extension().string());
    if (ext == ".exr") {
        return true;
    }
    return IsEXR(path.string().c_str()) == TINYEXR_SUCCESS;
}

std::string buildCacheKey(const std::string& keyBase,
                          const TextureCreateParams& params)
{
    return keyBase +
           "|cs=" + std::to_string(static_cast<uint32_t>(params.colorSpace)) +
           "|mips=" + (params.generateMipmaps ? "1" : "0") +
           "|f32=" + (params.preferFloat32 ? "1" : "0") +
           "|clampV=" + (params.clampToEdgeV ? "1" : "0") +
           "|flipV=" + (params.flipVertically ? "1" : "0");
}

void flipImageRowsInPlace(void* pixelData, uint32_t width, uint32_t height, size_t bytesPerPixel) {
    if (!pixelData || width == 0 || height < 2u || bytesPerPixel == 0) {
        return;
    }
    const size_t rowBytes = static_cast<size_t>(width) * bytesPerPixel;
    auto* bytes = static_cast<uint8_t*>(pixelData);
    std::vector<uint8_t> tmpRow(rowBytes);
    for (uint32_t y = 0; y < height / 2u; ++y) {
        uint8_t* topRow = bytes + static_cast<size_t>(y) * rowBytes;
        uint8_t* botRow = bytes + static_cast<size_t>(height - 1u - y) * rowBytes;
        std::memcpy(tmpRow.data(), topRow, rowBytes);
        std::memcpy(topRow, botRow, rowBytes);
        std::memcpy(botRow, tmpRow.data(), rowBytes);
    }
}

void transitionImageLayout(
    vk::CommandBuffer cmd,
    vk::Image image,
    vk::ImageLayout oldLayout,
    vk::ImageLayout newLayout,
    uint32_t baseMipLevel,
    uint32_t levelCount,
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
    barrier.setSubresourceRange(vk::ImageSubresourceRange(
        vk::ImageAspectFlagBits::eColor, baseMipLevel, levelCount, 0, 1));
    barrier.setSrcAccessMask(srcAccess);
    barrier.setDstAccessMask(dstAccess);

    cmd.pipelineBarrier(srcStage, dstStage, {}, 0, nullptr, 0, nullptr, 1, &barrier);
}

std::vector<uint16_t> convertRgbaFloatToHalf(const float* src, size_t pixelCount) {
    std::vector<uint16_t> out(pixelCount * 4);
    for (size_t i = 0; i < pixelCount * 4; ++i) {
        float v = src[i];
        if (!std::isfinite(v)) {
            v = 0.0f;
        }
        v = std::clamp(v, -65504.0f, 65504.0f);
        out[i] = glm::packHalf1x16(v);
    }
    return out;
}

std::vector<float> sanitizeRgbaFloat(const float* src, size_t pixelCount) {
    std::vector<float> out(pixelCount * 4);
    for (size_t i = 0; i < pixelCount * 4; ++i) {
        float v = src[i];
        out[i] = std::isfinite(v) ? v : 0.0f;
    }
    return out;
}

std::vector<float> downsampleRgbaFloat2x2(const float* src, uint32_t srcW, uint32_t srcH,
                                          uint32_t& outW, uint32_t& outH) {
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<float> dst(static_cast<size_t>(outW) * outH * 4u, 0.0f);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const size_t idx[4] = {
                (static_cast<size_t>(sy0) * srcW + sx0) * 4u,
                (static_cast<size_t>(sy0) * srcW + sx1) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx0) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx1) * 4u
            };
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            for (size_t c = 0; c < 4u; ++c) {
                dst[dstIdx + c] = 0.25f * (src[idx[0] + c] + src[idx[1] + c] +
                                           src[idx[2] + c] + src[idx[3] + c]);
            }
        }
    }
    return dst;
}

} // namespace

// ============================================================================
// TextureManager Lifecycle
// ============================================================================

TextureManager::~TextureManager() {
    if (m_initialized) {
        destroyAllInternal();
    }
}

TextureManager::TextureManager(TextureManager&& other) noexcept
    : m_device(std::exchange(other.m_device, vk::Device()))
    , m_allocator(std::exchange(other.m_allocator, VK_NULL_HANDLE))
    , m_initialized(std::exchange(other.m_initialized, false))
    , m_textures(std::move(other.m_textures))
    , m_pathCache(std::move(other.m_pathCache))
    , m_defaultWhiteSlot(std::exchange(other.m_defaultWhiteSlot, kInvalidSlot))
    , m_defaultNormalSlot(std::exchange(other.m_defaultNormalSlot, kInvalidSlot))
    , m_defaultBlackSlot(std::exchange(other.m_defaultBlackSlot, kInvalidSlot))
    , m_defaultEnvSlot(std::exchange(other.m_defaultEnvSlot, kInvalidSlot))
{}

TextureManager& TextureManager::operator=(TextureManager&& other) noexcept {
    if (this != &other) {
        destroyAllInternal();
        m_device            = std::exchange(other.m_device, vk::Device());
        m_allocator         = std::exchange(other.m_allocator, VK_NULL_HANDLE);
        m_initialized       = std::exchange(other.m_initialized, false);
        m_textures          = std::move(other.m_textures);
        m_pathCache         = std::move(other.m_pathCache);
        m_defaultWhiteSlot  = std::exchange(other.m_defaultWhiteSlot, kInvalidSlot);
        m_defaultNormalSlot = std::exchange(other.m_defaultNormalSlot, kInvalidSlot);
        m_defaultBlackSlot  = std::exchange(other.m_defaultBlackSlot, kInvalidSlot);
        m_defaultEnvSlot    = std::exchange(other.m_defaultEnvSlot, kInvalidSlot);
    }
    return *this;
}

uint32_t TextureManager::computeMipLevels(uint32_t width, uint32_t height) {
    const uint32_t maxDim = std::max(width, height);
    if (maxDim == 0) {
        return 1u;
    }
    return static_cast<uint32_t>(std::floor(std::log2(static_cast<double>(maxDim)))) + 1u;
}

bool TextureManager::initialize(VulkanContext& context) {
    if (m_initialized) {
        return true;
    }
    if (!context.isInitialized() || !context.getDevice() ||
        context.getVmaAllocator() == VK_NULL_HANDLE) {
        SPDLOG_ERROR("TextureManager::initialize: VulkanContext is not initialized");
        return false;
    }

    m_device      = context.getDevice();
    m_allocator   = context.getVmaAllocator();
    m_initialized = true;

    if (!createDefaultTextures(context)) {
        SPDLOG_ERROR("TextureManager::initialize: Failed to create default fallback textures");
        cleanup(context);
        return false;
    }

    SPDLOG_INFO("TextureManager: Initialized with {} default fallback textures", m_textures.size());
    return true;
}

void TextureManager::destroyTexture(GpuTexture& tex) {
    if (m_device) {
        if (tex.sampler) {
            m_device.destroySampler(tex.sampler);
            tex.sampler = vk::Sampler();
        }
        if (tex.view) {
            m_device.destroyImageView(tex.view);
            tex.view = vk::ImageView();
        }
    }
    if (m_allocator != VK_NULL_HANDLE && tex.image && tex.allocation != VK_NULL_HANDLE) {
        vmaDestroyImage(m_allocator, static_cast<VkImage>(tex.image), tex.allocation);
        tex.image      = vk::Image();
        tex.allocation = VK_NULL_HANDLE;
    }
}

void TextureManager::destroyAllInternal() {
    for (auto& tex : m_textures) {
        destroyTexture(tex);
    }
    m_textures.clear();
    m_pathCache.clear();
    m_defaultWhiteSlot  = kInvalidSlot;
    m_defaultNormalSlot = kInvalidSlot;
    m_defaultBlackSlot  = kInvalidSlot;
    m_defaultEnvSlot    = kInvalidSlot;
    m_device            = vk::Device();
    m_allocator         = VK_NULL_HANDLE;
    m_initialized       = false;
}

void TextureManager::cleanup(VulkanContext& context) {
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }
    destroyAllInternal();
}

bool TextureManager::createDefaultTextures(VulkanContext& context) {
    // Slot 0: 1x1 opaque white (sRGB)
    {
        const std::array<uint8_t, 4> white = {255, 255, 255, 255};
        TextureCreateParams p{};
        p.colorSpace      = TextureColorSpace::SRGB;
        p.generateMipmaps = false;
        p.debugName       = "default_white";
        m_defaultWhiteSlot = createTextureRGBA8(context, 1, 1, white.data(), p);
        if (m_defaultWhiteSlot == kInvalidSlot) {
            return false;
        }
    }

    // Slot 1: 1x1 flat tangent-space normal (0.5, 0.5, 1.0 -> 128, 128, 255, linear UNORM)
    {
        const std::array<uint8_t, 4> flatNormal = {128, 128, 255, 255};
        TextureCreateParams p{};
        p.colorSpace      = TextureColorSpace::Linear;
        p.generateMipmaps = false;
        p.debugName       = "default_flat_normal";
        m_defaultNormalSlot = createTextureRGBA8(context, 1, 1, flatNormal.data(), p);
        if (m_defaultNormalSlot == kInvalidSlot) {
            return false;
        }
    }

    // Slot 2: 1x1 linear black (0, 0, 0, 255)
    {
        const std::array<uint8_t, 4> black = {0, 0, 0, 255};
        TextureCreateParams p{};
        p.colorSpace      = TextureColorSpace::Linear;
        p.generateMipmaps = false;
        p.debugName       = "default_black";
        m_defaultBlackSlot = createTextureRGBA8(context, 1, 1, black.data(), p);
        if (m_defaultBlackSlot == kInvalidSlot) {
            return false;
        }
    }

    // Slot 3: 16x8 neutral studio HDR environment map (linear RGBA16F, equirectangular)
    {
        constexpr uint32_t kEnvW = 16;
        constexpr uint32_t kEnvH = 8;
        std::vector<float> envPixels(static_cast<size_t>(kEnvW) * kEnvH * 4u);
        for (uint32_t y = 0; y < kEnvH; ++y) {
            // Top of equirectangular image = zenith (+Y), bottom = nadir (-Y)
            const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kEnvH);
            const float skyFactor = 1.0f - v;
            const float r = 0.08f + 0.42f * skyFactor;
            const float g = 0.09f + 0.48f * skyFactor;
            const float b = 0.11f + 0.62f * skyFactor;
            for (uint32_t x = 0; x < kEnvW; ++x) {
                const size_t idx = (static_cast<size_t>(y) * kEnvW + x) * 4u;
                envPixels[idx + 0] = r;
                envPixels[idx + 1] = g;
                envPixels[idx + 2] = b;
                envPixels[idx + 3] = 1.0f;
            }
        }
        TextureCreateParams p{};
        p.colorSpace      = TextureColorSpace::Linear;
        p.generateMipmaps = true;
        p.preferFloat32   = false;
        p.clampToEdgeV    = true;
        p.addressModeU    = vk::SamplerAddressMode::eRepeat;
        p.addressModeV    = vk::SamplerAddressMode::eClampToEdge;
        p.debugName       = "default_neutral_hdr_env";
        m_defaultEnvSlot = createTextureRGBAFloat(context, kEnvW, kEnvH, envPixels.data(), p);
        if (m_defaultEnvSlot == kInvalidSlot) {
            return false;
        }
    }

    return true;
}

// ============================================================================
// GPU Upload & Mipmap Chain Generation
// ============================================================================

bool TextureManager::generateMipmapsBlit(
    vk::CommandBuffer cmd,
    vk::Image image,
    uint32_t width,
    uint32_t height,
    uint32_t mipLevels) const
{
    int32_t mipW = static_cast<int32_t>(width);
    int32_t mipH = static_cast<int32_t>(height);

    for (uint32_t i = 1; i < mipLevels; ++i) {
        // Transition mip i-1 from TransferDst -> TransferSrc
        transitionImageLayout(
            cmd,
            image,
            vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eTransferSrcOptimal,
            i - 1, 1,
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eTransfer,
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eTransferRead);

        const int32_t nextW = std::max(1, mipW / 2);
        const int32_t nextH = std::max(1, mipH / 2);

        vk::ImageBlit blit{};
        blit.srcOffsets[0] = vk::Offset3D{0, 0, 0};
        blit.srcOffsets[1] = vk::Offset3D{mipW, mipH, 1};
        blit.srcSubresource = vk::ImageSubresourceLayers(
            vk::ImageAspectFlagBits::eColor, i - 1, 0, 1);
        blit.dstOffsets[0] = vk::Offset3D{0, 0, 0};
        blit.dstOffsets[1] = vk::Offset3D{nextW, nextH, 1};
        blit.dstSubresource = vk::ImageSubresourceLayers(
            vk::ImageAspectFlagBits::eColor, i, 0, 1);

        cmd.blitImage(
            image, vk::ImageLayout::eTransferSrcOptimal,
            image, vk::ImageLayout::eTransferDstOptimal,
            1, &blit,
            vk::Filter::eLinear);

        // Transition completed mip i-1 -> ShaderReadOnlyOptimal
        transitionImageLayout(
            cmd,
            image,
            vk::ImageLayout::eTransferSrcOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            i - 1, 1,
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
            vk::AccessFlagBits::eTransferRead,
            vk::AccessFlagBits::eShaderRead);

        mipW = nextW;
        mipH = nextH;
    }

    // Transition final mip level TransferDst -> ShaderReadOnlyOptimal
    transitionImageLayout(
        cmd,
        image,
        vk::ImageLayout::eTransferDstOptimal,
        vk::ImageLayout::eShaderReadOnlyOptimal,
        mipLevels - 1, 1,
        vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
        vk::AccessFlagBits::eTransferWrite,
        vk::AccessFlagBits::eShaderRead);

    return true;
}

uint32_t TextureManager::uploadImageInternal(
    VulkanContext& context,
    uint32_t width,
    uint32_t height,
    vk::Format format,
    const void* pixelData,
    vk::DeviceSize byteSize,
    bool isHDR,
    bool isSRGB,
    const TextureCreateParams& params,
    const std::string& sourcePath)
{
    if (!m_initialized || !pixelData || width == 0 || height == 0 || byteSize == 0) {
        SPDLOG_ERROR("TextureManager: Invalid texture upload parameters ({}x{}, {} bytes)",
                     width, height, static_cast<uint64_t>(byteSize));
        return kInvalidSlot;
    }

    vk::FormatProperties fmtProps = context.getPhysicalDevice().getFormatProperties(format);
    const bool supportsLinearFilter =
        static_cast<bool>(fmtProps.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
    const bool supportsBlit =
        supportsLinearFilter &&
        static_cast<bool>(fmtProps.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitSrc) &&
        static_cast<bool>(fmtProps.optimalTilingFeatures & vk::FormatFeatureFlagBits::eBlitDst);

    uint32_t mipLevels = params.generateMipmaps ? computeMipLevels(width, height) : 1u;
    const bool useGpuBlit = (mipLevels > 1u && supportsBlit);
    const bool useCpuFloat32Mips = (mipLevels > 1u && !supportsBlit && format == vk::Format::eR32G32B32A32Sfloat);

    if (mipLevels > 1u && !useGpuBlit && !useCpuFloat32Mips) {
        // Fallback safely to single mip if format cannot blit and is not float32 CPU-downsampled
        mipLevels = 1u;
    }

    // Prepare staging buffer (single mip for GPU blit or non-mipped; concatenated mips for CPU float32 mips)
    VulkanBuffer staging;
    std::vector<vk::BufferImageCopy> copyRegions;

    if (useCpuFloat32Mips) {
        std::vector<std::vector<float>> cpuMips;
        cpuMips.reserve(mipLevels);
        const auto* baseFloats = static_cast<const float*>(pixelData);
        cpuMips.emplace_back(baseFloats, baseFloats + static_cast<size_t>(width) * height * 4u);

        uint32_t curW = width;
        uint32_t curH = height;
        vk::DeviceSize totalBytes = cpuMips[0].size() * sizeof(float);
        for (uint32_t m = 1; m < mipLevels; ++m) {
            uint32_t nextW = 1, nextH = 1;
            cpuMips.push_back(downsampleRgbaFloat2x2(cpuMips.back().data(), curW, curH, nextW, nextH));
            curW = nextW;
            curH = nextH;
            totalBytes += cpuMips.back().size() * sizeof(float);
        }

        if (!staging.createVma(
                context,
                totalBytes,
                vk::BufferUsageFlagBits::eTransferSrc,
                VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            SPDLOG_ERROR("TextureManager: Failed to create float32 mip staging buffer");
            return kInvalidSlot;
        }

        VmaAllocationInfo sInfo{};
        vmaGetAllocationInfo(m_allocator, staging.getAllocation(), &sInfo);
        auto* mapped = static_cast<uint8_t*>(sInfo.pMappedData);
        vk::DeviceSize offset = 0;
        curW = width;
        curH = height;
        for (uint32_t m = 0; m < mipLevels; ++m) {
            const vk::DeviceSize mipBytes = cpuMips[m].size() * sizeof(float);
            std::memcpy(mapped + offset, cpuMips[m].data(), static_cast<size_t>(mipBytes));

            vk::BufferImageCopy region{};
            region.setBufferOffset(offset);
            region.setImageSubresource(vk::ImageSubresourceLayers(
                vk::ImageAspectFlagBits::eColor, m, 0, 1));
            region.setImageExtent(vk::Extent3D{curW, curH, 1});
            copyRegions.push_back(region);

            offset += mipBytes;
            curW = std::max(1u, curW / 2u);
            curH = std::max(1u, curH / 2u);
        }
        (void)vmaFlushAllocation(m_allocator, staging.getAllocation(), 0, totalBytes);
    } else {
        if (!staging.createVma(
                context,
                byteSize,
                vk::BufferUsageFlagBits::eTransferSrc,
                VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            SPDLOG_ERROR("TextureManager: Failed to create staging buffer ({} bytes)",
                         static_cast<uint64_t>(byteSize));
            return kInvalidSlot;
        }

        VmaAllocationInfo sInfo{};
        vmaGetAllocationInfo(m_allocator, staging.getAllocation(), &sInfo);
        std::memcpy(sInfo.pMappedData, pixelData, static_cast<size_t>(byteSize));
        (void)vmaFlushAllocation(m_allocator, staging.getAllocation(), 0, byteSize);

        vk::BufferImageCopy region{};
        region.setBufferOffset(0);
        region.setImageSubresource(vk::ImageSubresourceLayers(
            vk::ImageAspectFlagBits::eColor, 0, 0, 1));
        region.setImageExtent(vk::Extent3D{width, height, 1});
        copyRegions.push_back(region);
    }

    // Create VMA-backed VkImage
    VkImageCreateInfo imageInfo{};
    imageInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType     = VK_IMAGE_TYPE_2D;
    imageInfo.extent.width  = width;
    imageInfo.extent.height = height;
    imageInfo.extent.depth  = 1;
    imageInfo.mipLevels     = mipLevels;
    imageInfo.arrayLayers   = 1;
    imageInfo.format        = static_cast<VkFormat>(format);
    imageInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageInfo.usage         = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (useGpuBlit) {
        imageInfo.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }
    imageInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    GpuTexture tex{};
    tex.format     = format;
    tex.width      = width;
    tex.height     = height;
    tex.mipLevels  = mipLevels;
    tex.isHDR      = isHDR;
    tex.isSRGB     = isSRGB;
    tex.debugName  = params.debugName;
    tex.sourcePath = sourcePath;

    VkImage rawImage = VK_NULL_HANDLE;
    VkResult vmaRes = vmaCreateImage(
        m_allocator, &imageInfo, &allocInfo, &rawImage, &tex.allocation, nullptr);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("TextureManager: vmaCreateImage failed ({}x{}, VkResult={})",
                     width, height, static_cast<int>(vmaRes));
        staging.cleanup(context);
        return kInvalidSlot;
    }
    tex.image = vk::Image(rawImage);

    // Record upload + mipmap generation command buffer
    vk::CommandBuffer cmd = context.beginSingleTimeCommands();
    if (!cmd) {
        destroyTexture(tex);
        staging.cleanup(context);
        return kInvalidSlot;
    }

    transitionImageLayout(
        cmd,
        tex.image,
        vk::ImageLayout::eUndefined,
        vk::ImageLayout::eTransferDstOptimal,
        0, mipLevels,
        vk::PipelineStageFlagBits::eTopOfPipe,
        vk::PipelineStageFlagBits::eTransfer,
        {},
        vk::AccessFlagBits::eTransferWrite);

    cmd.copyBufferToImage(
        staging.getBuffer(),
        tex.image,
        vk::ImageLayout::eTransferDstOptimal,
        static_cast<uint32_t>(copyRegions.size()),
        copyRegions.data());

    if (useGpuBlit) {
        generateMipmapsBlit(cmd, tex.image, width, height, mipLevels);
    } else {
        transitionImageLayout(
            cmd,
            tex.image,
            vk::ImageLayout::eTransferDstOptimal,
            vk::ImageLayout::eShaderReadOnlyOptimal,
            0, mipLevels,
            vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
            vk::AccessFlagBits::eTransferWrite,
            vk::AccessFlagBits::eShaderRead);
    }

    if (!context.endSingleTimeCommands(cmd)) {
        SPDLOG_ERROR("TextureManager: Failed to submit texture upload commands");
        destroyTexture(tex);
        staging.cleanup(context);
        return kInvalidSlot;
    }
    staging.cleanup(context);

    // Create VkImageView covering the entire mip chain
    vk::ImageViewCreateInfo viewInfo{};
    viewInfo.setImage(tex.image);
    viewInfo.setViewType(vk::ImageViewType::e2D);
    viewInfo.setFormat(format);
    viewInfo.setSubresourceRange(vk::ImageSubresourceRange(
        vk::ImageAspectFlagBits::eColor, 0, mipLevels, 0, 1));

    vk::Result viewRes = m_device.createImageView(&viewInfo, nullptr, &tex.view);
    if (viewRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("TextureManager: createImageView failed: {}", vk::to_string(viewRes));
        destroyTexture(tex);
        return kInvalidSlot;
    }

    // Create anisotropic VkSampler (strictly respecting device features & format filter capability)
    vk::PhysicalDeviceFeatures devFeatures = context.getPhysicalDevice().getFeatures();
    vk::PhysicalDeviceProperties devProps  = context.getPhysicalDevice().getProperties();
    const bool enableAniso = (devFeatures.samplerAnisotropy == VK_TRUE) && supportsLinearFilter;

    const vk::Filter filter = supportsLinearFilter ? vk::Filter::eLinear : vk::Filter::eNearest;
    const vk::SamplerMipmapMode mipMode =
        supportsLinearFilter ? vk::SamplerMipmapMode::eLinear : vk::SamplerMipmapMode::eNearest;

    vk::SamplerCreateInfo samplerInfo{};
    samplerInfo.setMagFilter(filter);
    samplerInfo.setMinFilter(filter);
    samplerInfo.setMipmapMode(mipMode);
    samplerInfo.setAddressModeU(params.addressModeU);
    samplerInfo.setAddressModeV(params.clampToEdgeV ? vk::SamplerAddressMode::eClampToEdge : params.addressModeV);
    samplerInfo.setAddressModeW(vk::SamplerAddressMode::eRepeat);
    samplerInfo.setAnisotropyEnable(enableAniso ? VK_TRUE : VK_FALSE);
    samplerInfo.setMaxAnisotropy(enableAniso ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy) : 1.0f);
    samplerInfo.setBorderColor(vk::BorderColor::eFloatOpaqueBlack);
    samplerInfo.setUnnormalizedCoordinates(VK_FALSE);
    samplerInfo.setCompareEnable(VK_FALSE);
    samplerInfo.setCompareOp(vk::CompareOp::eAlways);
    samplerInfo.setMinLod(0.0f);
    samplerInfo.setMaxLod(static_cast<float>(mipLevels));
    samplerInfo.setMipLodBias(0.0f);

    vk::Result sampRes = m_device.createSampler(&samplerInfo, nullptr, &tex.sampler);
    if (sampRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("TextureManager: createSampler failed: {}", vk::to_string(sampRes));
        destroyTexture(tex);
        return kInvalidSlot;
    }

    const uint32_t slot = static_cast<uint32_t>(m_textures.size());
    tex.bindlessSlot = slot;
    m_textures.push_back(std::move(tex));
    return slot;
}

uint32_t TextureManager::createTextureRGBA8(
    VulkanContext& context,
    uint32_t width,
    uint32_t height,
    const uint8_t* rgbaPixels,
    const TextureCreateParams& params)
{
    const bool isSRGB = (params.colorSpace == TextureColorSpace::SRGB);
    const vk::Format format = isSRGB ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
    const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(width) * height * 4u;
    return uploadImageInternal(context, width, height, format, rgbaPixels, byteSize,
                               false, isSRGB, params, {});
}

uint32_t TextureManager::createTextureRGBAFloat(
    VulkanContext& context,
    uint32_t width,
    uint32_t height,
    const float* rgbaFloatPixels,
    const TextureCreateParams& params)
{
    if (!rgbaFloatPixels || width == 0 || height == 0) {
        return kInvalidSlot;
    }
    const size_t pixelCount = static_cast<size_t>(width) * height;
    if (params.preferFloat32) {
        std::vector<float> sanitized = sanitizeRgbaFloat(rgbaFloatPixels, pixelCount);
        const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float);
        return uploadImageInternal(context, width, height, vk::Format::eR32G32B32A32Sfloat,
                                   sanitized.data(), byteSize, true, false, params, {});
    }

    std::vector<uint16_t> halfPixels = convertRgbaFloatToHalf(rgbaFloatPixels, pixelCount);
    const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(halfPixels.size()) * sizeof(uint16_t);
    return uploadImageInternal(context, width, height, vk::Format::eR16G16B16A16Sfloat,
                               halfPixels.data(), byteSize, true, false, params, {});
}

uint32_t TextureManager::loadTexture(
    VulkanContext& context,
    const std::filesystem::path& path,
    const TextureCreateParams& params)
{
    if (!m_initialized) {
        SPDLOG_ERROR("TextureManager::loadTexture: TextureManager is not initialized");
        return kInvalidSlot;
    }

    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(path, ec) || ec) {
        SPDLOG_ERROR("TextureManager::loadTexture: File not found '{}'", path.string());
        return kInvalidSlot;
    }

    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    if (ec) {
        canonical = path;
    }

    const std::string cacheKey = buildCacheKey(canonical.string(), params);
    if (auto it = m_pathCache.find(cacheKey); it != m_pathCache.end()) {
        return it->second;
    }

    TextureCreateParams effectiveParams = params;
    if (effectiveParams.debugName.empty()) {
        effectiveParams.debugName = canonical.filename().string();
    }

    uint32_t slot = kInvalidSlot;

    // 1. OpenEXR (.exr) via tinyexr v1.0.13 (supports float16 & float32 EXR)
    if (isExrFile(canonical)) {
        float* exrRgba = nullptr;
        int width  = 0;
        int height = 0;
        const char* err = nullptr;
        const int ret = LoadEXR(&exrRgba, &width, &height, canonical.string().c_str(), &err);
        if (ret != TINYEXR_SUCCESS || !exrRgba || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: tinyexr LoadEXR failed for '{}': {}",
                         canonical.string(), err ? err : "unknown error");
            if (err) {
                FreeEXRErrorMessage(err);
            }
            if (exrRgba) {
                std::free(exrRgba);
            }
            return kInvalidSlot;
        }

        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(exrRgba, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 4u * sizeof(float));
        }

        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        if (effectiveParams.preferFloat32) {
            std::vector<float> sanitized = sanitizeRgbaFloat(exrRgba, pixelCount);
            slot = uploadImageInternal(
                context,
                static_cast<uint32_t>(width),
                static_cast<uint32_t>(height),
                vk::Format::eR32G32B32A32Sfloat,
                sanitized.data(),
                static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, effectiveParams, canonical.string());
        } else {
            std::vector<uint16_t> halfData = convertRgbaFloatToHalf(exrRgba, pixelCount);
            slot = uploadImageInternal(
                context,
                static_cast<uint32_t>(width),
                static_cast<uint32_t>(height),
                vk::Format::eR16G16B16A16Sfloat,
                halfData.data(),
                static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
                true, false, effectiveParams, canonical.string());
        }
        std::free(exrRgba);
    }
    // 2. Radiance HDR (.hdr) via stb_image v2.34
    else if (toLowerCopy(canonical.extension().string()) == ".hdr" ||
             stbi_is_hdr(canonical.string().c_str()) != 0) {
        int width = 0, height = 0, channels = 0;
        float* hdrPixels = stbi_loadf(canonical.string().c_str(), &width, &height, &channels, STBI_rgb_alpha);
        if (!hdrPixels || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: stbi_loadf failed for '{}': {}",
                         canonical.string(), stbi_failure_reason() ? stbi_failure_reason() : "unknown");
            return kInvalidSlot;
        }

        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(hdrPixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 4u * sizeof(float));
        }

        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        if (effectiveParams.preferFloat32) {
            std::vector<float> sanitized = sanitizeRgbaFloat(hdrPixels, pixelCount);
            slot = uploadImageInternal(
                context,
                static_cast<uint32_t>(width),
                static_cast<uint32_t>(height),
                vk::Format::eR32G32B32A32Sfloat,
                sanitized.data(),
                static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, effectiveParams, canonical.string());
        } else {
            std::vector<uint16_t> halfData = convertRgbaFloatToHalf(hdrPixels, pixelCount);
            slot = uploadImageInternal(
                context,
                static_cast<uint32_t>(width),
                static_cast<uint32_t>(height),
                vk::Format::eR16G16B16A16Sfloat,
                halfData.data(),
                static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
                true, false, effectiveParams, canonical.string());
        }
        stbi_image_free(hdrPixels);
    }
    // 3. LDR PNG/JPG/TGA/BMP via stb_image v2.34
    else {
        int width = 0, height = 0, channels = 0;
        stbi_uc* ldrPixels = stbi_load(canonical.string().c_str(), &width, &height, &channels, STBI_rgb_alpha);
        if (!ldrPixels || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: stbi_load failed for '{}': {}",
                         canonical.string(), stbi_failure_reason() ? stbi_failure_reason() : "unknown");
            return kInvalidSlot;
        }

        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(ldrPixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 4u);
        }

        const bool isSRGB = (effectiveParams.colorSpace == TextureColorSpace::SRGB);
        const vk::Format format = isSRGB ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
        const vk::DeviceSize byteSize =
            static_cast<vk::DeviceSize>(width) * static_cast<vk::DeviceSize>(height) * 4u;

        slot = uploadImageInternal(
            context,
            static_cast<uint32_t>(width),
            static_cast<uint32_t>(height),
            format,
            ldrPixels,
            byteSize,
            false, isSRGB, effectiveParams, canonical.string());
        stbi_image_free(ldrPixels);
    }

    if (slot != kInvalidSlot) {
        m_pathCache[cacheKey] = slot;
    }
    return slot;
}

uint32_t TextureManager::loadTextureFromMemory(
    VulkanContext& context,
    const std::string& cacheKeyName,
    const uint8_t* data,
    size_t byteSize,
    const TextureCreateParams& params)
{
    if (!m_initialized || !data || byteSize == 0) {
        SPDLOG_ERROR("TextureManager::loadTextureFromMemory: Invalid arguments for '{}'", cacheKeyName);
        return kInvalidSlot;
    }

    const std::string cacheKey = buildCacheKey(cacheKeyName, params);
    if (auto it = m_pathCache.find(cacheKey); it != m_pathCache.end()) {
        return it->second;
    }

    TextureCreateParams effectiveParams = params;
    if (effectiveParams.debugName.empty()) {
        effectiveParams.debugName = cacheKeyName;
    }

    uint32_t slot = kInvalidSlot;

    // 1. OpenEXR from memory
    if (IsEXRFromMemory(data, byteSize) == TINYEXR_SUCCESS) {
        float* exrRgba = nullptr;
        int width = 0, height = 0;
        const char* err = nullptr;
        const int ret = LoadEXRFromMemory(&exrRgba, &width, &height, data, byteSize, &err);
        if (ret != TINYEXR_SUCCESS || !exrRgba || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: LoadEXRFromMemory failed for '{}': {}",
                         cacheKeyName, err ? err : "unknown error");
            if (err) FreeEXRErrorMessage(err);
            if (exrRgba) std::free(exrRgba);
            return kInvalidSlot;
        }
        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(exrRgba, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 4u * sizeof(float));
        }
        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        if (effectiveParams.preferFloat32) {
            std::vector<float> sanitized = sanitizeRgbaFloat(exrRgba, pixelCount);
            slot = uploadImageInternal(
                context, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                vk::Format::eR32G32B32A32Sfloat, sanitized.data(),
                static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, effectiveParams, cacheKeyName);
        } else {
            std::vector<uint16_t> halfData = convertRgbaFloatToHalf(exrRgba, pixelCount);
            slot = uploadImageInternal(
                context, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                vk::Format::eR16G16B16A16Sfloat, halfData.data(),
                static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
                true, false, effectiveParams, cacheKeyName);
        }
        std::free(exrRgba);
    }
    // 2. Radiance HDR from memory
    else if (byteSize <= static_cast<size_t>(INT_MAX) &&
             stbi_is_hdr_from_memory(data, static_cast<int>(byteSize)) != 0) {
        int width = 0, height = 0, channels = 0;
        float* hdrPixels = stbi_loadf_from_memory(
            data, static_cast<int>(byteSize), &width, &height, &channels, STBI_rgb_alpha);
        if (!hdrPixels || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: stbi_loadf_from_memory failed for '{}': {}",
                         cacheKeyName, stbi_failure_reason() ? stbi_failure_reason() : "unknown");
            return kInvalidSlot;
        }
        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(hdrPixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 4u * sizeof(float));
        }
        const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        if (effectiveParams.preferFloat32) {
            std::vector<float> sanitized = sanitizeRgbaFloat(hdrPixels, pixelCount);
            slot = uploadImageInternal(
                context, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                vk::Format::eR32G32B32A32Sfloat, sanitized.data(),
                static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, effectiveParams, cacheKeyName);
        } else {
            std::vector<uint16_t> halfData = convertRgbaFloatToHalf(hdrPixels, pixelCount);
            slot = uploadImageInternal(
                context, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                vk::Format::eR16G16B16A16Sfloat, halfData.data(),
                static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
                true, false, effectiveParams, cacheKeyName);
        }
        stbi_image_free(hdrPixels);
    }
    // 3. LDR PNG/JPG/TGA/BMP from memory
    else if (byteSize <= static_cast<size_t>(INT_MAX)) {
        int width = 0, height = 0, channels = 0;
        stbi_uc* ldrPixels = stbi_load_from_memory(
            data, static_cast<int>(byteSize), &width, &height, &channels, STBI_rgb_alpha);
        if (!ldrPixels || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: stbi_load_from_memory failed for '{}': {}",
                         cacheKeyName, stbi_failure_reason() ? stbi_failure_reason() : "unknown");
            return kInvalidSlot;
        }
        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(ldrPixels, static_cast<uint32_t>(width), static_cast<uint32_t>(height), 4u);
        }
        const bool isSRGB = (effectiveParams.colorSpace == TextureColorSpace::SRGB);
        const vk::Format format = isSRGB ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
        const vk::DeviceSize imgBytes =
            static_cast<vk::DeviceSize>(width) * static_cast<vk::DeviceSize>(height) * 4u;
        slot = uploadImageInternal(
            context, static_cast<uint32_t>(width), static_cast<uint32_t>(height),
            format, ldrPixels, imgBytes, false, isSRGB, effectiveParams, cacheKeyName);
        stbi_image_free(ldrPixels);
    } else {
        SPDLOG_ERROR("TextureManager::loadTextureFromMemory: Buffer exceeds stbi limit ({} bytes) for '{}'",
                     byteSize, cacheKeyName);
        return kInvalidSlot;
    }

    if (slot != kInvalidSlot) {
        m_pathCache[cacheKey] = slot;
    }
    return slot;
}

uint32_t TextureManager::loadEnvironmentHDR(
    VulkanContext& context,
    const std::filesystem::path& path,
    bool generateMipmaps,
    bool preferFloat32)
{
    TextureCreateParams params{};
    params.colorSpace      = TextureColorSpace::Linear;
    params.generateMipmaps = generateMipmaps;
    params.preferFloat32   = preferFloat32;
    params.clampToEdgeV    = true;
    params.addressModeU    = vk::SamplerAddressMode::eRepeat;
    params.addressModeV    = vk::SamplerAddressMode::eClampToEdge;
    return loadTexture(context, path, params);
}

const GpuTexture* TextureManager::getTexture(uint32_t slot) const {
    if (slot >= m_textures.size()) {
        return nullptr;
    }
    return &m_textures[slot];
}

std::vector<vk::DescriptorImageInfo> TextureManager::getDescriptorImageInfos(
    uint32_t padToSlotCount) const
{
    const size_t targetCount = std::max(static_cast<size_t>(padToSlotCount), m_textures.size());
    std::vector<vk::DescriptorImageInfo> infos;
    infos.reserve(targetCount);

    for (const auto& tex : m_textures) {
        vk::DescriptorImageInfo info{};
        info.setSampler(tex.sampler);
        info.setImageView(tex.view);
        info.setImageLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
        infos.push_back(info);
    }

    if (infos.size() < targetCount && m_defaultWhiteSlot < m_textures.size()) {
        const GpuTexture& fallback = m_textures[m_defaultWhiteSlot];
        vk::DescriptorImageInfo fallbackInfo{};
        fallbackInfo.setSampler(fallback.sampler);
        fallbackInfo.setImageView(fallback.view);
        fallbackInfo.setImageLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
        infos.resize(targetCount, fallbackInfo);
    }

    return infos;
}

} // namespace usd_vk
