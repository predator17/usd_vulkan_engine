#include "material_extractor.hpp"

#include "core/logger.hpp"

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/gf/vec4d.h>
#include <pxr/base/gf/vec4f.h>
#include <pxr/base/tf/token.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/payload.h>
#include <pxr/usd/sdf/primSpec.h>
#include <pxr/usd/sdf/reference.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdMtlx/materialXConfigAPI.h>
#include <pxr/usd/usdShade/connectableAPI.h>
#include <pxr/usd/usdShade/input.h>
#include <pxr/usd/usdShade/nodeGraph.h>
#include <pxr/usd/usdShade/shader.h>
#include <pxr/usd/usdShade/tokens.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace usd_vk {

namespace {

std::string toLowerAscii(const std::string& str) {
    std::string out;
    out.reserve(str.size());
    for (char ch : str) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool endsWithIgnoreCase(const std::string& str, const std::string& suffix) {
    if (suffix.size() > str.size()) {
        return false;
    }
    const size_t offset = str.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(str[offset + i]);
        const unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (std::tolower(a) != std::tolower(b)) {
            return false;
        }
    }
    return true;
}

bool containsUdimToken(const std::string& pathStr) {
    if (pathStr.size() < 6) {
        return false;
    }
    return toLowerAscii(pathStr).find("<udim>") != std::string::npos;
}

std::string normalizePathPreservingUdim(const std::string& pathStr) {
    if (pathStr.empty()) {
        return {};
    }

    const std::filesystem::path p(pathStr);
    std::error_code ec;

    if (containsUdimToken(pathStr)) {
        const std::filesystem::path parent = p.parent_path();
        const std::filesystem::path filename = p.filename();
        if (!parent.empty()) {
            const std::filesystem::path canonParent = std::filesystem::weakly_canonical(parent, ec);
            if (!ec) {
                return (canonParent / filename).string();
            }
        }
        return p.lexically_normal().string();
    }

    const std::filesystem::path normalized = std::filesystem::weakly_canonical(p, ec);
    return ec ? p.lexically_normal().string() : normalized.string();
}

std::string anchorRelativePathToLayer(const pxr::SdfLayerHandle& layer, const std::string& raw) {
    if (!layer || raw.empty()) {
        return {};
    }
    const std::string absPath = layer->ComputeAbsolutePath(raw);
    if (!absPath.empty() && std::filesystem::path(absPath).is_absolute()) {
        return normalizePathPreservingUdim(absPath);
    }
    // OpenUSD treats bare relative paths without leading "./" (e.g. "textures/foo.<UDIM>.dds")
    // as search-path assets and returns them relative unchanged when <UDIM> is not a literal file.
    // Anchor explicitly against the authoring layer's real directory.
    std::string layerPath = layer->GetRealPath();
    if (layerPath.empty() && !layer->IsAnonymous()) {
        const std::string& ident = layer->GetIdentifier();
        if (!ident.empty() && std::filesystem::path(ident).is_absolute()) {
            layerPath = ident;
        }
    }
    if (!layerPath.empty()) {
        const std::filesystem::path joined = std::filesystem::path(layerPath).parent_path() / raw;
        return normalizePathPreservingUdim(joined.string());
    }
    return {};
}

std::string resolveAssetPath(const pxr::SdfAssetPath& assetPath,
                             const pxr::UsdAttribute& attr,
                             pxr::UsdTimeCode timeCode) {
    const std::string& raw = assetPath.GetAssetPath();
    const std::string& resolved = assetPath.GetResolvedPath();
    const bool rawHasUdim = containsUdimToken(raw);

    if (!resolved.empty()) {
        if (!rawHasUdim || containsUdimToken(resolved)) {
            return resolved;
        }
    }

    if (raw.empty()) {
        return {};
    }

    if (std::filesystem::path(raw).is_absolute()) {
        return normalizePathPreservingUdim(raw);
    }

    // Resolve relative path against the strongest authoring layer of the attribute
    if (attr.IsValid()) {
        const pxr::SdfPropertySpecHandleVector propStack = attr.GetPropertyStack(timeCode);

        // First pass: prefer strongest non-anonymous layer that actually authored a value
        for (const auto& spec : propStack) {
            if (!spec) {
                continue;
            }
            const pxr::SdfLayerHandle layer = spec->GetLayer();
            if (!layer || layer->IsAnonymous()) {
                continue;
            }
            const bool hasVal = spec->HasDefaultValue() ||
                                (layer->GetNumTimeSamplesForPath(spec->GetPath()) > 0);
            if (!hasVal) {
                continue;
            }
            const std::string anchored = anchorRelativePathToLayer(layer, raw);
            if (!anchored.empty()) {
                return anchored;
            }
        }

        // Second pass: any layer in the property stack
        for (const auto& spec : propStack) {
            if (spec && spec->GetLayer()) {
                const std::string anchored = anchorRelativePathToLayer(spec->GetLayer(), raw);
                if (!anchored.empty()) {
                    return anchored;
                }
            }
        }

        // Fallback: resolve relative to stage root layer
        if (pxr::UsdPrim prim = attr.GetPrim()) {
            if (pxr::UsdStagePtr stage = prim.GetStage()) {
                if (pxr::SdfLayerHandle rootLayer = stage->GetRootLayer()) {
                    const std::string anchored = anchorRelativePathToLayer(rootLayer, raw);
                    if (!anchored.empty()) {
                        return anchored;
                    }
                }
            }
        }
    }

    return raw;
}

std::string normalizePathString(const std::string& pathStr) {
    if (pathStr.empty()) {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path p = std::filesystem::weakly_canonical(pathStr, ec);
    return ec ? pathStr : p.string();
}

std::string stripPrimvarsPrefix(const std::string& name) {
    static constexpr const char* kPrefix = "primvars:";
    if (name.rfind(kPrefix, 0) == 0) {
        return name.substr(9);
    }
    return name;
}

bool readStringOrTokenAttr(const pxr::UsdAttribute& attr,
                           pxr::UsdTimeCode timeCode,
                           std::string& outValue) {
    if (!attr.IsValid()) {
        return false;
    }

    std::string strVal;
    if (attr.Get(&strVal, timeCode) && !strVal.empty()) {
        outValue = strVal;
        return true;
    }

    pxr::TfToken tokVal;
    if (attr.Get(&tokVal, timeCode) && !tokVal.IsEmpty()) {
        outValue = tokVal.GetString();
        return true;
    }

    return false;
}

bool readStringOrTokenInput(const pxr::UsdShadeInput& input,
                            pxr::UsdTimeCode timeCode,
                            std::string& outValue) {
    if (!input) {
        return false;
    }

    if (input.HasConnectedSource()) {
        const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
        for (const pxr::UsdAttribute& attr : attrs) {
            if (readStringOrTokenAttr(attr, timeCode, outValue)) {
                return true;
            }
        }
    }

    return readStringOrTokenAttr(input.GetAttr(), timeCode, outValue);
}

bool readFloatFromAttr(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode, float& outValue) {
    if (!attr.IsValid()) {
        return false;
    }

    float fVal = 0.0f;
    if (attr.Get(&fVal, timeCode)) {
        outValue = fVal;
        return true;
    }

    double dVal = 0.0;
    if (attr.Get(&dVal, timeCode)) {
        outValue = static_cast<float>(dVal);
        return true;
    }

    int iVal = 0;
    if (attr.Get(&iVal, timeCode)) {
        outValue = static_cast<float>(iVal);
        return true;
    }

    return false;
}

bool readFloatInput(const pxr::UsdShadeShader& shader,
                    const char* inputName,
                    pxr::UsdTimeCode timeCode,
                    float& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid()) {
        return false;
    }

    if (input.HasConnectedSource()) {
        // Resolve constant interface inputs authored on Material / NodeGraph containers
        const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
        for (const pxr::UsdAttribute& attr : attrs) {
            if (attr.IsValid() && !attr.GetPrim().IsA<pxr::UsdShadeShader>()) {
                if (readFloatFromAttr(attr, timeCode, outValue)) {
                    return true;
                }
            }
        }
        return false;
    }

    return readFloatFromAttr(input.GetAttr(), timeCode, outValue);
}

bool readBoolFromAttr(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode, bool& outValue) {
    if (!attr.IsValid()) {
        return false;
    }

    bool bVal = false;
    if (attr.Get(&bVal, timeCode)) {
        outValue = bVal;
        return true;
    }

    int iVal = 0;
    if (attr.Get(&iVal, timeCode)) {
        outValue = (iVal != 0);
        return true;
    }

    return false;
}

bool readBoolInput(const pxr::UsdShadeShader& shader,
                   const char* inputName,
                   pxr::UsdTimeCode timeCode,
                   bool& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid()) {
        return false;
    }

    if (input.HasConnectedSource()) {
        const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
        for (const pxr::UsdAttribute& attr : attrs) {
            if (attr.IsValid() && !attr.GetPrim().IsA<pxr::UsdShadeShader>()) {
                if (readBoolFromAttr(attr, timeCode, outValue)) {
                    return true;
                }
            }
        }
        return false;
    }

    return readBoolFromAttr(input.GetAttr(), timeCode, outValue);
}

bool readColor3FromAttr(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode, glm::vec3& outValue) {
    if (!attr.IsValid()) {
        return false;
    }

    pxr::GfVec3f v3f(0.0f);
    if (attr.Get(&v3f, timeCode)) {
        outValue = glm::vec3(v3f[0], v3f[1], v3f[2]);
        return true;
    }

    pxr::GfVec3d v3d(0.0);
    if (attr.Get(&v3d, timeCode)) {
        outValue = glm::vec3(static_cast<float>(v3d[0]),
                             static_cast<float>(v3d[1]),
                             static_cast<float>(v3d[2]));
        return true;
    }

    return false;
}

