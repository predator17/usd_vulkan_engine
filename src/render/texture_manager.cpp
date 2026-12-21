#include "render/texture_manager.hpp"
#include "render/vulkan_buffer.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/packing.hpp>
#include <spdlog/spdlog.h>
#include <stb_image.h>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <utility>

namespace usd_vk {

namespace {

constexpr uint32_t kDdsMagic       = 0x20534444u; // "DDS "
constexpr uint32_t kDdsFourCcDx10  = 0x30315844u; // "DX10"
constexpr uint32_t kDdsFourCcDxt1  = 0x31545844u; // "DXT1"
constexpr uint32_t kDdsFourCcDxt5  = 0x35545844u; // "DXT5"
constexpr uint32_t kDdsFourCcBc4u  = 0x55344342u; // "BC4U"
constexpr uint32_t kDdsFourCcBc5u  = 0x55354342u; // "BC5U"
constexpr uint32_t kDdsPfFourCc    = 0x00000004u;
constexpr uint32_t kDdsDimTex2D    = 3u;

constexpr std::array<uint8_t, 12> kKtx2Magic = {
    0xABu, 0x4Bu, 0x54u, 0x58u, 0x20u, 0x32u,
    0x30u, 0xBBu, 0x0Du, 0x0Au, 0x1Au, 0x0Au
};

inline uint32_t readU32LE(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(uint32_t));
    return v;
}

inline uint64_t readU64LE(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(uint64_t));
    return v;
}

bool hasDdsMagic(const uint8_t* data, size_t byteSize) {
    return data && byteSize >= 128u && readU32LE(data) == kDdsMagic;
}

bool hasKtx2Magic(const uint8_t* data, size_t byteSize) {
    return data && byteSize >= 80u &&
           std::memcmp(data, kKtx2Magic.data(), kKtx2Magic.size()) == 0;
}

bool isCompressedExtension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return ext == ".dds" || ext == ".ktx2";
}

bool mapDxgiFormatToVulkan(uint32_t dxgiFormat,
                           TextureColorSpace requestedColorSpace,
                           vk::Format& outFormat,
                           uint32_t& outBlockBytes,
                           bool& outIsHDR,
                           bool& outIsSRGB)
{
    outIsHDR  = false;
    outIsSRGB = false;
    switch (dxgiFormat) {
        case 95u: // DXGI_FORMAT_BC6H_UF16
        case 94u: // DXGI_FORMAT_BC6H_TYPELESS
            outFormat     = vk::Format::eBc6HUfloatBlock;
            outBlockBytes = 16u;
            outIsHDR      = true;
            return true;
        case 96u: // DXGI_FORMAT_BC6H_SF16
            outFormat     = vk::Format::eBc6HSfloatBlock;
            outBlockBytes = 16u;
            outIsHDR      = true;
            return true;
        case 98u: // DXGI_FORMAT_BC7_UNORM
            outFormat     = vk::Format::eBc7UnormBlock;
            outBlockBytes = 16u;
            return true;
        case 99u: // DXGI_FORMAT_BC7_UNORM_SRGB
            outFormat     = vk::Format::eBc7SrgbBlock;
            outBlockBytes = 16u;
            outIsSRGB     = true;
            return true;
        case 97u: // DXGI_FORMAT_BC7_TYPELESS
            outIsSRGB     = (requestedColorSpace == TextureColorSpace::SRGB);
            outFormat     = outIsSRGB ? vk::Format::eBc7SrgbBlock : vk::Format::eBc7UnormBlock;
            outBlockBytes = 16u;
            return true;
        case 71u: // DXGI_FORMAT_BC1_UNORM
            outFormat     = vk::Format::eBc1RgbaUnormBlock;
            outBlockBytes = 8u;
            return true;
        case 72u: // DXGI_FORMAT_BC1_UNORM_SRGB
            outFormat     = vk::Format::eBc1RgbaSrgbBlock;
            outBlockBytes = 8u;
            outIsSRGB     = true;
            return true;
        case 77u: // DXGI_FORMAT_BC3_UNORM
            outFormat     = vk::Format::eBc3UnormBlock;
            outBlockBytes = 16u;
            return true;
        case 78u: // DXGI_FORMAT_BC3_UNORM_SRGB
            outFormat     = vk::Format::eBc3SrgbBlock;
            outBlockBytes = 16u;
            outIsSRGB     = true;
            return true;
        case 80u: // DXGI_FORMAT_BC4_UNORM
            outFormat     = vk::Format::eBc4UnormBlock;
            outBlockBytes = 8u;
            return true;
        case 83u: // DXGI_FORMAT_BC5_UNORM
            outFormat     = vk::Format::eBc5UnormBlock;
            outBlockBytes = 16u;
            return true;
        default:
            return false;
    }
}

