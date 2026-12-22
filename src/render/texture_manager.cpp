#include "render/texture_manager.hpp"
#include "render/vulkan_buffer.hpp"
#include "render/vulkan_context.hpp"

#include <glm/gtc/packing.hpp>
#include <spdlog/spdlog.h>
#include <stb_image.h>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>
#include <unordered_set>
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

std::vector<uint8_t> downsampleNormalRgba8Box2x2(const uint8_t* src,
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
            float nx = 0.0f, ny = 0.0f, nz = 0.0f;
            uint32_t aSum = 0u;
            int valid = 0;
            for (int k = 0; k < 4; ++k) {
                const float r = static_cast<float>(src[idx[k] + 0u]) * (1.0f / 255.0f);
                const float g = static_cast<float>(src[idx[k] + 1u]) * (1.0f / 255.0f);
                const float b = static_cast<float>(src[idx[k] + 2u]) * (1.0f / 255.0f);
                aSum += static_cast<uint32_t>(src[idx[k] + 3u]);
                if (!(r < 0.05f && g < 0.05f && b < 0.10f)) {
                    nx += r * 2.0f - 1.0f;
                    ny += g * 2.0f - 1.0f;
                    nz += b * 2.0f - 1.0f;
                    ++valid;
                }
            }
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            if (valid == 0) {
                dst[dstIdx + 0u] = 128u;
                dst[dstIdx + 1u] = 128u;
                dst[dstIdx + 2u] = 255u;
            } else {
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-5f) {
                    nx /= len; ny /= len; nz /= len;
                } else {
                    nx = 0.0f; ny = 0.0f; nz = 1.0f;
                }
                dst[dstIdx + 0u] = static_cast<uint8_t>(std::lround(std::clamp(nx * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                dst[dstIdx + 1u] = static_cast<uint8_t>(std::lround(std::clamp(ny * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                dst[dstIdx + 2u] = static_cast<uint8_t>(std::lround(std::clamp(nz * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
            }
            dst[dstIdx + 3u] = static_cast<uint8_t>((aSum + 2u) / 4u);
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
    std::string key = keyBase +
           "|cs=" + std::to_string(static_cast<uint32_t>(params.colorSpace)) +
           "|mips=" + (params.generateMipmaps ? "1" : "0") +
           "|f32=" + (params.preferFloat32 ? "1" : "0") +
           "|clampV=" + (params.clampToEdgeV ? "1" : "0") +
           "|flipV=" + (params.flipVertically ? "1" : "0") +
           "|amU=" + std::to_string(static_cast<uint32_t>(params.addressModeU)) +
           "|amV=" + std::to_string(static_cast<uint32_t>(params.addressModeV)) +
           "|aces=" + (params.convertExrAcesCgToLinearSrgb ? "1" : "0") +
           "|cnn=" + (params.clampNonNegative ? "1" : "0") +
           "|c01=" + (params.clampUnitRange ? "1" : "0") +
           "|nrm=" + (params.isNormalMap ? "1" : "0");
    if (!params.isNormalMap && params.hasValueTransform()) {
        key += "|vs=" + std::to_string(params.valueScale[0]) + "," + std::to_string(params.valueScale[1]) + "," +
               std::to_string(params.valueScale[2]) + "," + std::to_string(params.valueScale[3]) +
               "|vb=" + std::to_string(params.valueBias[0]) + "," + std::to_string(params.valueBias[1]) + "," +
               std::to_string(params.valueBias[2]) + "," + std::to_string(params.valueBias[3]);
    }
    return key;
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

std::vector<uint16_t> convertScalarFloatToHalf(const float* src, size_t pixelCount) {
    std::vector<uint16_t> out(pixelCount);
    for (size_t i = 0; i < pixelCount; ++i) {
        float v = src[i];
        if (!std::isfinite(v)) {
            v = 0.0f;
        }
        v = std::clamp(v, -65504.0f, 65504.0f);
        out[i] = glm::packHalf1x16(v);
    }
    return out;
}

std::vector<float> sanitizeScalarFloat(const float* src, size_t pixelCount) {
    std::vector<float> out(pixelCount);
    for (size_t i = 0; i < pixelCount; ++i) {
        const float v = src[i];
        out[i] = std::isfinite(v) ? v : 0.0f;
    }
    return out;
}

inline bool isNormalMapGutterPixel(float r, float g, float b) {
    return (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) ||
           (r < 0.05f && g < 0.05f && b < 0.10f);
}

void sanitizeNormalMapGutterRgbaFloat(float* rgba, size_t pixelCount) {
    if (!rgba) return;
    for (size_t i = 0; i < pixelCount; ++i) {
        float& r = rgba[i * 4u + 0u];
        float& g = rgba[i * 4u + 1u];
        float& b = rgba[i * 4u + 2u];
        if (isNormalMapGutterPixel(r, g, b)) {
            r = 0.5f;
            g = 0.5f;
            b = 1.0f;
        }
    }
}

std::vector<float> downsampleNormalRgbaFloat2x2(const float* src, uint32_t srcW, uint32_t srcH,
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
            float nx = 0.0f, ny = 0.0f, nz = 0.0f, aSum = 0.0f;
            int valid = 0;
            for (int k = 0; k < 4; ++k) {
                const float r = src[idx[k] + 0u];
                const float g = src[idx[k] + 1u];
                const float b = src[idx[k] + 2u];
                aSum += src[idx[k] + 3u];
                if (!isNormalMapGutterPixel(r, g, b)) {
                    nx += r * 2.0f - 1.0f;
                    ny += g * 2.0f - 1.0f;
                    nz += b * 2.0f - 1.0f;
                    ++valid;
                }
            }
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            if (valid == 0) {
                dst[dstIdx + 0u] = 0.5f;
                dst[dstIdx + 1u] = 0.5f;
                dst[dstIdx + 2u] = 1.0f;
            } else {
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-5f) {
                    nx /= len; ny /= len; nz /= len;
                } else {
                    nx = 0.0f; ny = 0.0f; nz = 1.0f;
                }
                dst[dstIdx + 0u] = std::clamp(nx * 0.5f + 0.5f, 0.0f, 1.0f);
                dst[dstIdx + 1u] = std::clamp(ny * 0.5f + 0.5f, 0.0f, 1.0f);
                dst[dstIdx + 2u] = std::clamp(nz * 0.5f + 0.5f, 0.0f, 1.0f);
            }
            dst[dstIdx + 3u] = 0.25f * aSum;
        }
    }
    return dst;
}

std::vector<float> downsampleScalarFloat2x2(const float* src, uint32_t srcW, uint32_t srcH,
                                            uint32_t& outW, uint32_t& outH) {
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<float> dst(static_cast<size_t>(outW) * outH, 0.0f);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            dst[static_cast<size_t>(y) * outW + x] = 0.25f * (
                src[static_cast<size_t>(sy0) * srcW + sx0] +
                src[static_cast<size_t>(sy0) * srcW + sx1] +
                src[static_cast<size_t>(sy1) * srcW + sx0] +
                src[static_cast<size_t>(sy1) * srcW + sx1]);
        }
    }
    return dst;
}

std::vector<uint16_t> downsampleScalarHalfBox2x2(const uint16_t* src, uint32_t srcW, uint32_t srcH,
                                                 uint32_t& outW, uint32_t& outH) {
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint16_t> dst(static_cast<size_t>(outW) * outH, 0u);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            float avg = 0.25f * (
                glm::unpackHalf1x16(src[static_cast<size_t>(sy0) * srcW + sx0]) +
                glm::unpackHalf1x16(src[static_cast<size_t>(sy0) * srcW + sx1]) +
                glm::unpackHalf1x16(src[static_cast<size_t>(sy1) * srcW + sx0]) +
                glm::unpackHalf1x16(src[static_cast<size_t>(sy1) * srcW + sx1]));
            if (!std::isfinite(avg)) {
                avg = 0.0f;
            }
            dst[static_cast<size_t>(y) * outW + x] = glm::packHalf1x16(std::clamp(avg, -65504.0f, 65504.0f));
        }
    }
    return dst;
}

inline float readExrChannelSample(const unsigned char* const* channelPtrs,
                                  const int* pixelTypes,
                                  int chIdx,
                                  size_t elemIdx)
{
    if (chIdx < 0 || !channelPtrs || !channelPtrs[chIdx]) {
        return 0.0f;
    }
    const int ptype = pixelTypes[chIdx];
    if (ptype == TINYEXR_PIXELTYPE_FLOAT) {
        const float v = reinterpret_cast<const float*>(channelPtrs[chIdx])[elemIdx];
        return std::isfinite(v) ? v : 0.0f;
    }
    if (ptype == TINYEXR_PIXELTYPE_HALF) {
        const uint16_t h = reinterpret_cast<const uint16_t*>(channelPtrs[chIdx])[elemIdx];
        const float v = glm::unpackHalf1x16(h);
        return std::isfinite(v) ? v : 0.0f;
    }
    if (ptype == TINYEXR_PIXELTYPE_UINT) {
        return static_cast<float>(reinterpret_cast<const uint32_t*>(channelPtrs[chIdx])[elemIdx]);
    }
    return 0.0f;
}

struct ExrChannelMapping {
    int  idxR = -1;
    int  idxG = -1;
    int  idxB = -1;
    int  idxA = -1;
    bool isSingleChannel = false;
};

ExrChannelMapping resolveExrChannelMapping(const EXRHeader& header) {
    ExrChannelMapping m{};
    if (header.num_channels <= 0 || !header.channels) {
        return m;
    }

    auto classifyLeaf = [&](const std::string& rawName, bool allowLayered,
                            int chIndex, std::string& chosenLayer,
                            int& idxR, int& idxG, int& idxB, int& idxA, int& idxY) {
        std::string layer;
        std::string leaf = rawName;
        const size_t dotPos = rawName.rfind('.');
        if (dotPos != std::string::npos) {
            if (!allowLayered) {
                return;
            }
            layer = rawName.substr(0, dotPos);
            leaf  = rawName.substr(dotPos + 1u);
            if (!chosenLayer.empty() && layer != chosenLayer) {
                return;
            }
        } else if (allowLayered) {
            return;
        }

        const std::string low = toLowerCopy(leaf);
        bool matched = false;
        if (low == "r" || low == "red") {
            if (idxR < 0) { idxR = chIndex; matched = true; }
        } else if (low == "g" || low == "green") {
            if (idxG < 0) { idxG = chIndex; matched = true; }
        } else if (low == "b" || low == "blue") {
            if (idxB < 0) { idxB = chIndex; matched = true; }
        } else if (low == "a" || low == "alpha") {
            if (idxA < 0) { idxA = chIndex; matched = true; }
        } else if (low == "y" || low == "luma" || low == "luminance") {
            if (idxY < 0) { idxY = chIndex; matched = true; }
        }
        if (matched && allowLayered && chosenLayer.empty()) {
            chosenLayer = layer;
        }
    };

    int idxR = -1, idxG = -1, idxB = -1, idxA = -1, idxY = -1;
    std::string chosenLayer;

    // Pass 1: unlayered top-level channels (R, G, B, A, Y)
    for (int i = 0; i < header.num_channels; ++i) {
        classifyLeaf(header.channels[i].name, false, i, chosenLayer, idxR, idxG, idxB, idxA, idxY);
    }

    // Pass 2: if no top-level RGB/Y found, pick first layer (e.g. default.R/G/B or RGBA.R/G/B)
    if (idxR < 0 && idxG < 0 && idxB < 0 && idxY < 0) {
        for (int i = 0; i < header.num_channels; ++i) {
            classifyLeaf(header.channels[i].name, true, i, chosenLayer, idxR, idxG, idxB, idxA, idxY);
        }
    }

    if (idxR >= 0 && idxG >= 0 && idxB >= 0) {
        m.idxR = idxR;
        m.idxG = idxG;
        m.idxB = idxB;
        m.idxA = idxA;
        m.isSingleChannel = false;
        return m;
    }

    // Single-channel scalar or grayscale luminance map (roughness, metallic, height, mask, Y, R)
    if (header.num_channels == 1) {
        m.idxR = 0;
        m.isSingleChannel = true;
        return m;
    }
    if (idxY >= 0 && idxA < 0) {
        m.idxR = idxY;
        m.isSingleChannel = true;
        return m;
    }
    if (idxY >= 0 && idxA >= 0) {
        m.idxR = idxY;
        m.idxG = idxY;
        m.idxB = idxY;
        m.idxA = idxA;
        m.isSingleChannel = false;
        return m;
    }
    if (idxR >= 0 && idxG >= 0) {
        // 2-channel RG map (e.g. XY normal or UV offset)
        m.idxR = idxR;
        m.idxG = idxG;
        m.idxB = -1;
        m.idxA = idxA;
        m.isSingleChannel = false;
        return m;
    }
    if (idxR >= 0) {
        m.idxR = idxR;
        m.isSingleChannel = true;
        return m;
    }
    // Generic fallback: if >= 3 channels, map first 3 as RGB; else channel 0 as scalar
    if (header.num_channels >= 3) {
        m.idxR = 0;
        m.idxG = 1;
        m.idxB = 2;
        m.idxA = (header.num_channels >= 4) ? 3 : -1;
        m.isSingleChannel = false;
    } else {
        m.idxR = 0;
        m.isSingleChannel = true;
    }
    return m;
}

bool supportsOptimalR16FloatSampling(VulkanContext& context, vk::Format fmt) {
    const vk::FormatProperties props = context.getPhysicalDevice().getFormatProperties(fmt);
    const auto required = vk::FormatFeatureFlagBits::eSampledImage |
                          vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
                          vk::FormatFeatureFlagBits::eBlitSrc |
                          vk::FormatFeatureFlagBits::eBlitDst;
    return (props.optimalTilingFeatures & required) == required;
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
    , m_freeSlots(std::move(other.m_freeSlots))
    , m_pathCache(std::move(other.m_pathCache))
    , m_samplerCache(std::move(other.m_samplerCache))
    , m_defaultWhiteSlot(std::exchange(other.m_defaultWhiteSlot, kInvalidSlot))
    , m_defaultNormalSlot(std::exchange(other.m_defaultNormalSlot, kInvalidSlot))
    , m_defaultBlackSlot(std::exchange(other.m_defaultBlackSlot, kInvalidSlot))
    , m_defaultEnvSlot(std::exchange(other.m_defaultEnvSlot, kInvalidSlot))
    , m_vramBudgetBytes(std::exchange(other.m_vramBudgetBytes, kDefaultVramBudgetBytes))
    , m_vramUsageBytes(std::exchange(other.m_vramUsageBytes, 0ull))
    , m_droppedMipLevels(std::exchange(other.m_droppedMipLevels, 0u))
    , m_maxTextureDimension(std::exchange(other.m_maxTextureDimension, 16384u))
    , m_maxBindlessSlots(std::exchange(other.m_maxBindlessSlots, 8192u))
    , m_vramBudgetExplicitlySet(std::exchange(other.m_vramBudgetExplicitlySet, false))
    , m_convertExrAcesCgToLinearSrgb(std::exchange(other.m_convertExrAcesCgToLinearSrgb, false))
{}

TextureManager& TextureManager::operator=(TextureManager&& other) noexcept {
    if (this != &other) {
        destroyAllInternal();
        m_device              = std::exchange(other.m_device, vk::Device());
        m_allocator           = std::exchange(other.m_allocator, VK_NULL_HANDLE);
        m_initialized         = std::exchange(other.m_initialized, false);
        m_textures            = std::move(other.m_textures);
        m_freeSlots           = std::move(other.m_freeSlots);
        m_pathCache           = std::move(other.m_pathCache);
        m_samplerCache        = std::move(other.m_samplerCache);
        m_defaultWhiteSlot    = std::exchange(other.m_defaultWhiteSlot, kInvalidSlot);
        m_defaultNormalSlot   = std::exchange(other.m_defaultNormalSlot, kInvalidSlot);
        m_defaultBlackSlot    = std::exchange(other.m_defaultBlackSlot, kInvalidSlot);
        m_defaultEnvSlot      = std::exchange(other.m_defaultEnvSlot, kInvalidSlot);
        m_vramBudgetBytes     = std::exchange(other.m_vramBudgetBytes, kDefaultVramBudgetBytes);
        m_vramUsageBytes      = std::exchange(other.m_vramUsageBytes, 0ull);
        m_droppedMipLevels    = std::exchange(other.m_droppedMipLevels, 0u);
        m_maxTextureDimension = std::exchange(other.m_maxTextureDimension, 16384u);
        m_maxBindlessSlots    = std::exchange(other.m_maxBindlessSlots, 8192u);
        m_vramBudgetExplicitlySet      = std::exchange(other.m_vramBudgetExplicitlySet, false);
        m_convertExrAcesCgToLinearSrgb = std::exchange(other.m_convertExrAcesCgToLinearSrgb, false);
    }
    return *this;
}

uint64_t TextureManager::computeSafeDefaultVramBudget(uint64_t deviceLocalVramBytes) {
    if (deviceLocalVramBytes == 0ull) {
        return kDefaultVramBudgetBytes;
    }
    constexpr uint64_t kMaxSafeBudget = 3584ull * 1024ull * 1024ull; // 3.5 GiB
    constexpr uint64_t kMinSafeBudget = 256ull * 1024ull * 1024ull;  // 256 MiB
    const uint64_t pct35 =
        (deviceLocalVramBytes / 20ull) * 7ull + ((deviceLocalVramBytes % 20ull) * 7ull) / 20ull;
    return std::clamp(pct35, kMinSafeBudget, kMaxSafeBudget);
}

void TextureManager::convertAcesCgToLinearSrgb(float& r, float& g, float& b) {
    // Exact Academy ACEScg (AP1, D60) -> Linear Rec.709 / sRGB (D65 via Bradford CAT) 3x3 matrix
    const float inR = std::isfinite(r) ? r : 0.0f;
    const float inG = std::isfinite(g) ? g : 0.0f;
    const float inB = std::isfinite(b) ? b : 0.0f;

    const float outR =  1.70505099f * inR - 0.62179212f * inG - 0.08325887f * inB;
    const float outG = -0.13025642f * inR + 1.14080474f * inG - 0.01054832f * inB;
    const float outB = -0.02400336f * inR - 0.12896898f * inG + 1.15297233f * inB;

    r = std::max(0.0f, outR);
    g = std::max(0.0f, outG);
    b = std::max(0.0f, outB);
}

bool TextureManager::isUdimPattern(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    const std::string lower = toLowerCopy(path);
    return lower.find("<udim>") != std::string::npos;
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
        case vk::Format::eR16Sfloat:
            return 2u;
        case vk::Format::eR32Sfloat:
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

uint32_t TextureManager::getResidentTextureCount() const {
    uint32_t count = 0u;
    for (const auto& tex : m_textures) {
        if (tex.valid()) {
            ++count;
        }
    }
    return count;
}

TextureResidencyStats TextureManager::getResidencyStats() const {
    TextureResidencyStats stats{};
    stats.vramBudgetBytes      = m_vramBudgetBytes;
    stats.vramUsageBytes       = m_vramUsageBytes;
    stats.residentTextureCount = getResidentTextureCount();
    stats.droppedMipLevels     = m_droppedMipLevels;
    stats.maxTextureDimension  = m_maxTextureDimension;
    return stats;
}

bool TextureManager::isDefaultSlot(uint32_t slot) const {
    return slot == m_defaultWhiteSlot ||
           slot == m_defaultNormalSlot ||
           slot == m_defaultBlackSlot ||
           slot == m_defaultEnvSlot;
}

bool TextureManager::hasAvailableSlot() const {
    return !m_freeSlots.empty() || (m_textures.size() < static_cast<size_t>(m_maxBindlessSlots));
}

uint32_t TextureManager::commitTextureSlot(GpuTexture&& tex) {
    uint32_t slot = kInvalidSlot;
    if (!m_freeSlots.empty()) {
        slot = m_freeSlots.back();
        m_freeSlots.pop_back();
        tex.bindlessSlot = slot;
        m_vramUsageBytes += tex.vramBytes;
        m_droppedMipLevels += tex.firstResidentMip;
        m_textures[slot] = std::move(tex);
        return slot;
    }
    if (m_textures.size() >= static_cast<size_t>(m_maxBindlessSlots)) {
        destroyTexture(tex);
        return kInvalidSlot;
    }
    slot = static_cast<uint32_t>(m_textures.size());
    tex.bindlessSlot = slot;
    m_vramUsageBytes += tex.vramBytes;
    m_droppedMipLevels += tex.firstResidentMip;
    m_textures.push_back(std::move(tex));
    return slot;
}

void TextureManager::resetToDefaults(VulkanContext& context) {
    if (!m_initialized) {
        return;
    }
    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    uint32_t keepCount = 0u;
    for (uint32_t i = 0u; i < static_cast<uint32_t>(m_textures.size()); ++i) {
        if (isDefaultSlot(i)) {
            keepCount = std::max(keepCount, i + 1u);
        } else {
            destroyTexture(m_textures[i]);
            m_textures[i] = GpuTexture{};
        }
    }
    m_textures.resize(keepCount);
    m_freeSlots.clear();
    for (uint32_t i = 0u; i < keepCount; ++i) {
        if (!m_textures[i].valid()) {
            m_freeSlots.push_back(i);
        }
    }
    m_pathCache.clear();

    m_vramUsageBytes   = 0ull;
    m_droppedMipLevels = 0u;
    for (const auto& tex : m_textures) {
        if (tex.valid()) {
            m_vramUsageBytes   += tex.vramBytes;
            m_droppedMipLevels += tex.firstResidentMip;
        }
    }
}

uint32_t TextureManager::evictUnreferenced(VulkanContext& context,
                                           const std::unordered_set<uint32_t>& usedSlots) {
    if (!m_initialized || m_textures.empty()) {
        return 0u;
    }

    bool anyToEvict = false;
    for (uint32_t i = 0u; i < static_cast<uint32_t>(m_textures.size()); ++i) {
        if (!isDefaultSlot(i) && m_textures[i].valid() && !usedSlots.contains(i)) {
            anyToEvict = true;
            break;
        }
    }
    if (!anyToEvict) {
        return 0u;
    }

    if (context.isInitialized() && context.getDevice()) {
        context.waitIdle();
    }

    uint32_t evictedCount = 0u;
    uint64_t freedBytes   = 0ull;
    std::unordered_set<uint32_t> evictedSlots;

    for (uint32_t i = 0u; i < static_cast<uint32_t>(m_textures.size()); ++i) {
        if (isDefaultSlot(i) || !m_textures[i].valid() || usedSlots.contains(i)) {
            continue;
        }
        freedBytes += m_textures[i].vramBytes;
        destroyTexture(m_textures[i]);
        m_textures[i] = GpuTexture{};
        evictedSlots.insert(i);
        ++evictedCount;
    }

    // Remove path-cache entries referencing evicted slots
    for (auto it = m_pathCache.begin(); it != m_pathCache.end(); ) {
        if (evictedSlots.contains(it->second)) {
            it = m_pathCache.erase(it);
        } else {
            ++it;
        }
    }

    // Compact trailing empty slots & rebuild clean free-slot list (lowest indices reused first via back())
    while (!m_textures.empty() && !m_textures.back().valid() &&
           !isDefaultSlot(static_cast<uint32_t>(m_textures.size() - 1u))) {
        m_textures.pop_back();
    }

    m_freeSlots.clear();
    for (uint32_t i = static_cast<uint32_t>(m_textures.size()); i > 0u; --i) {
        const uint32_t slot = i - 1u;
        if (!m_textures[slot].valid()) {
            m_freeSlots.push_back(slot);
        }
    }

    m_vramUsageBytes   = 0ull;
    m_droppedMipLevels = 0u;
    for (const auto& tex : m_textures) {
        if (tex.valid()) {
            m_vramUsageBytes   += tex.vramBytes;
            m_droppedMipLevels += tex.firstResidentMip;
        }
    }

    if (evictedCount > 0u) {
        SPDLOG_INFO("TextureManager: Evicted {} unreferenced textures (freed {:.1f} MiB, resident={} / {:.1f} MiB)",
                    evictedCount,
                    static_cast<double>(freedBytes) / (1024.0 * 1024.0),
                    getResidentTextureCount(),
                    static_cast<double>(m_vramUsageBytes) / (1024.0 * 1024.0));
    }
    return evictedCount;
}

uint32_t TextureManager::findCachedSlot(const std::string& cacheKey,
                                        const TextureCreateParams& params) const {
    if (!m_initialized || cacheKey.empty()) {
        return kInvalidSlot;
    }
    const std::string fullKey = buildCacheKey(cacheKey, params);
    auto it = m_pathCache.find(fullKey);
    if (it != m_pathCache.end() && it->second < m_textures.size() && m_textures[it->second].valid()) {
        return it->second;
    }
    return kInvalidSlot;
}

uint32_t TextureManager::computeFirstResidentMip(
    uint32_t width,
    uint32_t height,
    uint32_t availableMips,
    vk::Format format,
    bool generateMipmaps,
    uint32_t maxDimOverride) const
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

    // 1. Enforce maxTextureDimension residency cap (or fair batch override)
    uint32_t effectiveMaxDim = m_maxTextureDimension;
    if (maxDimOverride > 0u) {
        effectiveMaxDim = (effectiveMaxDim > 0u)
                              ? std::min(effectiveMaxDim, maxDimOverride)
                              : maxDimOverride;
    }
    if (effectiveMaxDim > 0u) {
        while (std::max(curW, curH) > effectiveMaxDim &&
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
    if (!m_vramBudgetExplicitlySet) {
        m_vramBudgetBytes = computeSafeDefaultVramBudget(context.getDeviceLocalVramBytes());
    }
    m_initialized = true;

    if (!createDefaultTextures(context)) {
        SPDLOG_ERROR("TextureManager::initialize: Failed to create default fallback textures");
        cleanup(context);
        return false;
    }

    SPDLOG_INFO("TextureManager: Initialized with {} default fallback textures (vramBudget={:.0f} MiB, maxTexDim={}, acescgExr={})",
                m_textures.size(),
                static_cast<double>(m_vramBudgetBytes) / (1024.0 * 1024.0),
                m_maxTextureDimension,
                m_convertExrAcesCgToLinearSrgb ? "ON" : "OFF");
    return true;
}

vk::Sampler TextureManager::getOrCreateSampler(
    VulkanContext& context,
    bool supportsLinearFilter,
    const TextureCreateParams& params)
{
    const vk::SamplerAddressMode addrU = params.addressModeU;
    const vk::SamplerAddressMode addrV =
        params.clampToEdgeV ? vk::SamplerAddressMode::eClampToEdge : params.addressModeV;

    // Pack sampler state into a 64-bit key (deduplicates across all 8,192 textures so we never
    // exceed NVIDIA RTX 3080's maxSamplerAllocationCount = 4000!).
    const uint64_t key =
        (supportsLinearFilter ? 1ull : 0ull) |
        (static_cast<uint64_t>(static_cast<uint32_t>(addrU) & 0xFFu) << 8u) |
        (static_cast<uint64_t>(static_cast<uint32_t>(addrV) & 0xFFu) << 16u);

    if (auto it = m_samplerCache.find(key); it != m_samplerCache.end()) {
        return it->second;
    }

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
    samplerInfo.setAddressModeU(addrU);
    samplerInfo.setAddressModeV(addrV);
    samplerInfo.setAddressModeW(vk::SamplerAddressMode::eRepeat);
    samplerInfo.setAnisotropyEnable(enableAniso ? VK_TRUE : VK_FALSE);
    samplerInfo.setMaxAnisotropy(enableAniso ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy) : 1.0f);
    samplerInfo.setBorderColor(vk::BorderColor::eFloatOpaqueBlack);
    samplerInfo.setUnnormalizedCoordinates(VK_FALSE);
    samplerInfo.setCompareEnable(VK_FALSE);
    samplerInfo.setCompareOp(vk::CompareOp::eAlways);
    samplerInfo.setMinLod(0.0f);
    samplerInfo.setMaxLod(VK_LOD_CLAMP_NONE);
    samplerInfo.setMipLodBias(0.0f);

    vk::Sampler sampler;
    const vk::Result sampRes = m_device.createSampler(&samplerInfo, nullptr, &sampler);
    if (sampRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("TextureManager: createSampler failed: {}", vk::to_string(sampRes));
        return vk::Sampler();
    }

    m_samplerCache.emplace(key, sampler);
    return sampler;
}

void TextureManager::destroyTexture(GpuTexture& tex) {
    // Samplers are owned & deduplicated in m_samplerCache; only destroy image view & VMA image here.
    tex.sampler = vk::Sampler();
    if (m_device) {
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
    m_freeSlots.clear();
    if (m_device) {
        for (auto& [key, sampler] : m_samplerCache) {
            if (sampler) {
                m_device.destroySampler(sampler);
            }
        }
    }
    m_samplerCache.clear();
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
    const std::string& sourcePath,
    uint32_t originalWidthOverride,
    uint32_t originalHeightOverride,
    uint32_t preDroppedMips)
{
    if (!m_initialized || !pixelData || width == 0 || height == 0 || byteSize == 0) {
        SPDLOG_ERROR("TextureManager: Invalid texture upload parameters ({}x{}, {} bytes)",
                     width, height, static_cast<uint64_t>(byteSize));
        return kInvalidSlot;
    }

    if (!hasAvailableSlot()) {
        SPDLOG_WARN("TextureManager: Bindless texture limit ({}) reached; skipping upload of '{}'",
                    m_maxBindlessSlots, sourcePath.empty() ? params.debugName : sourcePath);
        return kInvalidSlot;
    }

    const uint32_t originalWidth  = (originalWidthOverride > 0u) ? originalWidthOverride : width;
    const uint32_t originalHeight = (originalHeightOverride > 0u) ? originalHeightOverride : height;
    const uint32_t maxPossibleMips = computeMipLevels(width, height);
    const uint32_t extraSkipMips = computeFirstResidentMip(
        width, height, maxPossibleMips, format, params.generateMipmaps);
    const uint32_t totalDroppedMips = preDroppedMips + extraSkipMips;

    // Optional UsdUVTexture scale/bias transform (applied BEFORE mip downsampling; NEVER on normal maps)
    std::vector<uint8_t>  transformedU8;
    std::vector<uint16_t> transformedU16;
    std::vector<float>    transformedF32;
    const void* activePixelData = pixelData;
    vk::DeviceSize activeByteSize = byteSize;

    if (!params.isNormalMap && params.hasValueTransform()) {
        auto srgbToLin = [](float s) -> float {
            return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
        };
        auto linToSrgb = [](float c) -> float {
            c = std::clamp(c, 0.0f, 1.0f);
            return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
        };
        const size_t pxCount = static_cast<size_t>(width) * height;
        const auto& sc = params.valueScale;
        const auto& bi = params.valueBias;
        if (format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eR8G8B8A8Unorm) {
            const auto* src = static_cast<const uint8_t*>(pixelData);
            transformedU8.resize(pxCount * 4u);
            const bool isSrgbFmt = (format == vk::Format::eR8G8B8A8Srgb);
            for (size_t i = 0; i < pxCount; ++i) {
                for (size_t c = 0; c < 4u; ++c) {
                    float v = static_cast<float>(src[i * 4u + c]) * (1.0f / 255.0f);
                    if (isSrgbFmt && c < 3u) v = srgbToLin(v);
                    v = v * sc[c] + bi[c];
                    v = std::clamp(v, 0.0f, 1.0f);
                    if (isSrgbFmt && c < 3u) v = linToSrgb(v);
                    transformedU8[i * 4u + c] = static_cast<uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
                }
            }
            activePixelData = transformedU8.data();
            activeByteSize  = static_cast<vk::DeviceSize>(transformedU8.size());
        } else if (format == vk::Format::eR16G16B16A16Sfloat) {
            const auto* src = static_cast<const uint16_t*>(pixelData);
            transformedU16.resize(pxCount * 4u);
            for (size_t i = 0; i < pxCount; ++i) {
                for (size_t c = 0; c < 4u; ++c) {
                    float v = glm::unpackHalf1x16(src[i * 4u + c]) * sc[c] + bi[c];
                    if (params.clampUnitRange) v = std::clamp(v, 0.0f, 1.0f);
                    else if (params.clampNonNegative) v = std::max(v, 0.0f);
                    transformedU16[i * 4u + c] = glm::packHalf1x16(std::clamp(v, -65504.0f, 65504.0f));
                }
            }
            activePixelData = transformedU16.data();
            activeByteSize  = static_cast<vk::DeviceSize>(transformedU16.size()) * sizeof(uint16_t);
        } else if (format == vk::Format::eR32G32B32A32Sfloat) {
            const auto* src = static_cast<const float*>(pixelData);
            transformedF32.resize(pxCount * 4u);
            for (size_t i = 0; i < pxCount; ++i) {
                for (size_t c = 0; c < 4u; ++c) {
                    float v = src[i * 4u + c] * sc[c] + bi[c];
                    if (params.clampUnitRange) v = std::clamp(v, 0.0f, 1.0f);
                    else if (params.clampNonNegative) v = std::max(v, 0.0f);
                    transformedF32[i * 4u + c] = std::isfinite(v) ? v : 0.0f;
                }
            }
            activePixelData = transformedF32.data();
            activeByteSize  = static_cast<vk::DeviceSize>(transformedF32.size()) * sizeof(float);
        } else if (format == vk::Format::eR16Sfloat) {
            const auto* src = static_cast<const uint16_t*>(pixelData);
            transformedU16.resize(pxCount);
            for (size_t i = 0; i < pxCount; ++i) {
                float v = glm::unpackHalf1x16(src[i]) * sc[0] + bi[0];
                if (params.clampUnitRange) v = std::clamp(v, 0.0f, 1.0f);
                else if (params.clampNonNegative) v = std::max(v, 0.0f);
                transformedU16[i] = glm::packHalf1x16(std::clamp(v, -65504.0f, 65504.0f));
            }
            activePixelData = transformedU16.data();
            activeByteSize  = static_cast<vk::DeviceSize>(transformedU16.size()) * sizeof(uint16_t);
        } else if (format == vk::Format::eR32Sfloat) {
            const auto* src = static_cast<const float*>(pixelData);
            transformedF32.resize(pxCount);
            for (size_t i = 0; i < pxCount; ++i) {
                float v = src[i] * sc[0] + bi[0];
                if (params.clampUnitRange) v = std::clamp(v, 0.0f, 1.0f);
                else if (params.clampNonNegative) v = std::max(v, 0.0f);
                transformedF32[i] = std::isfinite(v) ? v : 0.0f;
            }
            activePixelData = transformedF32.data();
            activeByteSize  = static_cast<vk::DeviceSize>(transformedF32.size()) * sizeof(float);
        }
    }

    // Optional CPU top-mip reduction BEFORE staging/Vulkan allocation when residency cap / VRAM budget drops top mips
    std::vector<uint8_t>  downsampledU8;
    std::vector<uint16_t> downsampledU16;
    std::vector<float>    downsampledF32;

    if (extraSkipMips > 0u) {
        uint32_t curW = width;
        uint32_t curH = height;
        if (format == vk::Format::eR8G8B8A8Srgb || format == vk::Format::eR8G8B8A8Unorm) {
            const auto* srcBytes = static_cast<const uint8_t*>(activePixelData);
            downsampledU8.assign(srcBytes, srcBytes + static_cast<size_t>(width) * height * 4u);
            for (uint32_t s = 0; s < extraSkipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                if (params.isNormalMap && format == vk::Format::eR8G8B8A8Unorm) {
                    downsampledU8 = downsampleNormalRgba8Box2x2(downsampledU8.data(), curW, curH, nextW, nextH);
                } else {
                    downsampledU8 = downsampleRgba8Box2x2(downsampledU8.data(), curW, curH, nextW, nextH);
                }
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledU8.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledU8.size());
        } else if (format == vk::Format::eR16G16B16A16Sfloat) {
            const auto* srcHalf = static_cast<const uint16_t*>(activePixelData);
            downsampledU16.assign(srcHalf, srcHalf + static_cast<size_t>(width) * height * 4u);
            for (uint32_t s = 0; s < extraSkipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledU16 = downsampleRgbaHalfBox2x2(downsampledU16.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledU16.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledU16.size()) * sizeof(uint16_t);
        } else if (format == vk::Format::eR32G32B32A32Sfloat) {
            const auto* srcF32 = static_cast<const float*>(activePixelData);
            downsampledF32.assign(srcF32, srcF32 + static_cast<size_t>(width) * height * 4u);
            for (uint32_t s = 0; s < extraSkipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledF32 = downsampleRgbaFloat2x2(downsampledF32.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledF32.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledF32.size()) * sizeof(float);
        } else if (format == vk::Format::eR16Sfloat) {
            const auto* srcHalf = static_cast<const uint16_t*>(activePixelData);
            downsampledU16.assign(srcHalf, srcHalf + static_cast<size_t>(width) * height);
            for (uint32_t s = 0; s < extraSkipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledU16 = downsampleScalarHalfBox2x2(downsampledU16.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activePixelData = downsampledU16.data();
            activeByteSize  = static_cast<vk::DeviceSize>(downsampledU16.size()) * sizeof(uint16_t);
        } else if (format == vk::Format::eR32Sfloat) {
            const auto* srcF32 = static_cast<const float*>(activePixelData);
            downsampledF32.assign(srcF32, srcF32 + static_cast<size_t>(width) * height);
            for (uint32_t s = 0; s < extraSkipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampledF32 = downsampleScalarFloat2x2(downsampledF32.data(), curW, curH, nextW, nextH);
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
    tex.firstResidentMip = totalDroppedMips;
    tex.vramBytes        = computeImageVramBytes(width, height, mipLevels, format);
    tex.isHDR            = isHDR;
    tex.isSRGB           = isSRGB;
    tex.isCompressed     = false;
    tex.debugName        = params.debugName;
    tex.sourcePath       = sourcePath;

    VkImage rawImage = VK_NULL_HANDLE;
    VmaAllocationInfo vmaInfo{};
    VkResult vmaRes = vmaCreateImage(
        m_allocator, &imageInfo, &allocInfo, &rawImage, &tex.allocation, &vmaInfo);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("TextureManager: vmaCreateImage failed ({}x{}, VkResult={})",
                     width, height, static_cast<int>(vmaRes));
        staging.cleanup(context);
        return kInvalidSlot;
    }
    tex.image              = vk::Image(rawImage);
    tex.allocatedVramBytes = (vmaInfo.size > 0u) ? static_cast<uint64_t>(vmaInfo.size) : tex.vramBytes;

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

    // Create VkImageView covering the entire mip chain (broadcast R -> R,R,R,1 for single-channel scalar formats)
    vk::ImageViewCreateInfo viewInfo{};
    viewInfo.setImage(tex.image);
    viewInfo.setViewType(vk::ImageViewType::e2D);
    viewInfo.setFormat(format);
    if (format == vk::Format::eR16Sfloat || format == vk::Format::eR32Sfloat) {
        viewInfo.setComponents(vk::ComponentMapping{
            vk::ComponentSwizzle::eR,
            vk::ComponentSwizzle::eR,
            vk::ComponentSwizzle::eR,
            vk::ComponentSwizzle::eOne
        });
    }
    viewInfo.setSubresourceRange(vk::ImageSubresourceRange(
        vk::ImageAspectFlagBits::eColor, 0, mipLevels, 0, 1));

    vk::Result viewRes = m_device.createImageView(&viewInfo, nullptr, &tex.view);
    if (viewRes != vk::Result::eSuccess) {
        SPDLOG_ERROR("TextureManager: createImageView failed: {}", vk::to_string(viewRes));
        destroyTexture(tex);
        return kInvalidSlot;
    }

    // Fetch deduplicated anisotropic VkSampler (prevents hitting RTX 3080's 4000 sampler allocation limit)
    tex.sampler = getOrCreateSampler(context, supportsLinearFilter, params);
    if (!tex.sampler) {
        destroyTexture(tex);
        return kInvalidSlot;
    }

    return commitTextureSlot(std::move(tex));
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

    if (!hasAvailableSlot()) {
        SPDLOG_WARN("TextureManager: Bindless texture limit ({}) reached; skipping compressed upload '{}'",
                    m_maxBindlessSlots, sourcePath.empty() ? params.debugName : sourcePath);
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
    VmaAllocationInfo vmaInfo{};
    VkResult vmaRes = vmaCreateImage(
        m_allocator, &imageInfo, &allocInfo, &rawImage, &tex.allocation, &vmaInfo);
    if (vmaRes != VK_SUCCESS) {
        SPDLOG_ERROR("TextureManager: vmaCreateImage failed for compressed {}x{} ({}, VkResult={})",
                     resW, resH, vk::to_string(parsed.format), static_cast<int>(vmaRes));
        staging.cleanup(context);
        return kInvalidSlot;
    }
    tex.image              = vk::Image(rawImage);
    tex.allocatedVramBytes = (vmaInfo.size > 0u) ? static_cast<uint64_t>(vmaInfo.size) : tex.vramBytes;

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
    if (parsed.format == vk::Format::eBc4UnormBlock || parsed.format == vk::Format::eBc4SnormBlock) {
        viewInfo.setComponents(vk::ComponentMapping{
            vk::ComponentSwizzle::eR,
            vk::ComponentSwizzle::eR,
            vk::ComponentSwizzle::eR,
            vk::ComponentSwizzle::eOne
        });
    }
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
    tex.sampler = getOrCreateSampler(context, supportsLinearFilter, params);
    if (!tex.sampler) {
        destroyTexture(tex);
        return kInvalidSlot;
    }

    return commitTextureSlot(std::move(tex));
}

uint32_t TextureManager::createTextureRGBA8(
    VulkanContext& context,
    uint32_t width,
    uint32_t height,
    const uint8_t* rgbaPixels,
    const TextureCreateParams& params,
    const std::string& cacheKey)
{
    std::string fullKey;
    if (!cacheKey.empty()) {
        fullKey = buildCacheKey(cacheKey, params);
        if (auto it = m_pathCache.find(fullKey);
            it != m_pathCache.end() && it->second < m_textures.size() && m_textures[it->second].valid()) {
            return it->second;
        }
    }

    const bool isSRGB = (params.colorSpace == TextureColorSpace::SRGB);
    const vk::Format format = isSRGB ? vk::Format::eR8G8B8A8Srgb : vk::Format::eR8G8B8A8Unorm;
    const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(width) * height * 4u;
    const uint32_t slot = uploadImageInternal(context, width, height, format, rgbaPixels, byteSize,
                                              false, isSRGB, params, cacheKey);
    if (slot != kInvalidSlot && !fullKey.empty()) {
        m_pathCache[fullKey] = slot;
    }
    return slot;
}

uint32_t TextureManager::createTextureRGBAFloat(
    VulkanContext& context,
    uint32_t width,
    uint32_t height,
    const float* rgbaFloatPixels,
    const TextureCreateParams& params,
    const std::string& cacheKey)
{
    if (!rgbaFloatPixels || width == 0 || height == 0) {
        return kInvalidSlot;
    }

    std::string fullKey;
    if (!cacheKey.empty()) {
        fullKey = buildCacheKey(cacheKey, params);
        if (auto it = m_pathCache.find(fullKey);
            it != m_pathCache.end() && it->second < m_textures.size() && m_textures[it->second].valid()) {
            return it->second;
        }
    }

    const size_t pixelCount = static_cast<size_t>(width) * height;
    const TextureCreateParams& effectiveParams = params;
    uint32_t slot = kInvalidSlot;
    if (effectiveParams.preferFloat32) {
        std::vector<float> work(rgbaFloatPixels, rgbaFloatPixels + pixelCount * 4u);
        uint32_t curW = width;
        uint32_t curH = height;
        const uint32_t skipMips = computeFirstResidentMip(
            curW, curH, computeMipLevels(curW, curH), vk::Format::eR32G32B32A32Sfloat, effectiveParams.generateMipmaps);
        for (uint32_t s = 0; s < skipMips; ++s) {
            uint32_t nextW = 1u, nextH = 1u;
            work = downsampleRgbaFloat2x2(work.data(), curW, curH, nextW, nextH);
            curW = nextW;
            curH = nextH;
        }
        std::vector<float> sanitized = sanitizeRgbaFloat(work.data(), static_cast<size_t>(curW) * curH);
        const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float);
        slot = uploadImageInternal(context, curW, curH, vk::Format::eR32G32B32A32Sfloat,
                                   sanitized.data(), byteSize, true, false, effectiveParams, cacheKey,
                                   width, height, skipMips);
    } else {
        std::vector<float> work(rgbaFloatPixels, rgbaFloatPixels + pixelCount * 4u);
        uint32_t curW = width;
        uint32_t curH = height;
        const uint32_t skipMips = computeFirstResidentMip(
            curW, curH, computeMipLevels(curW, curH), vk::Format::eR16G16B16A16Sfloat, effectiveParams.generateMipmaps);
        for (uint32_t s = 0; s < skipMips; ++s) {
            uint32_t nextW = 1u, nextH = 1u;
            work = downsampleRgbaFloat2x2(work.data(), curW, curH, nextW, nextH);
            curW = nextW;
            curH = nextH;
        }
        std::vector<uint16_t> halfPixels = convertRgbaFloatToHalf(work.data(), static_cast<size_t>(curW) * curH);
        const vk::DeviceSize byteSize = static_cast<vk::DeviceSize>(halfPixels.size()) * sizeof(uint16_t);
        slot = uploadImageInternal(context, curW, curH, vk::Format::eR16G16B16A16Sfloat,
                                   halfPixels.data(), byteSize, true, false, effectiveParams, cacheKey,
                                   width, height, skipMips);
    }
    if (slot != kInvalidSlot && !fullKey.empty()) {
        m_pathCache[fullKey] = slot;
    }
    return slot;
}

bool TextureManager::decodeExrFromFile(
    const std::filesystem::path& path,
    const TextureCreateParams& params,
    vk::Format targetRgbaFormat,
    vk::Format targetSingleChannelFormat,
    DecodedExrResult& outResult,
    uint32_t maxDimOverride) const
{
    outResult = DecodedExrResult{};
    const std::string pathStr = path.string();

    EXRVersion exrVersion{};
    const int verRet = ParseEXRVersionFromFile(&exrVersion, pathStr.c_str());
    if (verRet != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("TextureManager: ParseEXRVersionFromFile failed for '{}' (code={})", pathStr, verRet);
        return false;
    }
    if (exrVersion.non_image) {
        SPDLOG_ERROR("TextureManager: Deep OpenEXR image '{}' is not supported as a 2D texture", pathStr);
        return false;
    }

    auto extractLevel = [&](const EXRHeader& header, const EXRImage& rootImage) -> bool {
        if (rootImage.width <= 0 || rootImage.height <= 0 || header.num_channels <= 0) {
            SPDLOG_ERROR("TextureManager: Invalid OpenEXR dimensions ({}x{}, ch={}) in '{}'",
                         rootImage.width, rootImage.height, header.num_channels, pathStr);
            return false;
        }

        const ExrChannelMapping mapping = resolveExrChannelMapping(header);
        if (mapping.idxR < 0) {
            SPDLOG_ERROR("TextureManager: Could not resolve usable channels in OpenEXR '{}'", pathStr);
            return false;
        }

        const uint32_t origW = static_cast<uint32_t>(rootImage.width);
        const uint32_t origH = static_cast<uint32_t>(rootImage.height);
        const vk::Format estFmt = mapping.isSingleChannel ? targetSingleChannelFormat : targetRgbaFormat;
        const uint32_t desiredSkipMips = computeFirstResidentMip(
            origW, origH, computeMipLevels(origW, origH), estFmt, params.generateMipmaps, maxDimOverride);

        // If tiled & mipmapped, select matching pre-filtered mip level directly from EXRImage::next_level
        // (For normal maps with (0,0,0) UV gutters, decode level 0 and downsample with gutter masking so
        //  empty UV borders never contaminate valid tangent normals!)
        const EXRImage* chosen = &rootImage;
        uint32_t selectedLevel = 0u;
        if (!params.isNormalMap && header.tiled && rootImage.next_level != nullptr && desiredSkipMips > 0u) {
            for (const EXRImage* cur = rootImage.next_level; cur != nullptr; cur = cur->next_level) {
                if (cur->level_x != cur->level_y || cur->width <= 0 || cur->height <= 0) {
                    continue;
                }
                if (header.tiled && (!cur->tiles || cur->num_tiles <= 0)) {
                    continue;
                }
                if (cur->level_x > static_cast<int>(desiredSkipMips)) {
                    continue;
                }
                if (cur->level_x > static_cast<int>(selectedLevel)) {
                    chosen = cur;
                    selectedLevel = static_cast<uint32_t>(cur->level_x);
                }
            }
        }

        uint32_t curW = static_cast<uint32_t>(chosen->width);
        uint32_t curH = static_cast<uint32_t>(chosen->height);
        const size_t pixelCount = static_cast<size_t>(curW) * curH;
        const size_t channelsOut = mapping.isSingleChannel ? 1u : 4u;
        std::vector<float> pixels(pixelCount * channelsOut, 0.0f);

        if (header.tiled) {
            if (!chosen->tiles || chosen->num_tiles <= 0 || header.tile_size_x <= 0 || header.tile_size_y <= 0) {
                SPDLOG_ERROR("TextureManager: Tiled OpenEXR '{}' has empty tiles or invalid tile size ({}x{})",
                             pathStr, header.tile_size_x, header.tile_size_y);
                return false;
            }
            const size_t tileSizeX = static_cast<size_t>(header.tile_size_x);
            const size_t tileSizeY = static_cast<size_t>(header.tile_size_y);

            for (int t = 0; t < chosen->num_tiles; ++t) {
                const EXRTile& tile = chosen->tiles[t];
                if (!tile.images || tile.offset_x < 0 || tile.offset_y < 0 || tile.width <= 0 || tile.height <= 0) {
                    continue;
                }
                const size_t baseX = static_cast<size_t>(tile.offset_x) * tileSizeX;
                const size_t baseY = static_cast<size_t>(tile.offset_y) * tileSizeY;
                const size_t copyW = std::min<size_t>(static_cast<size_t>(tile.width), tileSizeX);
                const size_t copyH = std::min<size_t>(static_cast<size_t>(tile.height), tileSizeY);

                for (size_t j = 0; j < copyH; ++j) {
                    const size_t dstY = baseY + j;
                    if (dstY >= curH) {
                        continue;
                    }
                    const size_t srcRow = j * tileSizeX;
                    const size_t dstRow = dstY * curW;
                    for (size_t i = 0; i < copyW; ++i) {
                        const size_t dstX = baseX + i;
                        if (dstX >= curW) {
                            continue;
                        }
                        const size_t srcIdx = srcRow + i;
                        const size_t dstPx  = dstRow + dstX;
                        if (mapping.isSingleChannel) {
                            pixels[dstPx] = readExrChannelSample(tile.images, header.pixel_types, mapping.idxR, srcIdx);
                        } else {
                            pixels[dstPx * 4u + 0u] = readExrChannelSample(tile.images, header.pixel_types, mapping.idxR, srcIdx);
                            pixels[dstPx * 4u + 1u] = readExrChannelSample(tile.images, header.pixel_types, mapping.idxG, srcIdx);
                            pixels[dstPx * 4u + 2u] = (mapping.idxB >= 0)
                                                          ? readExrChannelSample(tile.images, header.pixel_types, mapping.idxB, srcIdx)
                                                          : 0.0f;
                            pixels[dstPx * 4u + 3u] = (mapping.idxA >= 0)
                                                          ? readExrChannelSample(tile.images, header.pixel_types, mapping.idxA, srcIdx)
                                                          : 1.0f;
                        }
                    }
                }
            }
        } else {
            if (!chosen->images) {
                SPDLOG_ERROR("TextureManager: Scanline OpenEXR '{}' has null channel image pointers", pathStr);
                return false;
            }
            if (mapping.isSingleChannel) {
                for (size_t i = 0; i < pixelCount; ++i) {
                    pixels[i] = readExrChannelSample(chosen->images, header.pixel_types, mapping.idxR, i);
                }
            } else {
                for (size_t i = 0; i < pixelCount; ++i) {
                    pixels[i * 4u + 0u] = readExrChannelSample(chosen->images, header.pixel_types, mapping.idxR, i);
                    pixels[i * 4u + 1u] = readExrChannelSample(chosen->images, header.pixel_types, mapping.idxG, i);
                    pixels[i * 4u + 2u] = (mapping.idxB >= 0)
                                              ? readExrChannelSample(chosen->images, header.pixel_types, mapping.idxB, i)
                                              : 0.0f;
                    pixels[i * 4u + 3u] = (mapping.idxA >= 0)
                                              ? readExrChannelSample(chosen->images, header.pixel_types, mapping.idxA, i)
                                              : 1.0f;
                }
            }
        }

        if (params.flipVertically) {
            flipImageRowsInPlace(pixels.data(), curW, curH, channelsOut * sizeof(float));
        }

        if (params.isNormalMap && !mapping.isSingleChannel) {
            sanitizeNormalMapGutterRgbaFloat(pixels.data(), static_cast<size_t>(curW) * curH);
        }

        // Pre-upload CPU downsampling for any remaining mip levels beyond what the EXR stored
        uint32_t extraDrops = (desiredSkipMips > selectedLevel) ? (desiredSkipMips - selectedLevel) : 0u;
        for (uint32_t s = 0; s < extraDrops && (curW > 1u || curH > 1u); ++s) {
            uint32_t nextW = 1u, nextH = 1u;
            if (mapping.isSingleChannel) {
                pixels = downsampleScalarFloat2x2(pixels.data(), curW, curH, nextW, nextH);
            } else if (params.isNormalMap) {
                pixels = downsampleNormalRgbaFloat2x2(pixels.data(), curW, curH, nextW, nextH);
            } else {
                pixels = downsampleRgbaFloat2x2(pixels.data(), curW, curH, nextW, nextH);
            }
            curW = nextW;
            curH = nextH;
        }

        // ACEScg (AP1) -> Linear Rec.709/sRGB ONLY on RGB(A) color textures (NEVER on single-channel data maps)
        if (!mapping.isSingleChannel && params.convertExrAcesCgToLinearSrgb) {
            const size_t finalPixels = static_cast<size_t>(curW) * curH;
            for (size_t i = 0; i < finalPixels; ++i) {
                convertAcesCgToLinearSrgb(pixels[i * 4u + 0u], pixels[i * 4u + 1u], pixels[i * 4u + 2u]);
            }
        }

        // Clamp EXR negative mip/filter ringing cleanly when requested
        if (params.clampUnitRange) {
            for (float& v : pixels) {
                v = std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f);
            }
        } else if (params.clampNonNegative) {
            for (float& v : pixels) {
                v = std::max(std::isfinite(v) ? v : 0.0f, 0.0f);
            }
        }

        outResult.pixels          = std::move(pixels);
        outResult.width           = curW;
        outResult.height          = curH;
        outResult.originalWidth   = origW;
        outResult.originalHeight  = origH;
        outResult.preDroppedMips  = selectedLevel + extraDrops;
        outResult.isSingleChannel = mapping.isSingleChannel;
        return true;
    };

    const char* err = nullptr;
    if (exrVersion.multipart) {
        EXRHeader** headers = nullptr;
        int numHeaders = 0;
        const int hRet = ParseEXRMultipartHeaderFromFile(&headers, &numHeaders, &exrVersion, pathStr.c_str(), &err);
        if (hRet != TINYEXR_SUCCESS || !headers || numHeaders <= 0) {
            SPDLOG_ERROR("TextureManager: ParseEXRMultipartHeaderFromFile failed for '{}': {}",
                         pathStr, err ? err : "unknown error");
            if (err) FreeEXRErrorMessage(err);
            return false;
        }
        for (int p = 0; p < numHeaders; ++p) {
            for (int c = 0; c < headers[p]->num_channels; ++c) {
                if (headers[p]->pixel_types[c] == TINYEXR_PIXELTYPE_HALF) {
                    headers[p]->requested_pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
                }
            }
        }
        std::vector<EXRImage> images(static_cast<size_t>(numHeaders));
        for (int p = 0; p < numHeaders; ++p) {
            InitEXRImage(&images[static_cast<size_t>(p)]);
        }
        const int imgRet = LoadEXRMultipartImageFromFile(
            images.data(), const_cast<const EXRHeader**>(headers), static_cast<unsigned int>(numHeaders), pathStr.c_str(), &err);
        bool ok = false;
        if (imgRet != TINYEXR_SUCCESS) {
            SPDLOG_ERROR("TextureManager: LoadEXRMultipartImageFromFile failed for '{}': {}",
                         pathStr, err ? err : "unknown error");
            if (err) FreeEXRErrorMessage(err);
        } else {
            ok = extractLevel(*headers[0], images[0]);
        }
        for (int p = 0; p < numHeaders; ++p) {
            FreeEXRImage(&images[static_cast<size_t>(p)]);
            FreeEXRHeader(headers[p]);
            std::free(headers[p]);
        }
        std::free(headers);
        return ok;
    }

    EXRHeader exrHeader{};
    EXRImage exrImage{};
    InitEXRHeader(&exrHeader);
    InitEXRImage(&exrImage);

    const int hRet = ParseEXRHeaderFromFile(&exrHeader, &exrVersion, pathStr.c_str(), &err);
    if (hRet != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("TextureManager: ParseEXRHeaderFromFile failed for '{}': {}",
                     pathStr, err ? err : "unknown error");
        if (err) FreeEXRErrorMessage(err);
        FreeEXRHeader(&exrHeader);
        return false;
    }

    if (exrHeader.compression_type == TINYEXR_COMPRESSIONTYPE_DWAA ||
        exrHeader.compression_type == TINYEXR_COMPRESSIONTYPE_DWAB) {
        SPDLOG_WARN("TextureManager: OpenEXR '{}' uses DWAA/DWAB compression (unsupported by tinyexr v1.0.13)",
                    pathStr);
    }

    for (int i = 0; i < exrHeader.num_channels; ++i) {
        if (exrHeader.pixel_types[i] == TINYEXR_PIXELTYPE_HALF) {
            exrHeader.requested_pixel_types[i] = TINYEXR_PIXELTYPE_FLOAT;
        }
    }

    const int imgRet = LoadEXRImageFromFile(&exrImage, &exrHeader, pathStr.c_str(), &err);
    if (imgRet != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("TextureManager: LoadEXRImageFromFile failed for '{}': {}",
                     pathStr, err ? err : "unknown error");
        if (err) FreeEXRErrorMessage(err);
        FreeEXRHeader(&exrHeader);
        FreeEXRImage(&exrImage);
        return false;
    }

    const bool ok = extractLevel(exrHeader, exrImage);
    FreeEXRHeader(&exrHeader);
    FreeEXRImage(&exrImage);
    return ok;
}

bool TextureManager::decodeExrFromMemory(
    const std::string& debugLabel,
    const uint8_t* data,
    size_t byteSize,
    const TextureCreateParams& params,
    vk::Format targetRgbaFormat,
    vk::Format targetSingleChannelFormat,
    DecodedExrResult& outResult) const
{
    outResult = DecodedExrResult{};
    if (!data || byteSize == 0) {
        return false;
    }

    EXRVersion exrVersion{};
    const int verRet = ParseEXRVersionFromMemory(&exrVersion, data, byteSize);
    if (verRet != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("TextureManager: ParseEXRVersionFromMemory failed for '{}' (code={})", debugLabel, verRet);
        return false;
    }
    if (exrVersion.non_image) {
        SPDLOG_ERROR("TextureManager: Deep OpenEXR memory asset '{}' is unsupported", debugLabel);
        return false;
    }

    auto extractLevel = [&](const EXRHeader& header, const EXRImage& rootImage) -> bool {
        if (rootImage.width <= 0 || rootImage.height <= 0 || header.num_channels <= 0) {
            return false;
        }
        const ExrChannelMapping mapping = resolveExrChannelMapping(header);
        if (mapping.idxR < 0) {
            return false;
        }

        const uint32_t origW = static_cast<uint32_t>(rootImage.width);
        const uint32_t origH = static_cast<uint32_t>(rootImage.height);
        const vk::Format estFmt = mapping.isSingleChannel ? targetSingleChannelFormat : targetRgbaFormat;
        const uint32_t desiredSkipMips = computeFirstResidentMip(
            origW, origH, computeMipLevels(origW, origH), estFmt, params.generateMipmaps);

        const EXRImage* chosen = &rootImage;
        uint32_t selectedLevel = 0u;
        if (!params.isNormalMap && header.tiled && rootImage.next_level != nullptr && desiredSkipMips > 0u) {
            for (const EXRImage* cur = rootImage.next_level; cur != nullptr; cur = cur->next_level) {
                if (cur->level_x != cur->level_y || cur->width <= 0 || cur->height <= 0) {
                    continue;
                }
                if (header.tiled && (!cur->tiles || cur->num_tiles <= 0)) {
                    continue;
                }
                if (cur->level_x > static_cast<int>(desiredSkipMips)) {
                    continue;
                }
                if (cur->level_x > static_cast<int>(selectedLevel)) {
                    chosen = cur;
                    selectedLevel = static_cast<uint32_t>(cur->level_x);
                }
            }
        }

        uint32_t curW = static_cast<uint32_t>(chosen->width);
        uint32_t curH = static_cast<uint32_t>(chosen->height);
        const size_t pixelCount = static_cast<size_t>(curW) * curH;
        const size_t channelsOut = mapping.isSingleChannel ? 1u : 4u;
        std::vector<float> pixels(pixelCount * channelsOut, 0.0f);

        if (header.tiled) {
            if (!chosen->tiles || chosen->num_tiles <= 0 || header.tile_size_x <= 0 || header.tile_size_y <= 0) {
                return false;
            }
            const size_t tileSizeX = static_cast<size_t>(header.tile_size_x);
            const size_t tileSizeY = static_cast<size_t>(header.tile_size_y);
            for (int t = 0; t < chosen->num_tiles; ++t) {
                const EXRTile& tile = chosen->tiles[t];
                if (!tile.images || tile.offset_x < 0 || tile.offset_y < 0 || tile.width <= 0 || tile.height <= 0) {
                    continue;
                }
                const size_t baseX = static_cast<size_t>(tile.offset_x) * tileSizeX;
                const size_t baseY = static_cast<size_t>(tile.offset_y) * tileSizeY;
                const size_t copyW = std::min<size_t>(static_cast<size_t>(tile.width), tileSizeX);
                const size_t copyH = std::min<size_t>(static_cast<size_t>(tile.height), tileSizeY);
                for (size_t j = 0; j < copyH; ++j) {
                    const size_t dstY = baseY + j;
                    if (dstY >= curH) continue;
                    const size_t srcRow = j * tileSizeX;
                    const size_t dstRow = dstY * curW;
                    for (size_t i = 0; i < copyW; ++i) {
                        const size_t dstX = baseX + i;
                        if (dstX >= curW) continue;
                        const size_t srcIdx = srcRow + i;
                        const size_t dstPx  = dstRow + dstX;
                        if (mapping.isSingleChannel) {
                            pixels[dstPx] = readExrChannelSample(tile.images, header.pixel_types, mapping.idxR, srcIdx);
                        } else {
                            pixels[dstPx * 4u + 0u] = readExrChannelSample(tile.images, header.pixel_types, mapping.idxR, srcIdx);
                            pixels[dstPx * 4u + 1u] = readExrChannelSample(tile.images, header.pixel_types, mapping.idxG, srcIdx);
                            pixels[dstPx * 4u + 2u] = (mapping.idxB >= 0)
                                                          ? readExrChannelSample(tile.images, header.pixel_types, mapping.idxB, srcIdx)
                                                          : 0.0f;
                            pixels[dstPx * 4u + 3u] = (mapping.idxA >= 0)
                                                          ? readExrChannelSample(tile.images, header.pixel_types, mapping.idxA, srcIdx)
                                                          : 1.0f;
                        }
                    }
                }
            }
        } else {
            if (!chosen->images) {
                return false;
            }
            if (mapping.isSingleChannel) {
                for (size_t i = 0; i < pixelCount; ++i) {
                    pixels[i] = readExrChannelSample(chosen->images, header.pixel_types, mapping.idxR, i);
                }
            } else {
                for (size_t i = 0; i < pixelCount; ++i) {
                    pixels[i * 4u + 0u] = readExrChannelSample(chosen->images, header.pixel_types, mapping.idxR, i);
                    pixels[i * 4u + 1u] = readExrChannelSample(chosen->images, header.pixel_types, mapping.idxG, i);
                    pixels[i * 4u + 2u] = (mapping.idxB >= 0)
                                              ? readExrChannelSample(chosen->images, header.pixel_types, mapping.idxB, i)
                                              : 0.0f;
                    pixels[i * 4u + 3u] = (mapping.idxA >= 0)
                                              ? readExrChannelSample(chosen->images, header.pixel_types, mapping.idxA, i)
                                              : 1.0f;
                }
            }
        }

        if (params.flipVertically) {
            flipImageRowsInPlace(pixels.data(), curW, curH, channelsOut * sizeof(float));
        }

        if (params.isNormalMap && !mapping.isSingleChannel) {
            sanitizeNormalMapGutterRgbaFloat(pixels.data(), static_cast<size_t>(curW) * curH);
        }

        uint32_t extraDrops = (desiredSkipMips > selectedLevel) ? (desiredSkipMips - selectedLevel) : 0u;
        for (uint32_t s = 0; s < extraDrops && (curW > 1u || curH > 1u); ++s) {
            uint32_t nextW = 1u, nextH = 1u;
            if (mapping.isSingleChannel) {
                pixels = downsampleScalarFloat2x2(pixels.data(), curW, curH, nextW, nextH);
            } else if (params.isNormalMap) {
                pixels = downsampleNormalRgbaFloat2x2(pixels.data(), curW, curH, nextW, nextH);
            } else {
                pixels = downsampleRgbaFloat2x2(pixels.data(), curW, curH, nextW, nextH);
            }
            curW = nextW;
            curH = nextH;
        }

        if (!mapping.isSingleChannel && params.convertExrAcesCgToLinearSrgb) {
            const size_t finalPixels = static_cast<size_t>(curW) * curH;
            for (size_t i = 0; i < finalPixels; ++i) {
                convertAcesCgToLinearSrgb(pixels[i * 4u + 0u], pixels[i * 4u + 1u], pixels[i * 4u + 2u]);
            }
        }

        // Clamp EXR negative mip/filter ringing cleanly when requested
        if (params.clampUnitRange) {
            for (float& v : pixels) {
                v = std::clamp(std::isfinite(v) ? v : 0.0f, 0.0f, 1.0f);
            }
        } else if (params.clampNonNegative) {
            for (float& v : pixels) {
                v = std::max(std::isfinite(v) ? v : 0.0f, 0.0f);
            }
        }

        outResult.pixels          = std::move(pixels);
        outResult.width           = curW;
        outResult.height          = curH;
        outResult.originalWidth   = origW;
        outResult.originalHeight  = origH;
        outResult.preDroppedMips  = selectedLevel + extraDrops;
        outResult.isSingleChannel = mapping.isSingleChannel;
        return true;
    };

    const char* err = nullptr;
    if (exrVersion.multipart) {
        EXRHeader** headers = nullptr;
        int numHeaders = 0;
        if (ParseEXRMultipartHeaderFromMemory(&headers, &numHeaders, &exrVersion, data, byteSize, &err) != TINYEXR_SUCCESS ||
            !headers || numHeaders <= 0) {
            if (err) FreeEXRErrorMessage(err);
            return false;
        }
        for (int p = 0; p < numHeaders; ++p) {
            for (int c = 0; c < headers[p]->num_channels; ++c) {
                if (headers[p]->pixel_types[c] == TINYEXR_PIXELTYPE_HALF) {
                    headers[p]->requested_pixel_types[c] = TINYEXR_PIXELTYPE_FLOAT;
                }
            }
        }
        std::vector<EXRImage> images(static_cast<size_t>(numHeaders));
        for (int p = 0; p < numHeaders; ++p) InitEXRImage(&images[static_cast<size_t>(p)]);
        const int imgRet = LoadEXRMultipartImageFromMemory(
            images.data(), const_cast<const EXRHeader**>(headers), static_cast<unsigned int>(numHeaders), data, byteSize, &err);
        bool ok = false;
        if (imgRet != TINYEXR_SUCCESS) {
            if (err) FreeEXRErrorMessage(err);
        } else {
            ok = extractLevel(*headers[0], images[0]);
        }
        for (int p = 0; p < numHeaders; ++p) {
            FreeEXRImage(&images[static_cast<size_t>(p)]);
            FreeEXRHeader(headers[p]);
            std::free(headers[p]);
        }
        std::free(headers);
        return ok;
    }

    EXRHeader exrHeader{};
    EXRImage exrImage{};
    InitEXRHeader(&exrHeader);
    InitEXRImage(&exrImage);

    if (ParseEXRHeaderFromMemory(&exrHeader, &exrVersion, data, byteSize, &err) != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("TextureManager: ParseEXRHeaderFromMemory failed for '{}': {}",
                     debugLabel, err ? err : "unknown error");
        if (err) FreeEXRErrorMessage(err);
        FreeEXRHeader(&exrHeader);
        return false;
    }
    for (int i = 0; i < exrHeader.num_channels; ++i) {
        if (exrHeader.pixel_types[i] == TINYEXR_PIXELTYPE_HALF) {
            exrHeader.requested_pixel_types[i] = TINYEXR_PIXELTYPE_FLOAT;
        }
    }
    if (LoadEXRImageFromMemory(&exrImage, &exrHeader, data, byteSize, &err) != TINYEXR_SUCCESS) {
        SPDLOG_ERROR("TextureManager: LoadEXRImageFromMemory failed for '{}': {}",
                     debugLabel, err ? err : "unknown error");
        if (err) FreeEXRErrorMessage(err);
        FreeEXRHeader(&exrHeader);
        FreeEXRImage(&exrImage);
        return false;
    }
    const bool ok = extractLevel(exrHeader, exrImage);
    FreeEXRHeader(&exrHeader);
    FreeEXRImage(&exrImage);
    return ok;
}

uint32_t TextureManager::uploadDecodedExr(
    VulkanContext& context,
    DecodedExrResult& decoded,
    const TextureCreateParams& params,
    const std::string& sourcePath)
{
    const size_t pixelCount = static_cast<size_t>(decoded.width) * decoded.height;
    if (decoded.isSingleChannel) {
        if (params.preferFloat32 && supportsOptimalR16FloatSampling(context, vk::Format::eR32Sfloat)) {
            std::vector<float> sanitized = sanitizeScalarFloat(decoded.pixels.data(), pixelCount);
            return uploadImageInternal(
                context, decoded.width, decoded.height, vk::Format::eR32Sfloat,
                sanitized.data(), static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, params, sourcePath,
                decoded.originalWidth, decoded.originalHeight, decoded.preDroppedMips);
        }
        if (!params.preferFloat32 && supportsOptimalR16FloatSampling(context, vk::Format::eR16Sfloat)) {
            std::vector<uint16_t> halfScalar = convertScalarFloatToHalf(decoded.pixels.data(), pixelCount);
            return uploadImageInternal(
                context, decoded.width, decoded.height, vk::Format::eR16Sfloat,
                halfScalar.data(), static_cast<vk::DeviceSize>(halfScalar.size()) * sizeof(uint16_t),
                true, false, params, sourcePath,
                decoded.originalWidth, decoded.originalHeight, decoded.preDroppedMips);
        }
        // Fallback: expand single channel to RGBA
        std::vector<float> expanded(pixelCount * 4u);
        for (size_t i = 0; i < pixelCount; ++i) {
            const float v = std::isfinite(decoded.pixels[i]) ? decoded.pixels[i] : 0.0f;
            expanded[i * 4u + 0u] = v;
            expanded[i * 4u + 1u] = v;
            expanded[i * 4u + 2u] = v;
            expanded[i * 4u + 3u] = 1.0f;
        }
        if (params.preferFloat32) {
            return uploadImageInternal(
                context, decoded.width, decoded.height, vk::Format::eR32G32B32A32Sfloat,
                expanded.data(), static_cast<vk::DeviceSize>(expanded.size()) * sizeof(float),
                true, false, params, sourcePath,
                decoded.originalWidth, decoded.originalHeight, decoded.preDroppedMips);
        }
        std::vector<uint16_t> halfRgba = convertRgbaFloatToHalf(expanded.data(), pixelCount);
        return uploadImageInternal(
            context, decoded.width, decoded.height, vk::Format::eR16G16B16A16Sfloat,
            halfRgba.data(), static_cast<vk::DeviceSize>(halfRgba.size()) * sizeof(uint16_t),
            true, false, params, sourcePath,
            decoded.originalWidth, decoded.originalHeight, decoded.preDroppedMips);
    }

    if (params.preferFloat32) {
        std::vector<float> sanitized = sanitizeRgbaFloat(decoded.pixels.data(), pixelCount);
        return uploadImageInternal(
            context, decoded.width, decoded.height, vk::Format::eR32G32B32A32Sfloat,
            sanitized.data(), static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
            true, false, params, sourcePath,
            decoded.originalWidth, decoded.originalHeight, decoded.preDroppedMips);
    }

    std::vector<uint16_t> halfData = convertRgbaFloatToHalf(decoded.pixels.data(), pixelCount);
    return uploadImageInternal(
        context, decoded.width, decoded.height, vk::Format::eR16G16B16A16Sfloat,
        halfData.data(), static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
        true, false, params, sourcePath,
        decoded.originalWidth, decoded.originalHeight, decoded.preDroppedMips);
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

    // 1. OpenEXR (.exr) via tinyexr v1.0.13 low-level API (scanline, tiled, mipmapped, 1/2/3/4-channel, ACEScg)
    if (isExrFile(canonical)) {
        const vk::Format targetRgbaFmt =
            effectiveParams.preferFloat32 ? vk::Format::eR32G32B32A32Sfloat : vk::Format::eR16G16B16A16Sfloat;
        const vk::Format targetScalarFmt =
            effectiveParams.preferFloat32
                ? (supportsOptimalR16FloatSampling(context, vk::Format::eR32Sfloat) ? vk::Format::eR32Sfloat : targetRgbaFmt)
                : (supportsOptimalR16FloatSampling(context, vk::Format::eR16Sfloat) ? vk::Format::eR16Sfloat : targetRgbaFmt);

        DecodedExrResult decoded{};
        if (!decodeExrFromFile(canonical, effectiveParams, targetRgbaFmt, targetScalarFmt, decoded)) {
            return kInvalidSlot;
        }
        slot = uploadDecodedExr(context, decoded, effectiveParams, canonical.string());
    }
    // 2. Radiance HDR (.hdr) via stb_image v2.34 (CPU downsampled BEFORE half-float conversion & Vulkan allocation)
    else if (toLowerCopy(canonical.extension().string()) == ".hdr" ||
             stbi_is_hdr(canonical.string().c_str()) != 0) {
        int width = 0, height = 0, channels = 0;
        float* hdrPixels = stbi_loadf(canonical.string().c_str(), &width, &height, &channels, STBI_rgb_alpha);
        if (!hdrPixels || width <= 0 || height <= 0) {
            SPDLOG_ERROR("TextureManager: stbi_loadf failed for '{}': {}",
                         canonical.string(), stbi_failure_reason() ? stbi_failure_reason() : "unknown");
            return kInvalidSlot;
        }

        const uint32_t origW = static_cast<uint32_t>(width);
        const uint32_t origH = static_cast<uint32_t>(height);
        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(hdrPixels, origW, origH, 4u * sizeof(float));
        }

        const vk::Format targetFmt =
            effectiveParams.preferFloat32 ? vk::Format::eR32G32B32A32Sfloat : vk::Format::eR16G16B16A16Sfloat;
        const uint32_t skipMips = computeFirstResidentMip(
            origW, origH, computeMipLevels(origW, origH), targetFmt, effectiveParams.generateMipmaps);

        uint32_t curW = origW;
        uint32_t curH = origH;
        std::vector<float> downsampled;
        const float* activeFloats = hdrPixels;
        if (skipMips > 0u) {
            downsampled.assign(hdrPixels, hdrPixels + static_cast<size_t>(origW) * origH * 4u);
            for (uint32_t s = 0; s < skipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampled = downsampleRgbaFloat2x2(downsampled.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activeFloats = downsampled.data();
        }

        const size_t pixelCount = static_cast<size_t>(curW) * curH;
        if (effectiveParams.preferFloat32) {
            std::vector<float> sanitized = sanitizeRgbaFloat(activeFloats, pixelCount);
            slot = uploadImageInternal(
                context, curW, curH, vk::Format::eR32G32B32A32Sfloat,
                sanitized.data(), static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, effectiveParams, canonical.string(), origW, origH, skipMips);
        } else {
            std::vector<uint16_t> halfData = convertRgbaFloatToHalf(activeFloats, pixelCount);
            slot = uploadImageInternal(
                context, curW, curH, vk::Format::eR16G16B16A16Sfloat,
                halfData.data(), static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
                true, false, effectiveParams, canonical.string(), origW, origH, skipMips);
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

    // 1. OpenEXR from memory (scanline, tiled, mipmapped, 1/2/3/4-channel, ACEScg)
    if (IsEXRFromMemory(data, byteSize) == TINYEXR_SUCCESS) {
        const vk::Format targetRgbaFmt =
            effectiveParams.preferFloat32 ? vk::Format::eR32G32B32A32Sfloat : vk::Format::eR16G16B16A16Sfloat;
        const vk::Format targetScalarFmt =
            effectiveParams.preferFloat32
                ? (supportsOptimalR16FloatSampling(context, vk::Format::eR32Sfloat) ? vk::Format::eR32Sfloat : targetRgbaFmt)
                : (supportsOptimalR16FloatSampling(context, vk::Format::eR16Sfloat) ? vk::Format::eR16Sfloat : targetRgbaFmt);

        DecodedExrResult decoded{};
        if (!decodeExrFromMemory(cacheKeyName, data, byteSize, effectiveParams, targetRgbaFmt, targetScalarFmt, decoded)) {
            return kInvalidSlot;
        }
        slot = uploadDecodedExr(context, decoded, effectiveParams, cacheKeyName);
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
        const uint32_t origW = static_cast<uint32_t>(width);
        const uint32_t origH = static_cast<uint32_t>(height);
        if (effectiveParams.flipVertically) {
            flipImageRowsInPlace(hdrPixels, origW, origH, 4u * sizeof(float));
        }

        const vk::Format targetFmt =
            effectiveParams.preferFloat32 ? vk::Format::eR32G32B32A32Sfloat : vk::Format::eR16G16B16A16Sfloat;
        const uint32_t skipMips = computeFirstResidentMip(
            origW, origH, computeMipLevels(origW, origH), targetFmt, effectiveParams.generateMipmaps);

        uint32_t curW = origW;
        uint32_t curH = origH;
        std::vector<float> downsampled;
        const float* activeFloats = hdrPixels;
        if (skipMips > 0u) {
            downsampled.assign(hdrPixels, hdrPixels + static_cast<size_t>(origW) * origH * 4u);
            for (uint32_t s = 0; s < skipMips; ++s) {
                uint32_t nextW = 1u, nextH = 1u;
                downsampled = downsampleRgbaFloat2x2(downsampled.data(), curW, curH, nextW, nextH);
                curW = nextW;
                curH = nextH;
            }
            activeFloats = downsampled.data();
        }

        const size_t pixelCount = static_cast<size_t>(curW) * curH;
        if (effectiveParams.preferFloat32) {
            std::vector<float> sanitized = sanitizeRgbaFloat(activeFloats, pixelCount);
            slot = uploadImageInternal(
                context, curW, curH, vk::Format::eR32G32B32A32Sfloat,
                sanitized.data(), static_cast<vk::DeviceSize>(sanitized.size()) * sizeof(float),
                true, false, effectiveParams, cacheKeyName, origW, origH, skipMips);
        } else {
            std::vector<uint16_t> halfData = convertRgbaFloatToHalf(activeFloats, pixelCount);
            slot = uploadImageInternal(
                context, curW, curH, vk::Format::eR16G16B16A16Sfloat,
                halfData.data(), static_cast<vk::DeviceSize>(halfData.size()) * sizeof(uint16_t),
                true, false, effectiveParams, cacheKeyName, origW, origH, skipMips);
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

        const uint32_t maxAllowedMips = computeMipLevels(width, height);
        const uint32_t safeMipCount   = std::min(mipMapCount, maxAllowedMips);

        parsed.width  = width;
        parsed.height = height;
        parsed.mips.reserve(safeMipCount);

        size_t cursor = payloadOffset;
        uint32_t mipW = width;
        uint32_t mipH = height;
        for (uint32_t m = 0; m < safeMipCount; ++m) {
            const size_t mipBytes = computeCompressedMipBytes(mipW, mipH, parsed.blockBytes);
            if (mipBytes == 0u || cursor > byteSize || mipBytes > (byteSize - cursor)) {
                SPDLOG_ERROR("TextureManager: Truncated/overflowing DDS mip {} payload for '{}' (need {}+{}, have {})",
                             m, cacheKeyName, cursor, mipBytes, byteSize);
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
                if (tileId >= 1001u && tileId <= 1120u) {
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
        if (tileId >= 1001u && tileId <= 1120u) {
            fs::path resolved = fs::weakly_canonical(entry.path(), ec);
            tiles[tileId] = ec ? entry.path() : resolved;
        }
    }

    return tiles;
}

void TextureManager::loadTexturesBatch(
    VulkanContext& context,
    const std::vector<TextureBatchLoadItem>& items)
{
    if (!m_initialized || items.empty()) {
        return;
    }

    namespace fs = std::filesystem;

    struct PendingExr {
        fs::path            canonical;
        std::string         cacheKey;
        TextureCreateParams params;
    };

    std::vector<PendingExr> exrQueue;
    std::vector<TextureBatchLoadItem> otherQueue;
    std::unordered_set<std::string> seenKeys;
    seenKeys.reserve(items.size());

    for (const auto& item : items) {
        if (item.path.empty()) {
            continue;
        }
        std::error_code ec;
        fs::path canonical = fs::weakly_canonical(item.path, ec);
        if (ec) {
            canonical = item.path;
        }
        const std::string key = buildCacheKey(canonical.string(), item.params);
        if (m_pathCache.find(key) != m_pathCache.end() || !seenKeys.insert(key).second) {
            continue;
        }
        if (!fs::exists(canonical, ec)) {
            continue;
        }

        const std::string ext = toLowerCopy(canonical.extension().string());
        if (ext == ".exr") {
            TextureCreateParams eff = item.params;
            if (eff.debugName.empty()) {
                eff.debugName = canonical.filename().string();
            }
            exrQueue.push_back(PendingExr{std::move(canonical), key, std::move(eff)});
        } else {
            otherQueue.push_back(item);
        }
    }

    if (!exrQueue.empty()) {
        const bool supportsR16 = supportsOptimalR16FloatSampling(context, vk::Format::eR16Sfloat);
        const bool supportsR32 = supportsOptimalR16FloatSampling(context, vk::Format::eR32Sfloat);

        const size_t hwThreads = std::max<size_t>(1u, static_cast<size_t>(std::thread::hardware_concurrency()));

        // Fair VRAM budget pre-sizing (P1-4): fast header-only scan computes a uniform max-dimension cap
        // across the whole batch so early textures never exhaust vramBudgetBytes and starve later textures to 1x1!
        uint32_t fairBatchMaxDim = m_maxTextureDimension;
        if (m_vramBudgetBytes > 0ull && exrQueue.size() > 16u) {
            struct ExrHeaderEst {
                uint32_t   width  = 0u;
                uint32_t   height = 0u;
                vk::Format fmt    = vk::Format::eR16G16B16A16Sfloat;
                bool       mips   = true;
            };
            std::vector<ExrHeaderEst> ests(exrQueue.size());
            std::atomic<size_t> hCursor{0u};
            const size_t hWorkers = std::min(hwThreads, exrQueue.size());
            std::vector<std::thread> hThreads;
            hThreads.reserve(hWorkers);
            for (size_t w = 0; w < hWorkers; ++w) {
                hThreads.emplace_back([&]() {
                    while (true) {
                        const size_t idx = hCursor.fetch_add(1u, std::memory_order_relaxed);
                        if (idx >= exrQueue.size()) break;
                        const PendingExr& job = exrQueue[idx];
                        EXRVersion ver{};
                        if (ParseEXRVersionFromFile(&ver, job.canonical.string().c_str()) != TINYEXR_SUCCESS ||
                            ver.non_image || ver.multipart) {
                            continue;
                        }
                        EXRHeader hdr{};
                        InitEXRHeader(&hdr);
                        const char* err = nullptr;
                        if (ParseEXRHeaderFromFile(&hdr, &ver, job.canonical.string().c_str(), &err) == TINYEXR_SUCCESS) {
                            const int dw = hdr.data_window.max_x - hdr.data_window.min_x + 1;
                            const int dh = hdr.data_window.max_y - hdr.data_window.min_y + 1;
                            if (dw > 0 && dh > 0) {
                                const ExrChannelMapping map = resolveExrChannelMapping(hdr);
                                const vk::Format rgbaFmt = job.params.preferFloat32
                                                               ? vk::Format::eR32G32B32A32Sfloat
                                                               : vk::Format::eR16G16B16A16Sfloat;
                                const vk::Format scalFmt = job.params.preferFloat32
                                                               ? (supportsR32 ? vk::Format::eR32Sfloat : rgbaFmt)
                                                               : (supportsR16 ? vk::Format::eR16Sfloat : rgbaFmt);
                                ests[idx].width  = static_cast<uint32_t>(dw);
                                ests[idx].height = static_cast<uint32_t>(dh);
                                ests[idx].fmt    = map.isSingleChannel ? scalFmt : rgbaFmt;
                                ests[idx].mips   = job.params.generateMipmaps;
                            }
                        } else if (err) {
                            FreeEXRErrorMessage(err);
                        }
                        FreeEXRHeader(&hdr);
                    }
                });
            }
            for (auto& t : hThreads) t.join();

            const uint64_t availBudget =
                (m_vramBudgetBytes > m_vramUsageBytes) ? (m_vramBudgetBytes - m_vramUsageBytes) : 0ull;
            uint32_t cap = (fairBatchMaxDim > 0u) ? fairBatchMaxDim : 4096u;
            while (cap > 64u) {
                uint64_t estTotal = 0ull;
                for (const auto& e : ests) {
                    if (e.width == 0u || e.height == 0u) continue;
                    uint32_t cw = e.width;
                    uint32_t ch = e.height;
                    while (std::max(cw, ch) > cap && (cw > 1u || ch > 1u)) {
                        cw = std::max(1u, cw >> 1u);
                        ch = std::max(1u, ch >> 1u);
                    }
                    const uint32_t mips = e.mips ? computeMipLevels(cw, ch) : 1u;
                    estTotal += computeImageVramBytes(cw, ch, mips, e.fmt);
                }
                if (estTotal <= availBudget) {
                    break;
                }
                cap = std::max(64u, cap >> 1u);
            }
            if (cap != fairBatchMaxDim) {
                SPDLOG_INFO("TextureManager: Fair batch VRAM cap adjusted maxTexDim {} -> {} for {} EXRs (budget={:.1f} MiB)",
                            fairBatchMaxDim, cap, exrQueue.size(),
                            static_cast<double>(availBudget) / (1024.0 * 1024.0));
                fairBatchMaxDim = cap;
            }
        }

        constexpr size_t kChunkSize = 64u;

        for (size_t offset = 0; offset < exrQueue.size(); offset += kChunkSize) {
            const size_t count = std::min(kChunkSize, exrQueue.size() - offset);
            std::vector<DecodedExrResult> decodedChunk(count);
            std::vector<uint8_t> okFlags(count, 0u);

            const size_t numWorkers = std::min(hwThreads, count);
            if (numWorkers <= 1u) {
                for (size_t i = 0; i < count; ++i) {
                    const PendingExr& job = exrQueue[offset + i];
                    const vk::Format targetRgbaFmt = job.params.preferFloat32
                                                         ? vk::Format::eR32G32B32A32Sfloat
                                                         : vk::Format::eR16G16B16A16Sfloat;
                    const vk::Format targetScalarFmt = job.params.preferFloat32
                                                           ? (supportsR32 ? vk::Format::eR32Sfloat : targetRgbaFmt)
                                                           : (supportsR16 ? vk::Format::eR16Sfloat : targetRgbaFmt);
                    if (decodeExrFromFile(job.canonical, job.params, targetRgbaFmt, targetScalarFmt,
                                          decodedChunk[i], fairBatchMaxDim)) {
                        okFlags[i] = 1u;
                    }
                }
            } else {
                std::atomic<size_t> cursor{0u};
                std::vector<std::thread> workers;
                workers.reserve(numWorkers);
                for (size_t w = 0; w < numWorkers; ++w) {
                    workers.emplace_back([&]() {
                        while (true) {
                            const size_t idx = cursor.fetch_add(1u, std::memory_order_relaxed);
                            if (idx >= count) {
                                break;
                            }
                            const PendingExr& job = exrQueue[offset + idx];
                            const vk::Format targetRgbaFmt = job.params.preferFloat32
                                                                 ? vk::Format::eR32G32B32A32Sfloat
                                                                 : vk::Format::eR16G16B16A16Sfloat;
                            const vk::Format targetScalarFmt =
                                job.params.preferFloat32
                                    ? (supportsR32 ? vk::Format::eR32Sfloat : targetRgbaFmt)
                                    : (supportsR16 ? vk::Format::eR16Sfloat : targetRgbaFmt);
                            if (decodeExrFromFile(job.canonical, job.params, targetRgbaFmt, targetScalarFmt,
                                                  decodedChunk[idx], fairBatchMaxDim)) {
                                okFlags[idx] = 1u;
                            }
                        }
                    });
                }
                for (auto& t : workers) {
                    t.join();
                }
            }

            // Strictly single-threaded Vulkan upload on calling thread with live VRAM budget enforcement
            for (size_t i = 0; i < count; ++i) {
                if (!okFlags[i]) {
                    continue;
                }
                const PendingExr& job = exrQueue[offset + i];
                DecodedExrResult& dec = decodedChunk[i];

                // Re-check live VRAM budget in case earlier uploads in this chunk reduced headroom
                if (m_vramBudgetBytes > 0ull && (dec.width > 1u || dec.height > 1u)) {
                    const vk::Format actualFmt = dec.isSingleChannel
                        ? (job.params.preferFloat32
                               ? (supportsR32 ? vk::Format::eR32Sfloat : vk::Format::eR32G32B32A32Sfloat)
                               : (supportsR16 ? vk::Format::eR16Sfloat : vk::Format::eR16G16B16A16Sfloat))
                        : (job.params.preferFloat32
                               ? vk::Format::eR32G32B32A32Sfloat
                               : vk::Format::eR16G16B16A16Sfloat);
                    while (dec.width > 1u || dec.height > 1u) {
                        const uint32_t mips = job.params.generateMipmaps
                                                  ? computeMipLevels(dec.width, dec.height)
                                                  : 1u;
                        const uint64_t estBytes = computeImageVramBytes(dec.width, dec.height, mips, actualFmt);
                        if (m_vramUsageBytes + estBytes <= m_vramBudgetBytes) {
                            break;
                        }
                        uint32_t nextW = 1u, nextH = 1u;
                        if (dec.isSingleChannel) {
                            dec.pixels = downsampleScalarFloat2x2(dec.pixels.data(), dec.width, dec.height, nextW, nextH);
                        } else if (job.params.isNormalMap) {
                            dec.pixels = downsampleNormalRgbaFloat2x2(dec.pixels.data(), dec.width, dec.height, nextW, nextH);
                        } else {
                            dec.pixels = downsampleRgbaFloat2x2(dec.pixels.data(), dec.width, dec.height, nextW, nextH);
                        }
                        dec.width = nextW;
                        dec.height = nextH;
                        ++dec.preDroppedMips;
                    }
                }

                const uint32_t slot = uploadDecodedExr(context, dec, job.params, job.canonical.string());
                if (slot != kInvalidSlot) {
                    m_pathCache[job.cacheKey] = slot;
                }
                // Release decoded float buffer immediately after upload to keep peak RAM low
                dec.pixels.clear();
                dec.pixels.shrink_to_fit();
            }
        }
    }

    for (const auto& item : otherQueue) {
        (void)loadTexture(context, item.path, item.params);
    }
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
        // Clamp UDIM tiles to edge so bilinear/anisotropic filtering never bleeds across tile seams
        tileParams.addressModeU = vk::SamplerAddressMode::eClampToEdge;
        tileParams.addressModeV = vk::SamplerAddressMode::eClampToEdge;
        tileParams.clampToEdgeV = true;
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
    params.convertExrAcesCgToLinearSrgb = m_convertExrAcesCgToLinearSrgb;
    params.clampNonNegative            = true;
    return loadTexture(context, path, params);
}

const GpuTexture* TextureManager::getTexture(uint32_t slot) const {
    if (slot >= m_textures.size() || !m_textures[slot].valid()) {
        return nullptr;
    }
    return &m_textures[slot];
}

std::vector<vk::DescriptorImageInfo> TextureManager::getDescriptorImageInfos(
    uint32_t padToSlotCount,
    uint32_t maxSlotCount) const
{
    size_t targetCount = std::max(static_cast<size_t>(padToSlotCount), m_textures.size());
    if (maxSlotCount > 0u) {
        targetCount = std::min(targetCount, static_cast<size_t>(maxSlotCount));
    }

    vk::DescriptorImageInfo fallbackInfo{};
    const bool hasFallback = (m_defaultWhiteSlot < m_textures.size() && m_textures[m_defaultWhiteSlot].valid());
    if (hasFallback) {
        const GpuTexture& fallback = m_textures[m_defaultWhiteSlot];
        fallbackInfo.setSampler(fallback.sampler);
        fallbackInfo.setImageView(fallback.view);
        fallbackInfo.setImageLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
    }

    std::vector<vk::DescriptorImageInfo> infos;
    infos.reserve(targetCount);

    const size_t copyCount = std::min(m_textures.size(), targetCount);
    for (size_t i = 0; i < copyCount; ++i) {
        const auto& tex = m_textures[i];
        if (tex.valid()) {
            vk::DescriptorImageInfo info{};
            info.setSampler(tex.sampler);
            info.setImageView(tex.view);
            info.setImageLayout(vk::ImageLayout::eShaderReadOnlyOptimal);
            infos.push_back(info);
        } else if (hasFallback) {
            infos.push_back(fallbackInfo);
        }
    }

    if (infos.size() < targetCount && hasFallback) {
        infos.resize(targetCount, fallbackInfo);
    }

    return infos;
}

} // namespace usd_vk