bool readColor3Input(const pxr::UsdShadeShader& shader,
                     const char* inputName,
                     pxr::UsdTimeCode timeCode,
                     glm::vec3& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid()) {
        return false;
    }

    if (input.HasConnectedSource()) {
        const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
        for (const pxr::UsdAttribute& attr : attrs) {
            if (attr.IsValid() && !attr.GetPrim().IsA<pxr::UsdShadeShader>()) {
                if (readColor3FromAttr(attr, timeCode, outValue)) {
                    return true;
                }
            }
        }
        return false;
    }

    return readColor3FromAttr(input.GetAttr(), timeCode, outValue);
}

bool readVec4FromAttr(const pxr::UsdAttribute& attr,
                      pxr::UsdTimeCode timeCode,
                      float defaultW,
                      glm::vec4& outValue) {
    if (!attr.IsValid()) {
        return false;
    }
    auto sanitize = [](const glm::vec4& v, const glm::vec4& fb) {
        return glm::vec4(
            std::isfinite(v.x) ? v.x : fb.x,
            std::isfinite(v.y) ? v.y : fb.y,
            std::isfinite(v.z) ? v.z : fb.z,
            std::isfinite(v.w) ? v.w : fb.w);
    };
    const glm::vec4 fallback(defaultW, defaultW, defaultW, defaultW);

    pxr::GfVec4f v4f(0.0f);
    if (attr.Get(&v4f, timeCode)) {
        outValue = sanitize(glm::vec4(v4f[0], v4f[1], v4f[2], v4f[3]), fallback);
        return true;
    }
    pxr::GfVec4d v4d(0.0);
    if (attr.Get(&v4d, timeCode)) {
        outValue = sanitize(glm::vec4(static_cast<float>(v4d[0]),
                                      static_cast<float>(v4d[1]),
                                      static_cast<float>(v4d[2]),
                                      static_cast<float>(v4d[3])),
                            fallback);
        return true;
    }
    pxr::GfVec3f v3f(0.0f);
    if (attr.Get(&v3f, timeCode)) {
        outValue = sanitize(glm::vec4(v3f[0], v3f[1], v3f[2], defaultW), fallback);
        return true;
    }
    float fVal = 0.0f;
    if (attr.Get(&fVal, timeCode) && std::isfinite(fVal)) {
        outValue = glm::vec4(fVal, fVal, fVal, fVal);
        return true;
    }
    return false;
}

bool readVec4Input(const pxr::UsdShadeShader& shader,
                   const char* inputName,
                   pxr::UsdTimeCode timeCode,
                   float defaultW,
                   glm::vec4& outValue) {
    const pxr::UsdShadeInput input = shader.GetInput(pxr::TfToken(inputName));
    if (!input || !input.GetAttr().IsValid()) {
        return false;
    }

    if (input.HasConnectedSource()) {
        const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
        for (const pxr::UsdAttribute& attr : attrs) {
            if (attr.IsValid() && !attr.GetPrim().IsA<pxr::UsdShadeShader>()) {
                if (readVec4FromAttr(attr, timeCode, defaultW, outValue)) {
                    return true;
                }
            }
        }
        return false;
    }

    return readVec4FromAttr(input.GetAttr(), timeCode, defaultW, outValue);
}

// Fast zero-dependency BC4 DDS interior-block inspector for ALab textured opacity/roughness
// maps so MaterialExtractor distinguishes matte backlit translucent panels (e.g. roof skylights)
// from closed solid smooth refractive glass (e.g. chemistry flasks/beakers) right at extraction time.
bool inspectBc4DdsOpacityRoughness(const std::string& opacityPattern,
                                   const std::string& roughnessPattern,
                                   bool& outThinWalled,
                                   bool& outBacklitTranslucent) {
    if (opacityPattern.empty() || roughnessPattern.empty() ||
        !endsWithIgnoreCase(opacityPattern, ".dds") ||
        !endsWithIgnoreCase(roughnessPattern, ".dds")) {
        return false;
    }

    struct Bc4CacheEntry {
        bool valid = false;
        bool thinWalled = false;
        bool backlitTranslucent = false;
    };
    const std::string cacheKey = opacityPattern + "|" + roughnessPattern;
    static std::mutex s_bc4CacheMutex;
    static std::unordered_map<std::string, Bc4CacheEntry> s_bc4Cache;
    {
        std::scoped_lock lock(s_bc4CacheMutex);
        if (auto it = s_bc4Cache.find(cacheKey); it != s_bc4Cache.end()) {
            if (!it->second.valid) {
                return false;
            }
            outThinWalled = it->second.thinWalled;
            outBacklitTranslucent = it->second.backlitTranslucent;
            return true;
        }
    }

    auto resolveDdsTiles = [](const std::string& pat) -> std::map<uint32_t, std::filesystem::path> {
        std::map<uint32_t, std::filesystem::path> tiles;
        const std::string low = toLowerAscii(pat);
        if (low.find("<udim>") == std::string::npos) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(pat, ec) && !ec) {
                tiles.emplace(1001u, std::filesystem::path(pat));
            }
            return tiles;
        }
        const std::filesystem::path fullP(pat);
        const std::filesystem::path parent = fullP.parent_path();
        const std::string fnamePat = fullP.filename().string();
        const size_t tokPos = toLowerAscii(fnamePat).find("<udim>");
        if (tokPos == std::string::npos || parent.empty()) {
            return tiles;
        }
        const std::string prefix = fnamePat.substr(0, tokPos);
        const std::string suffix = fnamePat.substr(tokPos + 6);
        std::error_code ec;
        if (!std::filesystem::is_directory(parent, ec) || ec) {
            return tiles;
        }
        for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
            if (ec || !entry.is_regular_file()) {
                continue;
            }
            const std::string fn = entry.path().filename().string();
            if (fn.size() != prefix.size() + 4u + suffix.size()) {
                continue;
            }
            if (fn.compare(0, prefix.size(), prefix) != 0 ||
                fn.compare(prefix.size() + 4u, suffix.size(), suffix) != 0) {
                continue;
            }
            const std::string digits = fn.substr(prefix.size(), 4u);
            if (!std::isdigit(static_cast<unsigned char>(digits[0])) ||
                !std::isdigit(static_cast<unsigned char>(digits[1])) ||
                !std::isdigit(static_cast<unsigned char>(digits[2])) ||
                !std::isdigit(static_cast<unsigned char>(digits[3]))) {
                continue;
            }
            const uint32_t tid = static_cast<uint32_t>(std::stoul(digits));
            if (tid >= 1001u && tid <= 1999u) {
                tiles.emplace(tid, entry.path());
            }
        }
        return tiles;
    };

    auto readBc4Interior = [](const std::filesystem::path& p, std::vector<float>& outVals) -> bool {
        outVals.clear();
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs.is_open()) {
            return false;
        }
        uint8_t hdr[148]{};
        ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
        if (ifs.gcount() < 148 || std::memcmp(hdr, "DDS ", 4) != 0 || std::memcmp(hdr + 84, "DX10", 4) != 0) {
            return false;
        }
        uint32_t h = 0, w = 0, dxgi = 0;
        std::memcpy(&h, hdr + 12, sizeof(uint32_t));
        std::memcpy(&w, hdr + 16, sizeof(uint32_t));
        std::memcpy(&dxgi, hdr + 128, sizeof(uint32_t));
        if (dxgi != 80u || w == 0u || h == 0u) {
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
        outVals.reserve(static_cast<size_t>(kGrid * kGrid));
        for (uint64_t gy = 0; gy < kGrid; ++gy) {
            const uint64_t by = std::min(bh - 1u, ((2u * gy + 1u) * bh) / (2u * kGrid));
            for (uint64_t gx = 0; gx < kGrid; ++gx) {
                const uint64_t bx = std::min(bw - 1u, ((2u * gx + 1u) * bw) / (2u * kGrid));
                const uint64_t bi = by * bw + bx;
                const uint8_t r0 = mip0[static_cast<size_t>(bi * 8u)];
                const uint8_t r1 = mip0[static_cast<size_t>(bi * 8u + 1u)];
                if (std::abs(static_cast<int>(r0) - static_cast<int>(r1)) > 24) {
                    outVals.push_back(-1.0f);
                } else {
                    outVals.push_back(0.5f * static_cast<float>(static_cast<int>(r0) + static_cast<int>(r1)) / 255.0f);
                }
            }
        }
        return !outVals.empty();
    };

    const auto opTiles = resolveDdsTiles(opacityPattern);
    const auto rgTiles = resolveDdsTiles(roughnessPattern);
    size_t clearCount = 0u;
    size_t backlitCount = 0u;
    size_t pairs = 0u;
    std::vector<float> opVals;
    std::vector<float> rgVals;
    for (const auto& [tid, opPath] : opTiles) {
        if (pairs >= 32u) {
            break;
        }
        auto it = rgTiles.find(tid);
        if (it == rgTiles.end()) {
            continue;
        }
        if (!readBc4Interior(opPath, opVals) || !readBc4Interior(it->second, rgVals)) {
            continue;
        }
        ++pairs;
        const size_t n = std::min(opVals.size(), rgVals.size());
        for (size_t i = 0; i < n; ++i) {
            const float o = opVals[i];
            const float r = rgVals[i];
            if (o < 0.0f || r < 0.0f || (o <= 0.004f && r <= 0.004f)) {
                continue;
            }
            if (o < 0.45f && r < 0.25f) {
                ++clearCount;
            } else if (o >= 0.50f && o <= 0.985f && r >= 0.30f) {
                ++backlitCount;
            }
        }
    }

    Bc4CacheEntry entry{};
    if (pairs > 0u && (clearCount > 0u || backlitCount > 0u)) {
        entry.valid = true;
        if (backlitCount >= 32u && backlitCount >= 3u * clearCount) {
            entry.backlitTranslucent = true;
            entry.thinWalled = true;
        } else if (clearCount > 0u) {
            entry.backlitTranslucent = false;
            entry.thinWalled = false;
        } else {
            entry.backlitTranslucent = (backlitCount > 0u);
            entry.thinWalled = entry.backlitTranslucent;
        }
    }

    {
        constexpr size_t kMaxBc4CacheEntries = 2048u;
        std::scoped_lock lock(s_bc4CacheMutex);
        if (s_bc4Cache.size() >= kMaxBc4CacheEntries) {
            s_bc4Cache.clear();
        }
        s_bc4Cache.emplace(cacheKey, entry);
    }
    if (!entry.valid) {
        return false;
    }
    outThinWalled = entry.thinWalled;
    outBacklitTranslucent = entry.backlitTranslucent;
    return true;
}

