#include "mesh_extractor.hpp"

#include "core/logger.hpp"

#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/usd/sdf/valueTypeName.h>
#include <pxr/usd/usdGeom/primvar.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/subset.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdShade/tokens.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace usd_vk {

namespace {

enum class InterpMode {
    None = 0,
    Constant,
    Uniform,
    Varying,
    Vertex,
    FaceVarying
};

InterpMode parseInterpolation(const pxr::TfToken& token) {
    if (token == pxr::UsdGeomTokens->constant) {
        return InterpMode::Constant;
    }
    if (token == pxr::UsdGeomTokens->uniform) {
        return InterpMode::Uniform;
    }
    if (token == pxr::UsdGeomTokens->varying) {
        return InterpMode::Varying;
    }
    if (token == pxr::UsdGeomTokens->vertex) {
        return InterpMode::Vertex;
    }
    if (token == pxr::UsdGeomTokens->faceVarying) {
        return InterpMode::FaceVarying;
    }
    return InterpMode::Vertex;
}

template <typename T>
struct PrimvarData {
    std::vector<T> values;
    std::vector<int> indices;
    InterpMode interp = InterpMode::None;
    bool indexed = false;

    bool isValid() const {
        return interp != InterpMode::None && !values.empty();
    }

    bool requiresSplit() const {
        return isValid() && (interp == InterpMode::Uniform || interp == InterpMode::FaceVarying);
    }

    T sample(size_t faceIdx, size_t faceVertIdx, size_t pointIdx, const T& fallback) const {
        if (!isValid()) {
            return fallback;
        }

        size_t slot = 0;
        switch (interp) {
            case InterpMode::Constant:
                slot = 0;
                break;
            case InterpMode::Uniform:
                slot = faceIdx;
                break;
            case InterpMode::Varying:
            case InterpMode::Vertex:
                slot = pointIdx;
                break;
            case InterpMode::FaceVarying:
                slot = faceVertIdx;
                break;
            case InterpMode::None:
                return fallback;
        }

        if (indexed) {
            if (slot >= indices.size()) {
                return fallback;
            }
            const int mapped = indices[slot];
            if (mapped < 0 || static_cast<size_t>(mapped) >= values.size()) {
                return fallback;
            }
            return values[static_cast<size_t>(mapped)];
        }

        if (slot >= values.size()) {
            return fallback;
        }
        return values[slot];
    }
};

bool readVec3Primvar(const pxr::UsdGeomPrimvar& pv,
                     pxr::UsdTimeCode timeCode,
                     PrimvarData<glm::vec3>& out) {
    if (!pv || !pv.HasValue()) {
        return false;
    }

    pxr::VtVec3fArray arr;
    if (!pv.Get(&arr, timeCode) || arr.empty()) {
        return false;
    }

    out.values.resize(arr.size());
    for (size_t i = 0; i < arr.size(); ++i) {
        out.values[i] = glm::vec3(arr[i][0], arr[i][1], arr[i][2]);
    }
    out.interp = parseInterpolation(pv.GetInterpolation());

    if (pv.IsIndexed()) {
        pxr::VtIntArray idxArr;
        if (pv.GetIndices(&idxArr, timeCode) && !idxArr.empty()) {
            out.indices.assign(idxArr.begin(), idxArr.end());
            out.indexed = true;
        }
    }

    return true;
}

bool readVec2Primvar(const pxr::UsdGeomPrimvar& pv,
                     pxr::UsdTimeCode timeCode,
                     PrimvarData<glm::vec2>& out) {
    if (!pv || !pv.HasValue()) {
        return false;
    }

    pxr::VtVec2fArray arr;
    if (!pv.Get(&arr, timeCode) || arr.empty()) {
        return false;
    }

    out.values.resize(arr.size());
    for (size_t i = 0; i < arr.size(); ++i) {
        out.values[i] = glm::vec2(arr[i][0], arr[i][1]);
    }
    out.interp = parseInterpolation(pv.GetInterpolation());

    if (pv.IsIndexed()) {
        pxr::VtIntArray idxArr;
        if (pv.GetIndices(&idxArr, timeCode) && !idxArr.empty()) {
            out.indices.assign(idxArr.begin(), idxArr.end());
            out.indexed = true;
        }
    }

    return true;
}

uint32_t floatBitsNormalizedZero(float v) {
    if (v == 0.0f) {
        return 0u; // normalize -0.0f to +0.0f
    }
    return std::bit_cast<uint32_t>(v);
}

struct SplitVertexKey {
    uint32_t pointIdx = 0;
    uint32_t nx = 0, ny = 0, nz = 0;
    uint32_t u = 0, v = 0;
    uint32_t r = 0, g = 0, b = 0;

