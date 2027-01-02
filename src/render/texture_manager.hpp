#pragma once

#include "render/texture_pixel_ops.hpp"

#include <vk_mem_alloc.h>
#include <vulkan/vulkan.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace usd_vk {

class VulkanContext;

enum class TextureColorSpace : uint32_t { Linear = 0, SRGB = 1 };

struct TextureCreateParams {
    TextureColorSpace colorSpace = TextureColorSpace::SRGB;
    bool generateMipmaps = true;
    bool preferFloat32 = false;  // For HDR/EXR: true -> R32G32B32A32_SFLOAT, false -> R16G16B16A16_SFLOAT
    bool clampToEdgeV = false;   // True for equirectangular latlong environment HDRIs
    bool flipVertically = false; // True for OpenUSD UsdUVTexture bottom-left (0,0) UV convention
    bool convertExrAcesCgToLinearSrgb =
        false; // True to convert ACEScg (AP1) EXR color maps -> Linear Rec.709/sRGB (NEVER on data maps)
    bool clampNonNegative = false; // Clamp EXR color values >= 0 (removes mip resize negative ringing)
    bool clampUnitRange = false;   // Clamp EXR scalar data values to [0, 1] (roughness/metallic/ao/opacity)
    bool isNormalMap = false;      // Remap (0,0,0) UV gutters to flat (0.5,0.5,1.0) and renormalize when downsampling
    std::array<float, 4> valueScale = {1.0f, 1.0f, 1.0f, 1.0f}; // Optional UsdUVTexture scale (non-normal maps only)
    std::array<float, 4> valueBias = {0.0f, 0.0f, 0.0f, 0.0f};  // Optional UsdUVTexture bias  (non-normal maps only)
    vk::SamplerAddressMode addressModeU = vk::SamplerAddressMode::eRepeat;
    vk::SamplerAddressMode addressModeV = vk::SamplerAddressMode::eRepeat;
    std::string debugName;

    bool hasValueTransform() const {
        return valueScale[0] != 1.0f || valueScale[1] != 1.0f || valueScale[2] != 1.0f || valueScale[3] != 1.0f ||
               valueBias[0] != 0.0f || valueBias[1] != 0.0f || valueBias[2] != 0.0f || valueBias[3] != 0.0f;
    }
};

struct TextureResidencyStats {
    uint64_t vramBudgetBytes = 4ull * 1024ull * 1024ull * 1024ull; // 4 GiB default
    uint64_t vramUsageBytes = 0;
    uint32_t residentTextureCount = 0;
    uint32_t droppedMipLevels = 0;
    uint32_t maxTextureDimension = 16384u;
};

struct UdimTextureSet {
    std::string pattern;
    std::map<uint32_t, uint32_t> tileSlots; // UDIM tile ID (1001..1120) -> bindless texture slot
    uint32_t baseSlot = UINT32_MAX;

    [[nodiscard]] bool valid() const noexcept { return !tileSlots.empty(); }
};

struct GpuTexture {
    vk::Image image;
    VmaAllocation allocation = VK_NULL_HANDLE;
    vk::ImageView view;
    vk::Sampler sampler;
    vk::Format format = vk::Format::eUndefined;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t originalWidth = 0;
    uint32_t originalHeight = 0;
    uint32_t mipLevels = 1;
    uint32_t firstResidentMip = 0;
    uint32_t bindlessSlot = UINT32_MAX;
    uint64_t vramBytes = 0;
    uint64_t allocatedVramBytes = 0;
    bool isHDR = false;
    bool isSRGB = false;
    bool isCompressed = false;
    std::string debugName;
    std::string sourcePath;

    bool valid() const {
        return static_cast<bool>(image) && allocation != VK_NULL_HANDLE && static_cast<bool>(view) &&
               static_cast<bool>(sampler);
    }
};