std::string getShaderIdString(const pxr::UsdShadeShader& shader) {
    if (!shader) {
        return {};
    }
    pxr::TfToken id;
    if (shader.GetShaderId(&id) && !id.IsEmpty()) {
        return id.GetString();
    }
    if (shader.GetIdAttr().Get(&id) && !id.IsEmpty()) {
        return id.GetString();
    }
    return {};
}

bool isOpenPBRShaderId(const std::string& shaderId) {
    return shaderId == "ND_open_pbr_surface_surfaceshader" ||
           shaderId == "open_pbr_surface" ||
           shaderId.rfind("ND_open_pbr", 0) == 0;
}

bool isStandardSurfaceShaderId(const std::string& shaderId) {
    return shaderId == "ND_standard_surface_surfaceshader" ||
           shaderId == "standard_surface" ||
           shaderId.rfind("ND_standard_surface", 0) == 0;
}

bool isImageShaderId(const std::string& shaderId) {
    return shaderId == "UsdUVTexture" ||
           shaderId.rfind("ND_image_", 0) == 0 ||
           shaderId.rfind("ND_tiledimage_", 0) == 0 ||
           shaderId == "image" ||
           shaderId == "tiledimage";
}

bool isPrimvarReaderShaderId(const std::string& shaderId) {
    return shaderId.rfind("UsdPrimvarReader_", 0) == 0 ||
           shaderId == "UsdPrimvarReader" ||
           shaderId.rfind("ND_geompropvalue_", 0) == 0 ||
           shaderId == "geompropvalue";
}

UsdTextureChannel parseOutputChannelToken(const std::string& outputBaseName,
                                          UsdTextureChannel fallback = UsdTextureChannel::RGB) {
    const std::string lower = toLowerAscii(outputBaseName);
    if (lower == "r" || lower == "x" || lower == "outx" || lower == "outr") {
        return UsdTextureChannel::R;
    }
    if (lower == "g" || lower == "y" || lower == "outy" || lower == "outg") {
        return UsdTextureChannel::G;
    }
    if (lower == "b" || lower == "z" || lower == "outz" || lower == "outb") {
        return UsdTextureChannel::B;
    }
    if (lower == "a" || lower == "w" || lower == "outw" || lower == "outa") {
        return UsdTextureChannel::A;
    }
    if (lower == "rgba") {
        return UsdTextureChannel::RGBA;
    }
    if (lower == "rgb") {
        return UsdTextureChannel::RGB;
    }
    return fallback;
}

void classifyTextureMetadata(UsdTextureInfo& info, bool isColorSlot) {
    info.isUdim = containsUdimToken(info.path);
    info.isExr = endsWithIgnoreCase(info.path, ".exr");
    const bool isHdr = info.isExr || endsWithIgnoreCase(info.path, ".hdr");

    const std::string cs = toLowerAscii(info.sourceColorSpace);

    if (!isColorSlot) {
        // Non-color data maps (roughness, metallic, normal, opacity, occlusion, transmission)
        info.isAcesCgCandidate = false;
        info.colorSpace = UsdTextureColorSpace::Raw;
        return;
    }

    // Color-semantic maps (baseColor, emission, specularColor, transmissionColor)
    if (cs == "acescg" || cs == "lin_ap1" || cs == "aces_cg") {
        info.colorSpace = UsdTextureColorSpace::ACEScg;
        info.isAcesCgCandidate = true;
        return;
    }

    if (isHdr) {
        if (cs == "raw" || cs == "linear") {
            info.colorSpace = UsdTextureColorSpace::Raw;
            info.isAcesCgCandidate = false;
            return;
        }
        if (cs == "srgb" || cs == "srgb_texture") {
            info.colorSpace = UsdTextureColorSpace::SRGB;
            info.isAcesCgCandidate = false;
            return;
        }
        info.colorSpace = UsdTextureColorSpace::LinearHDR;
        const bool explicitlyNonAces =
            (cs == "lin_rec709" || cs == "lin_srgb" || cs == "rec709" ||
             cs == "lin_rec709_scene" || cs == "none");
        info.isAcesCgCandidate = info.isExr && !explicitlyNonAces;
        return;
    }

    if (cs == "raw" || cs == "linear" || cs == "lin_rec709" || cs == "lin_srgb" || cs == "rec709") {
        info.colorSpace = UsdTextureColorSpace::Raw;
    } else {
        // Default 8-bit LDR color maps (e.g. .jpg/.png with unset or "auto" sourceColorSpace) to sRGB
        info.colorSpace = UsdTextureColorSpace::SRGB;
    }
    info.isAcesCgCandidate = false;
}

std::string findUvPrimvarFromInput(const pxr::UsdShadeInput& input,
                                   pxr::UsdTimeCode timeCode,
                                   std::unordered_set<std::string>& visited,
                                   int depth = 0) {
    if (!input || !input.HasConnectedSource() || depth > 8) {
        return {};
    }

    const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
    for (const pxr::UsdAttribute& attr : attrs) {
        if (!attr.IsValid()) {
            continue;
        }
        const pxr::UsdPrim srcPrim = attr.GetPrim();
        if (!srcPrim.IsValid()) {
            continue;
        }
        const std::string primKey = srcPrim.GetPath().GetString();
        if (!visited.insert(primKey).second) {
            continue;
        }

        const pxr::UsdShadeShader srcShader(srcPrim);
        if (!srcShader) {
            continue;
        }

        const std::string shaderId = getShaderIdString(srcShader);
        if (isPrimvarReaderShaderId(shaderId)) {
            std::string varname;
            if (readStringOrTokenInput(srcShader.GetInput(pxr::TfToken("varname")), timeCode, varname) ||
                readStringOrTokenInput(srcShader.GetInput(pxr::TfToken("geomprop")), timeCode, varname)) {
                return stripPrimvarsPrefix(varname);
            }
        }

        // Traverse through UsdTransform2d / place2d / passthrough UV modifiers
        for (const char* passInputName : {"in", "in1", "input", "st", "texcoord"}) {
            if (const pxr::UsdShadeInput passInput = srcShader.GetInput(pxr::TfToken(passInputName))) {
                if (passInput.HasConnectedSource()) {
                    const std::string nested = findUvPrimvarFromInput(passInput, timeCode, visited, depth + 1);
                    if (!nested.empty()) {
                        return nested;
                    }
                }
            }
        }
    }

    return {};
}

std::string findTextureUvPrimvarName(const pxr::UsdShadeShader& texShader,
                                     pxr::UsdTimeCode timeCode) {
    if (!texShader) {
        return {};
    }
    for (const char* stInputName : {"st", "texcoord"}) {
        const pxr::UsdShadeInput stInput = texShader.GetInput(pxr::TfToken(stInputName));
        if (stInput && stInput.HasConnectedSource()) {
            std::unordered_set<std::string> visited;
            const std::string uvName = findUvPrimvarFromInput(stInput, timeCode, visited, 0);
            if (!uvName.empty()) {
                return uvName;
            }
        }
    }
    return {};
}

bool readFileAssetFromImageShader(const pxr::UsdShadeShader& imgShader,
                                  pxr::UsdTimeCode timeCode,
                                  std::string& outResolvedPath,
                                  std::string& outAttrColorSpace) {
    const pxr::UsdShadeInput fileInput = imgShader.GetInput(pxr::TfToken("file"));
    if (!fileInput || !fileInput.GetAttr().IsValid()) {
        return false;
    }

    if (fileInput.HasConnectedSource()) {
        const pxr::UsdShadeAttributeVector producing = fileInput.GetValueProducingAttributes();
        for (const pxr::UsdAttribute& prodAttr : producing) {
            pxr::SdfAssetPath assetPath;
            if (prodAttr.IsValid() && prodAttr.Get(&assetPath, timeCode)) {
                outResolvedPath = resolveAssetPath(assetPath, prodAttr, timeCode);
                const pxr::TfToken csTok = prodAttr.GetColorSpace();
                if (!csTok.IsEmpty()) {
                    outAttrColorSpace = csTok.GetString();
                }
                if (!outResolvedPath.empty()) {
                    return true;
                }
            }
        }
    }

    pxr::SdfAssetPath assetPath;
    if (fileInput.Get(&assetPath, timeCode)) {
        outResolvedPath = resolveAssetPath(assetPath, fileInput.GetAttr(), timeCode);
        const pxr::TfToken csTok = fileInput.GetAttr().GetColorSpace();
        if (!csTok.IsEmpty()) {
            outAttrColorSpace = csTok.GetString();
        }
        return !outResolvedPath.empty();
    }

    return false;
}