    bool operator==(const SplitVertexKey& other) const = default;
};

struct SplitVertexKeyHash {
    size_t operator()(const SplitVertexKey& k) const noexcept {
        size_t h = std::hash<uint32_t>{}(k.pointIdx);
        auto combine = [&h](uint32_t val) {
            h ^= std::hash<uint32_t>{}(val) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        };
        combine(k.nx);
        combine(k.ny);
        combine(k.nz);
        combine(k.u);
        combine(k.v);
        combine(k.r);
        combine(k.g);
        combine(k.b);
        return h;
    }
};

struct SubsetBucket {
    std::string name;
    int32_t materialIndex = -1;
    std::string materialPath;
    std::vector<uint32_t> indices;
};

} // namespace

bool MeshExtractor::extract(const pxr::UsdGeomMesh& usdMesh,
                            Mesh& outMesh,
                            pxr::UsdTimeCode timeCode,
                            const MaterialResolver& materialResolver,
                            const pxr::UsdPrim& bindingPrim) {
    if (!usdMesh || !usdMesh.GetPrim().IsValid()) {
        return false;
    }

    const pxr::UsdPrim prim = usdMesh.GetPrim();
    const pxr::UsdPrim matQueryPrim = bindingPrim.IsValid() ? bindingPrim : prim;

    pxr::VtVec3fArray points;
    if (!usdMesh.GetPointsAttr().Get(&points, timeCode) || points.empty()) {
        return false;
    }

    pxr::VtIntArray faceVertexCounts;
    pxr::VtIntArray faceVertexIndices;
    if (!usdMesh.GetFaceVertexCountsAttr().Get(&faceVertexCounts, timeCode) ||
        !usdMesh.GetFaceVertexIndicesAttr().Get(&faceVertexIndices, timeCode) ||
        faceVertexCounts.empty() || faceVertexIndices.empty()) {
        return false;
    }

    // Orientation: rightHanded (default CCW) vs leftHanded (CW -> flip winding to CCW)
    pxr::TfToken orientation = pxr::UsdGeomTokens->rightHanded;
    usdMesh.GetOrientationAttr().Get(&orientation);
    const bool isLeftHanded = (orientation == pxr::UsdGeomTokens->leftHanded);

    // Primvars: normals, UVs (st), displayColor
    const pxr::UsdGeomPrimvarsAPI primvarsAPI(usdMesh);

    PrimvarData<glm::vec3> normalsData;
    const pxr::UsdGeomPrimvar normalsPv = primvarsAPI.GetPrimvar(pxr::TfToken("normals"));
    if (!readVec3Primvar(normalsPv, timeCode, normalsData)) {
        pxr::VtVec3fArray normalArr;
        if (usdMesh.GetNormalsAttr().Get(&normalArr, timeCode) && !normalArr.empty()) {
            normalsData.values.resize(normalArr.size());
            for (size_t i = 0; i < normalArr.size(); ++i) {
                normalsData.values[i] = glm::vec3(normalArr[i][0], normalArr[i][1], normalArr[i][2]);
            }
            normalsData.interp = parseInterpolation(usdMesh.GetNormalsInterpolation());
        }
    }

    PrimvarData<glm::vec2> uvsData;
    static const char* kUVNames[] = {"st", "st0", "UVMap", "uv", "map1", "texcoord"};
    for (const char* uvName : kUVNames) {
        if (readVec2Primvar(primvarsAPI.GetPrimvar(pxr::TfToken(uvName)), timeCode, uvsData)) {
            break;
        }
    }
    if (!uvsData.isValid()) {
        for (const pxr::UsdGeomPrimvar& pv : primvarsAPI.GetPrimvarsWithValues()) {
            const pxr::SdfValueTypeName typeName = pv.GetTypeName();
            if (typeName == pxr::SdfValueTypeNames->TexCoord2fArray ||
                typeName == pxr::SdfValueTypeNames->Float2Array) {
                if (readVec2Primvar(pv, timeCode, uvsData)) {
                    break;
                }
            }
        }
    }

    PrimvarData<glm::vec3> colorsData;
    readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("displayColor")), timeCode, colorsData);

    // Resolve mesh-level material binding
    int32_t meshMaterialIndex = -1;
    std::string meshMaterialPath;
    if (materialResolver) {
        auto [matIdx, matPath] = materialResolver(matQueryPrim);
        meshMaterialIndex = matIdx;
        meshMaterialPath = std::move(matPath);
    }

    // Collect UsdGeomSubset face bindings (familyName = "materialBind")
    const size_t numFaces = faceVertexCounts.size();
    std::vector<int32_t> faceToBucket(numFaces, -1);
    std::vector<SubsetBucket> buckets;

    const pxr::UsdGeomImageable subsetOwner(matQueryPrim);
    const std::vector<pxr::UsdGeomSubset> subsets = pxr::UsdGeomSubset::GetGeomSubsets(
        subsetOwner,
        pxr::UsdGeomTokens->face,
        pxr::UsdShadeTokens->materialBind
    );

    if (!subsets.empty()) {
        for (const pxr::UsdGeomSubset& subset : subsets) {
            pxr::VtIntArray subsetFaces;
            if (!subset.GetIndicesAttr().Get(&subsetFaces, timeCode) || subsetFaces.empty()) {
                continue;
            }

            int32_t subsetMatIdx = meshMaterialIndex;
            std::string subsetMatPath = meshMaterialPath;
            if (materialResolver) {
                auto [idx, path] = materialResolver(subset.GetPrim());
                if (idx >= 0) {
                    subsetMatIdx = idx;
                    subsetMatPath = std::move(path);
                }
            }

            const int32_t bucketIdx = static_cast<int32_t>(buckets.size());
            SubsetBucket bucket;
            bucket.name = subset.GetPrim().GetName().GetString();
            bucket.materialIndex = subsetMatIdx;
            bucket.materialPath = std::move(subsetMatPath);
            buckets.push_back(std::move(bucket));

            for (int faceIdx : subsetFaces) {
                if (faceIdx >= 0 && static_cast<size_t>(faceIdx) < numFaces) {
                    faceToBucket[static_cast<size_t>(faceIdx)] = bucketIdx;
                }
            }
        }
    }

    // Add a default bucket for any faces not assigned to a subset
    const int32_t defaultBucketIdx = static_cast<int32_t>(buckets.size());
    {
        SubsetBucket defaultBucket;
        defaultBucket.name = "default";
        defaultBucket.materialIndex = meshMaterialIndex;
        defaultBucket.materialPath = meshMaterialPath;
        buckets.push_back(std::move(defaultBucket));
    }

    // Determine whether vertex splitting is needed
    const bool needSplit = normalsData.requiresSplit() ||
                           uvsData.requiresSplit() ||
                           colorsData.requiresSplit();

    std::vector<glm::vec3> vertices;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec2> uvs;
    std::vector<glm::vec3> colors;
    std::vector<uint32_t> originalPointIndices;

    const bool hasNormals = normalsData.isValid();
    const bool hasUVs = uvsData.isValid();
    const bool hasColors = colorsData.isValid();

    if (!needSplit) {
        // Fast 1:1 point path (preserves exact point count & UsdSkel index alignment)
        const size_t ptCount = points.size();
        vertices.resize(ptCount);
        originalPointIndices.resize(ptCount);
        for (size_t i = 0; i < ptCount; ++i) {
            vertices[i] = glm::vec3(points[i][0], points[i][1], points[i][2]);
            originalPointIndices[i] = static_cast<uint32_t>(i);
        }

        if (hasNormals) {
            normals.resize(ptCount);
            for (size_t i = 0; i < ptCount; ++i) {
                normals[i] = normalsData.sample(0, 0, i, glm::vec3(0.0f, 1.0f, 0.0f));
            }
        }

        uvs.resize(ptCount, glm::vec2(0.0f));
        if (hasUVs) {
            for (size_t i = 0; i < ptCount; ++i) {
                uvs[i] = uvsData.sample(0, 0, i, glm::vec2(0.0f));
            }
        }

        if (hasColors) {
            colors.resize(ptCount);
            for (size_t i = 0; i < ptCount; ++i) {
                colors[i] = colorsData.sample(0, 0, i, glm::vec3(1.0f));
            }
        }

        // Fan-triangulate faces into their assigned subset buckets
        size_t fvCursor = 0;
        for (size_t f = 0; f < numFaces; ++f) {
            const int count = faceVertexCounts[f];
            if (count < 3 || fvCursor + static_cast<size_t>(count) > faceVertexIndices.size()) {
                fvCursor += (count > 0) ? static_cast<size_t>(count) : 0;
                continue;
            }

            const int32_t bIdx = (faceToBucket[f] >= 0) ? faceToBucket[f] : defaultBucketIdx;
            auto& bucketIndices = buckets[static_cast<size_t>(bIdx)].indices;

            const int idx0 = faceVertexIndices[fvCursor];
            for (int k = 1; k + 1 < count; ++k) {
                const int idx1 = faceVertexIndices[fvCursor + static_cast<size_t>(k)];
                const int idx2 = faceVertexIndices[fvCursor + static_cast<size_t>(k + 1)];
                if (idx0 < 0 || idx1 < 0 || idx2 < 0 ||
                    static_cast<size_t>(idx0) >= ptCount ||
                    static_cast<size_t>(idx1) >= ptCount ||
                    static_cast<size_t>(idx2) >= ptCount) {
                    continue;
                }
                if (isLeftHanded) {
                    bucketIndices.push_back(static_cast<uint32_t>(idx0));
                    bucketIndices.push_back(static_cast<uint32_t>(idx2));
                    bucketIndices.push_back(static_cast<uint32_t>(idx1));
                } else {
                    bucketIndices.push_back(static_cast<uint32_t>(idx0));
                    bucketIndices.push_back(static_cast<uint32_t>(idx1));
                    bucketIndices.push_back(static_cast<uint32_t>(idx2));
                }
            }

            fvCursor += static_cast<size_t>(count);
        }
    } else {
        // Split & deduplicate path for uniform / faceVarying attributes
        const size_t ptCount = points.size();
        std::unordered_map<SplitVertexKey, uint32_t, SplitVertexKeyHash> dedupMap;
        dedupMap.reserve(faceVertexIndices.size());

        std::vector<uint32_t> faceCornerVerts;
        size_t fvCursor = 0;

        for (size_t f = 0; f < numFaces; ++f) {
            const int count = faceVertexCounts[f];
            if (count < 3 || fvCursor + static_cast<size_t>(count) > faceVertexIndices.size()) {
                fvCursor += (count > 0) ? static_cast<size_t>(count) : 0;
                continue;
            }

            faceCornerVerts.clear();
            faceCornerVerts.reserve(static_cast<size_t>(count));

            bool faceValid = true;
            for (int c = 0; c < count; ++c) {
                const size_t fvIdx = fvCursor + static_cast<size_t>(c);
                const int rawPtIdx = faceVertexIndices[fvIdx];
                if (rawPtIdx < 0 || static_cast<size_t>(rawPtIdx) >= ptCount) {
                    faceValid = false;
                    break;
                }

                const uint32_t ptIdx = static_cast<uint32_t>(rawPtIdx);
                const glm::vec3 nVal = hasNormals
                                           ? normalsData.sample(f, fvIdx, ptIdx, glm::vec3(0.0f, 1.0f, 0.0f))
                                           : glm::vec3(0.0f);
                const glm::vec2 uvVal = hasUVs
                                            ? uvsData.sample(f, fvIdx, ptIdx, glm::vec2(0.0f))
                                            : glm::vec2(0.0f);
                const glm::vec3 colVal = hasColors
                                             ? colorsData.sample(f, fvIdx, ptIdx, glm::vec3(1.0f))
                                             : glm::vec3(1.0f);

                SplitVertexKey key{};
                key.pointIdx = ptIdx;
                if (hasNormals) {
                    key.nx = floatBitsNormalizedZero(nVal.x);
                    key.ny = floatBitsNormalizedZero(nVal.y);
                    key.nz = floatBitsNormalizedZero(nVal.z);
                }
                if (hasUVs) {
                    key.u = floatBitsNormalizedZero(uvVal.x);
                    key.v = floatBitsNormalizedZero(uvVal.y);
                }
                if (hasColors) {
                    key.r = floatBitsNormalizedZero(colVal.r);
                    key.g = floatBitsNormalizedZero(colVal.g);
                    key.b = floatBitsNormalizedZero(colVal.b);
                }

                auto [it, inserted] = dedupMap.emplace(key, static_cast<uint32_t>(vertices.size()));
                if (inserted) {
                    const pxr::GfVec3f& p = points[ptIdx];
                    vertices.emplace_back(p[0], p[1], p[2]);
                    originalPointIndices.push_back(ptIdx);
                    if (hasNormals) {
                        normals.push_back(nVal);
                    }
                    uvs.push_back(uvVal);
                    if (hasColors) {
                        colors.push_back(colVal);
                    }
                }
                faceCornerVerts.push_back(it->second);
            }

            if (faceValid) {
                const int32_t bIdx = (faceToBucket[f] >= 0) ? faceToBucket[f] : defaultBucketIdx;
                auto& bucketIndices = buckets[static_cast<size_t>(bIdx)].indices;

                const uint32_t v0 = faceCornerVerts[0];
                for (size_t k = 1; k + 1 < faceCornerVerts.size(); ++k) {
                    const uint32_t v1 = faceCornerVerts[k];
                    const uint32_t v2 = faceCornerVerts[k + 1];
                    if (isLeftHanded) {
                        bucketIndices.push_back(v0);
                        bucketIndices.push_back(v2);
                        bucketIndices.push_back(v1);
                    } else {
                        bucketIndices.push_back(v0);
                        bucketIndices.push_back(v1);
                        bucketIndices.push_back(v2);
                    }
                }
            }

            fvCursor += static_cast<size_t>(count);
        }
    }

    // Flatten non-empty subset buckets into contiguous index buffer & SubMesh list
    std::vector<uint32_t> flatIndices;
    std::vector<SubMesh> subMeshes;

    size_t totalIndexCount = 0;
    for (const auto& b : buckets) {
        totalIndexCount += b.indices.size();
    }
    if (vertices.empty() || totalIndexCount == 0) {
        return false;
    }

    flatIndices.reserve(totalIndexCount);
    for (auto& b : buckets) {
        if (b.indices.empty()) {
            continue;
        }
        SubMesh sm;
        sm.indexOffset = static_cast<uint32_t>(flatIndices.size());
        sm.indexCount = static_cast<uint32_t>(b.indices.size());
        sm.materialIndex = b.materialIndex;
        sm.name = std::move(b.name);
        sm.materialPath = std::move(b.materialPath);

        flatIndices.insert(flatIndices.end(), b.indices.begin(), b.indices.end());
        subMeshes.push_back(std::move(sm));
    }

    // If mesh had no direct material binding, inherit primary subset material as top-level fallback
    if (meshMaterialIndex < 0 && !subMeshes.empty()) {
        meshMaterialIndex = subMeshes[0].materialIndex;
        meshMaterialPath = subMeshes[0].materialPath;
    }

    outMesh = Mesh{};
    outMesh.setName(matQueryPrim.GetName().GetString());
    outMesh.setPrimPath(matQueryPrim.GetPath().GetString());
    outMesh.setMaterialIndex(meshMaterialIndex);
    outMesh.setMaterialPath(std::move(meshMaterialPath));
    outMesh.setVertices(std::move(vertices));
    outMesh.setIndices(std::move(flatIndices));
    outMesh.setUVs(std::move(uvs));
    if (hasColors) {
        outMesh.setColors(std::move(colors));
    }
    outMesh.setSubMeshes(std::move(subMeshes));
    outMesh.setOriginalPointIndices(std::move(originalPointIndices));

    if (hasNormals && normals.size() == outMesh.getVertexCount()) {
        // Normalize authored normals defensively
        for (auto& n : normals) {
            const float len = glm::length(n);
            if (len > 1e-8f) {
                n /= len;
            } else {
                n = glm::vec3(0.0f, 1.0f, 0.0f);
            }
        }
        outMesh.setNormals(std::move(normals));
    } else {
        outMesh.computeNormals();
    }

    outMesh.computeTangents();
    outMesh.computeBounds();
    return outMesh.isValid();
}

} // namespace usd_vk