/**
 * @brief VMA-backed GPU Texture & HDRI Manager with bindless slot registration,
 *        direct hardware BC7/BC6H compressed streaming (DDS DX10 & KTX2),
 *        UDIM tile resolution, and virtual mip residency / VRAM budget enforcement.
 *
 * Supports:
 *  - Hardware block-compressed BC7 (`eBc7UnormBlock` / `eBc7SrgbBlock`) &
 *    BC6H (`eBc6HUfloatBlock` / `eBc6HSfloatBlock`) direct upload from DDS DX10 & KTX2
 *  - LDR PNG/JPG/TGA/BMP via `stb_image` v2.34 (`eR8G8B8A8Srgb` vs `eR8G8B8A8Unorm`)
 *  - Radiance `.hdr` via `stb_image` v2.34 (`eR16G16B16A16Sfloat` / `eR32G32B32A32Sfloat`)
 *  - OpenEXR `.exr` (float16 & float32) via `tinyexr` v1.0.13
 *  - UDIM `<UDIM>` & numbered (`1001..1120`) tile resolution & set loading
 *  - Virtual mip residency cap & VRAM budget tracking (`firstResidentMip` clamping)
 */
class TextureManager {
public:
    static constexpr uint32_t kInvalidSlot = UINT32_MAX;
    static constexpr uint64_t kDefaultVramBudgetBytes = 4ull * 1024ull * 1024ull * 1024ull;

    TextureManager() = default;
    ~TextureManager();

    TextureManager(const TextureManager&) = delete;
    TextureManager& operator=(const TextureManager&) = delete;

    TextureManager(TextureManager&& other) noexcept;
    TextureManager& operator=(TextureManager&& other) noexcept;

    /**
     * @brief Initialize default fallback textures (white, flat normal, black, neutral HDR env).
     */
    [[nodiscard]] bool initialize(VulkanContext& context);

    /**
     * @brief Destroy all VMA images, image views, and samplers deterministically.
     */
    void cleanup(VulkanContext& context);

    bool isInitialized() const { return m_initialized; }

    // Default fallback bindless slot indices (always valid when initialized)
    uint32_t getDefaultWhiteSlot() const { return m_defaultWhiteSlot; }
    uint32_t getDefaultNormalSlot() const { return m_defaultNormalSlot; }
    uint32_t getDefaultBlackSlot() const { return m_defaultBlackSlot; }
    uint32_t getDefaultEnvSlot() const { return m_defaultEnvSlot; }

    // ========================================================================
    // Virtual Mip Residency Cap & VRAM Budget Manager
    // ========================================================================

    void setVramBudgetBytes(uint64_t bytes) {
        m_vramBudgetBytes = bytes;
        m_vramBudgetExplicitlySet = true;
    }
    uint64_t getVramBudgetBytes() const { return m_vramBudgetBytes; }
    uint64_t getVramUsageBytes() const { return m_vramUsageBytes; }
    uint32_t getResidentTextureCount() const;
    uint32_t getDroppedMipLevelsCount() const { return m_droppedMipLevels; }
    void setMaxTextureDimension(uint32_t maxDim) { m_maxTextureDimension = maxDim; }
    uint32_t getMaxTextureDimension() const { return m_maxTextureDimension; }
    void setMaxBindlessSlots(uint32_t maxSlots) { m_maxBindlessSlots = std::max(maxSlots, 4u); }
    uint32_t getMaxBindlessSlots() const { return m_maxBindlessSlots; }
    void setConvertExrAcesCgToLinearSrgb(bool enabled) { m_convertExrAcesCgToLinearSrgb = enabled; }
    bool getConvertExrAcesCgToLinearSrgb() const { return m_convertExrAcesCgToLinearSrgb; }
    TextureResidencyStats getResidencyStats() const;

    /**
     * @brief Destroy all non-default VMA textures & clear path cache, returning to the 4 built-in defaults.
     *        Used on scene unload to reclaim 100% of scene texture VRAM immediately.
     */
    void resetToDefaults(VulkanContext& context);

