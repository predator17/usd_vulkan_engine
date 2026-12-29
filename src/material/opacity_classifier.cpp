#include "material/opacity_classifier.hpp"

#include <stb_image.h>
#include <tinyexr.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace usd_vk {

namespace {

struct BlockSample {
    float mean = -1.0f;
    float spread = 0.0f;
    float maxVal = 0.0f;
    bool valid = false;
};

constexpr uint64_t kSampleGridSize = 24u;
constexpr float kHighVarSpreadThreshold = 24.0f / 255.0f;

std::string toLowerClassifierAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool endsWithClassifierIgnoreCase(const std::string& s, const std::string& suffix) {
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

std::map<uint32_t, std::filesystem::path> resolveUdimTilePathsClassifier(const std::string& patternPath) {
    std::map<uint32_t, std::filesystem::path> tiles;
    if (patternPath.empty()) {
        return tiles;
    }

    const std::string lower = toLowerClassifierAscii(patternPath);
    if (lower.find("<udim>") == std::string::npos) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(patternPath, ec) && !ec) {
            tiles.emplace(1001u, std::filesystem::path(patternPath));
        }
        return tiles;
    }

    const std::filesystem::path fullP(patternPath);
    const std::filesystem::path parentDir = fullP.parent_path();
    const std::string filenamePattern = fullP.filename().string();
    const std::string lowerFile = toLowerClassifierAscii(filenamePattern);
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

BlockSample decodeBc4BlockSample(const uint8_t block[8]) {
    const uint8_t r0 = block[0];
    const uint8_t r1 = block[1];

    std::array<float, 8> palette{};
    palette[0] = static_cast<float>(r0) / 255.0f;
    palette[1] = static_cast<float>(r1) / 255.0f;
    if (r0 > r1) {
        for (int i = 2; i < 8; ++i) {
            palette[static_cast<size_t>(i)] = ((8.0f - static_cast<float>(i)) * static_cast<float>(r0) +
                                               (static_cast<float>(i) - 1.0f) * static_cast<float>(r1)) /
                                              (7.0f * 255.0f);
        }
    } else {
        for (int i = 2; i < 6; ++i) {
            palette[static_cast<size_t>(i)] = ((6.0f - static_cast<float>(i)) * static_cast<float>(r0) +
                                               (static_cast<float>(i) - 1.0f) * static_cast<float>(r1)) /
                                              (5.0f * 255.0f);
        }
        palette[6] = 0.0f;
        palette[7] = 1.0f;
    }

    uint64_t indexBits = 0u;
    for (int b = 0; b < 6; ++b) {
        indexBits |= static_cast<uint64_t>(block[2 + b]) << (8u * static_cast<uint64_t>(b));
    }

    float minV = 1.0f;
    float maxV = 0.0f;
    float sumV = 0.0f;
    for (int k = 0; k < 16; ++k) {
        const uint32_t code = static_cast<uint32_t>((indexBits >> (3u * static_cast<uint32_t>(k))) & 7u);
        const float v = palette[code];
        minV = std::min(minV, v);
        maxV = std::max(maxV, v);
        sumV += v;
    }

    BlockSample s{};
    s.mean = sumV * (1.0f / 16.0f);
    // Preserve exact BC4 endpoint spread when all texels span [r0, r1], while also
    // capturing explicit 0/1 extremes in the r0 <= r1 6-step BC4 mode.
    s.spread =
        std::max(maxV - minV, static_cast<float>(std::abs(static_cast<int>(r0) - static_cast<int>(r1))) / 255.0f);
    s.maxVal = maxV;
    s.valid = true;
    return s;
}

bool readBc4BlockSamples(const std::filesystem::path& path, std::vector<BlockSample>& outSamples) {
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

    outSamples.reserve(static_cast<size_t>(kSampleGridSize * kSampleGridSize));
    for (uint64_t gy = 0; gy < kSampleGridSize; ++gy) {
        const uint64_t by = std::min(bh - 1u, ((2u * gy + 1u) * bh) / (2u * kSampleGridSize));
        for (uint64_t gx = 0; gx < kSampleGridSize; ++gx) {
            const uint64_t bx = std::min(bw - 1u, ((2u * gx + 1u) * bw) / (2u * kSampleGridSize));
            const uint64_t bi = by * bw + bx;
            outSamples.push_back(decodeBc4BlockSample(mip0.data() + static_cast<size_t>(bi * 8u)));
        }
    }
    return !outSamples.empty();
}

bool readExrBlockSamples(const std::filesystem::path& path, std::vector<BlockSample>& outSamples) {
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

    const size_t uw = static_cast<size_t>(w);
    const size_t uh = static_cast<size_t>(h);
    const size_t bw = std::max<size_t>(1u, (uw + 3u) / 4u);
    const size_t bh = std::max<size_t>(1u, (uh + 3u) / 4u);

    outSamples.reserve(static_cast<size_t>(kSampleGridSize * kSampleGridSize));
    for (size_t gy = 0; gy < static_cast<size_t>(kSampleGridSize); ++gy) {
        const size_t by = std::min(bh - 1u, ((2u * gy + 1u) * bh) / (2u * static_cast<size_t>(kSampleGridSize)));
        const size_t y0 = std::min(by * 4u, uh - 1u);
        const size_t yEnd = std::min(y0 + 4u, uh);
        for (size_t gx = 0; gx < static_cast<size_t>(kSampleGridSize); ++gx) {
            const size_t bx = std::min(bw - 1u, ((2u * gx + 1u) * bw) / (2u * static_cast<size_t>(kSampleGridSize)));
            const size_t x0 = std::min(bx * 4u, uw - 1u);
            const size_t xEnd = std::min(x0 + 4u, uw);

            float minV = 1.0f;
            float maxV = 0.0f;
            float sumV = 0.0f;
            uint32_t validCount = 0u;
            for (size_t py = y0; py < yEnd; ++py) {
                for (size_t px = x0; px < xEnd; ++px) {
                    const float raw = rgba[(py * uw + px) * 4u];
                    if (!std::isfinite(raw)) {
                        continue;
                    }
                    const float v = std::clamp(raw, 0.0f, 1.0f);
                    minV = std::min(minV, v);
                    maxV = std::max(maxV, v);
                    sumV += v;
                    ++validCount;
                }
            }
            BlockSample bs{};
            if (validCount > 0u) {
                bs.mean = sumV / static_cast<float>(validCount);
                bs.spread = maxV - minV;
                bs.maxVal = maxV;
                bs.valid = true;
            }
            outSamples.push_back(bs);
        }
    }
    std::free(rgba);
    return !outSamples.empty();
}

bool readLdrBlockSamples(const std::filesystem::path& path, std::vector<BlockSample>& outSamples) {
    outSamples.clear();
    int w = 0, h = 0, ch = 0;
    unsigned char* px = stbi_load(path.string().c_str(), &w, &h, &ch, 1);
    if (!px || w <= 0 || h <= 0) {
        if (px) {
            stbi_image_free(px);
        }
        return false;
    }

    const size_t uw = static_cast<size_t>(w);
    const size_t uh = static_cast<size_t>(h);
    const size_t bw = std::max<size_t>(1u, (uw + 3u) / 4u);
    const size_t bh = std::max<size_t>(1u, (uh + 3u) / 4u);

    outSamples.reserve(static_cast<size_t>(kSampleGridSize * kSampleGridSize));
    for (size_t gy = 0; gy < static_cast<size_t>(kSampleGridSize); ++gy) {
        const size_t by = std::min(bh - 1u, ((2u * gy + 1u) * bh) / (2u * static_cast<size_t>(kSampleGridSize)));
        const size_t y0 = std::min(by * 4u, uh - 1u);
        const size_t yEnd = std::min(y0 + 4u, uh);
        for (size_t gx = 0; gx < static_cast<size_t>(kSampleGridSize); ++gx) {
            const size_t bx = std::min(bw - 1u, ((2u * gx + 1u) * bw) / (2u * static_cast<size_t>(kSampleGridSize)));
            const size_t x0 = std::min(bx * 4u, uw - 1u);
            const size_t xEnd = std::min(x0 + 4u, uw);

            float minV = 1.0f;
            float maxV = 0.0f;
            float sumV = 0.0f;
            uint32_t count = 0u;
            for (size_t py = y0; py < yEnd; ++py) {
                for (size_t pxIdx = x0; pxIdx < xEnd; ++pxIdx) {
                    const float v = static_cast<float>(px[py * uw + pxIdx]) / 255.0f;
                    minV = std::min(minV, v);
                    maxV = std::max(maxV, v);
                    sumV += v;
                    ++count;
                }
            }
            BlockSample bs{};
            if (count > 0u) {
                bs.mean = sumV / static_cast<float>(count);
                bs.spread = maxV - minV;
                bs.maxVal = maxV;
                bs.valid = true;
            }
            outSamples.push_back(bs);
        }
    }
    stbi_image_free(px);
    return !outSamples.empty();
}

bool readScalarBlockSamples(const std::filesystem::path& path, std::vector<BlockSample>& outSamples) {
    const std::string pStr = path.string();
    if (endsWithClassifierIgnoreCase(pStr, ".dds")) {
        return readBc4BlockSamples(path, outSamples);
    }
    if (endsWithClassifierIgnoreCase(pStr, ".exr")) {
        return readExrBlockSamples(path, outSamples);
    }
    return readLdrBlockSamples(path, outSamples);
}

float computeQuantile(std::vector<float>& vals, float q) {
    if (vals.empty()) {
        return 0.0f;
    }
    const float clampedQ = std::clamp(q, 0.0f, 1.0f);
    const size_t idx =
        std::min(vals.size() - 1u, static_cast<size_t>(std::floor(clampedQ * static_cast<float>(vals.size() - 1u))));
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(idx), vals.end());
    return vals[idx];
}