bool classifyVulkanCompressedFormat(vk::Format format,
                                    uint32_t& outBlockBytes,
                                    bool& outIsHDR,
                                    bool& outIsSRGB)
{
    outIsHDR  = false;
    outIsSRGB = false;
    switch (format) {
        case vk::Format::eBc6HUfloatBlock:
        case vk::Format::eBc6HSfloatBlock:
            outBlockBytes = 16u;
            outIsHDR      = true;
            return true;
        case vk::Format::eBc7UnormBlock:
            outBlockBytes = 16u;
            return true;
        case vk::Format::eBc7SrgbBlock:
            outBlockBytes = 16u;
            outIsSRGB     = true;
            return true;
        case vk::Format::eBc1RgbUnormBlock:
        case vk::Format::eBc1RgbaUnormBlock:
        case vk::Format::eBc4UnormBlock:
        case vk::Format::eBc4SnormBlock:
            outBlockBytes = 8u;
            return true;
        case vk::Format::eBc1RgbSrgbBlock:
        case vk::Format::eBc1RgbaSrgbBlock:
            outBlockBytes = 8u;
            outIsSRGB     = true;
            return true;
        case vk::Format::eBc2UnormBlock:
        case vk::Format::eBc3UnormBlock:
        case vk::Format::eBc5UnormBlock:
        case vk::Format::eBc5SnormBlock:
            outBlockBytes = 16u;
            return true;
        case vk::Format::eBc2SrgbBlock:
        case vk::Format::eBc3SrgbBlock:
            outBlockBytes = 16u;
            outIsSRGB     = true;
            return true;
        default:
            return false;
    }
}

size_t computeCompressedMipBytes(uint32_t width, uint32_t height, uint32_t blockBytes) {
    const size_t blocksX = (static_cast<size_t>(std::max(1u, width)) + 3u) / 4u;
    const size_t blocksY = (static_cast<size_t>(std::max(1u, height)) + 3u) / 4u;
    return blocksX * blocksY * static_cast<size_t>(blockBytes);
}

std::vector<uint8_t> downsampleRgba8Box2x2(const uint8_t* src,
                                           uint32_t srcW,
                                           uint32_t srcH,
                                           uint32_t& outW,
                                           uint32_t& outH)
{
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint8_t> dst(static_cast<size_t>(outW) * outH * 4u, 0u);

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
                const uint32_t sum = static_cast<uint32_t>(src[idx[0] + c]) +
                                     static_cast<uint32_t>(src[idx[1] + c]) +
                                     static_cast<uint32_t>(src[idx[2] + c]) +
                                     static_cast<uint32_t>(src[idx[3] + c]);
                dst[dstIdx + c] = static_cast<uint8_t>((sum + 2u) / 4u);
            }
        }
    }
    return dst;
}

std::vector<uint16_t> downsampleRgbaHalfBox2x2(const uint16_t* src,
                                               uint32_t srcW,
                                               uint32_t srcH,
                                               uint32_t& outW,
                                               uint32_t& outH)
{
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint16_t> dst(static_cast<size_t>(outW) * outH * 4u, 0u);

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
                float avg = 0.25f * (glm::unpackHalf1x16(src[idx[0] + c]) +
                                     glm::unpackHalf1x16(src[idx[1] + c]) +
                                     glm::unpackHalf1x16(src[idx[2] + c]) +
                                     glm::unpackHalf1x16(src[idx[3] + c]));
                if (!std::isfinite(avg)) {
                    avg = 0.0f;
                }
                dst[dstIdx + c] = glm::packHalf1x16(std::clamp(avg, -65504.0f, 65504.0f));
            }
        }
    }
    return dst;
}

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
    , m_vramBudgetBytes(std::exchange(other.m_vramBudgetBytes, kDefaultVramBudgetBytes))
    , m_vramUsageBytes(std::exchange(other.m_vramUsageBytes, 0ull))
    , m_droppedMipLevels(std::exchange(other.m_droppedMipLevels, 0u))
    , m_maxTextureDimension(std::exchange(other.m_maxTextureDimension, 16384u))
{}