    /**
     * @brief Destroy VMA images for every non-default texture slot NOT present in `usedSlots`,
     *        recycling freed slots and purging stale cache entries (eliminates variant/rebuild VRAM leaks).
     * @return Number of evicted textures.
     */
    uint32_t evictUnreferenced(VulkanContext& context, const std::unordered_set<uint32_t>& usedSlots);

    /**
     * @brief Lookup an already-cached texture slot by explicit cache key (e.g. baked MaterialX maps).
     */
    uint32_t findCachedSlot(const std::string& cacheKey, const TextureCreateParams& params = {}) const;

    /**
     * @brief Compute safe default texture VRAM budget from device-local heap size:
     *        min(3.5 GiB, 35% of device VRAM), clamped to >= 256 MiB.
     */
    static uint64_t computeSafeDefaultVramBudget(uint64_t deviceLocalVramBytes);

    /**
     * @brief Exact Academy ACEScg (AP1, D60) -> Linear Rec.709 / sRGB (D65 via Bradford CAT) 3x3 transform.
     */
    static void convertAcesCgToLinearSrgb(float& r, float& g, float& b);

    /**
     * @brief Returns true if `path` contains a `<UDIM>` token (case-insensitive).
     */
    static bool isUdimPattern(const std::string& path);

    // ========================================================================
    // Texture Loading (Uncompressed, Compressed BC7/BC6H DDS/KTX2, UDIM)
    // ========================================================================

    /**
     * @brief Load an image, HDRI, or compressed DDS/KTX2 file from disk
     *        (auto-detects DDS/KTX2/PNG/JPG/TGA/HDR/EXR).
     * @return Bindless texture slot index, or `kInvalidSlot` on failure.
     */
    uint32_t loadTexture(VulkanContext& context, const std::filesystem::path& path,
                         const TextureCreateParams& params = {});

    /**
     * @brief Decode and upload an image, HDRI, or compressed DDS/KTX2 texture from memory
     *        (e.g. textures embedded inside `.usdz` archives read via OpenUSD ArResolver).
     * @return Bindless texture slot index, or `kInvalidSlot` on failure.
     */
    uint32_t loadTextureFromMemory(VulkanContext& context, const std::string& cacheKeyName, const uint8_t* data,
                                   size_t byteSize, const TextureCreateParams& params = {});

    /**
     * @brief Direct hardware block-compressed upload from a DDS (DX10) or KTX2 memory buffer
     *        (BC7 unorm/sRGB, BC6H ufloat/sfloat, plus BC1/BC3/BC4/BC5) with zero CPU decompression.
     * @return Bindless texture slot index, or `kInvalidSlot` on failure.
     */
    uint32_t loadCompressedFromMemory(VulkanContext& context, const std::string& cacheKeyName, const uint8_t* data,
                                      size_t byteSize, const TextureCreateParams& params = {});

    /**
     * @brief Direct hardware block-compressed upload from a DDS (DX10) or KTX2 file on disk.
     * @return Bindless texture slot index, or `kInvalidSlot` on failure.
     */
    uint32_t loadCompressedFile(VulkanContext& context, const std::filesystem::path& path,
                                const TextureCreateParams& params = {});

    /**
     * @brief Resolve UDIM tile files matching `<UDIM>` or numbered `1001..1120` path patterns.
     * @return Sorted map of UDIM tile ID (1001..1120) -> resolved filesystem path.
     */
    [[nodiscard]] static std::map<uint32_t, std::filesystem::path> resolveUdimTiles(const std::string& pathPattern);

    /**
     * @brief Batch request item for parallel CPU texture decoding + sequential GPU upload.
     */
    struct TextureBatchLoadItem {
        std::filesystem::path path;
        TextureCreateParams params;
    };

    /**
     * @brief Pre-decode and upload a batch of textures into the path cache.
     *
     * Decodes OpenEXR files in parallel across worker threads (in bounded memory chunks),
     * then uploads every decoded texture sequentially on the calling thread while enforcing
     * `m_maxTextureDimension` and `m_vramBudgetBytes`. Subsequent `loadTexture()` or
     * `loadUdimTextureSet()` calls hit the path cache in O(1).
     */
    void loadTexturesBatch(VulkanContext& context, const std::vector<TextureBatchLoadItem>& items);

