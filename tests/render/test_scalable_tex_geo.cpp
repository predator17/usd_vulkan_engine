#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include "glfw_test_fixture.hpp"
#include "render/gi/gi_types.hpp"
#include "render/texture_manager.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/packing.hpp>
#include <stb_image_write.h>
#include <tinyexr.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct TempDirGuard {
    fs::path path;

    static std::string makeUniqueName(const std::string& prefix) {
        static std::atomic<uint64_t> counter{0};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        return prefix + "_" + std::to_string(stamp) + "_" + std::to_string(++counter);
    }

    explicit TempDirGuard(const std::string& name) {
        std::error_code ec;
        path = fs::temp_directory_path(ec) / makeUniqueName(name);
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

fs::path resolveAlabRootDir() {
    std::error_code ec;
    if (const char* envDir = std::getenv("USD_VK_ALAB_DIR"); envDir && envDir[0] != '\0') {
        const fs::path candidate = fs::path(envDir) / "alab_techvars" / "ALab";
        if (fs::is_directory(candidate, ec) && !ec) {
            return candidate;
        }
        ec.clear();
        const fs::path direct = fs::path(envDir) / "ALab";
        if (fs::is_directory(direct, ec) && !ec) {
            return direct;
        }
    }
    ec.clear();
    const fs::path dataCandidate = fs::path(TEST_DATA_DIR) / "external" / "alab" / "alab_techvars" / "ALab";
    if (fs::is_directory(dataCandidate, ec) && !ec) {
        return dataCandidate;
    }
    ec.clear();
    const fs::path relCandidate = fs::path("data") / "external" / "alab" / "alab_techvars" / "ALab";
    if (fs::is_directory(relCandidate, ec) && !ec) {
        return relCandidate;
    }
    return {};
}

// Write a custom scanline OpenEXR with arbitrary channel names (e.g. "rgb.R", "rgb.G", "rgb.B")
bool writeCustomChannelExr(const fs::path& path,
                           int width,
                           int height,
                           const std::vector<std::string>& channelNames,
                           const std::vector<std::vector<float>>& channelPlanes,
                           bool saveAsHalf = true) {
    if (channelNames.empty() || channelNames.size() != channelPlanes.size()) {
        return false;
    }

    EXRHeader header{};
    InitEXRHeader(&header);
    EXRImage image{};
    InitEXRImage(&image);

    const int numCh = static_cast<int>(channelNames.size());
    image.num_channels = numCh;
    image.width        = width;
    image.height       = height;

    std::vector<float*> ptrs(static_cast<size_t>(numCh));
    for (int i = 0; i < numCh; ++i) {
        ptrs[static_cast<size_t>(i)] = const_cast<float*>(channelPlanes[static_cast<size_t>(i)].data());
    }
    image.images = reinterpret_cast<unsigned char**>(ptrs.data());

    header.num_channels = numCh;
    header.channels = static_cast<EXRChannelInfo*>(std::calloc(static_cast<size_t>(numCh), sizeof(EXRChannelInfo)));
    header.pixel_types = static_cast<int*>(std::calloc(static_cast<size_t>(numCh), sizeof(int)));
    header.requested_pixel_types = static_cast<int*>(std::calloc(static_cast<size_t>(numCh), sizeof(int)));
    header.compression_type = TINYEXR_COMPRESSIONTYPE_ZIP;

    for (int i = 0; i < numCh; ++i) {
        std::snprintf(header.channels[i].name, sizeof(header.channels[i].name), "%s", channelNames[static_cast<size_t>(i)].c_str());
        header.pixel_types[i] = TINYEXR_PIXELTYPE_FLOAT;
        header.requested_pixel_types[i] = saveAsHalf ? TINYEXR_PIXELTYPE_HALF : TINYEXR_PIXELTYPE_FLOAT;
    }

    const char* err = nullptr;
    const int ret = SaveEXRImageToFile(&image, &header, path.string().c_str(), &err);
    if (err) {
        FreeEXRErrorMessage(err);
    }

    std::free(header.channels);
    std::free(header.pixel_types);
    std::free(header.requested_pixel_types);
    return ret == TINYEXR_SUCCESS;
}

} // namespace