// Recursively search upstream connected shaders for a texture asset and its metadata
bool findUpstreamTextureInfo(const pxr::UsdShadeInput& input,
                             pxr::UsdTimeCode timeCode,
                             bool isColorSlot,
                             UsdTextureInfo& outInfo,
                             std::unordered_set<std::string>& visited,
                             UsdTextureChannel inheritedChannel = UsdTextureChannel::RGB,
                             bool hasInheritedChannel = false,
                             int depth = 0) {
    if (!input || !input.HasConnectedSource() || depth > 8) {
        return false;
    }

    // Use OpenUSD's GetValueProducingAttributes which traverses NodeGraph boundaries
    const pxr::UsdShadeAttributeVector attrs = input.GetValueProducingAttributes();
    for (const pxr::UsdAttribute& attr : attrs) {
        if (!attr.IsValid()) {
            continue;
        }
        const pxr::UsdPrim srcPrim = attr.GetPrim();
        if (!srcPrim.IsValid()) {
            continue;
        }
        const std::string primKey = srcPrim.GetPath().GetString();
        if (!visited.insert(primKey).second) {
            continue;
        }

        const pxr::UsdShadeShader srcShader(srcPrim);
        if (!srcShader) {
            continue;
        }

        const std::string outputBaseName = attr.GetBaseName().GetString();
        UsdTextureChannel curChannel = inheritedChannel;
        bool curHasChannel = hasInheritedChannel;
        if (!curHasChannel) {
            const UsdTextureChannel parsed = parseOutputChannelToken(outputBaseName, UsdTextureChannel::RGB);
            const std::string lowerOut = toLowerAscii(outputBaseName);
            if (lowerOut == "r" || lowerOut == "g" || lowerOut == "b" || lowerOut == "a" ||
                lowerOut == "rgb" || lowerOut == "rgba" ||
                lowerOut == "outx" || lowerOut == "outy" || lowerOut == "outz" || lowerOut == "outw" ||
                lowerOut == "outr" || lowerOut == "outg" || lowerOut == "outb" || lowerOut == "outa") {
                curChannel = parsed;
                curHasChannel = true;
            }
        }

        const std::string shaderId = getShaderIdString(srcShader);
        if (isImageShaderId(shaderId)) {
            std::string resolvedPath;
            std::string attrColorSpace;
            if (readFileAssetFromImageShader(srcShader, timeCode, resolvedPath, attrColorSpace)) {
                outInfo = UsdTextureInfo{};
                outInfo.path = std::move(resolvedPath);
                outInfo.channel = curChannel;

                std::string srcCS;
                if (readStringOrTokenInput(srcShader.GetInput(pxr::TfToken("sourceColorSpace")), timeCode, srcCS)) {
                    outInfo.sourceColorSpace = std::move(srcCS);
                } else if (!attrColorSpace.empty()) {
                    outInfo.sourceColorSpace = std::move(attrColorSpace);
                }

                // Extract UsdUVTexture inputs:scale (default 1,1,1,1) and inputs:bias (default 0,0,0,0)
                glm::vec4 texScale(1.0f, 1.0f, 1.0f, 1.0f);
                if (readVec4Input(srcShader, "scale", timeCode, 1.0f, texScale)) {
                    outInfo.scale = texScale;
                }
                glm::vec4 texBias(0.0f, 0.0f, 0.0f, 0.0f);
                if (readVec4Input(srcShader, "bias", timeCode, 0.0f, texBias)) {
                    outInfo.bias = texBias;
                }

                outInfo.uvPrimvarName = findTextureUvPrimvarName(srcShader, timeCode);
                classifyTextureMetadata(outInfo, isColorSlot);
                return true;
            }
        }

        // Handle MaterialX ND_extract_* index channel selector if present
        if (!curHasChannel && shaderId.rfind("ND_extract_", 0) == 0) {
            int idx = -1;
            const pxr::UsdShadeInput idxInput = srcShader.GetInput(pxr::TfToken("index"));
            if (idxInput && idxInput.Get(&idx, timeCode)) {
                if (idx == 0) { curChannel = UsdTextureChannel::R; curHasChannel = true; }
                else if (idx == 1) { curChannel = UsdTextureChannel::G; curHasChannel = true; }
                else if (idx == 2) { curChannel = UsdTextureChannel::B; curHasChannel = true; }
                else if (idx == 3) { curChannel = UsdTextureChannel::A; curHasChannel = true; }
            }
        }

        // Look through single-step pass-through nodes (e.g., ND_normalmap, ND_separate3, ND_extract, ND_convert, ND_multiply, ND_mix)
        for (const char* passInputName : {"in", "in1", "in2", "input", "color", "fg", "bg"}) {
            if (const pxr::UsdShadeInput passInput = srcShader.GetInput(pxr::TfToken(passInputName))) {
                if (passInput.HasConnectedSource()) {
                    if (findUpstreamTextureInfo(passInput, timeCode, isColorSlot, outInfo,
                                                visited, curChannel, curHasChannel, depth + 1)) {
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

// Check if a Material prim has an actual external .mtlx layer, SdfReference, or SdfPayload in its prim stack
bool detectExternalMtlxReference(const pxr::UsdPrim& prim,
                                 std::string& outFilePath,
                                 std::string& outMaterialName) {
    if (!prim.IsValid()) {
        return false;
    }

    const pxr::SdfPrimSpecHandleVector primStack = prim.GetPrimStack();
    for (const pxr::SdfPrimSpecHandle& spec : primStack) {
        if (!spec) {
            continue;
        }

        const pxr::SdfLayerHandle layer = spec->GetLayer();
        if (layer) {
            const std::string realPath = layer->GetRealPath();
            if (!realPath.empty() && endsWithIgnoreCase(realPath, ".mtlx")) {
                outFilePath = normalizePathString(realPath);
                if (outMaterialName.empty()) {
                    outMaterialName = spec->GetName();
                }
                return true;
            }
        }

        if (spec->HasReferences()) {
            std::vector<pxr::SdfReference> refs;
            spec->GetReferenceList().ApplyEditsToList(&refs);
            for (const pxr::SdfReference& ref : refs) {
                const std::string& asset = ref.GetAssetPath();
                if (!asset.empty() && endsWithIgnoreCase(asset, ".mtlx")) {
                    if (layer) {
                        const std::string anchored = anchorRelativePathToLayer(layer, asset);
                        outFilePath = !anchored.empty() ? anchored : asset;
                    } else {
                        outFilePath = asset;
                    }
                    if (!ref.GetPrimPath().IsEmpty()) {
                        outMaterialName = ref.GetPrimPath().GetName();
                    }
                    return true;
                }
            }
        }

        if (spec->HasPayloads()) {
            std::vector<pxr::SdfPayload> payloads;
            spec->GetPayloadList().ApplyEditsToList(&payloads);
            for (const pxr::SdfPayload& payload : payloads) {
                const std::string& asset = payload.GetAssetPath();
                if (!asset.empty() && endsWithIgnoreCase(asset, ".mtlx")) {
                    if (layer) {
                        const std::string anchored = anchorRelativePathToLayer(layer, asset);
                        outFilePath = !anchored.empty() ? anchored : asset;
                    } else {
                        outFilePath = asset;
                    }
                    if (!payload.GetPrimPath().IsEmpty()) {
                        outMaterialName = payload.GetPrimPath().GetName();
                    }
                    return true;
                }
            }
        }
    }

    return false;
}

bool hasExtractableSurfaceShader(const pxr::UsdShadeMaterial& material) {
    if (!material || !material.GetPrim().IsValid()) {
        return false;
    }
    const pxr::UsdShadeShader mtlxShader =
        material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::TfToken("mtlx")});
    if (mtlxShader) {
        return true;
    }
    const pxr::UsdShadeShader universalShader =
        material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::UsdShadeTokens->universalRenderContext});
    if (universalShader) {
        return true;
    }
    const pxr::UsdPrim matPrim = material.GetPrim();
    if (matPrim.GetAttribute(pxr::TfToken("mtlx:sourceDocument")).IsValid()) {
        return true;
    }
    std::string dummyPath;
    std::string dummyName;
    return detectExternalMtlxReference(matPrim, dummyPath, dummyName);
}

void inspectConnectedInputs(const pxr::UsdShadeShader& shader,
                            pxr::UsdTimeCode timeCode,
                            UsdMaterialData& data) {
    if (!shader) {
        return;
    }

    for (const pxr::UsdShadeInput& input : shader.GetInputs()) {
        if (!input || !input.HasConnectedSource()) {
            continue;
        }

        const std::string baseName = input.GetBaseName().GetString();
        if (!data.isInputConnected(baseName)) {
            data.connectedInputs.push_back(baseName);
        }

        // Check if connected directly to a NodeGraph or procedural shader
        pxr::UsdShadeConnectableAPI source;
        pxr::TfToken sourceName;
        pxr::UsdShadeAttributeType sourceType;
        if (input.GetConnectedSource(&source, &sourceName, &sourceType)) {
            const pxr::UsdPrim sourcePrim = source.GetPrim();
            if (sourcePrim.IsValid()) {
                if (sourcePrim.IsA<pxr::UsdShadeNodeGraph>() &&
                    !sourcePrim.IsA<pxr::UsdShadeMaterial>()) {
                    data.hasProceduralGraph = true;
                    if (data.nodeGraphPrimPath.empty()) {
                        data.nodeGraphPrimPath = sourcePrim.GetPath().GetString();
                    }
                } else if (const pxr::UsdShadeShader srcShader(sourcePrim); srcShader) {
                    const std::string srcId = getShaderIdString(srcShader);
                    if (!isImageShaderId(srcId)) {
                        data.hasProceduralGraph = true;
                    }
                }
            }
        }

        const bool isColorSlot =
            (baseName == "base_color" || baseName == "diffuseColor" ||
             baseName == "emission_color" || baseName == "emissiveColor" ||
             baseName == "transmission_color" ||
             baseName == "specular_color" || baseName == "specularColor");

        std::unordered_set<std::string> visited;
        UsdTextureInfo texInfo;
        if (findUpstreamTextureInfo(input, timeCode, isColorSlot, texInfo, visited)) {
            if (baseName == "base_color" || baseName == "diffuseColor") {
                data.baseColorTexture = texInfo.path;
                data.baseColorTextureInfo = texInfo;
                if (!texInfo.uvPrimvarName.empty()) {
                    // Base color texture's UV primvar has top priority
                    data.uvPrimvarName = texInfo.uvPrimvarName;
                }
            } else if (baseName == "base_metalness" || baseName == "metallic" || baseName == "metalness") {
                data.metallicTexture = texInfo.path;
                data.metallicTextureInfo = texInfo;
            } else if (baseName == "specular_roughness" || baseName == "roughness") {
                data.roughnessTexture = texInfo.path;
                data.roughnessTextureInfo = texInfo;
            } else if (baseName == "geometry_normal" || baseName == "normal") {
                data.normalTexture = texInfo.path;
                data.normalTextureInfo = texInfo;
            } else if (baseName == "emission_color" || baseName == "emissiveColor") {
                data.emissionTexture = texInfo.path;
                data.emissionTextureInfo = texInfo;
            } else if (baseName == "coat_roughness" || baseName == "clearcoatRoughness") {
                data.coatRoughnessTexture = texInfo.path;
                data.coatRoughnessTextureInfo = texInfo;
            } else if (baseName == "transmission_weight" || baseName == "transmission") {
                data.transmissionTexture = texInfo.path;
                data.transmissionTextureInfo = texInfo;
            } else if (baseName == "transmission_color") {
                data.transmissionColorTexture = texInfo.path;
                data.transmissionColorTextureInfo = texInfo;
            } else if (baseName == "specular_color" || baseName == "specularColor") {
                data.specularColorTexture = texInfo.path;
                data.specularColorTextureInfo = texInfo;
            } else if (baseName == "ior" || baseName == "specular_ior" || baseName == "specular_IOR") {
                data.iorTexture = texInfo.path;
                data.iorTextureInfo = texInfo;
            } else if (baseName == "geometry_opacity" || baseName == "opacity") {
                data.opacityTexture = texInfo.path;
                data.opacityTextureInfo = texInfo;
            } else if (baseName == "occlusion") {
                data.occlusionTexture = texInfo.path;
                data.occlusionTextureInfo = texInfo;
            }

            if (data.uvPrimvarName.empty() && !texInfo.uvPrimvarName.empty()) {
                data.uvPrimvarName = texInfo.uvPrimvarName;
            }
        }
    }
}

void extractOpenPBRInputs(const pxr::UsdShadeShader& shader,
                          pxr::UsdTimeCode timeCode,
                          UsdMaterialData& data) {
    const std::string shaderId = getShaderIdString(shader);
    const bool isStdSurf = isStandardSurfaceShaderId(shaderId);

    // Base lobe
    if (!readFloatInput(shader, "base_weight", timeCode, data.baseWeight) && isStdSurf) {
        readFloatInput(shader, "base", timeCode, data.baseWeight);
    }
    readColor3Input(shader, "base_color", timeCode, data.baseColor);
    if (!readFloatInput(shader, "base_diffuse_roughness", timeCode, data.baseDiffuseRoughness) && isStdSurf) {
        readFloatInput(shader, "diffuse_roughness", timeCode, data.baseDiffuseRoughness);
    }
    if (!readFloatInput(shader, "base_metalness", timeCode, data.baseMetalness) && isStdSurf) {
        readFloatInput(shader, "metalness", timeCode, data.baseMetalness);
    }

    // Specular lobe
    if (!readFloatInput(shader, "specular_weight", timeCode, data.specularWeight) && isStdSurf) {
        readFloatInput(shader, "specular", timeCode, data.specularWeight);
    }
    readColor3Input(shader, "specular_color", timeCode, data.specularColor);
    readFloatInput(shader, "specular_roughness", timeCode, data.specularRoughness);
    if (!readFloatInput(shader, "specular_ior", timeCode, data.specularIOR) && isStdSurf) {
        readFloatInput(shader, "specular_IOR", timeCode, data.specularIOR);
    }
    if (!readFloatInput(shader, "specular_roughness_anisotropy", timeCode, data.specularAnisotropy)) {
        readFloatInput(shader, "specular_anisotropy", timeCode, data.specularAnisotropy);
    }

    // Transmission lobe
    if (!readFloatInput(shader, "transmission_weight", timeCode, data.transmissionWeight) && isStdSurf) {
        readFloatInput(shader, "transmission", timeCode, data.transmissionWeight);
    }
    readColor3Input(shader, "transmission_color", timeCode, data.transmissionColor);
    readFloatInput(shader, "transmission_depth", timeCode, data.transmissionDepth);
    readColor3Input(shader, "transmission_scatter", timeCode, data.transmissionScatter);
    readFloatInput(shader, "transmission_scatter_anisotropy", timeCode, data.transmissionScatterAnisotropy);
    readFloatInput(shader, "transmission_dispersion_scale", timeCode, data.transmissionDispersionScale);
    readFloatInput(shader, "transmission_dispersion_abbe_number", timeCode, data.transmissionDispersionAbbeNumber);

    // Subsurface lobe
    if (!readFloatInput(shader, "subsurface_weight", timeCode, data.subsurfaceWeight) && isStdSurf) {
        readFloatInput(shader, "subsurface", timeCode, data.subsurfaceWeight);
    }
    readColor3Input(shader, "subsurface_color", timeCode, data.subsurfaceColor);
    readFloatInput(shader, "subsurface_radius", timeCode, data.subsurfaceRadius);
    readColor3Input(shader, "subsurface_radius_scale", timeCode, data.subsurfaceRadiusScale);
    readFloatInput(shader, "subsurface_scatter_anisotropy", timeCode, data.subsurfaceScatterAnisotropy);

    // Coat lobe
    if (!readFloatInput(shader, "coat_weight", timeCode, data.coatWeight) && isStdSurf) {
        readFloatInput(shader, "coat", timeCode, data.coatWeight);
    }
    readColor3Input(shader, "coat_color", timeCode, data.coatColor);
    readFloatInput(shader, "coat_roughness", timeCode, data.coatRoughness);
    if (!readFloatInput(shader, "coat_roughness_anisotropy", timeCode, data.coatRoughnessAnisotropy)) {
        readFloatInput(shader, "coat_anisotropy", timeCode, data.coatRoughnessAnisotropy);
    }
    if (!readFloatInput(shader, "coat_ior", timeCode, data.coatIOR) && isStdSurf) {
        readFloatInput(shader, "coat_IOR", timeCode, data.coatIOR);
    }
    readFloatInput(shader, "coat_darkening", timeCode, data.coatDarkening);

    // Fuzz / sheen lobe
    if (!readFloatInput(shader, "fuzz_weight", timeCode, data.fuzzWeight) && isStdSurf) {
        readFloatInput(shader, "sheen", timeCode, data.fuzzWeight);
    }
    if (!readColor3Input(shader, "fuzz_color", timeCode, data.fuzzColor) && isStdSurf) {
        readColor3Input(shader, "sheen_color", timeCode, data.fuzzColor);
    }
    if (!readFloatInput(shader, "fuzz_roughness", timeCode, data.fuzzRoughness) && isStdSurf) {
        readFloatInput(shader, "sheen_roughness", timeCode, data.fuzzRoughness);
    }

    // Thin-film lobe
    readFloatInput(shader, "thin_film_weight", timeCode, data.thinFilmWeight);
    readFloatInput(shader, "thin_film_thickness", timeCode, data.thinFilmThickness);
    readFloatInput(shader, "thin_film_ior", timeCode, data.thinFilmIOR);

    // Emission lobe (always normalized to OpenPBR physical nits: 100 nits = 1.0 linear radiance)
    if (!readFloatInput(shader, "emission_luminance", timeCode, data.emissionLuminance) && isStdSurf) {
        float stdEmission = 0.0f;
        if (readFloatInput(shader, "emission", timeCode, stdEmission)) {
            data.emissionLuminance = stdEmission * 100.0f;
        }
    }
    readColor3Input(shader, "emission_color", timeCode, data.emissionColor);

    // Geometry
    if (!readFloatInput(shader, "geometry_opacity", timeCode, data.geometryOpacity) && isStdSurf) {
        glm::vec3 opCol(1.0f);
        if (readColor3Input(shader, "opacity", timeCode, opCol)) {
            data.geometryOpacity = (opCol.r + opCol.g + opCol.b) / 3.0f;
        } else {
            readFloatInput(shader, "opacity", timeCode, data.geometryOpacity);
        }
    }
    if (!readBoolInput(shader, "geometry_thin_walled", timeCode, data.geometryThinWalled) && isStdSurf) {
        readBoolInput(shader, "thin_walled", timeCode, data.geometryThinWalled);
    }

    inspectConnectedInputs(shader, timeCode, data);

    // When a scalar/color input is driven by a bound image texture, reset the scalar multiplier
    // to neutral 1.0 so the texture is used directly rather than attenuated by a fallback default.
    if (!data.baseColorTexture.empty() && data.isInputConnected("base_color")) {
        data.baseColor = glm::vec3(1.0f);
    }
    if (!data.metallicTexture.empty() &&
        (data.isInputConnected("base_metalness") || data.isInputConnected("metalness"))) {
        data.baseMetalness = 1.0f;
    }
    if (!data.roughnessTexture.empty() && data.isInputConnected("specular_roughness")) {
        data.specularRoughness = 1.0f;
    }
    if (!data.coatRoughnessTexture.empty() && data.isInputConnected("coat_roughness")) {
        data.coatRoughness = 1.0f;
    }
    if (!data.transmissionTexture.empty() &&
        (data.isInputConnected("transmission_weight") || data.isInputConnected("transmission"))) {
        data.transmissionWeight = 1.0f;
    }
    if (!data.transmissionColorTexture.empty() && data.isInputConnected("transmission_color")) {
        data.transmissionColor = glm::vec3(1.0f);
    }
    if (!data.specularColorTexture.empty() && data.isInputConnected("specular_color")) {
        data.specularColor = glm::vec3(1.0f);
    }
    if (!data.emissionTexture.empty() && data.isInputConnected("emission_color")) {
        data.emissionColor = glm::vec3(1.0f);
    }
    if (!data.opacityTexture.empty() &&
        (data.isInputConnected("geometry_opacity") || data.isInputConnected("opacity"))) {
        data.geometryOpacity = 1.0f;
    }

    // OpenPBR separates refractive transmission (transmission_weight) from cutout/presence (geometry_opacity):
    // Classify dielectric glass ONLY from transmissionWeight/transmissionTexture; geometry_opacity < 1 or
    // opacityTexture with transmissionWeight == 0 is alpha-cutout/presence (not solid refractive glass!).
    const bool hasOpenPbrTrans = (data.transmissionWeight > 0.05f) || !data.transmissionTexture.empty();
    const bool hasOpacityPresence = (data.geometryOpacity < 0.999f) || !data.opacityTexture.empty();
    data.isDielectricGlass = hasOpenPbrTrans;
    data.isBacklitTranslucent = false;
    data.isAlphaCutout = (data.opacityThreshold > 0.0f) || (!hasOpenPbrTrans && hasOpacityPresence);

    // Vertex color (primvars:displayColor) modulation:
    // - True when base_color is driven by UsdPrimvarReader("displayColor") / ND_geompropvalue("displayColor")
    // - False when base_color is driven by a texture or procedural MaterialX graph
    // - True for untextured inline OpenPBR (preserves Scene 06 Mat_GoldenFur / Mat_LuminousParticles displayColor)
    bool drivenByDisplayColor = false;
    if (const pxr::UsdShadeInput bcIn = shader.GetInput(pxr::TfToken("base_color"));
        bcIn && bcIn.HasConnectedSource()) {
        std::unordered_set<std::string> visited;
        const std::string pvName = findUvPrimvarFromInput(bcIn, timeCode, visited, 0);
        if (pvName == "displayColor") {
            drivenByDisplayColor = true;
        }
    }
    data.useVertexColor = drivenByDisplayColor ||
                          (data.baseColorTexture.empty() && !data.hasProceduralGraph);
}

void extractUsdPreviewSurfaceFallback(const pxr::UsdShadeShader& shader,
                                      pxr::UsdTimeCode timeCode,
                                      UsdMaterialData& data,
                                      bool onlyUnauthoredConnectedSlots) {
    glm::vec3 diffuseColor(0.18f, 0.18f, 0.18f);
    const bool hasDiffuse = readColor3Input(shader, "diffuseColor", timeCode, diffuseColor);

    float metallic = 0.0f;
    const bool hasMetallic = readFloatInput(shader, "metallic", timeCode, metallic);

    float roughness = 0.5f;
    const bool hasRoughness = readFloatInput(shader, "roughness", timeCode, roughness);

    float ior = 1.5f;
    const bool hasIOR = readFloatInput(shader, "ior", timeCode, ior);

    float clearcoat = 0.0f;
    const bool hasClearcoat = readFloatInput(shader, "clearcoat", timeCode, clearcoat);

    float clearcoatRoughness = 0.01f;
    const bool hasClearcoatRough = readFloatInput(shader, "clearcoatRoughness", timeCode, clearcoatRoughness);

    float opacity = 1.0f;
    const bool hasOpacity = readFloatInput(shader, "opacity", timeCode, opacity);

    float opacityThreshold = 0.0f;
    const bool hasOpacityThresh = readFloatInput(shader, "opacityThreshold", timeCode, opacityThreshold);

    glm::vec3 emissiveColor(0.0f, 0.0f, 0.0f);
    const bool hasEmissive = readColor3Input(shader, "emissiveColor", timeCode, emissiveColor);

    bool useSpecularWorkflow = false;
    readBoolInput(shader, "useSpecularWorkflow", timeCode, useSpecularWorkflow);

    glm::vec3 previewSpecColor(0.0f, 0.0f, 0.0f); // UsdPreviewSurface spec default (0,0,0)
    const bool hasSpecColor = readColor3Input(shader, "specularColor", timeCode, previewSpecColor);

    if (onlyUnauthoredConnectedSlots) {
        // Fill preview fallback ONLY for inputs that are graph-driven on the OpenPBR shader
        // and NOT already backed by an extracted texture (never clobber neutral 1.0 multipliers!).
        if (hasDiffuse && data.baseColorTexture.empty() && data.isInputConnected("base_color")) {
            data.baseColor = diffuseColor;
        }
        if (hasMetallic && data.metallicTexture.empty() && data.isInputConnected("base_metalness")) {
            data.baseMetalness = metallic;
        }
        if (hasRoughness && data.roughnessTexture.empty() && data.isInputConnected("specular_roughness")) {
            data.specularRoughness = roughness;
        }
        return;
    }

    // Full UsdPreviewSurface -> OpenPBR v1.1.2 mapping
    data.baseWeight = 1.0f;
    data.baseColor = hasDiffuse ? diffuseColor : glm::vec3(0.18f, 0.18f, 0.18f);
    data.baseDiffuseRoughness = 0.0f;
    data.specularRoughness = hasRoughness ? std::clamp(roughness, 0.0f, 1.0f) : 0.5f;
    data.specularIOR = hasIOR ? std::max(ior, 1.0f) : 1.5f;

    if (!useSpecularWorkflow) {
        data.baseMetalness = hasMetallic ? std::clamp(metallic, 0.0f, 1.0f) : 0.0f;
        data.specularWeight = 1.0f;
        data.specularColor = glm::vec3(1.0f, 1.0f, 1.0f);
    } else {
        // Specular workflow: dielectric F0 <= 0.16 -> derived IOR + normalized tint;
        // high-F0 (> 0.16) -> smooth metallic conductor blend.
        const glm::vec3 specClamped = hasSpecColor
                                          ? glm::clamp(previewSpecColor, glm::vec3(0.0f), glm::vec3(1.0f))
                                          : glm::vec3(0.0f);
        const float maxSpec = std::max({specClamped.r, specClamped.g, specClamped.b});
        if (maxSpec <= 1e-5f) {
            data.baseMetalness = 0.0f;
            data.specularWeight = 0.0f;
            data.specularColor = glm::vec3(1.0f);
        } else if (maxSpec <= 0.16f) {
            const float sqrtF0 = std::sqrt(maxSpec);
            const float derivedIOR = (1.0f + sqrtF0) / std::max(1.0f - sqrtF0, 1e-3f);
            data.baseMetalness = 0.0f;
            data.specularWeight = 1.0f;
            data.specularIOR = std::clamp(derivedIOR, 1.0f, 3.0f);
            data.specularColor = specClamped / maxSpec;
        } else {
            const float metalBlend = std::clamp((maxSpec - 0.16f) / (0.45f - 0.16f), 0.0f, 1.0f);
            const float dielectricF0 = std::min(maxSpec, 0.16f);
            const float sqrtF0 = std::sqrt(dielectricF0);
            const float derivedIOR = (1.0f + sqrtF0) / std::max(1.0f - sqrtF0, 1e-3f);
            data.baseMetalness = metalBlend;
            data.baseColor = glm::mix(data.baseColor, specClamped, metalBlend);
            data.specularWeight = 1.0f;
            data.specularIOR = std::clamp(glm::mix(derivedIOR, 1.5f, metalBlend), 1.0f, 3.0f);
            data.specularColor = glm::mix(specClamped / maxSpec, glm::vec3(1.0f), metalBlend);
        }
    }

    data.coatWeight = hasClearcoat ? std::clamp(clearcoat, 0.0f, 1.0f) : 0.0f;
    data.coatRoughness = hasClearcoatRough ? std::clamp(clearcoatRoughness, 0.0f, 1.0f) : 0.01f;
    data.coatIOR = std::max(data.specularIOR, 1.0f);

    data.geometryOpacity = hasOpacity ? std::clamp(opacity, 0.0f, 1.0f) : 1.0f;
    data.opacityThreshold = hasOpacityThresh ? std::clamp(opacityThreshold, 0.0f, 1.0f) : 0.0f;

    // Normalize UsdPreviewSurface linear scene radiance into OpenPBR nits (* 100.0f) consistently
    if (hasEmissive) {
        const glm::vec3 emPos = glm::max(emissiveColor, glm::vec3(0.0f));
        const float maxComp = std::max({emPos.r, emPos.g, emPos.b});
        if (maxComp > 0.0f) {
            data.emissionColor = emPos / maxComp;
            data.emissionLuminance = maxComp * 100.0f;
        } else {
            data.emissionColor = glm::vec3(0.0f);
            data.emissionLuminance = 0.0f;
        }
    }

    inspectConnectedInputs(shader, timeCode, data);

    // Connected UsdUVTexture channels replace the fallback defaults in UsdPreviewSurface;
    // keep scalar multipliers at 1.0 so shaders sample the texture unattenuated.
    if (!data.baseColorTexture.empty() && data.isInputConnected("diffuseColor")) {
        data.baseColor = glm::vec3(1.0f);
    }
    if (!data.metallicTexture.empty() && data.isInputConnected("metallic")) {
        data.baseMetalness = 1.0f;
    }
    if (!data.roughnessTexture.empty() && data.isInputConnected("roughness")) {
        data.specularRoughness = 1.0f;
    }
    if (!data.coatRoughnessTexture.empty() && data.isInputConnected("clearcoatRoughness")) {
        data.coatRoughness = 1.0f;
    }
    if (!data.specularColorTexture.empty() && data.isInputConnected("specularColor")) {
        data.specularWeight = 1.0f;
        data.specularColor = glm::vec3(1.0f);
    }
    if (!data.opacityTexture.empty() && data.isInputConnected("opacity")) {
        data.geometryOpacity = 1.0f;
    }
    if (!data.emissionTexture.empty() && data.isInputConnected("emissiveColor")) {
        data.emissionColor = glm::vec3(1.0f);
        data.emissionLuminance = 100.0f;
    }

    // Classify UsdPreviewSurface opacity into:
    //  1. Binary alpha cutout (`opacityThreshold > 0`)
    //  2. Matte/satin thin-walled backlit translucent panels (e.g. corrugated fiberglass skylights:
    //     opacity in [0.50, 0.98], roughness >= 0.30, dielectric) -> `isBacklitTranslucent = true, geometryThinWalled = true`
    //  3. Smooth closed solid refractive glass (roughness < 0.25, e.g. double-walled chemistry flasks/beakers)
    //     -> `isDielectricGlass = true, geometryThinWalled = false` (enables Snell refraction + rim caustics!)
    data.isBacklitTranslucent = false;
    if (data.opacityThreshold > 0.0f) {
        data.isAlphaCutout = true;
        data.isDielectricGlass = false;
        data.geometryThinWalled = false;
    } else {
        data.isAlphaCutout = false;
        const bool hasOpacityTrans = (data.geometryOpacity < 0.999f) || !data.opacityTexture.empty();
        const bool isDielectric = (data.specularIOR > 1.05f) &&
                                  (!data.metallicTexture.empty() || data.baseMetalness < 0.2f);
        if (hasOpacityTrans && isDielectric) {
            data.isDielectricGlass = true;
            if (data.opacityTexture.empty()) {
                data.transmissionWeight = std::clamp(1.0f - data.geometryOpacity, 0.0f, 1.0f);
                data.transmissionColor = glm::mix(
                    glm::vec3(1.0f),
                    glm::clamp(data.baseColor, glm::vec3(0.0f), glm::vec3(1.0f)),
                    0.35f);
                const bool isMatteTranslucent =
                    (data.geometryOpacity >= 0.50f && data.geometryOpacity <= 0.98f &&
                     data.specularRoughness >= 0.30f && data.baseMetalness < 0.2f);
                if (isMatteTranslucent) {
                    data.isBacklitTranslucent = true;
                    data.geometryThinWalled = true;
                } else {
                    // Keep solid refractive glass (thinWalled = false) when smooth (roughness < 0.25)
                    data.geometryThinWalled = (data.specularRoughness >= 0.25f);
                }
            } else {
                data.transmissionWeight = 0.0f;
                data.transmissionColor = glm::vec3(1.0f);
                // Do NOT blindly force geometryThinWalled = true on solid textured glass meshes!
                data.geometryThinWalled = false;
                if (data.roughnessTexture.empty()) {
                    if (data.specularRoughness >= 0.30f) {
                        data.isBacklitTranslucent = true;
                        data.geometryThinWalled = true;
                    } else if (data.specularRoughness >= 0.25f) {
                        data.geometryThinWalled = true;
                    }
                } else {
                    bool thinWalled = false;
                    bool backlitTranslucent = false;
                    if (inspectBc4DdsOpacityRoughness(
                            data.opacityTexture, data.roughnessTexture, thinWalled, backlitTranslucent)) {
                        data.geometryThinWalled = thinWalled;
                        data.isBacklitTranslucent = backlitTranslucent;
                    }
                }
            }
        } else {
            data.isDielectricGlass = false;
            data.geometryThinWalled = false;
        }
    }

    // Per OpenUSD UsdPreviewSurface specification, primvars:displayColor only modulates diffuseColor
    // when explicitly connected via UsdPrimvarReader("displayColor") (or on unauthored fallback materials).
    // Never multiply textured UsdPreviewSurface materials by Houdini groom-debug displayColor!
    bool drivenByDisplayColor = false;
    if (const pxr::UsdShadeInput dcIn = shader.GetInput(pxr::TfToken("diffuseColor"));
        dcIn && dcIn.HasConnectedSource()) {
        std::unordered_set<std::string> visited;
        const std::string pvName = findUvPrimvarFromInput(dcIn, timeCode, visited, 0);
        if (pvName == "displayColor") {
            drivenByDisplayColor = true;
        }
    }
    if (drivenByDisplayColor) {
        data.useVertexColor = true;
        data.baseColor = glm::vec3(1.0f);
    } else if (!data.baseColorTexture.empty() || hasDiffuse || data.hasProceduralGraph) {
        data.useVertexColor = false;
    } else {
        data.useVertexColor = true;
    }
}

pxr::UsdShadeMaterial queryBoundMaterialWithCache(
    const pxr::UsdShadeMaterialBindingAPI& bindingAPI,
    pxr::UsdShadeMaterialBindingAPI::BindingsCache* bindingsCache,
    pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache,
    const pxr::TfToken& purposeToken) {
    if (bindingsCache && collectionCache) {
        return bindingAPI.ComputeBoundMaterial(bindingsCache, collectionCache, purposeToken);
    }
    return bindingAPI.ComputeBoundMaterial(purposeToken);
}

pxr::UsdShadeMaterial computeBoundMaterialImpl(
    const pxr::UsdPrim& prim,
    pxr::UsdShadeMaterialBindingAPI::BindingsCache* fullCache,
    pxr::UsdShadeMaterialBindingAPI::BindingsCache* previewCache,
    pxr::UsdShadeMaterialBindingAPI::BindingsCache* allPurposeCache,
    pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache,
    MaterialPurposeMode purposeMode) {
    if (!prim.IsValid()) {
        return pxr::UsdShadeMaterial();
    }

    const pxr::UsdShadeMaterialBindingAPI bindingAPI(prim);

    if (purposeMode == MaterialPurposeMode::AllPurpose) {
        return queryBoundMaterialWithCache(
            bindingAPI, allPurposeCache, collectionCache, pxr::UsdShadeTokens->allPurpose);
    }

    if (purposeMode == MaterialPurposeMode::Preview) {
        const pxr::UsdShadeMaterial previewMat = queryBoundMaterialWithCache(
            bindingAPI, previewCache, collectionCache, pxr::UsdShadeTokens->preview);
        if (previewMat && previewMat.GetPrim().IsValid()) {
            return previewMat;
        }
        return queryBoundMaterialWithCache(
            bindingAPI, allPurposeCache, collectionCache, pxr::UsdShadeTokens->allPurpose);
    }

    // MaterialPurposeMode::Full:
    // 1. Try "full" (which OpenUSD resolves with allPurpose fallback per prim strength)
    // 2. If "full" is absent OR has no extractable surface shader (e.g. RenderMan-only ri:surface),
    //    check "preview" so preview-purpose UsdPreviewSurface / MaterialX bindings are honored cleanly.
    // 3. Fallback to allPurpose.
    const pxr::UsdShadeMaterial fullMat = queryBoundMaterialWithCache(
        bindingAPI, fullCache, collectionCache, pxr::UsdShadeTokens->full);
    if (fullMat && fullMat.GetPrim().IsValid()) {
        if (hasExtractableSurfaceShader(fullMat)) {
            return fullMat;
        }
        const pxr::UsdShadeMaterial previewMat = queryBoundMaterialWithCache(
            bindingAPI, previewCache, collectionCache, pxr::UsdShadeTokens->preview);
        if (previewMat && previewMat.GetPrim().IsValid() && hasExtractableSurfaceShader(previewMat)) {
            return previewMat;
        }
        return fullMat;
    }

    const pxr::UsdShadeMaterial previewMat = queryBoundMaterialWithCache(
        bindingAPI, previewCache, collectionCache, pxr::UsdShadeTokens->preview);
    if (previewMat && previewMat.GetPrim().IsValid()) {
        return previewMat;
    }

    return queryBoundMaterialWithCache(
        bindingAPI, allPurposeCache, collectionCache, pxr::UsdShadeTokens->allPurpose);
}

} // namespace

pxr::UsdShadeMaterial MaterialExtractor::computeBoundMaterial(
    const pxr::UsdPrim& prim,
    pxr::UsdShadeMaterialBindingAPI::BindingsCache* bindingsCache,
    pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache,
    MaterialPurposeMode purposeMode) {
    // Only bind the caller-supplied single BindingsCache to the primary purpose query
    // so OpenUSD's SdfPath-keyed BindingsCache is never aliased across different purposes.
    switch (purposeMode) {
        case MaterialPurposeMode::Full:
            return computeBoundMaterialImpl(prim, bindingsCache, nullptr, nullptr, collectionCache, purposeMode);
        case MaterialPurposeMode::Preview:
            return computeBoundMaterialImpl(prim, nullptr, bindingsCache, nullptr, collectionCache, purposeMode);
        case MaterialPurposeMode::AllPurpose:
            return computeBoundMaterialImpl(prim, nullptr, nullptr, bindingsCache, collectionCache, purposeMode);
    }
    return computeBoundMaterialImpl(prim, bindingsCache, nullptr, nullptr, collectionCache, MaterialPurposeMode::Full);
}

pxr::UsdShadeMaterial MaterialExtractor::computeBoundMaterial(
    const pxr::UsdPrim& prim,
    MaterialBindingCaches* caches,
    MaterialPurposeMode purposeMode) {
    if (!caches) {
        return computeBoundMaterialImpl(prim, nullptr, nullptr, nullptr, nullptr, purposeMode);
    }
    return computeBoundMaterialImpl(
        prim,
        &caches->fullBindingsCache,
        &caches->previewBindingsCache,
        &caches->allPurposeBindingsCache,
        &caches->collectionCache,
        purposeMode);
}

std::string MaterialExtractor::extractUvPrimvarName(const pxr::UsdShadeMaterial& material,
                                                    pxr::UsdTimeCode timeCode) {
    if (!material || !material.GetPrim().IsValid()) {
        return {};
    }

    const auto inspectShaderUv = [&](const pxr::UsdShadeShader& shader) -> std::string {
        if (!shader) {
            return {};
        }
        // Check color/albedo inputs first for primary UV set
        for (const char* primaryInput : {"base_color", "diffuseColor"}) {
            if (const pxr::UsdShadeInput inp = shader.GetInput(pxr::TfToken(primaryInput))) {
                if (inp.HasConnectedSource()) {
                    std::unordered_set<std::string> visited;
                    UsdTextureInfo info;
                    if (findUpstreamTextureInfo(inp, timeCode, true, info, visited) &&
                        !info.uvPrimvarName.empty()) {
                        return info.uvPrimvarName;
                    }
                }
            }
        }
        for (const pxr::UsdShadeInput& inp : shader.GetInputs()) {
            if (!inp || !inp.HasConnectedSource()) {
                continue;
            }
            std::unordered_set<std::string> visited;
            UsdTextureInfo info;
            if (findUpstreamTextureInfo(inp, timeCode, false, info, visited) &&
                !info.uvPrimvarName.empty()) {
                return info.uvPrimvarName;
            }
        }
        return {};
    };

    if (const pxr::UsdShadeShader mtlxShader =
            material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::TfToken("mtlx")})) {
        const std::string uv = inspectShaderUv(mtlxShader);
        if (!uv.empty()) {
            return uv;
        }
    }
    if (const pxr::UsdShadeShader universalShader =
            material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::UsdShadeTokens->universalRenderContext})) {
        return inspectShaderUv(universalShader);
    }
    return {};
}

