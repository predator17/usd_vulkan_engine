#include "material/material.hpp"

#include <stb_image.h>
#include <tinyexr.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace usd_vk {

Material::Material(std::string name, OpenPBRParams params)
    : m_name(std::move(name))
    , m_params(std::move(params))
    , m_gpuData(packGpuOpenPBRMaterial(m_params, m_textureSlots, m_shaderPipelineId, m_materialId))
{}

Material Material::fromOpenPBR(std::string name, const OpenPBRParams& params) {
    return Material(std::move(name), params);
}

Material Material::fromUsdPreviewSurface(std::string name, const UsdPreviewSurfaceParams& params) {
    return Material(std::move(name), translateUsdPreviewSurfaceToOpenPBR(params));
}

Material Material::fromMaterialXFile(
    const MaterialXCompiler& compiler,
    const std::filesystem::path& mtlxPath,
    const std::string& materialName,
    const MaterialXCompiler::CompileOptions& opts)
{
    MaterialCompiledArtifact artifact = compiler.compileFromFile(mtlxPath, materialName, opts);
    std::string resolvedName = !artifact.materialName.empty()
                                   ? artifact.materialName
                                   : (!materialName.empty() ? materialName : mtlxPath.stem().string());

    OpenPBRParams params{};
    if (artifact.hasExtractedOpenPBR) {
        params = artifact.extractedOpenPBR;
    } else {
        params.mtlxFilePath     = mtlxPath.string();
        params.mtlxMaterialName = resolvedName;
        params.sourceKind       = MaterialSourceKind::MaterialXGraph;
    }

    Material mat(std::move(resolvedName), std::move(params));
    mat.m_artifact = std::move(artifact);
    mat.syncGpuData();
    return mat;
}

void Material::setParams(const OpenPBRParams& params) {
    m_params = params;
    syncGpuData();
}

void Material::setTextureSlots(const OpenPBRTextureSlots& slots) {
    m_textureSlots = slots;
    syncGpuData();
}

void Material::setMaterialId(uint32_t id) {
    m_materialId = id;
    syncGpuData();
}

void Material::setShaderPipelineId(uint32_t pipelineId) {
    m_shaderPipelineId = pipelineId;
    syncGpuData();
}

const GpuOpenPBRMaterial& Material::syncGpuData() {
    m_gpuData = packGpuOpenPBRMaterial(m_params, m_textureSlots, m_shaderPipelineId, m_materialId);
    return m_gpuData;
}

bool Material::compile(const MaterialXCompiler& compiler,
                       const MaterialXCompiler::CompileOptions& opts)
{
    if (!m_params.mtlxFilePath.empty() && m_params.hasProceduralGraph) {
        m_artifact = compiler.compileFromFile(m_params.mtlxFilePath, m_params.mtlxMaterialName, opts);
    } else {
        m_artifact = compiler.compileFromOpenPBR(m_params, m_name, opts);
    }
    return hasCompiledArtifact();
}

bool Material::compileGBuffer(const MaterialXCompiler& compiler,
                              const MaterialXCompiler::CompileOptions& opts)
{
    if (!m_params.mtlxFilePath.empty()) {
        m_gbufferArtifact = compiler.compileGBufferShader(
            m_params.mtlxFilePath, m_params.mtlxMaterialName, opts);
    } else {
        const std::string xml = compiler.buildOpenPBRMaterialXDocument(m_params, m_name);
        m_gbufferArtifact = compiler.compileGBufferFromXml(xml, m_name, {}, opts);
    }
    return hasCompiledGBufferArtifact();
}

uint64_t Material::getContentHash() const {
    if (m_artifact && m_artifact->contentHash != 0) {
        return m_artifact->contentHash;
    }
    return m_params.computeContentHash();
}

// ============================================================================
// Fast Cached CPU IOR & Opacity/Roughness Texture Samplers
// ============================================================================

