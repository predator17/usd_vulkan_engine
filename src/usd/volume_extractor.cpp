#include "volume_extractor.hpp"

#include "usd/mesh.hpp"

#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/attribute.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usdGeom/boundable.h>
#include <pxr/usd/usdVol/openVDBAsset.h>
#include <pxr/usd/usdVol/tokens.h>
#include <pxr/usd/usdVol/volumeFieldAsset.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

namespace usd_vk {

namespace {

uint32_t hashU32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

uint32_t hashString(const std::string& s) {
    uint32_t h = 2166136261u;
    for (char ch : s) {
        h ^= static_cast<uint32_t>(static_cast<unsigned char>(ch));
        h *= 16777619u;
    }
    return hashU32(h);
}

uint32_t hashInt3(int x, int y, int z, uint32_t seed) {
    return hashU32(static_cast<uint32_t>(x) * 374761393u +
                   static_cast<uint32_t>(y) * 668265263u +
                   static_cast<uint32_t>(z) * 2147483647u +
                   seed * 1597334677u);
}

glm::vec3 hashGrad3(int x, int y, int z, uint32_t seed) {
    const uint32_t h0 = hashInt3(x, y, z, seed);
    const uint32_t h1 = hashU32(h0 ^ 0x9e3779b9u);
    const uint32_t h2 = hashU32(h1 ^ 0x85ebca6bu);
    glm::vec3 g(
        static_cast<float>(h0 & 0x00FFFFFFu) / 8388608.0f - 1.0f,
        static_cast<float>(h1 & 0x00FFFFFFu) / 8388608.0f - 1.0f,
        static_cast<float>(h2 & 0x00FFFFFFu) / 8388608.0f - 1.0f
    );
    const float len = glm::length(g);
    return (len > 1e-4f) ? (g / len) : glm::vec3(0.0f, 1.0f, 0.0f);
}

float quinticFade(float t) {
    return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
}

float perlinNoise3D(const glm::vec3& p, uint32_t seed) {
    const int x0 = static_cast<int>(std::floor(p.x));
    const int y0 = static_cast<int>(std::floor(p.y));
    const int z0 = static_cast<int>(std::floor(p.z));
    const float fx = p.x - static_cast<float>(x0);
    const float fy = p.y - static_cast<float>(y0);
    const float fz = p.z - static_cast<float>(z0);

    const float u = quinticFade(fx);
    const float v = quinticFade(fy);
    const float w = quinticFade(fz);

    auto dotGrad = [seed](int ix, int iy, int iz, float dx, float dy, float dz) -> float {
        const glm::vec3 g = hashGrad3(ix, iy, iz, seed);
        return g.x * dx + g.y * dy + g.z * dz;
    };

    const float c000 = dotGrad(x0,     y0,     z0,     fx,        fy,        fz);
    const float c100 = dotGrad(x0 + 1, y0,     z0,     fx - 1.0f, fy,        fz);
    const float c010 = dotGrad(x0,     y0 + 1, z0,     fx,        fy - 1.0f, fz);
    const float c110 = dotGrad(x0 + 1, y0 + 1, z0,     fx - 1.0f, fy - 1.0f, fz);
    const float c001 = dotGrad(x0,     y0,     z0 + 1, fx,        fy,        fz - 1.0f);
    const float c101 = dotGrad(x0 + 1, y0,     z0 + 1, fx - 1.0f, fy,        fz - 1.0f);
    const float c011 = dotGrad(x0,     y0 + 1, z0 + 1, fx,        fy - 1.0f, fz - 1.0f);
    const float c111 = dotGrad(x0 + 1, y0 + 1, z0 + 1, fx - 1.0f, fy - 1.0f, fz - 1.0f);

    const float x00 = glm::mix(c000, c100, u);
    const float x10 = glm::mix(c010, c110, u);
    const float x01 = glm::mix(c001, c101, u);
    const float x11 = glm::mix(c011, c111, u);
    const float y0v = glm::mix(x00, x10, v);
    const float y1v = glm::mix(x01, x11, v);
    return glm::mix(y0v, y1v, w);
}

float fbm3D(const glm::vec3& p, uint32_t seed, int octaves = 4) {
    float sum = 0.0f;
    float amp = 0.5f;
    glm::vec3 pos = p;
    for (int i = 0; i < octaves; ++i) {
        sum += amp * perlinNoise3D(pos, seed + static_cast<uint32_t>(i) * 101u);
        pos *= 2.03f;
        amp *= 0.5f;
    }
    return sum;
}

float smoothstep01(float edge0, float edge1, float x) {
    if (edge1 <= edge0) {
        return (x >= edge1) ? 1.0f : 0.0f;
    }
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

std::string anchorPathToLayer(const pxr::SdfLayerHandle& layer, const std::string& raw) {
    if (!layer || raw.empty()) {
        return {};
    }
    const std::string absPath = layer->ComputeAbsolutePath(raw);
    if (!absPath.empty() && std::filesystem::path(absPath).is_absolute()) {
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(absPath, ec);
        return ec ? std::filesystem::path(absPath).lexically_normal().string() : p.string();
    }
    std::string layerPath = layer->GetRealPath();
    if (layerPath.empty() && !layer->IsAnonymous()) {
        const std::string& ident = layer->GetIdentifier();
        if (!ident.empty() && std::filesystem::path(ident).is_absolute()) {
            layerPath = ident;
        }
    }
    if (!layerPath.empty()) {
        const std::filesystem::path joined = std::filesystem::path(layerPath).parent_path() / raw;
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(joined, ec);
        return ec ? joined.lexically_normal().string() : p.string();
    }
    return {};
}

std::string resolveAssetAttributePath(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode) {
    if (!attr.IsValid()) {
        return {};
    }
    pxr::SdfAssetPath assetPath;
    if (!attr.Get(&assetPath, timeCode)) {
        return {};
    }
    if (!assetPath.GetResolvedPath().empty()) {
        return assetPath.GetResolvedPath();
    }
    const std::string& raw = assetPath.GetAssetPath();
    if (raw.empty()) {
        return {};
    }
    if (std::filesystem::path(raw).is_absolute()) {
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(raw, ec);
        return ec ? raw : p.string();
    }

    for (const auto& spec : attr.GetPropertyStack(timeCode)) {
        if (spec && spec->GetLayer() && !spec->GetLayer()->IsAnonymous()) {
            const std::string anchored = anchorPathToLayer(spec->GetLayer(), raw);
            if (!anchored.empty()) {
                return anchored;
            }
        }
    }
    if (pxr::UsdPrim prim = attr.GetPrim()) {
        if (pxr::UsdStagePtr stage = prim.GetStage()) {
            if (pxr::SdfLayerHandle rootLayer = stage->GetRootLayer()) {
                const std::string anchored = anchorPathToLayer(rootLayer, raw);
                if (!anchored.empty()) {
                    return anchored;
                }
            }
        }
    }
    return raw;
}

bool readFloatAttrAny(const pxr::UsdPrim& prim,
                      const std::initializer_list<const char*>& names,
                      pxr::UsdTimeCode timeCode,
                      float& outVal) {
    for (const char* name : names) {
        const pxr::UsdAttribute attr = prim.GetAttribute(pxr::TfToken(name));
        if (attr && attr.HasValue()) {
            float v = 0.0f;
            if (attr.Get(&v, timeCode) && std::isfinite(v)) {
                outVal = v;
                return true;
            }
            double dv = 0.0;
            if (attr.Get(&dv, timeCode) && std::isfinite(dv)) {
                outVal = static_cast<float>(dv);
                return true;
            }
        }
    }
    return false;
}

bool readVec3AttrAny(const pxr::UsdPrim& prim,
                     const std::initializer_list<const char*>& names,
                     pxr::UsdTimeCode timeCode,
                     glm::vec3& outVal) {
    for (const char* name : names) {
        const pxr::UsdAttribute attr = prim.GetAttribute(pxr::TfToken(name));
        if (attr && attr.HasValue()) {
            pxr::GfVec3f v(0.0f);
            if (attr.Get(&v, timeCode) &&
                std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2])) {
                outVal = glm::vec3(v[0], v[1], v[2]);
                return true;
            }
        }
    }
    return false;
}

bool readIntAttrAny(const pxr::UsdPrim& prim,
                    const std::initializer_list<const char*>& names,
                    pxr::UsdTimeCode timeCode,
                    int& outVal) {
    for (const char* name : names) {
        const pxr::UsdAttribute attr = prim.GetAttribute(pxr::TfToken(name));
        if (attr && attr.HasValue()) {
            int v = 0;
            if (attr.Get(&v, timeCode)) {
                outVal = v;
                return true;
            }
        }
    }
    return false;
}

std::string readStringOrTokenAttrAny(const pxr::UsdPrim& prim,
                                     const std::initializer_list<const char*>& names,
                                     pxr::UsdTimeCode timeCode) {
    for (const char* name : names) {
        const pxr::UsdAttribute attr = prim.GetAttribute(pxr::TfToken(name));
        if (attr && attr.HasValue()) {
            pxr::TfToken tok;
            if (attr.Get(&tok, timeCode) && !tok.IsEmpty()) {
                return tok.GetString();
            }
            std::string str;
            if (attr.Get(&str, timeCode) && !str.empty()) {
                return str;
            }
        }
    }
    return {};
}

void synthesizeProceduralVolume(SceneVolume& volume,
                                uint32_t seed,
                                const std::string& plumeStyle,
                                bool hasEmissionField) {
    const uint32_t dx = volume.dimX;
    const uint32_t dy = volume.dimY;
    const uint32_t dz = volume.dimZ;
    const size_t total = volume.voxelCount();

    volume.densityGrid.assign(total, 0.0f);
    volume.emissionGrid.assign(total, 0.0f);

    const bool wantEmission = hasEmissionField || (volume.emissionIntensity > 1e-5f);
    const float densityScale = std::max(volume.densityScale, 0.0f);
    const float emissionScale = std::max(volume.emissionIntensity, hasEmissionField ? 0.5f : 0.0f);

    // Multi-lobe offsets for realistic billowing plume/cloud silhouette
    const std::array<glm::vec4, 4> plumeLobes = {{
        glm::vec4( 0.00f, -0.30f,  0.00f, 0.52f),
        glm::vec4(-0.18f,  0.08f,  0.12f, 0.56f),
        glm::vec4( 0.22f,  0.18f, -0.10f, 0.54f),
        glm::vec4( 0.02f,  0.42f,  0.05f, 0.48f),
    }};

    const std::array<glm::vec4, 4> cloudLobes = {{
        glm::vec4(-0.32f, -0.08f,  0.04f, 0.50f),
        glm::vec4( 0.00f,  0.10f, -0.04f, 0.62f),
        glm::vec4( 0.34f, -0.05f,  0.06f, 0.48f),
        glm::vec4( 0.08f, -0.16f,  0.22f, 0.44f),
    }};

    float maxDensity = 0.0f;

    for (uint32_t z = 0; z < dz; ++z) {
        const float wz = (static_cast<float>(z) + 0.5f) / static_cast<float>(dz);
        const float pz = wz * 2.0f - 1.0f;
        for (uint32_t y = 0; y < dy; ++y) {
            const float wy = (static_cast<float>(y) + 0.5f) / static_cast<float>(dy);
            const float py = wy * 2.0f - 1.0f;
            for (uint32_t x = 0; x < dx; ++x) {
                const float wx = (static_cast<float>(x) + 0.5f) / static_cast<float>(dx);
                const float px = wx * 2.0f - 1.0f;

                const glm::vec3 p(px, py, pz);

                // Soft box boundary attenuation so volume fades cleanly to 0 at AABB faces
                const float edgeDist = std::max({std::abs(px), std::abs(py), std::abs(pz)});
                const float boxFade = 1.0f - smoothstep01(0.78f, 0.98f, edgeDist);
                if (boxFade <= 1e-5f) {
                    continue;
                }

                // Domain-warped 3D FBM turbulence
                const glm::vec3 warp(
                    fbm3D(p * 1.9f + glm::vec3(1.7f, 0.3f, 2.1f), seed + 13u, 3),
                    fbm3D(p * 1.9f + glm::vec3(4.2f, 2.8f, 0.9f), seed + 37u, 3),
                    fbm3D(p * 1.9f + glm::vec3(0.6f, 5.1f, 3.4f), seed + 71u, 3)
                );
                const glm::vec3 warpedP = p + warp * 0.28f;
                const float fbm = fbm3D(warpedP * 2.4f, seed, 4); // ~[-0.7, 0.7]
                const float detail = 0.5f + 0.5f * std::clamp(fbm * 1.4f, -1.0f, 1.0f);

                float baseShape = 0.0f;
                if (plumeStyle == "fog") {
                    const float radial = glm::length(p * glm::vec3(0.85f, 1.05f, 0.85f));
                    baseShape = (1.0f - smoothstep01(0.25f, 0.95f, radial)) * (0.45f + 0.55f * detail);
                } else if (plumeStyle == "cloud") {
                    for (const auto& lobe : cloudLobes) {
                        const float d = glm::length(warpedP - glm::vec3(lobe)) / lobe.w;
                        baseShape = std::max(baseShape, 1.0f - smoothstep01(0.35f, 1.15f, d));
                    }
                    baseShape *= (0.35f + 0.95f * detail);
                } else {
                    // Default buoyant billowing "plume"
                    for (const auto& lobe : plumeLobes) {
                        const float d = glm::length(warpedP - glm::vec3(lobe)) / lobe.w;
                        baseShape = std::max(baseShape, 1.0f - smoothstep01(0.25f, 1.15f, d));
                    }
                    // Slight vertical billow taper
                    const float heightBoost = 0.75f + 0.35f * smoothstep01(-0.85f, 0.45f, py);
                    baseShape = baseShape * heightBoost * (0.35f + 0.95f * detail);
                }

                const float density = std::max(0.0f, baseShape * boxFade * densityScale);
                const size_t idx = static_cast<size_t>(x) +
                                   static_cast<size_t>(dx) * (static_cast<size_t>(y) +
                                                              static_cast<size_t>(dy) * static_cast<size_t>(z));
                volume.densityGrid[idx] = std::isfinite(density) ? density : 0.0f;
                maxDensity = std::max(maxDensity, volume.densityGrid[idx]);

                // Decouple emission from density so pure-emissive volumes (densityScale == 0) still emit
                if (wantEmission && (density > 1e-4f || densityScale <= 1e-6f)) {
                    // Warm inner emissive core concentrated toward the lower/center plume
                    const float coreDist = glm::length((warpedP - glm::vec3(0.0f, -0.18f, 0.0f)) *
                                                       glm::vec3(1.25f, 1.1f, 1.25f));
                    const float coreMask = 1.0f - smoothstep01(0.15f, 0.78f, coreDist);
                    const float em = std::max(0.0f, coreMask * coreMask * (0.4f + 0.8f * detail) *
                                                    boxFade * emissionScale);
                    volume.emissionGrid[idx] = std::isfinite(em) ? em : 0.0f;
                }
            }
        }
    }

    // Defensive fallback if densityScale was authored as 0 or extreme parameters zeroed everything
    if (maxDensity <= 1e-6f && densityScale > 0.0f && total > 0) {
        const uint32_t cx = dx / 2;
        const uint32_t cy = dy / 2;
        const uint32_t cz = dz / 2;
        const size_t centerIdx = static_cast<size_t>(cx) +
                                 static_cast<size_t>(dx) * (static_cast<size_t>(cy) +
                                                            static_cast<size_t>(dy) * static_cast<size_t>(cz));
        volume.densityGrid[centerIdx] = densityScale;
    }
}

} // namespace

