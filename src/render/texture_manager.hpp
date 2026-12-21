#pragma once

#include <vulkan/vulkan.hpp>
#include <vk_mem_alloc.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

class VulkanContext;

namespace usd_vk {

enum class TextureColorSpace : uint32_t {
    Linear = 0,
    SRGB   = 1
};

struct TextureCreateParams {
    TextureColorSpace colorSpace = TextureColorSpace::SRGB;
    bool generateMipmaps         = true;
    bool preferFloat32           = false; // For HDR/EXR: true -> R32G32B32A32_SFLOAT, false -> R16G16B16A16_SFLOAT
    bool clampToEdgeV            = false; // True for equirectangular latlong environment HDRIs
    bool flipVertically          = false; // True for OpenUSD UsdUVTexture bottom-left (0,0) UV convention
    vk::SamplerAddressMode addressModeU = vk::SamplerAddressMode::eRepeat;
    vk::SamplerAddressMode addressModeV = vk::SamplerAddressMode::eRepeat;
    std::string debugName;
};

struct GpuTexture {
    vk::Image image;
    VmaAllocation allocation = VK_NULL_HANDLE;
    vk::ImageView view;
    vk::Sampler sampler;
    vk::Format format   = vk::Format::eUndefined;
    uint32_t width      = 0;
    uint32_t height     = 0;
    uint32_t mipLevels  = 1;
    uint32_t bindlessSlot = UINT32_MAX;
    bool isHDR          = false;
    bool isSRGB         = false;
    std::string debugName;
    std::string sourcePath;

    bool valid() const {
        return static_cast<bool>(image) &&
               allocation != VK_NULL_HANDLE &&
               static_cast<bool>(view) &&
               static_cast<bool>(sampler);
    }
};

/**
 * @brief VMA-backed GPU Texture & HDRI Manager with bindless slot registration.
 *
 * Supports:
 *  - LDR PNG/JPG/TGA/BMP via `stb_image` v2.34 (`eR8G8B8A8Srgb` vs `eR8G8B8A8Unorm`)
 *  - Radiance `.hdr` via `stb_image` v2.34 (`eR16G16B16A16Sfloat` / `eR32G32B32A32Sfloat`)
 *  - OpenEXR `.exr` (float16 & float32) via `tinyexr` v1.0.13
 *  - Staging buffer upload, GPU blit mipmap chain generation (with CPU fallback for non-blit formats),
 *    anisotropic filtering, path deduplication, default fallback textures, and bindless descriptor export.
 */
class TextureManager {
public:
    static constexpr uint32_t kInvalidSlot = UINT32_MAX;

    TextureManager() = default;
    ~TextureManager();

    TextureManager(const TextureManager&) = delete;
    TextureManager& operator=(const TextureManager&) = delete;

    TextureManager(TextureManager&& other) noexcept;
    TextureManager& operator=(TextureManager&& other) noexcept;

    /**
     * @brief Initialize default fallback textures (white, flat normal, black, neutral HDR env).
     */
    bool initialize(VulkanContext& context);

    /**
     * @brief Destroy all VMA images, image views, and samplers deterministically.
     */
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }

    // Default fallback bindless slot indices (always valid when initialized)
    uint32_t getDefaultWhiteSlot() const  { return m_defaultWhiteSlot; }
    uint32_t getDefaultNormalSlot() const { return m_defaultNormalSlot; }
    uint32_t getDefaultBlackSlot() const  { return m_defaultBlackSlot; }
    uint32_t getDefaultEnvSlot() const    { return m_defaultEnvSlot; }

    /**
     * @brief Load an image or HDRI file from disk (auto-detects PNG/JPG/TGA/HDR/EXR).
     * @return Bindless texture slot index, or `kInvalidSlot` on failure.
     */
    uint32_t loadTexture(
        VulkanContext& context,
        const std::filesystem::path& path,
        const TextureCreateParams& params = {});

    /**
     * @brief Decode and upload an image or HDRI directly from an in-memory byte buffer
     *        (e.g. textures embedded inside `.usdz` archives read via OpenUSD ArResolver).
     * @return Bindless texture slot index, or `kInvalidSlot` on failure.
     */
    uint32_t loadTextureFromMemory(
        VulkanContext& context,
        const std::string& cacheKeyName,
        const uint8_t* data,
        size_t byteSize,
        const TextureCreateParams& params = {});

    /**
     * @brief Convenience wrapper for equirectangular environment HDR/EXR maps (repeat U, clamp V).
     */
    uint32_t loadEnvironmentHDR(
        VulkanContext& context,
        const std::filesystem::path& path,
        bool generateMipmaps = true,
        bool preferFloat32 = false);

    /**
     * @brief Create a GPU texture directly from an RGBA8 CPU pixel buffer.
     */
    uint32_t createTextureRGBA8(
        VulkanContext& context,
        uint32_t width,
        uint32_t height,
        const uint8_t* rgbaPixels,
        const TextureCreateParams& params = {});

    /**
     * @brief Create a GPU HDR texture directly from an RGBA32F CPU pixel buffer.
     *
     * Uploads as `eR16G16B16A16Sfloat` by default or `eR32G32B32A32Sfloat` when `params.preferFloat32` is true.
     */
    uint32_t createTextureRGBAFloat(
        VulkanContext& context,
        uint32_t width,
        uint32_t height,
        const float* rgbaFloatPixels,
        const TextureCreateParams& params = {});

    const GpuTexture* getTexture(uint32_t slot) const;
    size_t getTextureCount() const { return m_textures.size(); }

    /**
     * @brief Export `vk::DescriptorImageInfo` array for Phase 3C bindless descriptor set updates.
     *
     * All entries use `vk::ImageLayout::eShaderReadOnlyOptimal`. If `padToSlotCount > m_textures.size()`,
     * remaining slots are padded with the default white texture descriptor.
     */
    std::vector<vk::DescriptorImageInfo> getDescriptorImageInfos(uint32_t padToSlotCount = 0) const;

    static uint32_t computeMipLevels(uint32_t width, uint32_t height);

private:
    bool createDefaultTextures(VulkanContext& context);
    uint32_t uploadImageInternal(
        VulkanContext& context,
        uint32_t width,
        uint32_t height,
        vk::Format format,
        const void* pixelData,
        vk::DeviceSize byteSize,
        bool isHDR,
        bool isSRGB,
        const TextureCreateParams& params,
        const std::string& sourcePath);

    bool generateMipmapsBlit(
        vk::CommandBuffer cmd,
        vk::Image image,
        uint32_t width,
        uint32_t height,
        uint32_t mipLevels) const;

    void destroyTexture(GpuTexture& tex);
    void destroyAllInternal();

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    bool m_initialized = false;

    std::vector<GpuTexture> m_textures;
    std::unordered_map<std::string, uint32_t> m_pathCache;

    uint32_t m_defaultWhiteSlot  = kInvalidSlot;
    uint32_t m_defaultNormalSlot = kInvalidSlot;
    uint32_t m_defaultBlackSlot  = kInvalidSlot;
    uint32_t m_defaultEnvSlot    = kInvalidSlot;
};

} // namespace usd_vk