    /**
     * @brief Resolve and upload all tiles in a UDIM texture set.
     */
    UdimTextureSet loadUdimTextureSet(VulkanContext& context, const std::string& pathPattern,
                                      const TextureCreateParams& params = {});

    /**
     * @brief Convenience wrapper for equirectangular environment HDR/EXR maps (repeat U, clamp V).
     */
    uint32_t loadEnvironmentHDR(VulkanContext& context, const std::filesystem::path& path, bool generateMipmaps = true,
                                bool preferFloat32 = false);

    /**
     * @brief Create a GPU texture directly from an RGBA8 CPU pixel buffer.
     *        When `cacheKey` is non-empty, deduplicates uploads across scene rebuilds.
     */
    uint32_t createTextureRGBA8(VulkanContext& context, uint32_t width, uint32_t height, const uint8_t* rgbaPixels,
                                const TextureCreateParams& params = {}, const std::string& cacheKey = {});

    /**
     * @brief Create a GPU HDR texture directly from an RGBA32F CPU pixel buffer.
     *
     * Uploads as `eR16G16B16A16Sfloat` by default or `eR32G32B32A32Sfloat` when `params.preferFloat32` is true.
     * When `cacheKey` is non-empty, deduplicates uploads across scene rebuilds.
     */
    uint32_t createTextureRGBAFloat(VulkanContext& context, uint32_t width, uint32_t height,
                                    const float* rgbaFloatPixels, const TextureCreateParams& params = {},
                                    const std::string& cacheKey = {});

    const GpuTexture* getTexture(uint32_t slot) const;
    size_t getTextureCount() const { return m_textures.size(); }
    uint64_t getMutationRevision() const { return m_mutationRevision; }

    /**
     * @brief Read back an uncompressed resident texture (selecting a mip <= maxWidth x maxHeight)
     *        into linear RGBA32F pixels for CPU-side importance-sampling CDF construction.
     */
    bool readbackTextureRgbaFloat(VulkanContext& context, uint32_t slot, uint32_t maxWidth, uint32_t maxHeight,
                                  uint32_t& outWidth, uint32_t& outHeight, std::vector<float>& outRgbaFloat) const;

    /**
     * @brief Export `vk::DescriptorImageInfo` array for Phase 3C bindless descriptor set updates.
     *
     * All entries use `vk::ImageLayout::eShaderReadOnlyOptimal`. If `padToSlotCount > m_textures.size()`,
     * remaining slots are padded with the default white texture descriptor. If `maxSlotCount > 0`,
     * the returned array is strictly capped to `<= maxSlotCount` entries.
     */
    std::vector<vk::DescriptorImageInfo> getDescriptorImageInfos(uint32_t padToSlotCount = 0,
                                                                 uint32_t maxSlotCount = 0) const;

    static uint32_t computeMipLevels(uint32_t width, uint32_t height);
    static bool isBlockCompressedFormat(vk::Format format);
    static uint32_t getFormatBlockByteSize(vk::Format format);
    static uint64_t computeImageVramBytes(uint32_t width, uint32_t height, uint32_t mipLevels, vk::Format format);

private:
    struct CompressedMipSlice {
        const uint8_t* data = nullptr;
        size_t byteSize = 0;
        uint32_t width = 0;
        uint32_t height = 0;
    };

    struct ParsedCompressedImage {
        vk::Format format = vk::Format::eUndefined;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t blockBytes = 16;
        bool isHDR = false;
        bool isSRGB = false;
        std::vector<CompressedMipSlice> mips;
    };

    bool createDefaultTextures(VulkanContext& context);

    uint32_t computeFirstResidentMip(uint32_t width, uint32_t height, uint32_t availableMips, vk::Format format,
                                     bool generateMipmaps, uint32_t maxDimOverride = 0u) const;