bool VolumeExtractor::validateOpenVDBHeader(const std::string& filePath,
                                            uint32_t* outFileVersion) {
    if (filePath.empty()) {
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(filePath, ec) || ec) {
        return false;
    }

    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    std::array<unsigned char, 12> header{};
    ifs.read(reinterpret_cast<char*>(header.data()), static_cast<std::streamsize>(header.size()));
    if (ifs.gcount() < 12) {
        return false;
    }

    // Official OpenVDB binary magic: " BDV\0\0\0\0" (0x20, 'B', 'D', 'V', 0, 0, 0, 0)
    static constexpr std::array<unsigned char, 8> kVdbMagic = {
        0x20u, 0x42u, 0x44u, 0x56u, 0x00u, 0x00u, 0x00u, 0x00u
    };
    if (std::memcmp(header.data(), kVdbMagic.data(), kVdbMagic.size()) != 0) {
        return false;
    }

    uint32_t fileVersion = 0;
    std::memcpy(&fileVersion, header.data() + 8, sizeof(uint32_t));
    if (outFileVersion) {
        *outFileVersion = fileVersion;
    }
    return fileVersion >= 200u && fileVersion <= 1000u;
}

bool VolumeExtractor::extract(const pxr::UsdVolVolume& usdVolume,
                              SceneVolume& outVolume,
                              const glm::mat4& worldTransform,
                              pxr::UsdTimeCode timeCode,
                              uint32_t defaultResolution) {
    if (!usdVolume || !usdVolume.GetPrim().IsValid()) {
        return false;
    }

    const pxr::UsdPrim prim = usdVolume.GetPrim();
    const pxr::UsdStagePtr stage = prim.GetStage();

    outVolume = SceneVolume{};
    outVolume.name = prim.GetName().GetString();
    outVolume.primPath = prim.GetPath().GetString();
    outVolume.transform = worldTransform;
    const float det = glm::determinant(worldTransform);
    outVolume.invTransform = (std::isfinite(det) && std::abs(det) > 1e-12f)
                                 ? glm::inverse(worldTransform)
                                 : glm::mat4(1.0f);

    // 1. Extract local bounds from extent attribute (fallback to [-1, 1]^3)
    usd_vk::Bounds localBounds;
    pxr::VtVec3fArray extent;
    if (usdVolume.GetExtentAttr().Get(&extent, timeCode) && extent.size() == 2) {
        localBounds.expand(glm::vec3(extent[0][0], extent[0][1], extent[0][2]));
        localBounds.expand(glm::vec3(extent[1][0], extent[1][1], extent[1][2]));
    } else {
        pxr::VtVec3fArray computedExtent;
        if (pxr::UsdGeomBoundable::ComputeExtentFromPlugins(usdVolume, timeCode, &computedExtent) &&
            computedExtent.size() == 2) {
            localBounds.expand(glm::vec3(computedExtent[0][0], computedExtent[0][1], computedExtent[0][2]));
            localBounds.expand(glm::vec3(computedExtent[1][0], computedExtent[1][1], computedExtent[1][2]));
        }
    }

    if (!localBounds.isValid()) {
        localBounds.expand(glm::vec3(-1.0f, -1.0f, -1.0f));
        localBounds.expand(glm::vec3( 1.0f,  1.0f,  1.0f));
    }

    outVolume.localBounds = localBounds;
    outVolume.worldBounds = transformBounds(localBounds, worldTransform);

    // 2. Inspect bound field relationships (field:density, field:emission, etc.)
    bool hasEmissionField = false;
    uint32_t vdbVersionSeed = 0u;
    const pxr::UsdVolVolume::FieldMap fieldPaths = usdVolume.GetFieldPaths();

    for (const auto& [fieldRelToken, targetPath] : fieldPaths) {
        VolumeFieldInfo fInfo;
        fInfo.relationshipName = fieldRelToken.GetString();
        fInfo.primPath = targetPath.GetString();

        if (stage) {
            const pxr::UsdPrim fieldPrim = stage->GetPrimAtPath(targetPath);
            if (fieldPrim.IsValid()) {
                if (fieldPrim.IsA<pxr::UsdVolVolumeFieldAsset>()) {
                    const pxr::UsdVolVolumeFieldAsset fieldAsset(fieldPrim);
                    fInfo.filePath = resolveAssetAttributePath(fieldAsset.GetFilePathAttr(), timeCode);

                    pxr::TfToken fName;
                    if (fieldAsset.GetFieldNameAttr().Get(&fName, timeCode)) {
                        fInfo.fieldName = fName.GetString();
                    }
                    pxr::TfToken fDataType;
                    if (fieldAsset.GetFieldDataTypeAttr().Get(&fDataType, timeCode)) {
                        fInfo.fieldDataType = fDataType.GetString();
                    }
                    int fIndex = 0;
                    if (fieldAsset.GetFieldIndexAttr().Get(&fIndex, timeCode)) {
                        fInfo.fieldIndex = fIndex;
                    }
                }
                if (fieldPrim.IsA<pxr::UsdVolOpenVDBAsset>()) {
                    const pxr::UsdVolOpenVDBAsset vdbAsset(fieldPrim);
                    pxr::TfToken fClass;
                    if (vdbAsset.GetFieldClassAttr().Get(&fClass, timeCode)) {
                        fInfo.fieldClass = fClass.GetString();
                    }
                }

                if (!fInfo.filePath.empty()) {
                    std::error_code ec;
                    fInfo.vdbFileExists = std::filesystem::is_regular_file(fInfo.filePath, ec) && !ec;
                    if (fInfo.vdbFileExists) {
                        uint32_t vdbVer = 0u;
                        fInfo.vdbHeaderValid = validateOpenVDBHeader(fInfo.filePath, &vdbVer);
                        if (fInfo.vdbHeaderValid) {
                            vdbVersionSeed ^= vdbVer;
                        }
                    }
                }
            }
        }

        if (fInfo.relationshipName == "density" || fInfo.fieldName == "density") {
            outVolume.densityFilePath = fInfo.filePath;
        }
        if (fInfo.relationshipName == "emission" ||
            fInfo.relationshipName == "temperature" ||
            fInfo.fieldName == "emission" ||
            fInfo.fieldName == "temperature") {
            outVolume.emissionFilePath = fInfo.filePath;
            hasEmissionField = true;
        }

        outVolume.fields.push_back(std::move(fInfo));
    }

    // 3. Extract volume scattering, absorption, anisotropy, and emission metadata
    readVec3AttrAny(prim,
                    {"vol:scatteringAlbedo", "inputs:scatteringColor", "scatteringAlbedo"},
                    timeCode,
                    outVolume.scatteringAlbedo);
    outVolume.scatteringAlbedo = glm::clamp(outVolume.scatteringAlbedo, glm::vec3(0.0f), glm::vec3(1.0f));

    readVec3AttrAny(prim,
                    {"vol:emissionColor", "inputs:emissionColor", "emissionColor"},
                    timeCode,
                    outVolume.emissionColor);
    outVolume.emissionColor = glm::max(outVolume.emissionColor, glm::vec3(0.0f));

    readFloatAttrAny(prim,
                     {"vol:densityScale", "vol:extinctionScale", "inputs:density", "densityScale"},
                     timeCode,
                     outVolume.densityScale);
    outVolume.densityScale = std::max(outVolume.densityScale, 0.0f);

    readFloatAttrAny(prim,
                     {"vol:absorptionScale", "inputs:absorption", "absorptionScale"},
                     timeCode,
                     outVolume.absorptionScale);
    outVolume.absorptionScale = std::max(outVolume.absorptionScale, 0.0f);

    readFloatAttrAny(prim,
                     {"vol:anisotropy", "inputs:anisotropy", "anisotropy"},
                     timeCode,
                     outVolume.anisotropy);
    outVolume.anisotropy = std::clamp(outVolume.anisotropy, -0.95f, 0.95f);

    readFloatAttrAny(prim,
                     {"vol:emissionIntensity", "inputs:emissionIntensity", "emissionIntensity"},
                     timeCode,
                     outVolume.emissionIntensity);
    outVolume.emissionIntensity = std::max(outVolume.emissionIntensity, 0.0f);

    int authoredRes = static_cast<int>(defaultResolution);
    readIntAttrAny(prim, {"vol:resolution", "resolution"}, timeCode, authoredRes);
    const uint32_t res = static_cast<uint32_t>(std::clamp(authoredRes, 16, 64));
    outVolume.dimX = res;
    outVolume.dimY = res;
    outVolume.dimZ = res;

    // Seed deterministically from primPath + local bounds + optional vol:seed
    uint32_t seed = hashString(outVolume.primPath) ^ vdbVersionSeed;
    auto safeScaledU32 = [](float v) -> uint32_t {
        if (!std::isfinite(v)) {
            return 0u;
        }
        const double scaled = std::round(std::clamp(static_cast<double>(v) * 1000.0, 0.0, 4.0e9));
        return static_cast<uint32_t>(scaled);
    };
    const glm::vec3 bSize = localBounds.getSize();
    seed ^= hashU32(safeScaledU32(bSize.x) * 73856093u ^
                    safeScaledU32(bSize.y) * 19349663u ^
                    safeScaledU32(bSize.z) * 83492791u);
    int authoredSeed = 0;
    if (readIntAttrAny(prim, {"vol:seed", "seed"}, timeCode, authoredSeed)) {
        seed = hashU32(static_cast<uint32_t>(authoredSeed));
    }

    const std::string plumeStyle = readStringOrTokenAttrAny(
        prim, {"vol:plumeStyle", "plumeStyle"}, timeCode);

    // 4. Populate dense 3D density & emission voxel grids
    synthesizeProceduralVolume(outVolume, seed, plumeStyle.empty() ? "plume" : plumeStyle, hasEmissionField);

    return outVolume.isValid();
}

} // namespace usd_vk