namespace {

std::string toLowerMatAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool endsWithMatIgnoreCase(const std::string& s, const std::string& suffix) {
    if (suffix.size() > s.size()) {
        return false;
    }
    const size_t offset = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[offset + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

std::map<uint32_t, std::filesystem::path> resolveUdimTilePathsMat(const std::string& patternPath) {
    std::map<uint32_t, std::filesystem::path> tiles;
    if (patternPath.empty()) {
        return tiles;
    }

    const std::string lower = toLowerMatAscii(patternPath);
    const size_t pos = lower.find("<udim>");
    if (pos == std::string::npos) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(patternPath, ec) && !ec) {
            tiles.emplace(1001u, std::filesystem::path(patternPath));
        }
        return tiles;
    }

    const std::filesystem::path fullP(patternPath);
    const std::filesystem::path parentDir = fullP.parent_path();
    const std::string filenamePattern = fullP.filename().string();
    const std::string lowerFile = toLowerMatAscii(filenamePattern);
    const size_t tokPos = lowerFile.find("<udim>");
    if (tokPos == std::string::npos || parentDir.empty()) {
        return tiles;
    }

    const std::string prefix = filenamePattern.substr(0, tokPos);
    const std::string suffix = filenamePattern.substr(tokPos + 6);

    std::error_code ec;
    if (!std::filesystem::is_directory(parentDir, ec) || ec) {
        return tiles;
    }

    for (const auto& entry : std::filesystem::directory_iterator(parentDir, ec)) {
        if (ec || !entry.is_regular_file()) {
            continue;
        }
        const std::string fname = entry.path().filename().string();
        if (fname.size() != prefix.size() + 4u + suffix.size()) {
            continue;
        }
        if (fname.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        if (fname.compare(prefix.size() + 4u, suffix.size(), suffix) != 0) {
            continue;
        }
        const std::string digits = fname.substr(prefix.size(), 4u);
        if (!std::isdigit(static_cast<unsigned char>(digits[0])) ||
            !std::isdigit(static_cast<unsigned char>(digits[1])) ||
            !std::isdigit(static_cast<unsigned char>(digits[2])) ||
            !std::isdigit(static_cast<unsigned char>(digits[3]))) {
            continue;
        }
        const uint32_t tileId = static_cast<uint32_t>(std::stoul(digits));
        if (tileId >= 1001u && tileId <= 1999u) {
            tiles.emplace(tileId, entry.path());
        }
    }
    return tiles;
}

bool readBc4Mip0Samples(const std::filesystem::path& path,
                        std::vector<float>& outSamples,
                        bool rejectSeamBlocks,
                        size_t maxSamples = 512u) {
    outSamples.clear();
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    uint8_t header[148]{};
    ifs.read(reinterpret_cast<char*>(header), sizeof(header));
    if (ifs.gcount() < static_cast<std::streamsize>(sizeof(header))) {
        return false;
    }
    if (std::memcmp(header, "DDS ", 4) != 0 || std::memcmp(header + 84, "DX10", 4) != 0) {
        return false;
    }

    uint32_t h = 0, w = 0, dxgiFormat = 0;
    std::memcpy(&h, header + 12, sizeof(uint32_t));
    std::memcpy(&w, header + 16, sizeof(uint32_t));
    std::memcpy(&dxgiFormat, header + 128, sizeof(uint32_t));
    if (dxgiFormat != 80u || w == 0u || h == 0u) { // 80 = DXGI_FORMAT_BC4_UNORM
        return false;
    }

    const uint64_t bw = std::max<uint64_t>(1u, (static_cast<uint64_t>(w) + 3u) / 4u);
    const uint64_t bh = std::max<uint64_t>(1u, (static_cast<uint64_t>(h) + 3u) / 4u);
    const uint64_t totalBlocks = bw * bh;
    const uint64_t mip0Bytes = totalBlocks * 8u;
    if (mip0Bytes > 64ull * 1024ull * 1024ull) {
        return false;
    }

    std::vector<uint8_t> mip0(static_cast<size_t>(mip0Bytes));
    ifs.read(reinterpret_cast<char*>(mip0.data()), static_cast<std::streamsize>(mip0Bytes));
    if (ifs.gcount() < static_cast<std::streamsize>(mip0Bytes)) {
        return false;
    }

    constexpr uint64_t kGrid = 24u;
    (void)maxSamples;
    outSamples.reserve(static_cast<size_t>(kGrid * kGrid));
    for (uint64_t gy = 0; gy < kGrid; ++gy) {
        const uint64_t by = std::min(bh - 1u, ((2u * gy + 1u) * bh) / (2u * kGrid));
        for (uint64_t gx = 0; gx < kGrid; ++gx) {
            const uint64_t bx = std::min(bw - 1u, ((2u * gx + 1u) * bw) / (2u * kGrid));
            const uint64_t bi = by * bw + bx;
            const uint8_t r0 = mip0[static_cast<size_t>(bi * 8u)];
            const uint8_t r1 = mip0[static_cast<size_t>(bi * 8u + 1u)];
            if (rejectSeamBlocks && std::abs(static_cast<int>(r0) - static_cast<int>(r1)) > 24) {
                outSamples.push_back(-1.0f);
            } else {
                outSamples.push_back(0.5f * static_cast<float>(static_cast<int>(r0) + static_cast<int>(r1)) / 255.0f);
            }
        }
    }
    return !outSamples.empty();
}

bool readExrRedSamples(const std::filesystem::path& path,
                       std::vector<float>& outSamples,
                       size_t maxSamples = 1024u) {
    outSamples.clear();
    float* rgba = nullptr;
    int w = 0;
    int h = 0;
    const char* err = nullptr;
    const int ret = LoadEXR(&rgba, &w, &h, path.string().c_str(), &err);
    if (err) {
        FreeEXRErrorMessage(err);
    }
    if (ret != TINYEXR_SUCCESS || !rgba || w <= 0 || h <= 0) {
        if (rgba) {
            std::free(rgba);
        }
        return false;
    }

    constexpr size_t kGrid = 24u;
    (void)maxSamples;
    const size_t uw = static_cast<size_t>(w);
    const size_t uh = static_cast<size_t>(h);
    outSamples.reserve(kGrid * kGrid);
    for (size_t gy = 0; gy < kGrid; ++gy) {
        const size_t py = std::min(uh - 1u, ((2u * gy + 1u) * uh) / (2u * kGrid));
        for (size_t gx = 0; gx < kGrid; ++gx) {
            const size_t px = std::min(uw - 1u, ((2u * gx + 1u) * uw) / (2u * kGrid));
            outSamples.push_back(rgba[(py * uw + px) * 4u]);
        }
    }
    std::free(rgba);
    return !outSamples.empty();
}

bool readLdrRedSamples(const std::filesystem::path& path,
                       std::vector<float>& outSamples,
                       size_t maxSamples = 1024u) {
    outSamples.clear();
    int w = 0, h = 0, ch = 0;
    unsigned char* px = stbi_load(path.string().c_str(), &w, &h, &ch, 1);
    if (!px || w <= 0 || h <= 0) {
        if (px) {
            stbi_image_free(px);
        }
        return false;
    }

    constexpr size_t kGrid = 24u;
    (void)maxSamples;
    const size_t uw = static_cast<size_t>(w);
    const size_t uh = static_cast<size_t>(h);
    outSamples.reserve(kGrid * kGrid);
    for (size_t gy = 0; gy < kGrid; ++gy) {
        const size_t py = std::min(uh - 1u, ((2u * gy + 1u) * uh) / (2u * kGrid));
        for (size_t gx = 0; gx < kGrid; ++gx) {
            const size_t pxIdx = std::min(uw - 1u, ((2u * gx + 1u) * uw) / (2u * kGrid));
            outSamples.push_back(static_cast<float>(px[py * uw + pxIdx]) / 255.0f);
        }
    }
    stbi_image_free(px);
    return !outSamples.empty();
}

bool readScalarTextureSamples(const std::filesystem::path& path,
                              std::vector<float>& outSamples,
                              bool rejectSeamBlocks,
                              size_t maxSamples = 512u) {
    const std::string pStr = path.string();
    if (endsWithMatIgnoreCase(pStr, ".dds")) {
        return readBc4Mip0Samples(path, outSamples, rejectSeamBlocks, maxSamples);
    }
    if (endsWithMatIgnoreCase(pStr, ".exr")) {
        return readExrRedSamples(path, outSamples, maxSamples);
    }
    return readLdrRedSamples(path, outSamples, maxSamples);
}

} // namespace

float sampleRepresentativeDielectricIor(const std::string& iorTexturePath, float fallbackIor) {
    const float safeFallback = (std::isfinite(fallbackIor) && fallbackIor >= 1.0f)
                                   ? std::clamp(fallbackIor, 1.0f, 3.0f)
                                   : 1.5f;
    if (iorTexturePath.empty()) {
        return safeFallback;
    }

    static std::mutex s_iorCacheMutex;
    static std::unordered_map<std::string, float> s_iorCache;
    {
        std::scoped_lock lock(s_iorCacheMutex);
        if (auto it = s_iorCache.find(iorTexturePath); it != s_iorCache.end()) {
            return it->second;
        }
    }

    const auto tiles = resolveUdimTilePathsMat(iorTexturePath);
    if (tiles.empty()) {
        return safeFallback;
    }

    std::vector<float> dielectricSamples;
    std::vector<float> allValidSamples;
    dielectricSamples.reserve(2048u);
    allValidSamples.reserve(2048u);

    size_t inspectedTiles = 0u;
    std::vector<float> tileSamples;
    for (const auto& [tileId, tilePath] : tiles) {
        (void)tileId;
        if (inspectedTiles >= 16u) {
            break;
        }
        if (!readScalarTextureSamples(tilePath, tileSamples, false, 512u)) {
            continue;
        }
        ++inspectedTiles;
        for (float v : tileSamples) {
            if (!std::isfinite(v) || v < 1.005f || v > 10.0f) {
                continue;
            }
            allValidSamples.push_back(v);
            if (v <= 2.5f) {
                dielectricSamples.push_back(v);
            }
        }
    }

    float result = safeFallback;
    auto& chosen = !dielectricSamples.empty() ? dielectricSamples : allValidSamples;
    if (!chosen.empty()) {
        const size_t mid = chosen.size() / 2u;
        std::nth_element(chosen.begin(), chosen.begin() + static_cast<std::ptrdiff_t>(mid), chosen.end());
        result = std::clamp(chosen[mid], 1.0f, 3.0f);
    }

    {
        constexpr size_t kMaxIorCacheEntries = 2048u;
        std::scoped_lock lock(s_iorCacheMutex);
        if (s_iorCache.size() >= kMaxIorCacheEntries) {
            s_iorCache.clear();
        }
        s_iorCache.emplace(iorTexturePath, result);
    }
    return result;
}

bool refineTranslucentClassificationFromTextures(const std::string& opacityTexturePath,
                                                 const std::string& roughnessTexturePath,
                                                 bool& inOutThinWalled,
                                                 bool& inOutBacklitTranslucent) {
    if (opacityTexturePath.empty() || roughnessTexturePath.empty()) {
        return false;
    }

    struct CachedResult {
        bool valid = false;
        bool thinWalled = false;
        bool backlitTranslucent = false;
    };

    const std::string cacheKey = opacityTexturePath + "|" + roughnessTexturePath;
    static std::mutex s_transCacheMutex;
    static std::unordered_map<std::string, CachedResult> s_transCache;
    {
        std::scoped_lock lock(s_transCacheMutex);
        if (auto it = s_transCache.find(cacheKey); it != s_transCache.end()) {
            if (!it->second.valid) {
                return false;
            }
            inOutThinWalled = it->second.thinWalled;
            inOutBacklitTranslucent = it->second.backlitTranslucent;
            return true;
        }
    }

    const auto opTiles = resolveUdimTilePathsMat(opacityTexturePath);
    const auto rgTiles = resolveUdimTilePathsMat(roughnessTexturePath);
    if (opTiles.empty() || rgTiles.empty()) {
        return false;
    }

    size_t clearCount = 0u;
    size_t backlitCount = 0u;
    size_t inspectedPairs = 0u;
    std::vector<float> opSamples;
    std::vector<float> rgSamples;

    for (const auto& [tileId, opPath] : opTiles) {
        if (inspectedPairs >= 32u) {
            break;
        }
        auto rgIt = rgTiles.find(tileId);
        if (rgIt == rgTiles.end()) {
            continue;
        }
        if (!readScalarTextureSamples(opPath, opSamples, true, 512u) ||
            !readScalarTextureSamples(rgIt->second, rgSamples, true, 512u)) {
            continue;
        }
        ++inspectedPairs;
        const size_t n = std::min(opSamples.size(), rgSamples.size());
        for (size_t i = 0; i < n; ++i) {
            const float o = opSamples[i];
            const float r = rgSamples[i];
            if (!std::isfinite(o) || !std::isfinite(r) || o < 0.0f || r < 0.0f) {
                continue;
            }
            if (o <= 0.004f && r <= 0.004f) {
                continue; // UV gutter
            }
            if (o < 0.45f && r < 0.25f) {
                ++clearCount;
            } else if (o >= 0.50f && o <= 0.985f && r >= 0.30f) {
                ++backlitCount;
            }
        }
    }

    CachedResult res{};
    if (inspectedPairs > 0u && (clearCount > 0u || backlitCount > 0u)) {
        res.valid = true;
        if (backlitCount >= 32u && backlitCount >= 3u * clearCount) {
            res.backlitTranslucent = true;
            res.thinWalled = true;
        } else if (clearCount > 0u) {
            res.backlitTranslucent = false;
            res.thinWalled = false;
        } else {
            res.backlitTranslucent = (backlitCount > 0u);
            res.thinWalled = res.backlitTranslucent;
        }
    }

    {
        constexpr size_t kMaxTransCacheEntries = 2048u;
        std::scoped_lock lock(s_transCacheMutex);
        if (s_transCache.size() >= kMaxTransCacheEntries) {
            s_transCache.clear();
        }
        s_transCache.emplace(cacheKey, res);
    }

    if (!res.valid) {
        return false;
    }
    inOutThinWalled = res.thinWalled;
    inOutBacklitTranslucent = res.backlitTranslucent;
    return true;
}

} // namespace usd_vk