TEST_CASE("Scalable Bindless Textures: >256 slots, sampler deduplication & device limits",
          "[render][bindless][scalability][VulkanGPUTests]") {
    usd_vk::test::ScopedVulkanTestContext fx(256, 256, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    // Verify Vulkan 1.2 descriptor indexing capabilities & clamped bindless capacity
    REQUIRE(usd_vk::kMaxBindlessTextures == 8192u);
    REQUIRE(fx.context.getMaxBindlessTextures() >= 1024u);
    REQUIRE(fx.context.getMaxBindlessTextures() <= usd_vk::kMaxBindlessTextures);
    REQUIRE(fx.context.supportsDescriptorIndexing());
    REQUIRE(fx.context.supportsNonUniformSampledImageIndexing());
    REQUIRE(fx.context.supportsDescriptorBindingPartiallyBound());
    REQUIRE(fx.context.supportsRuntimeDescriptorArray());

    // Verify safe VRAM default calculation (35% of 10 GiB -> 3.5 GiB cap)
    constexpr uint64_t k10GiB = 10ull * 1024ull * 1024ull * 1024ull;
    constexpr uint64_t k3500MiB = 3584ull * 1024ull * 1024ull; // 3.5 GiB
    REQUIRE(usd_vk::TextureManager::computeSafeDefaultVramBudget(k10GiB) == k3500MiB);
    REQUIRE(usd_vk::TextureManager::computeSafeDefaultVramBudget(4ull * 1024ull * 1024ull * 1024ull) ==
            (4ull * 1024ull * 1024ull * 1024ull * 7ull) / 20ull);

    usd_vk::TextureManager texMgr;
    REQUIRE(texMgr.initialize(fx.context));
    REQUIRE(texMgr.getVramBudgetBytes() <= k3500MiB);
    REQUIRE(texMgr.getVramBudgetBytes() >= 256ull * 1024ull * 1024ull);

    // Upload 320 distinct textures (> 256 legacy cap!) and verify sampler deduplication
    constexpr uint32_t kExtraTextures = 320u;
    std::set<VkSampler> uniqueSamplers;
    std::vector<uint8_t> px(4u * 4u * 4u, 255u);
    for (uint32_t i = 0; i < kExtraTextures; ++i) {
        px[0] = static_cast<uint8_t>(i & 0xFFu);
        px[1] = static_cast<uint8_t>((i * 7u) & 0xFFu);
        px[2] = static_cast<uint8_t>((i * 13u) & 0xFFu);
        usd_vk::TextureCreateParams tp{};
        tp.colorSpace      = usd_vk::TextureColorSpace::SRGB;
        tp.generateMipmaps = false;
        tp.addressModeU    = (i % 2u == 0u) ? vk::SamplerAddressMode::eRepeat : vk::SamplerAddressMode::eClampToEdge;
        tp.addressModeV    = tp.addressModeU;
        tp.debugName       = "bindless_stress_" + std::to_string(i);
        const uint32_t slot = texMgr.createTextureRGBA8(fx.context, 4u, 4u, px.data(), tp);
        REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
        const usd_vk::GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->valid());
        uniqueSamplers.insert(static_cast<VkSampler>(tex->sampler));
    }

    REQUIRE(texMgr.getTextureCount() >= 4u + kExtraTextures);
    // All 320+ textures share only a tiny handful of cached VkSampler objects (never hits RTX 3080 4000 limit!)
    REQUIRE(uniqueSamplers.size() <= 4u);

    const auto descInfos = texMgr.getDescriptorImageInfos(0u);
    REQUIRE(descInfos.size() == texMgr.getTextureCount());

    texMgr.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

TEST_CASE("OpenEXR Decoding: Layered rgb.R 1-ch, rgb.R/G/B 3-ch, ACEScg matrix, UDIM 1111 & pre-upload cap",
          "[render][exr][acescg][udim][vram][VulkanGPUTests]") {
    // 1. Exact Academy ACEScg (AP1, D60) -> Linear Rec.709 (D65 Bradford) matrix checks
    {
        float r = 0.5f, g = 0.5f, b = 0.5f;
        usd_vk::TextureManager::convertAcesCgToLinearSrgb(r, g, b);
        REQUIRE(r == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(g == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(b == Catch::Approx(0.5f).margin(1e-5f));

        r = 1.0f; g = 0.0f; b = 0.0f;
        usd_vk::TextureManager::convertAcesCgToLinearSrgb(r, g, b);
        REQUIRE(r == Catch::Approx(1.705051f).margin(1e-4f));
        REQUIRE(g == 0.0f); // Clamped >= 0
        REQUIRE(b == 0.0f);

        r = 0.0f; g = 1.0f; b = 0.0f;
        usd_vk::TextureManager::convertAcesCgToLinearSrgb(r, g, b);
        REQUIRE(r == 0.0f);
        REQUIRE(g == Catch::Approx(1.140805f).margin(1e-4f));
        REQUIRE(b == 0.0f);

        r = 0.0f; g = 0.0f; b = 1.0f;
        usd_vk::TextureManager::convertAcesCgToLinearSrgb(r, g, b);
        REQUIRE(r == 0.0f);
        REQUIRE(g == 0.0f);
        REQUIRE(b == Catch::Approx(1.152972f).margin(1e-4f));
    }

    usd_vk::test::ScopedVulkanTestContext fx(256, 256, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    TempDirGuard tmpDir("usd_vk_scalable_exr_tests");

    // 2. Single-channel ALab-style "rgb.R" scalar EXR with negative ringing & >1 values
    const fs::path scalarExrPath = tmpDir.path / "roughness_single_rgbr.exr";
    {
        std::vector<float> plane(64u * 64u, 0.35f);
        plane[0] = -0.12f;
        plane[1] =  1.08f;
        REQUIRE(writeCustomChannelExr(scalarExrPath, 64, 64, {"rgb.R"}, {plane}, /*saveAsHalf=*/true));
    }

    // 3. 3-channel ALab-style "rgb.R", "rgb.G", "rgb.B" color EXR (512x512 for pre-upload cap test!)
    const fs::path colorExrPath = tmpDir.path / "albedo_512_rgbrgb.exr";
    {
        const size_t n = 512u * 512u;
        std::vector<float> pR(n, 0.8f);
        std::vector<float> pG(n, 0.2f);
        std::vector<float> pB(n, 0.1f);
        pR[0] = -0.05f;
        REQUIRE(writeCustomChannelExr(colorExrPath, 512, 512, {"rgb.B", "rgb.G", "rgb.R"}, {pB, pG, pR}, /*saveAsHalf=*/true));
    }

    // 4. UDIM resolution up to tile 1111 (ALab max tile!)
    {
        std::vector<uint8_t> px(8u * 8u * 4u, 200u);
        for (uint32_t tileId : {1001u, 1002u, 1091u, 1101u, 1111u}) {
            const fs::path p = tmpDir.path / ("louver." + std::to_string(tileId) + ".png");
            REQUIRE(stbi_write_png(p.string().c_str(), 8, 8, 4, px.data(), 8 * 4) != 0);
        }
        const std::string pat = (tmpDir.path / "louver.<UDIM>.png").string();
        REQUIRE(usd_vk::TextureManager::isUdimPattern(pat));
        const auto resolved = usd_vk::TextureManager::resolveUdimTiles(pat);
        REQUIRE(resolved.size() == 5u);
        REQUIRE(resolved.count(1001u) == 1u);
        REQUIRE(resolved.count(1101u) == 1u);
        REQUIRE(resolved.count(1111u) == 1u);
    }

    usd_vk::TextureManager texMgr;
    REQUIRE(texMgr.initialize(fx.context));
    texMgr.setMaxTextureDimension(128u);

    // Load 1-channel "rgb.R" EXR -> must succeed and use compact R16_SFLOAT (4x less VRAM!)
    {
        usd_vk::TextureCreateParams tp{};
        tp.colorSpace      = usd_vk::TextureColorSpace::Linear;
        tp.generateMipmaps = true;
        tp.clampUnitRange  = true;
        const uint32_t slot = texMgr.loadTexture(fx.context, scalarExrPath, tp);
        REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
        const usd_vk::GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->valid());
        REQUIRE(tex->width == 64u);
        REQUIRE(tex->height == 64u);
        REQUIRE(tex->format == vk::Format::eR16Sfloat);
        const uint64_t expectedRgbaBytes =
            usd_vk::TextureManager::computeImageVramBytes(64u, 64u, tex->mipLevels, vk::Format::eR16G16B16A16Sfloat);
        REQUIRE(tex->vramBytes * 4u == expectedRgbaBytes);
    }

    // Load 512x512 3-channel "rgb.R/G/B" EXR with maxTextureDimension=128 & ACEScg -> downsampled BEFORE upload!
    {
        usd_vk::TextureCreateParams tp{};
        tp.colorSpace                  = usd_vk::TextureColorSpace::SRGB;
        tp.generateMipmaps             = true;
        tp.convertExrAcesCgToLinearSrgb = true;
        tp.clampNonNegative            = true;
        const uint32_t slot = texMgr.loadTexture(fx.context, colorExrPath, tp);
        REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
        const usd_vk::GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->valid());
        REQUIRE(tex->originalWidth == 512u);
        REQUIRE(tex->originalHeight == 512u);
        REQUIRE(tex->width == 128u);
        REQUIRE(tex->height == 128u);
        REQUIRE(tex->firstResidentMip == 2u);
        REQUIRE(tex->format == vk::Format::eR16G16B16A16Sfloat);
        const uint64_t expectedBytes =
            usd_vk::TextureManager::computeImageVramBytes(128u, 128u, tex->mipLevels, vk::Format::eR16G16B16A16Sfloat);
        REQUIRE(tex->vramBytes == expectedBytes);
    }

    // 5. Verify DDS DX10 DXGI_FORMAT_BC4_UNORM (80) -> vk::Format::eBc4UnormBlock (8 bytes / 4x4 block)
    {
        auto writeU32 = [](std::vector<uint8_t>& buf, size_t off, uint32_t v) {
            buf[off + 0] = static_cast<uint8_t>(v & 0xFFu);
            buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
            buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
            buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        };
        // 8x8 BC4 mip0 (4 blocks * 8B = 32B) + 4x4 mip1 (1 block * 8B = 8B) = 40B payload
        std::vector<uint8_t> dds(148u + 40u, 0u);
        writeU32(dds, 0u,   0x20534444u); // "DDS "
        writeU32(dds, 4u,   124u);        // dwSize
        writeU32(dds, 8u,   0x00021007u); // DDSD_CAPS|HEIGHT|WIDTH|PIXELFORMAT|MIPMAPCOUNT
        writeU32(dds, 12u,  8u);          // height
        writeU32(dds, 16u,  8u);          // width
        writeU32(dds, 28u,  2u);          // mipMapCount
        writeU32(dds, 76u,  32u);         // ddspf.dwSize
        writeU32(dds, 80u,  0x00000004u); // DDPF_FOURCC
        writeU32(dds, 84u,  0x30315844u); // "DX10"
        writeU32(dds, 108u, 0x00401008u); // DDSCAPS_COMPLEX|TEXTURE|MIPMAP
        writeU32(dds, 128u, 80u);         // DXGI_FORMAT_BC4_UNORM
        writeU32(dds, 132u, 3u);          // D3D10_RESOURCE_DIMENSION_TEXTURE2D
        writeU32(dds, 140u, 1u);          // arraySize
        // Fill BC4 blocks with constant 0.5 (endpoint0=128, endpoint1=128, indices=0)
        for (size_t b = 0; b < 5u; ++b) {
            dds[148u + b * 8u + 0u] = 128u;
            dds[148u + b * 8u + 1u] = 128u;
        }

        usd_vk::TextureCreateParams tp{};
        tp.colorSpace = usd_vk::TextureColorSpace::Linear;
        const uint32_t slot = texMgr.loadCompressedFromMemory(
            fx.context, "synthetic_bc4_scalar.dds", dds.data(), dds.size(), tp);
        REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
        const usd_vk::GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->valid());
        REQUIRE(tex->isCompressed);
        REQUIRE(tex->format == vk::Format::eBc4UnormBlock);
        REQUIRE(tex->width == 8u);
        REQUIRE(tex->height == 8u);
        REQUIRE(tex->mipLevels == 2u);
        REQUIRE(tex->vramBytes == 40ull);
    }

    // 5b. Verify Fair Batch VRAM Budget Allocation (P1-4): never starve later EXRs down to 1x1 clay!
    {
        usd_vk::TextureManager batchMgr;
        REQUIRE(batchMgr.initialize(fx.context));
        batchMgr.setMaxTextureDimension(512u);
        // Tight 6 MiB budget across 24 256x256 RGB EXRs (full 256px RGBA16F w/mips ~ 0.67 MiB * 24 = 16 MiB > 6 MiB,
        // fair uniform cap should drop all 24 evenly to 128px ~ 0.17 MiB * 24 = 4 MiB, ZERO 1x1 starvation!)
        batchMgr.setVramBudgetBytes(6ull * 1024ull * 1024ull);

        const fs::path batchDir = tmpDir.path / "fair_batch";
        std::error_code batchEc;
        fs::create_directories(batchDir, batchEc);

        const std::vector<float> planeR(256u * 256u, 0.5f);
        const std::vector<float> planeG(256u * 256u, 0.5f);
        const std::vector<float> planeB(256u * 256u, 1.0f);

        std::vector<usd_vk::TextureManager::TextureBatchLoadItem> items;
        items.reserve(24u);
        for (uint32_t i = 0; i < 24u; ++i) {
            const fs::path p = batchDir / ("nrm_" + std::to_string(i) + ".exr");
            REQUIRE(writeCustomChannelExr(p, 256, 256, {"rgb.R", "rgb.G", "rgb.B"}, {planeR, planeG, planeB}));
            usd_vk::TextureCreateParams tp{};
            tp.colorSpace  = usd_vk::TextureColorSpace::Linear;
            tp.isNormalMap = true;
            items.push_back(usd_vk::TextureManager::TextureBatchLoadItem{p, tp});
        }

        batchMgr.loadTexturesBatch(fx.context, items);
        REQUIRE(batchMgr.getVramUsageBytes() <= batchMgr.getVramBudgetBytes());

        uint32_t minW = UINT32_MAX;
        for (const auto& it : items) {
            const uint32_t slot = batchMgr.loadTexture(fx.context, it.path, it.params);
            REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
            const usd_vk::GpuTexture* tex = batchMgr.getTexture(slot);
            REQUIRE(tex != nullptr);
            minW = std::min(minW, tex->width);
        }
        // Every texture in the batch must stay >= 64px (zero 1x1 clay starvation!)
        REQUIRE(minW >= 64u);
        batchMgr.cleanup(fx.context);
    }

    texMgr.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}

TEST_CASE("Scalable Textures: Real ALab tiled/mipmapped EXR decoding (optional external dataset)",
          "[render][vulkan][texture][exr][alab]") {
    const fs::path alabRoot = resolveAlabRootDir();
    if (alabRoot.empty()) {
        SKIP("ALab external dataset not installed (set USD_VK_ALAB_DIR or link data/external/alab)");
    }

    usd_vk::test::ScopedVulkanTestContext fx(640, 480, true);
    SKIP_IF_NO_DISPLAY(fx);
    REQUIRE(fx.context.isInitialized());

    std::error_code ec;
    fs::path sample1Ch;
    fs::path sample3Ch;
    for (const auto& entry : fs::recursive_directory_iterator(alabRoot, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().extension() != ".exr") continue;
        const std::string fname = entry.path().filename().string();
        if (sample1Ch.empty() && fname.find("roughness") != std::string::npos) {
            sample1Ch = entry.path();
        } else if (sample3Ch.empty() && fname.find("surfaceColor") != std::string::npos) {
            sample3Ch = entry.path();
        }
        if (!sample1Ch.empty() && !sample3Ch.empty()) {
            break;
        }
    }
    if (sample1Ch.empty() && sample3Ch.empty()) {
        SKIP("No ALab roughness/surfaceColor EXR files found under ALab root");
    }

    usd_vk::TextureManager texMgr;
    REQUIRE(texMgr.initialize(fx.context));
    texMgr.setMaxTextureDimension(128u);

    if (!sample1Ch.empty()) {
        usd_vk::TextureCreateParams tp{};
        tp.colorSpace     = usd_vk::TextureColorSpace::Linear;
        tp.clampUnitRange = true;
        const uint32_t slot = texMgr.loadTexture(fx.context, sample1Ch, tp);
        REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
        const usd_vk::GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->valid());
        REQUIRE(tex->width <= 128u);
        REQUIRE(tex->originalWidth >= 128u);
    }
    if (!sample3Ch.empty()) {
        usd_vk::TextureCreateParams tp{};
        tp.colorSpace                   = usd_vk::TextureColorSpace::SRGB;
        tp.convertExrAcesCgToLinearSrgb = true;
        tp.clampNonNegative             = true;
        const uint32_t slot = texMgr.loadTexture(fx.context, sample3Ch, tp);
        REQUIRE(slot != usd_vk::TextureManager::kInvalidSlot);
        const usd_vk::GpuTexture* tex = texMgr.getTexture(slot);
        REQUIRE(tex != nullptr);
        REQUIRE(tex->valid());
        REQUIRE(tex->width <= 128u);
        REQUIRE(tex->originalWidth >= 128u);
    }

    texMgr.cleanup(fx.context);
    REQUIRE(fx.context.getValidationErrorCount() == 0u);
}