UsdMaterialData MaterialExtractor::makeDefault(const std::string& name) {
    UsdMaterialData data;
    data.name = name;
    data.sourceType = UsdMaterialSourceType::Default;
    data.useVertexColor = true;
    return data;
}

UsdMaterialData MaterialExtractor::extract(const pxr::UsdShadeMaterial& material,
                                           pxr::UsdTimeCode timeCode) {
    UsdMaterialData data;
    if (!material || !material.GetPrim().IsValid()) {
        return makeDefault();
    }

    const pxr::UsdPrim matPrim = material.GetPrim();
    data.name = matPrim.GetName().GetString();
    data.primPath = matPrim.GetPath().GetString();

    // 1. Inspect MaterialXConfigAPI metadata
    if (matPrim.HasAPI<pxr::UsdMtlxMaterialXConfigAPI>()) {
        data.hasMaterialXConfig = true;
    }
    if (const pxr::UsdAttribute versionAttr = matPrim.GetAttribute(pxr::TfToken("config:mtlx:version"))) {
        std::string versionStr;
        if (versionAttr.Get(&versionStr)) {
            data.mtlxConfigVersion = versionStr;
            data.hasMaterialXConfig = true;
        }
    }

    // Companion custom attributes (e.g., mtlx:sourceDocument, mtlx:materialName)
    std::string attrMtlxDocPath;
    if (const pxr::UsdAttribute docAttr = matPrim.GetAttribute(pxr::TfToken("mtlx:sourceDocument"))) {
        pxr::SdfAssetPath assetPath;
        if (docAttr.Get(&assetPath, timeCode)) {
            attrMtlxDocPath = resolveAssetPath(assetPath, docAttr, timeCode);
        }
    }
    std::string attrMtlxMatName;
    if (const pxr::UsdAttribute nameAttr = matPrim.GetAttribute(pxr::TfToken("mtlx:materialName"))) {
        nameAttr.Get(&attrMtlxMatName, timeCode);
    }

    // 2. Detect true external .mtlx layer / SdfReference composition on the material prim
    std::string refMtlxPath;
    std::string refMtlxMatName;
    bool hasExternalMtlxRef = detectExternalMtlxReference(matPrim, refMtlxPath, refMtlxMatName);

    // 3. Query surface shaders for mtlx and universal render contexts
    const pxr::UsdShadeShader mtlxSurfaceShader =
        material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::TfToken("mtlx")});
    const pxr::UsdShadeShader universalSurfaceShader =
        material.ComputeSurfaceSource(pxr::TfTokenVector{pxr::UsdShadeTokens->universalRenderContext});

    const std::string mtlxShaderId = getShaderIdString(mtlxSurfaceShader);
    const std::string universalShaderId = getShaderIdString(universalSurfaceShader);

    // Also check if the surface shader itself uses sourceAsset pointing to .mtlx
    if (!hasExternalMtlxRef && mtlxSurfaceShader) {
        pxr::SdfAssetPath srcAsset;
        if (mtlxSurfaceShader.GetSourceAsset(&srcAsset, pxr::TfToken("mtlx")) &&
            !srcAsset.GetAssetPath().empty()) {
            pxr::UsdAttribute srcAttr =
                mtlxSurfaceShader.GetPrim().GetAttribute(pxr::TfToken("info:mtlx:sourceAsset"));
            if (!srcAttr.IsValid()) {
                srcAttr = mtlxSurfaceShader.GetPrim().GetAttribute(pxr::TfToken("info:sourceAsset"));
            }
            refMtlxPath = resolveAssetPath(srcAsset, srcAttr, timeCode);
            pxr::TfToken subId;
            if (mtlxSurfaceShader.GetSourceAssetSubIdentifier(&subId, pxr::TfToken("mtlx")) && !subId.IsEmpty()) {
                refMtlxMatName = subId.GetString();
            }
            hasExternalMtlxRef = true;
        } else if (detectExternalMtlxReference(mtlxSurfaceShader.GetPrim(), refMtlxPath, refMtlxMatName)) {
            hasExternalMtlxRef = true;
        }
    }

    // Populate MaterialX document path & material name metadata
    if (hasExternalMtlxRef) {
        data.mtlxFilePath = !refMtlxPath.empty() ? refMtlxPath : attrMtlxDocPath;
        data.mtlxMaterialName = !attrMtlxMatName.empty()
                                    ? attrMtlxMatName
                                    : (!refMtlxMatName.empty() ? refMtlxMatName : data.name);
    } else if (!attrMtlxDocPath.empty()) {
        data.mtlxFilePath = attrMtlxDocPath;
        data.mtlxMaterialName = !attrMtlxMatName.empty() ? attrMtlxMatName : data.name;
    }

    // 4. Classify source mode and extract shader parameters
    const bool hasMtlxOpenPBR = mtlxSurfaceShader &&
                                (isOpenPBRShaderId(mtlxShaderId) || isStandardSurfaceShaderId(mtlxShaderId));
    const bool hasUniversalOpenPBR = universalSurfaceShader &&
                                     (isOpenPBRShaderId(universalShaderId) || isStandardSurfaceShaderId(universalShaderId));
    const pxr::UsdShadeShader activeOpenPBRShader =
        hasMtlxOpenPBR ? mtlxSurfaceShader : (hasUniversalOpenPBR ? universalSurfaceShader : pxr::UsdShadeShader());
    const bool hasOpenPBR = static_cast<bool>(activeOpenPBRShader);
    const bool hasPreview = universalSurfaceShader && (universalShaderId == "UsdPreviewSurface");

    if (hasExternalMtlxRef) {
        data.sourceType = UsdMaterialSourceType::MaterialXFile;
        if (hasOpenPBR) {
            data.shaderPrimPath = activeOpenPBRShader.GetPath().GetString();
            extractOpenPBRInputs(activeOpenPBRShader, timeCode, data);
            if (hasPreview) {
                extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, true);
            }
        } else if (hasPreview) {
            data.shaderPrimPath = universalSurfaceShader.GetPath().GetString();
            extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, false);
        }
    } else if (hasOpenPBR) {
        data.sourceType = UsdMaterialSourceType::OpenPBR;
        data.shaderPrimPath = activeOpenPBRShader.GetPath().GetString();
        extractOpenPBRInputs(activeOpenPBRShader, timeCode, data);
        if (hasPreview) {
            extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, true);
        }
    } else if (!attrMtlxDocPath.empty() && !hasPreview) {
        data.sourceType = UsdMaterialSourceType::MaterialXFile;
    } else if (hasPreview) {
        data.sourceType = UsdMaterialSourceType::UsdPreviewSurface;
        data.shaderPrimPath = universalSurfaceShader.GetPath().GetString();
        extractUsdPreviewSurfaceFallback(universalSurfaceShader, timeCode, data, false);
    } else if (mtlxSurfaceShader) {
        // Generic MaterialX / non-OpenPBR surface shader fallback
        data.sourceType = data.mtlxFilePath.empty() ? UsdMaterialSourceType::OpenPBR
                                                    : UsdMaterialSourceType::MaterialXFile;
        data.shaderPrimPath = mtlxSurfaceShader.GetPath().GetString();
        extractOpenPBRInputs(mtlxSurfaceShader, timeCode, data);
    } else if (universalSurfaceShader) {
        // Generic universal surface shader (e.g. MaterialX/standard_surface bound on outputs:surface)
        data.sourceType = UsdMaterialSourceType::OpenPBR;
        data.shaderPrimPath = universalSurfaceShader.GetPath().GetString();
        extractOpenPBRInputs(universalSurfaceShader, timeCode, data);
    } else {
        data.sourceType = UsdMaterialSourceType::Default;
        data.useVertexColor = true;
    }

    return data;
}

} // namespace usd_vk