float computeMedian(std::vector<float>& vals) {
    return computeQuantile(vals, 0.5f);
}

} // namespace

OpacityClassificationResult classifyOpacityRoughnessDetailed(const std::string& opacityTexturePath,
                                                             const std::string& roughnessTexturePath,
                                                             float fallbackRoughness) {
    OpacityClassificationResult unknownRes{};
    if (opacityTexturePath.empty()) {
        return unknownRes;
    }
    const bool useScalarRoughness = roughnessTexturePath.empty();
    if (useScalarRoughness && (!std::isfinite(fallbackRoughness) || fallbackRoughness < 0.0f)) {
        return unknownRes;
    }

    const int fallbackKey =
        useScalarRoughness ? static_cast<int>(std::lround(std::clamp(fallbackRoughness, 0.0f, 1.0f) * 1000.0f)) : -1;
    const std::string cacheKey = opacityTexturePath + "|" + roughnessTexturePath + "|" + std::to_string(fallbackKey);

    static std::mutex s_cacheMutex;
    static std::unordered_map<std::string, OpacityClassificationResult> s_cache;
    {
        std::scoped_lock lock(s_cacheMutex);
        if (auto it = s_cache.find(cacheKey); it != s_cache.end()) {
            return it->second;
        }
    }

    const auto opTiles = resolveUdimTilePathsClassifier(opacityTexturePath);
    const auto rgTiles = useScalarRoughness ? std::map<uint32_t, std::filesystem::path>{}
                                            : resolveUdimTilePathsClassifier(roughnessTexturePath);
    if (opTiles.empty() || (!useScalarRoughness && rgTiles.empty())) {
        std::scoped_lock lock(s_cacheMutex);
        if (s_cache.size() >= 2048u) {
            s_cache.clear();
        }
        s_cache.emplace(cacheKey, unknownRes);
        return unknownRes;
    }

    const float clampedFallbackRough = useScalarRoughness ? std::clamp(fallbackRoughness, 0.0f, 1.0f) : 0.0f;

    size_t inspectedPairs = 0u;
    size_t nonGutterCount = 0u;
    size_t highVarCount = 0u;
    size_t clearCount = 0u;
    size_t backlitCount = 0u;
    std::vector<float> allOpMeans;
    std::vector<float> allRgMeans;
    std::vector<float> solidYarnRg;
    std::vector<float> yarnMaxRg;
    allOpMeans.reserve(2048u);
    allRgMeans.reserve(2048u);
    solidYarnRg.reserve(2048u);
    yarnMaxRg.reserve(2048u);

    std::vector<BlockSample> opSamples;
    std::vector<BlockSample> rgSamples;

    for (const auto& [tileId, opPath] : opTiles) {
        if (inspectedPairs >= 32u) {
            break;
        }
        if (!useScalarRoughness) {
            auto rgIt = rgTiles.find(tileId);
            if (rgIt == rgTiles.end()) {
                continue;
            }
            if (!readScalarBlockSamples(opPath, opSamples) || !readScalarBlockSamples(rgIt->second, rgSamples)) {
                continue;
            }
        } else {
            if (!readScalarBlockSamples(opPath, opSamples)) {
                continue;
            }
        }

        ++inspectedPairs;
        const size_t n = useScalarRoughness ? opSamples.size() : std::min(opSamples.size(), rgSamples.size());
        for (size_t i = 0; i < n; ++i) {
            const BlockSample& os = opSamples[i];
            if (!os.valid || !std::isfinite(os.mean) || !std::isfinite(os.spread)) {
                continue;
            }
            BlockSample rs{};
            if (useScalarRoughness) {
                rs.mean = clampedFallbackRough;
                rs.spread = 0.0f;
                rs.maxVal = clampedFallbackRough;
                rs.valid = true;
            } else {
                rs = rgSamples[i];
                if (!rs.valid || !std::isfinite(rs.mean) || !std::isfinite(rs.spread)) {
                    continue;
                }
            }

            // Skip UV gutter blocks (flat black in both opacity and roughness)
            const bool isGutter =
                (os.mean <= 0.004f && rs.mean <= 0.004f && os.spread <= 0.004f && rs.spread <= 0.004f);
            if (isGutter) {
                continue;
            }

            ++nonGutterCount;
            allOpMeans.push_back(os.mean);
            allRgMeans.push_back(rs.mean);
            if (os.mean >= 0.70f && rs.mean >= 0.30f) {
                solidYarnRg.push_back(rs.mean);
            }
            if (os.maxVal >= 0.50f && rs.maxVal >= 0.30f) {
                yarnMaxRg.push_back(rs.maxVal);
            }

            const bool isHighVar = (os.spread > kHighVarSpreadThreshold) || (rs.spread > kHighVarSpreadThreshold);
            if (isHighVar) {
                ++highVarCount;
                continue;
            }

            if (os.mean < 0.45f && rs.mean < 0.25f) {
                ++clearCount;
            } else if (os.mean >= 0.50f && os.mean <= 0.985f && rs.mean >= 0.30f) {
                ++backlitCount;
            }
        }
    }

    OpacityClassificationResult result{};
    if (inspectedPairs > 0u && nonGutterCount > 0u) {
        const float oMedian = computeMedian(allOpMeans);
        const float rMedian = computeMedian(allRgMeans);
        const double highVarFrac = static_cast<double>(highVarCount) / static_cast<double>(nonGutterCount);
        const size_t maxClearForFabric =
            std::max<size_t>(16u, static_cast<size_t>(std::floor(0.05 * static_cast<double>(nonGutterCount))));

        if (highVarFrac >= 0.50 && clearCount < maxClearForFabric && rMedian >= 0.35f && oMedian >= 0.65f) {
            result.classification = OpacityClassification::OpaqueFabric;
            // Derive a matte yarn roughness floor from solid yarn blocks (ignoring zeroed knit pores!)
            // so clearing opacityTexture never exposes 0.00-roughness mirror pores or mip-diluted glossy bands.
            float yarnFloor = rMedian;
            if (!solidYarnRg.empty()) {
                yarnFloor = computeQuantile(solidYarnRg, 0.25f);
            } else if (!yarnMaxRg.empty()) {
                yarnFloor = computeQuantile(yarnMaxRg, 0.25f);
            }
            result.solidRoughnessFloor = std::clamp(yarnFloor, 0.50f, 0.90f);
        } else if (clearCount > 0u || backlitCount > 0u) {
            const bool backlitDominant = (backlitCount >= 32u && backlitCount >= 3u * clearCount);
            if (clearCount > 0u && !backlitDominant) {
                result.classification = OpacityClassification::SolidGlass;
            } else {
                result.classification = OpacityClassification::BacklitTranslucent;
            }
        }
    }

    {
        constexpr size_t kMaxCacheEntries = 2048u;
        std::scoped_lock lock(s_cacheMutex);
        if (s_cache.size() >= kMaxCacheEntries) {
            s_cache.clear();
        }
        s_cache.emplace(cacheKey, result);
    }
    return result;
}

OpacityClassification classifyOpacityRoughnessFromTextures(const std::string& opacityTexturePath,
                                                           const std::string& roughnessTexturePath,
                                                           float fallbackRoughness) {
    return classifyOpacityRoughnessDetailed(opacityTexturePath, roughnessTexturePath, fallbackRoughness).classification;
}

} // namespace usd_vk