    struct DecodedExrResult {
        std::vector<float> pixels; // RGBA32F (4 floats/px) or scalar R32F (1 float/px) when isSingleChannel
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t originalWidth = 0;
        uint32_t originalHeight = 0;
        uint32_t preDroppedMips = 0;
        bool isSingleChannel = false;
    };

    bool decodeExrFromFile(const std::filesystem::path& path, const TextureCreateParams& params,
                           vk::Format targetRgbaFormat, vk::Format targetSingleChannelFormat,
                           DecodedExrResult& outResult, uint32_t maxDimOverride = 0u) const;

    bool decodeExrFromMemory(const std::string& debugLabel, const uint8_t* data, size_t byteSize,
                             const TextureCreateParams& params, vk::Format targetRgbaFormat,
                             vk::Format targetSingleChannelFormat, DecodedExrResult& outResult) const;

    uint32_t uploadDecodedExr(VulkanContext& context, DecodedExrResult& decoded, const TextureCreateParams& params,
                              const std::string& sourcePath);

    struct MipByteSlice {
        std::span<const std::byte> bytes;
        uint32_t width = 0u;
        uint32_t height = 0u;
    };

    struct UploadMetadata {
        uint32_t originalWidth = 0u;
        uint32_t originalHeight = 0u;
        uint32_t preDroppedMips = 0u;
    };

    template <UncompressedPixelFormat Fmt>
    uint32_t uploadTypedImage(VulkanContext& context, uint32_t width, uint32_t height,
                              std::span<const PixelScalar_t<Fmt>> pixels, const TextureCreateParams& params,
                              const std::string& sourcePath, const UploadMetadata& meta);

    uint32_t uploadPreparedMipsInternal(VulkanContext& context, uint32_t width, uint32_t height, vk::Format format,
                                        std::span<const MipByteSlice> cpuMips, uint32_t totalMipLevels, bool useGpuBlit,
                                        bool supportsLinearFilter, bool isHDR, bool isSRGB,
                                        const TextureCreateParams& params, const std::string& sourcePath,
                                        uint32_t originalWidth, uint32_t originalHeight, uint32_t totalDroppedMips);

    uint32_t uploadCompressedInternal(VulkanContext& context, const ParsedCompressedImage& parsed,
                                      const TextureCreateParams& params, const std::string& sourcePath);

    bool generateMipmapsBlit(vk::CommandBuffer cmd, vk::Image image, uint32_t width, uint32_t height,
                             uint32_t mipLevels) const;

    vk::Sampler getOrCreateSampler(VulkanContext& context, bool supportsLinearFilter,
                                   const TextureCreateParams& params);

    bool hasAvailableSlot() const;
    uint32_t commitTextureSlot(GpuTexture&& tex);
    bool isDefaultSlot(uint32_t slot) const;
    void destroyTexture(GpuTexture& tex);
    void destroyAllInternal();

    vk::Device m_device;
    VmaAllocator m_allocator = VK_NULL_HANDLE;
    bool m_initialized = false;

    std::vector<GpuTexture> m_textures;
    std::vector<uint32_t> m_freeSlots;
    std::unordered_map<std::string, uint32_t> m_pathCache;
    std::unordered_map<uint64_t, vk::Sampler> m_samplerCache;

    uint32_t m_defaultWhiteSlot = kInvalidSlot;
    uint32_t m_defaultNormalSlot = kInvalidSlot;
    uint32_t m_defaultBlackSlot = kInvalidSlot;
    uint32_t m_defaultEnvSlot = kInvalidSlot;

    uint64_t m_vramBudgetBytes = kDefaultVramBudgetBytes;
    uint64_t m_vramUsageBytes = 0;
    uint32_t m_droppedMipLevels = 0;
    uint32_t m_maxTextureDimension = 16384u;
    uint32_t m_maxBindlessSlots = 8192u;
    uint64_t m_mutationRevision = 0u;
    bool m_vramBudgetExplicitlySet = false;
    bool m_convertExrAcesCgToLinearSrgb = false;
};

} // namespace usd_vk