TextureManager& TextureManager::operator=(TextureManager&& other) noexcept {
    if (this != &other) {
        destroyAllInternal();
        m_device              = std::exchange(other.m_device, vk::Device());
        m_allocator           = std::exchange(other.m_allocator, VK_NULL_HANDLE);
        m_initialized         = std::exchange(other.m_initialized, false);
        m_textures            = std::move(other.m_textures);
        m_pathCache           = std::move(other.m_pathCache);
        m_defaultWhiteSlot    = std::exchange(other.m_defaultWhiteSlot, kInvalidSlot);
        m_defaultNormalSlot   = std::exchange(other.m_defaultNormalSlot, kInvalidSlot);
        m_defaultBlackSlot    = std::exchange(other.m_defaultBlackSlot, kInvalidSlot);
        m_defaultEnvSlot      = std::exchange(other.m_defaultEnvSlot, kInvalidSlot);
        m_vramBudgetBytes     = std::exchange(other.m_vramBudgetBytes, kDefaultVramBudgetBytes);
        m_vramUsageBytes      = std::exchange(other.m_vramUsageBytes, 0ull);
        m_droppedMipLevels    = std::exchange(other.m_droppedMipLevels, 0u);
        m_maxTextureDimension = std::exchange(other.m_maxTextureDimension, 16384u);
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

bool TextureManager::isBlockCompressedFormat(vk::Format format) {
    uint32_t blockBytes = 0;
    bool isHdr = false;
    bool isSrgb = false;
    return classifyVulkanCompressedFormat(format, blockBytes, isHdr, isSrgb);
}

uint32_t TextureManager::getFormatBlockByteSize(vk::Format format) {
    uint32_t blockBytes = 0;
    bool isHdr = false;
    bool isSrgb = false;
    if (classifyVulkanCompressedFormat(format, blockBytes, isHdr, isSrgb)) {
        return blockBytes;
    }
    switch (format) {
        case vk::Format::eR8G8B8A8Unorm:
        case vk::Format::eR8G8B8A8Srgb:
            return 4u;
        case vk::Format::eR16G16B16A16Sfloat:
            return 8u;
        case vk::Format::eR32G32B32A32Sfloat:
            return 16u;
        default:
            return 4u;
    }
}

uint64_t TextureManager::computeImageVramBytes(
    uint32_t width, uint32_t height, uint32_t mipLevels, vk::Format format)
{
    if (width == 0 || height == 0 || mipLevels == 0) {
        return 0ull;
    }
    const bool compressed = isBlockCompressedFormat(format);
    const uint32_t elemBytes = getFormatBlockByteSize(format);
    uint64_t totalBytes = 0ull;
    uint32_t w = width;
    uint32_t h = height;
    for (uint32_t m = 0; m < mipLevels; ++m) {
        if (compressed) {
            totalBytes += static_cast<uint64_t>(computeCompressedMipBytes(w, h, elemBytes));
        } else {
            totalBytes += static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * elemBytes;
        }
        w = std::max(1u, w >> 1u);
        h = std::max(1u, h >> 1u);
    }
    return totalBytes;
}

TextureResidencyStats TextureManager::getResidencyStats() const {
    TextureResidencyStats stats{};
    stats.vramBudgetBytes      = m_vramBudgetBytes;
    stats.vramUsageBytes       = m_vramUsageBytes;
    stats.residentTextureCount = static_cast<uint32_t>(m_textures.size());
    stats.droppedMipLevels     = m_droppedMipLevels;
    stats.maxTextureDimension  = m_maxTextureDimension;
    return stats;
}

uint32_t TextureManager::computeFirstResidentMip(
    uint32_t width,
    uint32_t height,
    uint32_t availableMips,
    vk::Format format,
    bool generateMipmaps) const
{
    if (width <= 1u && height <= 1u) {
        return 0u;
    }

    const uint32_t maxDropMips = (availableMips > 1u) ? (availableMips - 1u) : 0u;
    uint32_t skipMips = 0u;
    uint32_t curW = width;
    uint32_t curH = height;

    auto currentMipCount = [&](uint32_t skip, uint32_t w, uint32_t h) -> uint32_t {
        if (isBlockCompressedFormat(format)) {
            return std::max(1u, availableMips - skip);
        }
        return generateMipmaps ? computeMipLevels(w, h) : 1u;
    };

    // 1. Enforce maxTextureDimension residency cap
    if (m_maxTextureDimension > 0u) {
        while (std::max(curW, curH) > m_maxTextureDimension &&
               skipMips < maxDropMips &&
               (curW > 1u || curH > 1u)) {
            ++skipMips;
            curW = std::max(1u, curW >> 1u);
            curH = std::max(1u, curH >> 1u);
        }
    }

    // 2. Enforce VRAM budget cap by dropping top-level mips cleanly
    if (m_vramBudgetBytes > 0ull) {
        while (skipMips < maxDropMips && (curW > 1u || curH > 1u)) {
            const uint32_t remMips = currentMipCount(skipMips, curW, curH);
            const uint64_t estBytes = computeImageVramBytes(curW, curH, remMips, format);
            if (m_vramUsageBytes + estBytes <= m_vramBudgetBytes) {
                break;
            }
            ++skipMips;
            curW = std::max(1u, curW >> 1u);
            curH = std::max(1u, curH >> 1u);
        }
    }

    return skipMips;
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
    m_vramUsageBytes    = 0ull;
    m_droppedMipLevels  = 0u;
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

    const uint32_t originalWidth  = width;
    const uint32_t originalHeight = height;
    const uint32_t maxPossibleMips = computeMipLevels(width, height);
    const uint32_t firstResidentMip = computeFirstResidentMip(
        width, height, maxPossibleMips, format, params.generateMipmaps);

    // Optional CPU top-mip reduction when residency cap / VRAM budget drops top mip levels
    std::vector<uint8_t>  downsampledU8;
    std::vector<uint16_t> downsampledU16;
    std::vector<float>    downsampledF32;
    const void* activePixelData = pixelData;
    vk::DeviceSize activeByteSize = byteSize;

    if (firstResidentMip > 0u) {
        uint32_t curW = width;
        uint32_t curH = height;
        if (format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eR8G8B8A8Unorm) {
            const auto* srcBytes = static_cast<const uint8_t*>(pixelData);
            downsampledU8.assign(srcBytes, srcBytes + static_cast<size_t>(width) * height * 4u);
            for (uint32_t s = 0; s < firstResidentMip; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledU8 = downsampleRgba8Box2x2(downsampledU8.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledU8.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledU8.size());
        } else if (format == vk::Format::eR16G16B16A16Sfloat) {
            const auto* srcHalf = static_cast<const uint16_t*>(pixelData);
            downsampledU16.assign(srcHalf, srcHalf + static_cast<size_t>(width) * height * 4u);
            for (uint32_t s = 0; s < firstResidentMip; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledU16 = downsampleRgbaHalfBox2x2(downsampledU16.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledU16.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledU16.size()) * sizeof(uint16_t);
        } else if (format == vk::Format::eR32G32B32A32Sfloat) {
            const auto* srcF32 = static_cast<const float*>(pixelData);
            downsampledF32.assign(srcF32, srcF32 + static_cast<size_t>(width) * height * 4u);
            for (uint32_t s = 0; s < firstResidentMip; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledF32 = downsampleRgbaFloat2x2(downsampledF32.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledF32.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledF32.size()) * sizeof(float);
        }
        width  = curW;
        height = curH;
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
        const auto* baseFloats = static_cast<const float*>(activePixelData);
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
                activeByteSize,
                vk::BufferUsageFlagBits::eTransferSrc,
                VMA_MEMORY_USAGE_AUTO,
                VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                vk::MemoryPropertyFlagBits::eHostVisible)) {
            SPDLOG_ERROR("TextureManager: Failed to create staging buffer ({} bytes)",
                         static_cast<uint64_t>(activeByteSize));
            return kInvalidSlot;
        }

        VmaAllocationInfo sInfo{};
        vmaGetAllocationInfo(m_allocator, staging.getAllocation(), &sInfo);
        std::memcpy(sInfo.pMappedData, activePixelData, static_cast<size_t>(activeByteSize));
        (void)vmaFlushAllocation(m_allocator, staging.getAllocation(), 0, activeByteSize);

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
    tex.format           = format;
    tex.width            = width;
    tex.height           = height;
    tex.originalWidth    = originalWidth;
    tex.originalHeight   = originalHeight;
    tex.mipLevels        = mipLevels;
    tex.firstResidentMip = firstResidentMip;
    tex.vramBytes        = computeImageVramBytes(width, height, mipLevels, format);
    tex.isHDR            = isHDR;
    tex.isSRGB           = isSRGB;
    tex.isCompressed     = false;
    tex.debugName        = params.debugName;
    tex.sourcePath       = sourcePath;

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
    m_vramUsageBytes += tex.vramBytes;
    m_droppedMipLevels += tex.firstResidentMip;
    m_textures.push_back(std::move(tex));
    return slot;
}

uint32_t TextureManager::uploadCompressedInternal(
    VulkanContext& context,
    const ParsedCompressedImage& parsed,
    const TextureCreateParams& params,
    const std::string& sourcePath)
{
    if (!m_initialized || parsed.width == 0 || parsed.height == 0 || parsed.mips.empty()) {
        SPDLOG_ERROR("TextureManager: Invalid compressed texture parameters");
        return kInvalidSlot;
    }

    // Query hardware format properties before allocating GPU resources
    vk::FormatProperties fmtProps = context.getPhysicalDevice().getFormatProperties(parsed.format);
    if (!(fmtProps.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage)) {
        SPDLOG_ERROR("TextureManager: GPU does not support eSampledImage for compressed format {}",
                     vk::to_string(parsed.format));
        return kInvalidSlot;
    }

    const uint32_t totalMips = static_cast<uint32_t>(parsed.mips.size());
    const uint32_t firstResidentMip = computeFirstResidentMip(
        parsed.width, parsed.height, totalMips, parsed.format, true);
    const uint32_t residentMips = totalMips - firstResidentMip;
    const uint32_t resW = parsed.mips[firstResidentMip].width;
    const uint32_t resH = parsed.mips[firstResidentMip].height;

    // Calculate 16-byte aligned staging buffer size across all resident mip levels
    vk::DeviceSize totalStagingBytes = 0;
    std::vector<vk::DeviceSize> mipOffsets;
    mipOffsets.reserve(residentMips);
    for (uint32_t i = 0; i < residentMips; ++i) {
        totalStagingBytes = (totalStagingBytes + 15u) & ~vk::DeviceSize{15u};
        mipOffsets.push_back(totalStagingBytes);
        totalStagingBytes += static_cast<vk::DeviceSize>(parsed.mips[firstResidentMip + i].byteSize);
    }

    VulkanBuffer staging;
    if (!staging.createVma(
            context,
            totalStagingBytes,
            vk::BufferUsageFlagBits::eTransferSrc,
            VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            vk::MemoryPropertyFlagBits::eHostVisible)) {
        SPDLOG_ERROR("TextureManager: Failed to create compressed texture staging buffer ({} bytes)",
                     static_cast<uint64_t>(totalStagingBytes));
        return kInvalidSlot;
    }

    VmaAllocationInfo sInfo{};
    vmaGetAllocationInfo(m_allocator, staging.getAllocation(), &sInfo);
    auto* mapped = static_cast<uint8_t*>(sInfo.pMappedData);

    std::vector<vk::BufferImageCopy> copyRegions;
    copyRegions.reserve(residentMips);
    for (uint32_t i = 0; i < residentMips; ++i) {
        const CompressedMipSlice& slice = parsed.mips[firstResidentMip + i];
        std::memcpy(mapped + mipOffsets[i], slice.data, slice.byteSize);

        vk::BufferImageCopy region{};
        region.setBufferOffset(mipOffsets[i]);
        region.setBufferRowLength(0);
        region.setBufferImageHeight(0);
        region.setImageSubresource(vk::ImageSubresourceLayers(
            vk::ImageAspectFlagBits::eColor, i, 0, 1));
        region.setImageOffset(vk::Offset3D{0, 0, 0});
        region.setImageExtent(vk::Extent3D{slice.width, slice.height, 1});
        copyRegions.push_back(region);
    }
    (void)vmaFlushAllocation(m_allocator, staging.getAllocation(), 0, totalStagingBytes);

    // Create VMA-backed optimal compressed VkImage directly (zero CPU decompression)
    VkImageCreateInfo imageInfo{};
    imageInfo.sType         = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType     = VK_IMAGE_TYPE_2D;
    imageInfo.extent.width  = resW;
    imageInfo.extent.height = resH;
    imageInfo.extent.depth  = 1;
    imageInfo.mipLevels     = residentMips;
    imageInfo.arrayLayers   = 1;
    imageInfo.format        = static_cast<VkFormat>(parsed.format);
    imageInfo.tiling        = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    imageInfo.usage         = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.samples       = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo allocInfo{};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    GpuTexture tex{};
    tex.format           = parsed.format;
    tex.width            = resW;
    tex.height           = resH;
    tex.originalWidth    = parsed.width;
    tex.originalHeight   = parsed.height;
    tex.mipLevels        = residentMips;
    tex.firstResidentMip = firstResidentMip;
    tex.vramBytes        = computeImageVramBytes(resW, resH, residentMips, parsed.format);
    tex.isHDR            = parsed.isHDR;
    tex.isSRGB           = parsed.isSRGB;
    tex.isCompressed     = true;
    tex.debugName        = params.debugName;
    tex.sourcePath       = sourcePath;

    VkImage rawImage = VK_NULL_HANDLE;
    VkResult vmaRes = vmaCreateImage(
        m_allocator, &imageInfo, &allocInfo, &rawImage, &tex.allocation, nullptr);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("TextureManager: vmaCreateImage failed for compressed {}x{} ({}, VkResult={})",
                     resW, resH, vk::to_string(parsed.format), static_cast<int>(vmaRes));
        staging.cleanup(context);
        return kInvalidSlot;
    }
    tex.image = vk::Image(rawImage);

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
        0, residentMips,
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

    transitionImageLayout(
        cmd,
        tex.image,
        vk::ImageLayout::eTransferDstOptimal,
        vk::ImageLayout::eShaderReadOnlyOptimal,
        0, residentMips,
        vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eComputeShader,
        vk::AccessFlagBits::eTransferWrite,
        vk::AccessFlagBits::eShaderRead);

    if (!context.endSingleTimeCommands(cmd)) {
        SPDLOG_ERROR("TextureManager: Failed to submit compressed texture upload commands");
        destroyTexture(tex);
        staging.cleanup(context);
        return kInvalidSlot;
    }
    staging.cleanup(context);

    vk::ImageViewCreateInfo viewInfo{};
    viewInfo.setImage(tex.image);
    viewInfo.setViewType(vk::ImageViewType::e2D);
    viewInfo.setFormat(parsed.format);
    viewInfo.setSubresourceRange(vk::ImageSubresourceRange(
        vk::ImageAspectFlagBits::eColor, 0, residentMips, 0, 1));

    vk::Result viewRes = m_device.createImageView(&viewInfo, nullptr, &tex.view);
    if (viewRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("TextureManager: createImageView failed for compressed texture: {}", vk::to_string(viewRes));
        destroyTexture(tex);
        return kInvalidSlot;
    }

    const bool supportsLinearFilter =
        static_cast<bool>(fmtProps.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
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
    samplerInfo.setMaxLod(static_cast<float>(residentMips));
    samplerInfo.setMipLodBias(0.0f);

    vk::Result sampRes = m_device.createSampler(&samplerInfo, nullptr, &tex.sampler);
    if (sampRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("TextureManager: createSampler failed for compressed texture: {}", vk::to_string(sampRes));
        destroyTexture(tex);
        return kInvalidSlot;
    }

    const uint32_t slot = static_cast<uint32_t>(m_textures.size());
    tex.bindlessSlot = slot;
    m_vramUsageBytes += tex.vramBytes;
    m_droppedMipLevels += tex.firstResidentMip;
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

    // 0. Hardware block-compressed DDS (DX10) / KTX2 direct streaming
    if (isCompressedExtension(canonical)) {
        slot = loadCompressedFile(context, canonical, effectiveParams);
        if (slot != kInvalidSlot) {
            m_pathCache[cacheKey] = slot;
        }
        return slot;
    }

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

    // 0. Hardware block-compressed DDS (DX10) / KTX2 from memory
    if (hasDdsMagic(data, byteSize) || hasKtx2Magic(data, byteSize)) {
        return loadCompressedFromMemory(context, cacheKeyName, data, byteSize, effectiveParams);
    }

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

uint32_t TextureManager::loadCompressedFromMemory(
    VulkanContext& context,
    const std::string& cacheKeyName,
    const uint8_t* data,
    size_t byteSize,
    const TextureCreateParams& params)
{
    if (!m_initialized || !data || byteSize == 0) {
        SPDLOG_ERROR("TextureManager::loadCompressedFromMemory: Invalid arguments for '{}'", cacheKeyName);
        return kInvalidSlot;
    }

    const std::string cacheKey = buildCacheKey("compressed:" + cacheKeyName, params);
    if (auto it = m_pathCache.find(cacheKey); it != m_pathCache.end()) {
        return it->second;
    }

    TextureCreateParams effectiveParams = params;
    if (effectiveParams.debugName.empty()) {
        effectiveParams.debugName = cacheKeyName;
    }

    ParsedCompressedImage parsed{};

    if (hasDdsMagic(data, byteSize)) {
        // Parse DDS header (4-byte magic + 124-byte DDS_HEADER)
        const uint32_t dwSize = readU32LE(data + 4u);
        if (dwSize != 124u) {
            SPDLOG_ERROR("TextureManager: Invalid DDS header size {} for '{}'", dwSize, cacheKeyName);
            return kInvalidSlot;
        }
        const uint32_t height      = readU32LE(data + 12u);
        const uint32_t width       = readU32LE(data + 16u);
        const uint32_t mipMapCount = std::max(1u, readU32LE(data + 28u));
        const uint32_t pfFlags     = readU32LE(data + 80u);
        const uint32_t fourCc      = readU32LE(data + 84u);

        if (width == 0u || height == 0u) {
            SPDLOG_ERROR("TextureManager: DDS zero dimensions ({}x{}) for '{}'", width, height, cacheKeyName);
            return kInvalidSlot;
        }

        size_t payloadOffset = 128u;
        if ((pfFlags & kDdsPfFourCc) != 0u && fourCc == kDdsFourCcDx10) {
            if (byteSize < 148u) {
                SPDLOG_ERROR("TextureManager: Truncated DDS DX10 header for '{}'", cacheKeyName);
                return kInvalidSlot;
            }
            const uint32_t dxgiFormat        = readU32LE(data + 128u);
            const uint32_t resourceDimension = readU32LE(data + 132u);
            if (resourceDimension != kDdsDimTex2D) {
                SPDLOG_ERROR("TextureManager: Unsupported DDS DX10 dimension {} for '{}'",
                             resourceDimension, cacheKeyName);
                return kInvalidSlot;
            }
            if (!mapDxgiFormatToVulkan(dxgiFormat, params.colorSpace,
                                       parsed.format, parsed.blockBytes,
                                       parsed.isHDR, parsed.isSRGB)) {
                SPDLOG_ERROR("TextureManager: Unsupported DDS DXGI format {} for '{}'",
                             dxgiFormat, cacheKeyName);
                return kInvalidSlot;
            }
            payloadOffset = 148u;
        } else if ((pfFlags & kDdsPfFourCc) != 0u) {
            const bool wantSrgb = (params.colorSpace == TextureColorSpace::SRGB);
            switch (fourCc) {
                case kDdsFourCcDxt1:
                    parsed.format     = wantSrgb ? vk::Format::eBc1RgbaSrgbBlock : vk::Format::eBc1RgbaUnormBlock;
                    parsed.blockBytes = 8u;
                    parsed.isSRGB     = wantSrgb;
                    break;
                case kDdsFourCcDxt5:
                    parsed.format     = wantSrgb ? vk::Format::eBc3SrgbBlock : vk::Format::eBc3UnormBlock;
                    parsed.blockBytes = 16u;
                    parsed.isSRGB     = wantSrgb;
                    break;
                case kDdsFourCcBc4u:
                    parsed.format     = vk::Format::eBc4UnormBlock;
                    parsed.blockBytes = 8u;
                    break;
                case kDdsFourCcBc5u:
                    parsed.format     = vk::Format::eBc5UnormBlock;
                    parsed.blockBytes = 16u;
                    break;
                default:
                    SPDLOG_ERROR("TextureManager: Unsupported legacy DDS FourCC 0x{:08x} for '{}'",
                                 fourCc, cacheKeyName);
                    return kInvalidSlot;
            }
        } else {
            SPDLOG_ERROR("TextureManager: DDS file '{}' is not FourCC/DX10 block-compressed", cacheKeyName);
            return kInvalidSlot;
        }

        parsed.width  = width;
        parsed.height = height;
        parsed.mips.reserve(mipMapCount);

        size_t cursor = payloadOffset;
        uint32_t mipW = width;
        uint32_t mipH = height;
        for (uint32_t m = 0; m < mipMapCount; ++m) {
            const size_t mipBytes = computeCompressedMipBytes(mipW, mipH, parsed.blockBytes);
            if (cursor + mipBytes > byteSize) {
                SPDLOG_ERROR("TextureManager: Truncated DDS mip {} payload for '{}' (need {}, have {})",
                             m, cacheKeyName, cursor + mipBytes, byteSize);
                return kInvalidSlot;
            }
            parsed.mips.push_back(CompressedMipSlice{data + cursor, mipBytes, mipW, mipH});
            cursor += mipBytes;
            mipW = std::max(1u, mipW >> 1u);
            mipH = std::max(1u, mipH >> 1u);
        }
    } else if (hasKtx2Magic(data, byteSize)) {
        // Parse KTX2 header (12-byte identifier + 68-byte header = 80 bytes)
        const auto vkFmt             = static_cast<vk::Format>(readU32LE(data + 12u));
        const uint32_t pixelWidth    = readU32LE(data + 20u);
        const uint32_t pixelHeight   = readU32LE(data + 24u);
        const uint32_t pixelDepth    = readU32LE(data + 28u);
        const uint32_t faceCount     = readU32LE(data + 36u);
        const uint32_t levelCount    = std::max(1u, readU32LE(data + 40u));
        const uint32_t supercomp     = readU32LE(data + 44u);

        if (pixelWidth == 0u || pixelHeight == 0u || pixelDepth > 1u || faceCount != 1u) {
            SPDLOG_ERROR("TextureManager: Unsupported KTX2 dimensions ({}x{}x{}, faces={}) for '{}'",
                         pixelWidth, pixelHeight, pixelDepth, faceCount, cacheKeyName);
            return kInvalidSlot;
        }
        if (supercomp != 0u) {
            SPDLOG_ERROR("TextureManager: Unsupported KTX2 supercompression scheme {} for '{}'",
                         supercomp, cacheKeyName);
            return kInvalidSlot;
        }
        if (!classifyVulkanCompressedFormat(vkFmt, parsed.blockBytes, parsed.isHDR, parsed.isSRGB)) {
            SPDLOG_ERROR("TextureManager: Unsupported KTX2 VkFormat {} for '{}'",
                         static_cast<uint32_t>(vkFmt), cacheKeyName);
            return kInvalidSlot;
        }

        const size_t levelIndexEnd = 80u + static_cast<size_t>(levelCount) * 24u;
        if (levelIndexEnd > byteSize) {
            SPDLOG_ERROR("TextureManager: Truncated KTX2 level index for '{}'", cacheKeyName);
            return kInvalidSlot;
        }

        parsed.format = vkFmt;
        parsed.width  = pixelWidth;
        parsed.height = pixelHeight;
        parsed.mips.reserve(levelCount);

        uint32_t mipW = pixelWidth;
        uint32_t mipH = pixelHeight;
        for (uint32_t m = 0; m < levelCount; ++m) {
            const size_t entryOff     = 80u + static_cast<size_t>(m) * 24u;
            const uint64_t byteOffset = readU64LE(data + entryOff);
            const uint64_t byteLength = readU64LE(data + entryOff + 8u);
            const size_t expected     = computeCompressedMipBytes(mipW, mipH, parsed.blockBytes);
            if (byteOffset > byteSize || byteLength < expected || (byteSize - byteOffset) < byteLength) {
                SPDLOG_ERROR("TextureManager: Invalid KTX2 mip {} range (off={}, len={}, expected={}) for '{}'",
                             m, byteOffset, byteLength, expected, cacheKeyName);
                return kInvalidSlot;
            }
            parsed.mips.push_back(CompressedMipSlice{
                data + static_cast<size_t>(byteOffset), expected, mipW, mipH});
            mipW = std::max(1u, mipW >> 1u);
            mipH = std::max(1u, mipH >> 1u);
        }
    } else {
        SPDLOG_ERROR("TextureManager::loadCompressedFromMemory: Unrecognized compressed header for '{}' (expected DDS or KTX2)",
                     cacheKeyName);
        return kInvalidSlot;
    }

    const uint32_t slot = uploadCompressedInternal(context, parsed, effectiveParams, cacheKeyName);
    if (slot != kInvalidSlot) {
        m_pathCache[cacheKey] = slot;
    }
    return slot;
}

uint32_t TextureManager::loadCompressedFile(
    VulkanContext& context,
    const std::filesystem::path& path,
    const TextureCreateParams& params)
{
    std::error_code ec;
    if (path.empty() || !std::filesystem::exists(path, ec) || ec) {
        SPDLOG_ERROR("TextureManager::loadCompressedFile: File not found '{}'", path.string());
        return kInvalidSlot;
    }

    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    if (ec) {
        canonical = path;
    }

    std::ifstream in(canonical, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        SPDLOG_ERROR("TextureManager::loadCompressedFile: Could not open '{}'", canonical.string());
        return kInvalidSlot;
    }
    const std::streamsize size = in.tellg();
    if (size <= 0) {
        SPDLOG_ERROR("TextureManager::loadCompressedFile: Empty file '{}'", canonical.string());
        return kInvalidSlot;
    }
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), size)) {
        SPDLOG_ERROR("TextureManager::loadCompressedFile: Failed to read '{}'", canonical.string());
        return kInvalidSlot;
    }

    TextureCreateParams effectiveParams = params;
    if (effectiveParams.debugName.empty()) {
        effectiveParams.debugName = canonical.filename().string();
    }
    return loadCompressedFromMemory(context, canonical.string(), bytes.data(), bytes.size(), effectiveParams);
}

std::map<uint32_t, std::filesystem::path> TextureManager::resolveUdimTiles(
    const std::string& pathPattern)
{
    namespace fs = std::filesystem;
    std::map<uint32_t, fs::path> tiles;
    if (pathPattern.empty()) {
        return tiles;
    }

    const fs::path rawPath(pathPattern);
    const fs::path parentDir = rawPath.has_parent_path() ? rawPath.parent_path() : fs::path(".");
    std::error_code ec;
    if (!fs::is_directory(parentDir, ec) || ec) {
        return tiles;
    }

    const std::string filename = rawPath.filename().string();
    std::string prefix;
    std::string suffix;

    // 1. Check for <UDIM> (case-insensitive) token
    const std::string lowerFilename = toLowerCopy(filename);
    const size_t tagPos = lowerFilename.find("<udim>");
    if (tagPos != std::string::npos) {
        prefix = filename.substr(0, tagPos);
        suffix = filename.substr(tagPos + 6u);
    } else {
        // 2. Check for an explicit 4-digit UDIM tile number (1001..1099) bounded by non-digits
        bool foundNumbered = false;
        for (size_t i = 0; i + 4u <= filename.size(); ++i) {
            const bool leftOk = (i == 0) || !std::isdigit(static_cast<unsigned char>(filename[i - 1]));
            const bool rightOk = (i + 4u == filename.size()) ||
                                 !std::isdigit(static_cast<unsigned char>(filename[i + 4u]));
            if (!leftOk || !rightOk) {
                continue;
            }
            if (std::isdigit(static_cast<unsigned char>(filename[i])) &&
                std::isdigit(static_cast<unsigned char>(filename[i + 1])) &&
                std::isdigit(static_cast<unsigned char>(filename[i + 2])) &&
                std::isdigit(static_cast<unsigned char>(filename[i + 3]))) {
                const uint32_t tileId = static_cast<uint32_t>(std::stoul(filename.substr(i, 4u)));
                if (tileId >= 1001u && tileId <= 1099u) {
                    prefix = filename.substr(0, i);
                    suffix = filename.substr(i + 4u);
                    foundNumbered = true;
                    break;
                }
            }
        }
        if (!foundNumbered) {
            return tiles;
        }
    }

    for (const auto& entry : fs::directory_iterator(parentDir, ec)) {
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }
        const std::string candidate = entry.path().filename().string();
        if (candidate.size() != prefix.size() + 4u + suffix.size()) {
            continue;
        }
        if (candidate.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        if (candidate.compare(prefix.size() + 4u, suffix.size(), suffix) != 0) {
            continue;
        }
        const std::string digits = candidate.substr(prefix.size(), 4u);
        if (!std::all_of(digits.begin(), digits.end(), [](unsigned char c) {
                return std::isdigit(c) != 0;
            })) {
            continue;
        }
        const uint32_t tileId = static_cast<uint32_t>(std::stoul(digits));
        if (tileId >= 1001u && tileId <= 1099u) {
            fs::path resolved = fs::weakly_canonical(entry.path(), ec);
            tiles[tileId] = ec ? entry.path() : resolved;
        }
    }

    return tiles;
}

UdimTextureSet TextureManager::loadUdimTextureSet(
    VulkanContext& context,
    const std::string& pathPattern,
    const TextureCreateParams& params)
{
    UdimTextureSet result{};
    result.pattern = pathPattern;

    const auto tiles = resolveUdimTiles(pathPattern);
    for (const auto& [tileId, tilePath] : tiles) {
        TextureCreateParams tileParams = params;
        if (!tileParams.debugName.empty()) {
            tileParams.debugName += "_udim_" + std::to_string(tileId);
        } else {
            tileParams.debugName = tilePath.filename().string();
        }
        const uint32_t slot = loadTexture(context, tilePath, tileParams);
        if (slot != kInvalidSlot) {
            result.tileSlots[tileId] = slot;
            if (result.baseSlot == kInvalidSlot) {
                result.baseSlot = slot;
            }
        }
    }
    return result;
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
