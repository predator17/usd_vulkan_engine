#include "mesh_extractor.hpp"

#include "core/logger.hpp"
#include "material_extractor.hpp"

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

#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace usd_vk {

namespace {

enum class InterpMode { None = 0, Constant, Uniform, Varying, Vertex, FaceVarying };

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

template <typename T> struct PrimvarData {
    std::vector<T> values;
    std::vector<int> indices;
    InterpMode interp = InterpMode::None;
    bool indexed = false;

    bool isValid() const { return interp != InterpMode::None && !values.empty(); }

    bool requiresSplit() const {
        return isValid() && (interp == InterpMode::Uniform || interp == InterpMode::FaceVarying);
    }

    T sample(size_t faceIdx, size_t faceVertIdx, size_t pointIdx, const T& fallback) const {
        if (!isValid()) {
            return fallback;
        }

        size_t slot = 0;
        switch (interp) {
        case InterpMode::Constant: slot = 0; break;
        case InterpMode::Uniform: slot = faceIdx; break;
        case InterpMode::Varying:
        case InterpMode::Vertex: slot = pointIdx; break;
        case InterpMode::FaceVarying: slot = faceVertIdx; break;
        case InterpMode::None: return fallback;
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

    size_t logicalSize() const { return indexed ? indices.size() : values.size(); }

    T atSlot(size_t slot, const T& fallback) const {
        if (!isValid()) {
            return fallback;
        }
        if (indexed) {
            if (indices.empty()) {
                return fallback;
            }
            const size_t clampedSlot = std::min(slot, indices.size() - 1);
            const int mapped = indices[clampedSlot];
            if (mapped < 0 || static_cast<size_t>(mapped) >= values.size()) {
                return fallback;
            }
            return values[static_cast<size_t>(mapped)];
        }
        if (values.empty()) {
            return fallback;
        }
        return values[std::min(slot, values.size() - 1)];
    }
};

inline bool isFiniteVec3(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

inline glm::vec3 sanitizeVec3(const glm::vec3& v, const glm::vec3& fallback) {
    return isFiniteVec3(v) ? v : fallback;
}

inline glm::vec2 sanitizeVec2(const glm::vec2& v, const glm::vec2& fallback = glm::vec2(0.0f)) {
    return (std::isfinite(v.x) && std::isfinite(v.y)) ? v : fallback;
}

// 2D ear-clipping triangulation for arbitrary (possibly concave) n-gons (count > 4)
// projected onto the polygon's Newell plane; falls back cleanly to fan triangulation if degenerate.
void triangulatePolygonIndices(const std::vector<glm::vec3>& vertices, const std::vector<uint32_t>& polyVerts,
                               bool isLeftHanded, std::vector<uint32_t>& outIndices) {
    const size_t n = polyVerts.size();
    if (n < 3) {
        return;
    }

    auto emitTri = [&](uint32_t a, uint32_t b, uint32_t c) {
        if (isLeftHanded) {
            outIndices.push_back(a);
            outIndices.push_back(c);
            outIndices.push_back(b);
        } else {
            outIndices.push_back(a);
            outIndices.push_back(b);
            outIndices.push_back(c);
        }
    };

    if (n <= 4) {
        const uint32_t v0 = polyVerts[0];
        for (size_t k = 1; k + 1 < n; ++k) {
            emitTri(v0, polyVerts[k], polyVerts[k + 1]);
        }
        return;
    }

    // Compute Newell polygon normal to build a stable 2D projection basis
    glm::vec3 polyNormal(0.0f);
    for (size_t i = 0; i < n; ++i) {
        const glm::vec3& curr = vertices[polyVerts[i]];
        const glm::vec3& next = vertices[polyVerts[(i + 1) % n]];
        polyNormal.x += (curr.y - next.y) * (curr.z + next.z);
        polyNormal.y += (curr.z - next.z) * (curr.x + next.x);
        polyNormal.z += (curr.x - next.x) * (curr.y + next.y);
    }
    const float nLen = glm::length(polyNormal);
    if (!std::isfinite(nLen) || nLen <= 1e-8f) {
        const uint32_t v0 = polyVerts[0];
        for (size_t k = 1; k + 1 < n; ++k) {
            emitTri(v0, polyVerts[k], polyVerts[k + 1]);
        }
        return;
    }
    polyNormal /= nLen;
    const glm::vec3 refAxis =
        (std::abs(polyNormal.y) < 0.9f) ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 axisU = glm::normalize(glm::cross(refAxis, polyNormal));
    const glm::vec3 axisV = glm::cross(polyNormal, axisU);

    std::vector<glm::vec2> pts2D(n);
    for (size_t i = 0; i < n; ++i) {
        const glm::vec3& p = vertices[polyVerts[i]];
        pts2D[i] = glm::vec2(glm::dot(p, axisU), glm::dot(p, axisV));
    }

    auto cross2D = [](const glm::vec2& a, const glm::vec2& b, const glm::vec2& c) {
        return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    };

    // Determine 2D winding sign (positive = CCW)
    float signedArea2 = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const glm::vec2& a = pts2D[i];
        const glm::vec2& b = pts2D[(i + 1) % n];
        signedArea2 += a.x * b.y - b.x * a.y;
    }
    const float windingSign = (signedArea2 >= 0.0f) ? 1.0f : -1.0f;

    std::vector<size_t> rem(n);
    for (size_t i = 0; i < n; ++i) {
        rem[i] = i;
    }

    auto pointInTri2D = [&](const glm::vec2& p, const glm::vec2& a, const glm::vec2& b, const glm::vec2& c) {
        const float c1 = cross2D(a, b, p) * windingSign;
        const float c2 = cross2D(b, c, p) * windingSign;
        const float c3 = cross2D(c, a, p) * windingSign;
        return (c1 >= -1e-6f) && (c2 >= -1e-6f) && (c3 >= -1e-6f);
    };

    std::vector<uint32_t> clipped;
    clipped.reserve((n - 2) * 3u);

    size_t guard = n * n;
    while (rem.size() > 3 && guard-- > 0) {
        bool earFound = false;
        const size_t m = rem.size();
        for (size_t i = 0; i < m; ++i) {
            const size_t iPrev = rem[(i + m - 1) % m];
            const size_t iCurr = rem[i];
            const size_t iNext = rem[(i + 1) % m];

            const glm::vec2& a = pts2D[iPrev];
            const glm::vec2& b = pts2D[iCurr];
            const glm::vec2& c = pts2D[iNext];

            if (cross2D(a, b, c) * windingSign <= 1e-7f) {
                continue; // Reflex or collinear
            }

            bool containsOther = false;
            for (size_t j = 0; j < m; ++j) {
                const size_t idx = rem[j];
                if (idx == iPrev || idx == iCurr || idx == iNext) {
                    continue;
                }
                if (pointInTri2D(pts2D[idx], a, b, c)) {
                    containsOther = true;
                    break;
                }
            }
            if (containsOther) {
                continue;
            }

            clipped.push_back(polyVerts[iPrev]);
            clipped.push_back(polyVerts[iCurr]);
            clipped.push_back(polyVerts[iNext]);
            rem.erase(rem.begin() + static_cast<std::ptrdiff_t>(i));
            earFound = true;
            break;
        }
        if (!earFound) {
            break;
        }
    }

    if (rem.size() == 3) {
        clipped.push_back(polyVerts[rem[0]]);
        clipped.push_back(polyVerts[rem[1]]);
        clipped.push_back(polyVerts[rem[2]]);
        for (size_t t = 0; t + 2 < clipped.size(); t += 3) {
            emitTri(clipped[t], clipped[t + 1], clipped[t + 2]);
        }
    } else {
        // Fallback to fan triangulation for self-intersecting / degenerate n-gons
        const uint32_t v0 = polyVerts[0];
        for (size_t k = 1; k + 1 < n; ++k) {
            emitTri(v0, polyVerts[k], polyVerts[k + 1]);
        }
    }
}

bool readFloatPrimvar(const pxr::UsdGeomPrimvar& pv, pxr::UsdTimeCode timeCode, PrimvarData<float>& out) {
    if (!pv || !pv.HasValue()) {
        return false;
    }

    pxr::VtFloatArray arr;
    if (pv.Get(&arr, timeCode) && !arr.empty()) {
        out.values.assign(arr.begin(), arr.end());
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

    // Scalar constant primvar fallback (float / double)
    float scalarF = 0.0f;
    if (pv.Get(&scalarF, timeCode)) {
        out.values = {scalarF};
        out.interp = InterpMode::Constant;
        out.indexed = false;
        return true;
    }
    double scalarD = 0.0;
    if (pv.Get(&scalarD, timeCode)) {
        out.values = {static_cast<float>(scalarD)};
        out.interp = InterpMode::Constant;
        out.indexed = false;
        return true;
    }

    return false;
}

bool readVec3Primvar(const pxr::UsdGeomPrimvar& pv, pxr::UsdTimeCode timeCode, PrimvarData<glm::vec3>& out) {
    if (!pv || !pv.HasValue()) {
        return false;
    }

    pxr::VtVec3fArray arr;
    if (pv.Get(&arr, timeCode) && !arr.empty()) {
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

    // Scalar constant primvar fallback (GfVec3f / GfVec3d)
    pxr::GfVec3f scalarV3f(0.0f);
    if (pv.Get(&scalarV3f, timeCode)) {
        out.values = {glm::vec3(scalarV3f[0], scalarV3f[1], scalarV3f[2])};
        out.interp = InterpMode::Constant;
        out.indexed = false;
        return true;
    }
    pxr::GfVec3d scalarV3d(0.0);
    if (pv.Get(&scalarV3d, timeCode)) {
        out.values = {glm::vec3(static_cast<float>(scalarV3d[0]), static_cast<float>(scalarV3d[1]),
                                static_cast<float>(scalarV3d[2]))};
        out.interp = InterpMode::Constant;
        out.indexed = false;
        return true;
    }

    return false;
}

bool readVec2Primvar(const pxr::UsdGeomPrimvar& pv, pxr::UsdTimeCode timeCode, PrimvarData<glm::vec2>& out) {
    if (!pv || !pv.HasValue()) {
        return false;
    }

    pxr::VtVec2fArray arr;
    if (pv.Get(&arr, timeCode) && !arr.empty()) {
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

    // Scalar constant primvar fallback (GfVec2f / GfVec2d)
    pxr::GfVec2f scalarV2f(0.0f);
    if (pv.Get(&scalarV2f, timeCode)) {
        out.values = {glm::vec2(scalarV2f[0], scalarV2f[1])};
        out.interp = InterpMode::Constant;
        out.indexed = false;
        return true;
    }
    pxr::GfVec2d scalarV2d(0.0);
    if (pv.Get(&scalarV2d, timeCode)) {
        out.values = {glm::vec2(static_cast<float>(scalarV2d[0]), static_cast<float>(scalarV2d[1]))};
        out.interp = InterpMode::Constant;
        out.indexed = false;
        return true;
    }

    return false;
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

std::string stripPrimvarsPrefixLocal(const std::string& name) {
    static constexpr const char* kPrefix = "primvars:";
    if (name.rfind(kPrefix, 0) == 0) {
        return name.substr(9);
    }
    return name;
}

bool readPreferredUvPrimvar(const pxr::UsdGeomPrimvarsAPI& primvarsAPI, pxr::UsdTimeCode timeCode,
                            const std::string& preferredUvPrimvar, const pxr::UsdPrim& matQueryPrim,
                            bool allowMaterialLookup, PrimvarData<glm::vec2>& outUvs) {
    std::string effectivePref = stripPrimvarsPrefixLocal(preferredUvPrimvar);
    if (effectivePref.empty() && allowMaterialLookup && matQueryPrim.IsValid()) {
        const pxr::UsdShadeMaterial boundMat = MaterialExtractor::computeBoundMaterial(matQueryPrim);
        if (boundMat && boundMat.GetPrim().IsValid()) {
            effectivePref = stripPrimvarsPrefixLocal(MaterialExtractor::extractUvPrimvarName(boundMat, timeCode));
        }
    }

    if (!effectivePref.empty()) {
        if (readVec2Primvar(primvarsAPI.GetPrimvar(pxr::TfToken(effectivePref)), timeCode, outUvs)) {
            return true;
        }
    }

    static const char* kUVNames[] = {"st", "st0", "UVMap", "perfuv", "uv", "map1", "texcoord"};
    for (const char* uvName : kUVNames) {
        if (readVec2Primvar(primvarsAPI.GetPrimvar(pxr::TfToken(uvName)), timeCode, outUvs)) {
            return true;
        }
    }

    for (const pxr::UsdGeomPrimvar& pv : primvarsAPI.GetPrimvarsWithValues()) {
        const pxr::SdfValueTypeName typeName = pv.GetTypeName();
        if (typeName == pxr::SdfValueTypeNames->TexCoord2fArray || typeName == pxr::SdfValueTypeNames->Float2Array) {
            if (readVec2Primvar(pv, timeCode, outUvs)) {
                return true;
            }
        }
    }

    // Fallback: combine separate scalar primvars:surfaceU + primvars:surfaceV (used by ALab raw procedurals)
    PrimvarData<float> surfU;
    PrimvarData<float> surfV;
    if (readFloatPrimvar(primvarsAPI.GetPrimvar(pxr::TfToken("surfaceU")), timeCode, surfU) &&
        readFloatPrimvar(primvarsAPI.GetPrimvar(pxr::TfToken("surfaceV")), timeCode, surfV) &&
        surfU.interp == surfV.interp) {
        const size_t n = std::min(surfU.logicalSize(), surfV.logicalSize());
        if (n > 0) {
            outUvs = PrimvarData<glm::vec2>{};
            outUvs.interp = surfU.interp;
            outUvs.indexed = false;
            outUvs.values.resize(n);
            for (size_t i = 0; i < n; ++i) {
                outUvs.values[i] = glm::vec2(surfU.atSlot(i, 0.0f), surfV.atSlot(i, 0.0f));
            }
            return true;
        }
    }

    return false;
}

size_t computeCurveSegmentCount(int rawCount, bool isLinear, bool isPeriodic, bool isPinned, size_t vstep) {
    if (rawCount <= 0) {
        return 0;
    }
    const size_t numVerts = static_cast<size_t>(rawCount);
    if (isLinear) {
        if (isPeriodic) {
            return (numVerts >= 3) ? numVerts : 0;
        }
        return (numVerts >= 2) ? (numVerts - 1) : 0;
    }
    if (isPinned) {
        return (numVerts >= 2) ? (numVerts - 1) : 0;
    }
    if (isPeriodic) {
        return (numVerts >= 3 && (numVerts % vstep) == 0) ? (numVerts / vstep) : 0;
    }
    return (numVerts >= 4) ? ((numVerts - 4) / vstep + 1) : 0;
}

} // namespace

bool MeshExtractor::extract(const pxr::UsdGeomMesh& usdMesh, Mesh& outMesh, pxr::UsdTimeCode timeCode,
                            const MaterialResolver& materialResolver, const pxr::UsdPrim& bindingPrim,
                            const std::string& preferredUvPrimvar) {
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
        !usdMesh.GetFaceVertexIndicesAttr().Get(&faceVertexIndices, timeCode) || faceVertexCounts.empty() ||
        faceVertexIndices.empty()) {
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
    readPreferredUvPrimvar(primvarsAPI, timeCode, preferredUvPrimvar, matQueryPrim, !materialResolver, uvsData);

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

    // Collect UsdGeomSubset face bindings (familyName = "materialBind") & UsdGeomMesh holeIndices
    const size_t numFaces = faceVertexCounts.size();
    std::vector<uint8_t> isHoleFace(numFaces, 0u);
    {
        pxr::VtIntArray holeIndices;
        if (usdMesh.GetHoleIndicesAttr().Get(&holeIndices, timeCode)) {
            for (int hIdx : holeIndices) {
                if (hIdx >= 0 && static_cast<size_t>(hIdx) < numFaces) {
                    isHoleFace[static_cast<size_t>(hIdx)] = 1u;
                }
            }
        }
    }
    std::vector<int32_t> faceToBucket(numFaces, -1);
    std::vector<SubsetBucket> buckets;

    const pxr::UsdGeomImageable subsetOwner(matQueryPrim);
    const std::vector<pxr::UsdGeomSubset> subsets =
        pxr::UsdGeomSubset::GetGeomSubsets(subsetOwner, pxr::UsdGeomTokens->face, pxr::UsdShadeTokens->materialBind);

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
    const bool needSplit = normalsData.requiresSplit() || uvsData.requiresSplit() || colorsData.requiresSplit();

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
        std::vector<uint8_t> pointFinite(ptCount, 1u);
        for (size_t i = 0; i < ptCount; ++i) {
            const glm::vec3 p(points[i][0], points[i][1], points[i][2]);
            if (isFiniteVec3(p)) {
                vertices[i] = p;
            } else {
                vertices[i] = glm::vec3(0.0f);
                pointFinite[i] = 0u;
            }
            originalPointIndices[i] = static_cast<uint32_t>(i);
        }

        if (hasNormals) {
            normals.resize(ptCount);
            for (size_t i = 0; i < ptCount; ++i) {
                normals[i] =
                    sanitizeVec3(normalsData.sample(0, 0, i, glm::vec3(0.0f, 1.0f, 0.0f)), glm::vec3(0.0f, 1.0f, 0.0f));
            }
        }

        uvs.resize(ptCount, glm::vec2(0.0f));
        if (hasUVs) {
            for (size_t i = 0; i < ptCount; ++i) {
                uvs[i] = sanitizeVec2(uvsData.sample(0, 0, i, glm::vec2(0.0f)));
            }
        }

        if (hasColors) {
            colors.resize(ptCount);
            for (size_t i = 0; i < ptCount; ++i) {
                colors[i] = sanitizeVec3(colorsData.sample(0, 0, i, glm::vec3(1.0f)), glm::vec3(1.0f));
            }
        }

        // Triangulate non-hole faces into their assigned subset buckets
        std::vector<uint32_t> polyVerts;
        size_t fvCursor = 0;
        for (size_t f = 0; f < numFaces; ++f) {
            const int count = faceVertexCounts[f];
            if (count < 3 || fvCursor + static_cast<size_t>(count) > faceVertexIndices.size()) {
                fvCursor += (count > 0) ? static_cast<size_t>(count) : 0;
                continue;
            }
            if (isHoleFace[f]) {
                fvCursor += static_cast<size_t>(count);
                continue;
            }

            polyVerts.clear();
            polyVerts.reserve(static_cast<size_t>(count));
            bool faceValid = true;
            for (int c = 0; c < count; ++c) {
                const int rawIdx = faceVertexIndices[fvCursor + static_cast<size_t>(c)];
                if (rawIdx < 0 || static_cast<size_t>(rawIdx) >= ptCount || !pointFinite[static_cast<size_t>(rawIdx)]) {
                    faceValid = false;
                    break;
                }
                polyVerts.push_back(static_cast<uint32_t>(rawIdx));
            }

            if (faceValid) {
                const int32_t bIdx = (faceToBucket[f] >= 0) ? faceToBucket[f] : defaultBucketIdx;
                triangulatePolygonIndices(vertices, polyVerts, isLeftHanded,
                                          buckets[static_cast<size_t>(bIdx)].indices);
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
            if (isHoleFace[f]) {
                fvCursor += static_cast<size_t>(count);
                continue;
            }

            // Pre-validate all face vertex indices & finiteness BEFORE inserting any split vertices
            // so malformed faces never leave orphaned vertices in the vertex buffer.
            bool faceValid = true;
            for (int c = 0; c < count; ++c) {
                const int rawPtIdx = faceVertexIndices[fvCursor + static_cast<size_t>(c)];
                if (rawPtIdx < 0 || static_cast<size_t>(rawPtIdx) >= ptCount) {
                    faceValid = false;
                    break;
                }
                const pxr::GfVec3f& p = points[static_cast<size_t>(rawPtIdx)];
                if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) {
                    faceValid = false;
                    break;
                }
            }
            if (!faceValid) {
                fvCursor += static_cast<size_t>(count);
                continue;
            }

            faceCornerVerts.clear();
            faceCornerVerts.reserve(static_cast<size_t>(count));

            for (int c = 0; c < count; ++c) {
                const size_t fvIdx = fvCursor + static_cast<size_t>(c);
                const uint32_t ptIdx = static_cast<uint32_t>(faceVertexIndices[fvIdx]);

                const glm::vec3 nVal =
                    hasNormals ? sanitizeVec3(normalsData.sample(f, fvIdx, ptIdx, glm::vec3(0.0f, 1.0f, 0.0f)),
                                              glm::vec3(0.0f, 1.0f, 0.0f))
                               : glm::vec3(0.0f);
                const glm::vec2 uvVal =
                    hasUVs ? sanitizeVec2(uvsData.sample(f, fvIdx, ptIdx, glm::vec2(0.0f))) : glm::vec2(0.0f);
                const glm::vec3 colVal =
                    hasColors ? sanitizeVec3(colorsData.sample(f, fvIdx, ptIdx, glm::vec3(1.0f)), glm::vec3(1.0f))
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

            const int32_t bIdx = (faceToBucket[f] >= 0) ? faceToBucket[f] : defaultBucketIdx;
            triangulatePolygonIndices(vertices, faceCornerVerts, isLeftHanded,
                                      buckets[static_cast<size_t>(bIdx)].indices);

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

    // In OpenUSD UsdGeomMesh, subdivisionScheme defaults to "catmullClark" (smooth surface);
    // only smooth C1/C2 subdivision schemes ("catmullClark" / "loop") weld generated normals
    // across UV/primvar splits, while polygonal "none" and piecewise-flat "bilinear" keep creases.
    pxr::TfToken subdivScheme = pxr::UsdGeomTokens->catmullClark;
    if (!usdMesh.GetSubdivisionSchemeAttr().Get(&subdivScheme) || subdivScheme.IsEmpty()) {
        subdivScheme = pxr::UsdGeomTokens->catmullClark;
    }
    const bool smoothSubdiv =
        (subdivScheme == pxr::UsdGeomTokens->catmullClark || subdivScheme == pxr::UsdGeomTokens->loop);
    outMesh.setSmoothNormalsAcrossSeams(smoothSubdiv);

    // Inspect subdivision creases & corners so sharp creased points (sharpness > 0) are NOT welded across splits.
    if (smoothSubdiv && !hasNormals) {
        std::vector<uint8_t> creasedPoints(points.size(), 0u);
        bool anyCreased = false;
        auto markPoint = [&](int rawIdx) {
            if (rawIdx >= 0 && static_cast<size_t>(rawIdx) < creasedPoints.size()) {
                creasedPoints[static_cast<size_t>(rawIdx)] = 1u;
                anyCreased = true;
            }
        };

        pxr::VtIntArray creaseIndices;
        pxr::VtIntArray creaseLengths;
        pxr::VtFloatArray creaseSharpnesses;
        if (usdMesh.GetCreaseIndicesAttr().Get(&creaseIndices, timeCode) &&
            usdMesh.GetCreaseLengthsAttr().Get(&creaseLengths, timeCode) &&
            usdMesh.GetCreaseSharpnessesAttr().Get(&creaseSharpnesses, timeCode) && !creaseIndices.empty() &&
            !creaseLengths.empty() && !creaseSharpnesses.empty()) {
            size_t totalCreaseEdges = 0u;
            for (int len : creaseLengths) {
                if (len > 1) {
                    totalCreaseEdges += static_cast<size_t>(len - 1);
                }
            }
            const bool perChainSharpness = (creaseSharpnesses.size() == creaseLengths.size());
            const bool perEdgeSharpness = (!perChainSharpness && creaseSharpnesses.size() == totalCreaseEdges);
            const bool singleConstantSharpness =
                (!perChainSharpness && !perEdgeSharpness && creaseSharpnesses.size() == 1u);

            size_t idxCursor = 0u;
            size_t edgeCursor = 0u;
            for (size_t c = 0u; c < creaseLengths.size(); ++c) {
                const int len = creaseLengths[c];
                if (len <= 0) {
                    continue;
                }
                const size_t uLen = static_cast<size_t>(len);
                if (idxCursor + uLen > creaseIndices.size()) {
                    break;
                }
                if (uLen >= 2u) {
                    if (perChainSharpness || singleConstantSharpness) {
                        const float s = perChainSharpness ? creaseSharpnesses[c] : creaseSharpnesses[0];
                        // OpenUSD/OpenSubdiv encode infinitely sharp creases as +inf; accept +inf while rejecting NaN.
                        if (!std::isnan(s) && s > 0.0f) {
                            for (size_t k = 0u; k < uLen; ++k) {
                                markPoint(creaseIndices[idxCursor + k]);
                            }
                        }
                    } else if (perEdgeSharpness) {
                        for (size_t e = 0u; e + 1u < uLen && edgeCursor < creaseSharpnesses.size(); ++e, ++edgeCursor) {
                            const float s = creaseSharpnesses[edgeCursor];
                            if (!std::isnan(s) && s > 0.0f) {
                                markPoint(creaseIndices[idxCursor + e]);
                                markPoint(creaseIndices[idxCursor + e + 1u]);
                            }
                        }
                    }
                }
                idxCursor += uLen;
            }
        }

        pxr::VtIntArray cornerIndices;
        pxr::VtFloatArray cornerSharpnesses;
        if (usdMesh.GetCornerIndicesAttr().Get(&cornerIndices, timeCode) &&
            usdMesh.GetCornerSharpnessesAttr().Get(&cornerSharpnesses, timeCode) && !cornerIndices.empty() &&
            !cornerSharpnesses.empty()) {
            const bool singleConstantCorner = (cornerSharpnesses.size() == 1u);
            for (size_t i = 0u; i < cornerIndices.size(); ++i) {
                const float s = singleConstantCorner ? cornerSharpnesses[0]
                                                     : (i < cornerSharpnesses.size() ? cornerSharpnesses[i] : 0.0f);
                if (!std::isnan(s) && s > 0.0f) {
                    markPoint(cornerIndices[i]);
                }
            }
        }

        if (anyCreased) {
            const auto& origPts = outMesh.getOriginalPointIndices();
            std::vector<uint8_t> creasedVertexMask(outMesh.getVertexCount(), 0u);
            for (size_t v = 0u; v < origPts.size() && v < creasedVertexMask.size(); ++v) {
                const uint32_t ptIdx = origPts[v];
                if (ptIdx < creasedPoints.size() && creasedPoints[ptIdx] != 0u) {
                    creasedVertexMask[v] = 1u;
                }
            }
            outMesh.setCreasedVertexMask(std::move(creasedVertexMask));
        }
    }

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

namespace {

void evalCubicBasisWeights(const pxr::TfToken& basis, float u, float w[4], float dw[4]) {
    const float u2 = u * u;
    const float u3 = u2 * u;

    if (basis == pxr::UsdGeomTokens->bspline) {
        const float omt = 1.0f - u;
        w[0] = (omt * omt * omt) / 6.0f;
        w[1] = (3.0f * u3 - 6.0f * u2 + 4.0f) / 6.0f;
        w[2] = (-3.0f * u3 + 3.0f * u2 + 3.0f * u + 1.0f) / 6.0f;
        w[3] = u3 / 6.0f;

        dw[0] = -0.5f * omt * omt;
        dw[1] = 0.5f * (3.0f * u2 - 4.0f * u);
        dw[2] = 0.5f * (-3.0f * u2 + 2.0f * u + 1.0f);
        dw[3] = 0.5f * u2;
    } else if (basis == pxr::UsdGeomTokens->catmullRom) {
        w[0] = 0.5f * (-u3 + 2.0f * u2 - u);
        w[1] = 0.5f * (3.0f * u3 - 5.0f * u2 + 2.0f);
        w[2] = 0.5f * (-3.0f * u3 + 4.0f * u2 + u);
        w[3] = 0.5f * (u3 - u2);

        dw[0] = 0.5f * (-3.0f * u2 + 4.0f * u - 1.0f);
        dw[1] = 0.5f * (9.0f * u2 - 10.0f * u);
        dw[2] = 0.5f * (-9.0f * u2 + 8.0f * u + 1.0f);
        dw[3] = 0.5f * (3.0f * u2 - 2.0f * u);
    } else {
        // Bezier (default)
        const float omt = 1.0f - u;
        w[0] = omt * omt * omt;
        w[1] = 3.0f * omt * omt * u;
        w[2] = 3.0f * omt * u2;
        w[3] = u3;

        dw[0] = -3.0f * omt * omt;
        dw[1] = 3.0f * omt * (1.0f - 3.0f * u);
        dw[2] = 3.0f * u * (2.0f - 3.0f * u);
        dw[3] = 3.0f * u2;
    }
}

template <typename T>
T evalCubicControlValue(const PrimvarData<T>& data, size_t vertexOffset, size_t numVerts, int localIdx, bool isPeriodic,
                        bool isPinned, const T& fallback) {
    if (numVerts == 0) {
        return fallback;
    }
    if (isPinned && numVerts >= 2) {
        if (localIdx < 0) {
            const T v0 = data.atSlot(vertexOffset, fallback);
            const T v1 = data.atSlot(vertexOffset + 1, fallback);
            return v0 * 2.0f - v1;
        }
        if (static_cast<size_t>(localIdx) >= numVerts) {
            const T vn1 = data.atSlot(vertexOffset + numVerts - 1, fallback);
            const T vn2 = data.atSlot(vertexOffset + numVerts - 2, fallback);
            return vn1 * 2.0f - vn2;
        }
        return data.atSlot(vertexOffset + static_cast<size_t>(localIdx), fallback);
    }
    if (isPeriodic) {
        const size_t wrapped = static_cast<size_t>(
            (localIdx % static_cast<int>(numVerts) + static_cast<int>(numVerts)) % static_cast<int>(numVerts));
        return data.atSlot(vertexOffset + wrapped, fallback);
    }
    const size_t clamped = static_cast<size_t>(std::clamp(localIdx, 0, static_cast<int>(numVerts) - 1));
    return data.atSlot(vertexOffset + clamped, fallback);
}

template <typename T>
T sampleCurvePrimvar(const PrimvarData<T>& data, size_t curveIdx, size_t vertexOffset, size_t numVerts,
                     size_t varyingOffset, size_t numSegments, size_t segIdx, float u, bool isLinear, bool isPeriodic,
                     bool isPinned, const pxr::TfToken& basis, size_t vstep, const T& fallback) {
    if (!data.isValid()) {
        return fallback;
    }

    switch (data.interp) {
    case InterpMode::Constant: return data.atSlot(0, fallback);
    case InterpMode::Uniform: return data.atSlot(curveIdx, fallback);
    case InterpMode::Varying:
    case InterpMode::FaceVarying: {
        const size_t s0 = varyingOffset + segIdx;
        const size_t nextSeg = isPeriodic ? ((segIdx + 1) % numSegments) : (segIdx + 1);
        const size_t s1 = varyingOffset + nextSeg;
        return glm::mix(data.atSlot(s0, fallback), data.atSlot(s1, fallback), u);
    }
    case InterpMode::Vertex: {
        if (isLinear) {
            const size_t i0 = vertexOffset + segIdx;
            const size_t nextV = isPeriodic ? ((segIdx + 1) % numVerts) : std::min(segIdx + 1, numVerts - 1);
            const size_t i1 = vertexOffset + nextV;
            return glm::mix(data.atSlot(i0, fallback), data.atSlot(i1, fallback), u);
        }
        float w[4]{};
        float dw[4]{};
        evalCubicBasisWeights(basis, u, w, dw);
        const int baseIdx = isPinned ? (static_cast<int>(segIdx) - 1) : static_cast<int>(segIdx * vstep);
        const T cv0 = evalCubicControlValue(data, vertexOffset, numVerts, baseIdx + 0, isPeriodic, isPinned, fallback);
        const T cv1 = evalCubicControlValue(data, vertexOffset, numVerts, baseIdx + 1, isPeriodic, isPinned, fallback);
        const T cv2 = evalCubicControlValue(data, vertexOffset, numVerts, baseIdx + 2, isPeriodic, isPinned, fallback);
        const T cv3 = evalCubicControlValue(data, vertexOffset, numVerts, baseIdx + 3, isPeriodic, isPinned, fallback);
        return cv0 * w[0] + cv1 * w[1] + cv2 * w[2] + cv3 * w[3];
    }
    case InterpMode::None: return fallback;
    }
    return fallback;
}

glm::vec3 evalCurvePointControl(const pxr::VtVec3fArray& pts, size_t vertexOffset, size_t numVerts, int localIdx,
                                bool isPeriodic, bool isPinned) {
    auto getPt = [&](size_t idx) -> glm::vec3 {
        const pxr::GfVec3f& p = pts[vertexOffset + idx];
        return glm::vec3(p[0], p[1], p[2]);
    };

    if (isPinned && numVerts >= 2) {
        if (localIdx < 0) {
            return getPt(0) * 2.0f - getPt(1);
        }
        if (static_cast<size_t>(localIdx) >= numVerts) {
            return getPt(numVerts - 1) * 2.0f - getPt(numVerts - 2);
        }
        return getPt(static_cast<size_t>(localIdx));
    }
    if (isPeriodic) {
        const int n = static_cast<int>(numVerts);
        const size_t wrapped = static_cast<size_t>((localIdx % n + n) % n);
        return getPt(wrapped);
    }
    const size_t clamped = static_cast<size_t>(std::clamp(localIdx, 0, static_cast<int>(numVerts) - 1));
    return getPt(clamped);
}

glm::vec3 orthonormalPerp(const glm::vec3& axis) {
    // Duff et al. (2017) "Building an Orthonormal Basis, Revisited" (JCGT 6(1)):
    // Continuous branchless orthonormal tangent without the discontinuous |axis.y| < 0.9 pop.
    const float len = glm::length(axis);
    if (len <= 1e-6f) {
        return glm::vec3(1.0f, 0.0f, 0.0f);
    }
    const glm::vec3 n = axis / len;
    const float sign = std::copysign(1.0f, n.z);
    const float a = -1.0f / (sign + n.z);
    const float b = n.x * n.y * a;
    return glm::vec3(1.0f + sign * n.x * n.x * a, sign * b, -sign * n.x);
}

glm::vec3 rotateVectorAroundAxis(const glm::vec3& v, const glm::vec3& axis, float angleRad) {
    const float c = std::cos(angleRad);
    const float s = std::sin(angleRad);
    return v * c + glm::cross(axis, v) * s + axis * (glm::dot(axis, v) * (1.0f - c));
}

glm::mat3 buildRotationFromYToNormal(const glm::vec3& targetNormal) {
    const float len = glm::length(targetNormal);
    if (len < 1e-6f) {
        return glm::mat3(1.0f);
    }
    const glm::vec3 yAxis = targetNormal / len;
    const glm::vec3 xAxis = orthonormalPerp(yAxis);
    const glm::vec3 zAxis = glm::cross(xAxis, yAxis);
    return glm::mat3(xAxis, yAxis, zAxis);
}

struct CurveSample {
    glm::vec3 position{0.0f};
    glm::vec3 tangent{0.0f, 1.0f, 0.0f};
    glm::vec3 authoredNormal{0.0f};
    glm::vec3 color{1.0f};
    glm::vec2 uv{0.0f};
    float radius = 0.01f;
    float vParam = 0.0f;
    uint32_t sourcePointIdx = 0;
};

} // namespace

bool MeshExtractor::estimateBasisCurvesStats(const pxr::UsdGeomBasisCurves& usdCurves, pxr::UsdTimeCode timeCode,
                                             uint64_t& outCurveCount, uint64_t& outSegmentCount) {
    outCurveCount = 0;
    outSegmentCount = 0;

    if (!usdCurves || !usdCurves.GetPrim().IsValid()) {
        return false;
    }

    pxr::VtIntArray curveVertexCounts;
    if (!usdCurves.GetCurveVertexCountsAttr().Get(&curveVertexCounts, timeCode) || curveVertexCounts.empty()) {
        return false;
    }

    pxr::TfToken curveType = pxr::UsdGeomTokens->cubic;
    usdCurves.GetTypeAttr().Get(&curveType);
    const bool isLinear = (curveType == pxr::UsdGeomTokens->linear);

    pxr::TfToken basis = pxr::UsdGeomTokens->bezier;
    usdCurves.GetBasisAttr().Get(&basis);

    pxr::TfToken wrap = pxr::UsdGeomTokens->nonperiodic;
    usdCurves.GetWrapAttr().Get(&wrap);
    const bool isPeriodic = (wrap == pxr::UsdGeomTokens->periodic);
    const bool isPinned = (!isLinear && wrap == pxr::UsdGeomTokens->pinned &&
                           (basis == pxr::UsdGeomTokens->bspline || basis == pxr::UsdGeomTokens->catmullRom));

    const size_t vstep = (!isLinear && basis == pxr::UsdGeomTokens->bezier) ? 3u : 1u;

    for (size_t i = 0; i < curveVertexCounts.size(); ++i) {
        const size_t segs = computeCurveSegmentCount(curveVertexCounts[i], isLinear, isPeriodic, isPinned, vstep);
        if (segs > 0) {
            ++outCurveCount;
            outSegmentCount += static_cast<uint64_t>(segs);
        }
    }

    return outSegmentCount > 0;
}

bool MeshExtractor::extractBasisCurves(const pxr::UsdGeomBasisCurves& usdCurves, Mesh& outMesh,
                                       pxr::UsdTimeCode timeCode, const MaterialResolver& materialResolver,
                                       const pxr::UsdPrim& bindingPrim, uint32_t radialSegments,
                                       uint32_t subdivisionsPerSegment, const std::string& preferredUvPrimvar,
                                       float localToWorldScale, const std::vector<uint8_t>* lockedKeepMask,
                                       std::vector<uint8_t>* outKeepMask) {
    if (!usdCurves || !usdCurves.GetPrim().IsValid()) {
        return false;
    }

    const pxr::UsdPrim prim = usdCurves.GetPrim();
    const pxr::UsdPrim matQueryPrim = bindingPrim.IsValid() ? bindingPrim : prim;

    pxr::VtVec3fArray points;
    pxr::VtIntArray curveVertexCounts;
    if (!usdCurves.GetPointsAttr().Get(&points, timeCode) || points.empty() ||
        !usdCurves.GetCurveVertexCountsAttr().Get(&curveVertexCounts, timeCode) || curveVertexCounts.empty()) {
        return false;
    }

    pxr::TfToken curveType = pxr::UsdGeomTokens->cubic;
    usdCurves.GetTypeAttr().Get(&curveType);
    const bool isLinear = (curveType == pxr::UsdGeomTokens->linear);

    pxr::TfToken basis = pxr::UsdGeomTokens->bezier;
    usdCurves.GetBasisAttr().Get(&basis);

    pxr::TfToken wrap = pxr::UsdGeomTokens->nonperiodic;
    usdCurves.GetWrapAttr().Get(&wrap);
    const bool isPeriodic = (wrap == pxr::UsdGeomTokens->periodic);
    const bool isPinned = (!isLinear && wrap == pxr::UsdGeomTokens->pinned &&
                           (basis == pxr::UsdGeomTokens->bspline || basis == pxr::UsdGeomTokens->catmullRom));

    const size_t vstep = (!isLinear && basis == pxr::UsdGeomTokens->bezier) ? 3u : 1u;

    const pxr::UsdGeomPrimvarsAPI primvarsAPI(usdCurves);

    // Widths: primvars:widths takes precedence over widths attribute per USD spec
    PrimvarData<float> widthsData;
    if (!readFloatPrimvar(primvarsAPI.GetPrimvar(pxr::TfToken("widths")), timeCode, widthsData)) {
        pxr::VtFloatArray widthArr;
        if (usdCurves.GetWidthsAttr().Get(&widthArr, timeCode) && !widthArr.empty()) {
            widthsData.values.assign(widthArr.begin(), widthArr.end());
            widthsData.interp = parseInterpolation(usdCurves.GetWidthsInterpolation());
        }
    }

    // Normals: optional ribbon/tube frame orientation
    PrimvarData<glm::vec3> normalsData;
    if (!readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("normals")), timeCode, normalsData)) {
        pxr::VtVec3fArray normalArr;
        if (usdCurves.GetNormalsAttr().Get(&normalArr, timeCode) && !normalArr.empty()) {
            normalsData.values.resize(normalArr.size());
            for (size_t i = 0; i < normalArr.size(); ++i) {
                normalsData.values[i] = glm::vec3(normalArr[i][0], normalArr[i][1], normalArr[i][2]);
            }
            normalsData.interp = parseInterpolation(usdCurves.GetNormalsInterpolation());
        }
    }

    // DisplayColor
    PrimvarData<glm::vec3> colorsData;
    readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("displayColor")), timeCode, colorsData);

    // UVs
    PrimvarData<glm::vec2> uvsData;
    readPreferredUvPrimvar(primvarsAPI, timeCode, preferredUvPrimvar, matQueryPrim, !materialResolver, uvsData);

    int32_t materialIndex = -1;
    std::string materialPath;
    if (materialResolver) {
        auto [matIdx, matPath] = materialResolver(matQueryPrim);
        materialIndex = matIdx;
        materialPath = std::move(matPath);
    }

    const uint32_t radSegs = std::max(radialSegments, 4u);
    const uint32_t subdivs = isLinear ? 1u : std::max(subdivisionsPerSegment, 1u);
    const bool hasColors = colorsData.isValid();
    const bool hasAuthoredNormals = normalsData.isValid();
    const bool hasAuthoredUVs = uvsData.isValid();
    constexpr float kDefaultWidth = 0.02f;

    std::vector<glm::vec3> vertices;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec2> uvs;
    std::vector<glm::vec3> colors;
    std::vector<uint32_t> indices;
    std::vector<uint32_t> originalPointIndices;

    const bool useLockedMask = (lockedKeepMask != nullptr) && (lockedKeepMask->size() == curveVertexCounts.size());
    const bool enableMicroStubbleCull =
        !useLockedMask && std::isfinite(localToWorldScale) && (localToWorldScale > 0.0f);
    if (outKeepMask != nullptr) {
        outKeepMask->assign(curveVertexCounts.size(), 0u);
    }

    std::vector<CurveSample> samples;
    size_t vertexOffset = 0;
    size_t varyingOffset = 0;
    size_t evaluatedStrandCount = 0;
    size_t microStubbleStrandCount = 0;
    float maxSurvivingWorldWidth = 0.0f;

    for (size_t curveIdx = 0; curveIdx < curveVertexCounts.size(); ++curveIdx) {
        const int rawCount = curveVertexCounts[curveIdx];
        if (rawCount <= 0) {
            continue;
        }
        const size_t numVerts = static_cast<size_t>(rawCount);

        size_t numSegments = 0;
        if (isLinear) {
            if (isPeriodic) {
                numSegments = (numVerts >= 3) ? numVerts : 0;
            } else {
                numSegments = (numVerts >= 2) ? (numVerts - 1) : 0;
            }
        } else {
            if (isPinned) {
                numSegments = (numVerts >= 2) ? (numVerts - 1) : 0;
            } else if (isPeriodic) {
                numSegments = (numVerts >= 3 && (numVerts % vstep) == 0) ? (numVerts / vstep) : 0;
            } else {
                numSegments = (numVerts >= 4) ? ((numVerts - 4) / vstep + 1) : 0;
            }
        }

        const size_t varyingAdvance = (numSegments > 0) ? (isPeriodic ? numSegments : (numSegments + 1)) : 0;

        if (numSegments == 0 || vertexOffset + numVerts > points.size() ||
            (useLockedMask && (*lockedKeepMask)[curveIdx] == 0u)) {
            vertexOffset += numVerts;
            varyingOffset += varyingAdvance;
            continue;
        }

        samples.clear();
        const size_t totalSteps = numSegments * subdivs;
        samples.reserve(totalSteps + 1);
        float maxRawWidth = 0.0f;

        for (size_t seg = 0; seg < numSegments; ++seg) {
            const uint32_t stepEnd = (seg + 1 == numSegments && !isPeriodic) ? (subdivs + 1) : subdivs;
            for (uint32_t st = 0; st < stepEnd; ++st) {
                const float u = static_cast<float>(st) / static_cast<float>(subdivs);

                CurveSample smp{};
                if (isLinear) {
                    const size_t i0 = seg;
                    const size_t i1 = isPeriodic ? ((seg + 1) % numVerts) : (seg + 1);
                    const pxr::GfVec3f& gp0 = points[vertexOffset + i0];
                    const pxr::GfVec3f& gp1 = points[vertexOffset + i1];
                    const glm::vec3 p0(gp0[0], gp0[1], gp0[2]);
                    const glm::vec3 p1(gp1[0], gp1[1], gp1[2]);
                    smp.position = glm::mix(p0, p1, u);
                    smp.tangent = p1 - p0;
                    smp.sourcePointIdx = static_cast<uint32_t>(vertexOffset + ((u < 0.5f) ? i0 : i1));
                } else {
                    float w[4]{};
                    float dw[4]{};
                    evalCubicBasisWeights(basis, u, w, dw);
                    const int baseIdx = isPinned ? (static_cast<int>(seg) - 1) : static_cast<int>(seg * vstep);
                    const glm::vec3 p0 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 0, isPeriodic, isPinned);
                    const glm::vec3 p1 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 1, isPeriodic, isPinned);
                    const glm::vec3 p2 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 2, isPeriodic, isPinned);
                    const glm::vec3 p3 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 3, isPeriodic, isPinned);

                    smp.position = p0 * w[0] + p1 * w[1] + p2 * w[2] + p3 * w[3];
                    smp.tangent = p0 * dw[0] + p1 * dw[1] + p2 * dw[2] + p3 * dw[3];
                    const size_t approxLocal = std::min(static_cast<size_t>(std::max(baseIdx + 1, 0)), numVerts - 1);
                    smp.sourcePointIdx = static_cast<uint32_t>(vertexOffset + approxLocal);
                }

                const float width =
                    sampleCurvePrimvar<float>(widthsData, curveIdx, vertexOffset, numVerts, varyingOffset, numSegments,
                                              seg, u, isLinear, isPeriodic, isPinned, basis, vstep, kDefaultWidth);
                if (std::isfinite(width) && width > maxRawWidth) {
                    maxRawWidth = width;
                }
                smp.radius = std::max(width * 0.5f, 1e-4f);

                if (hasColors) {
                    smp.color = glm::max(sampleCurvePrimvar<glm::vec3>(
                                             colorsData, curveIdx, vertexOffset, numVerts, varyingOffset, numSegments,
                                             seg, u, isLinear, isPeriodic, isPinned, basis, vstep, glm::vec3(1.0f)),
                                         glm::vec3(0.0f));
                }

                if (hasAuthoredNormals) {
                    smp.authoredNormal = sampleCurvePrimvar<glm::vec3>(
                        normalsData, curveIdx, vertexOffset, numVerts, varyingOffset, numSegments, seg, u, isLinear,
                        isPeriodic, isPinned, basis, vstep, glm::vec3(0.0f));
                }

                if (hasAuthoredUVs) {
                    smp.uv = sampleCurvePrimvar<glm::vec2>(uvsData, curveIdx, vertexOffset, numVerts, varyingOffset,
                                                           numSegments, seg, u, isLinear, isPeriodic, isPinned, basis,
                                                           vstep, glm::vec2(0.0f));
                }

                samples.push_back(smp);
            }
        }

        vertexOffset += numVerts;
        varyingOffset += varyingAdvance;

        if (samples.size() < 2) {
            continue;
        }

        // Compute normalized arc-length parameter vParam & robust unit tangents
        float totalArcLen = 0.0f;
        samples[0].vParam = 0.0f;
        for (size_t s = 1; s < samples.size(); ++s) {
            totalArcLen += glm::length(samples[s].position - samples[s - 1].position);
            samples[s].vParam = totalArcLen;
        }
        if (isPeriodic) {
            totalArcLen += glm::length(samples[0].position - samples.back().position);
        }

        if (enableMicroStubbleCull) {
            ++evaluatedStrandCount;
            const float worldArcLen = totalArcLen * localToWorldScale;
            const float worldMaxWidth = maxRawWidth * localToWorldScale;
            if (worldArcLen < kMicroStubbleMaxWorldLengthMeters && worldMaxWidth < kMicroStubbleMaxWorldWidthMeters) {
                ++microStubbleStrandCount;
                continue;
            }
            maxSurvivingWorldWidth = std::max(maxSurvivingWorldWidth, worldMaxWidth);
        }

        if (outKeepMask != nullptr) {
            (*outKeepMask)[curveIdx] = 1u;
        }
        if (totalArcLen > 1e-6f) {
            for (auto& smp : samples) {
                smp.vParam /= totalArcLen;
            }
        } else {
            for (size_t s = 0; s < samples.size(); ++s) {
                samples[s].vParam = static_cast<float>(s) / static_cast<float>(samples.size() - 1);
            }
        }

        glm::vec3 lastValidTangent(0.0f, 1.0f, 0.0f);
        for (size_t s = 0; s < samples.size(); ++s) {
            float tLen = glm::length(samples[s].tangent);
            if (tLen < 1e-6f) {
                if (s + 1 < samples.size()) {
                    samples[s].tangent = samples[s + 1].position - samples[s].position;
                } else {
                    samples[s].tangent = samples[s].position - samples[s - 1].position;
                }
                tLen = glm::length(samples[s].tangent);
            }
            if (tLen > 1e-6f) {
                samples[s].tangent /= tLen;
                lastValidTangent = samples[s].tangent;
            } else {
                samples[s].tangent = lastValidTangent;
            }
        }

        // Build rotation-minimizing (Bishop / parallel transport) tubular cross-section frames
        const uint32_t ringStride = radSegs + 1u;
        const size_t ringCount = samples.size();
        const uint32_t curveBaseVert = static_cast<uint32_t>(vertices.size());

        glm::vec3 frameT = samples[0].tangent;
        glm::vec3 frameN = orthonormalPerp(frameT);
        if (hasAuthoredNormals) {
            const glm::vec3 proj = samples[0].authoredNormal - frameT * glm::dot(frameT, samples[0].authoredNormal);
            const float projLen = glm::length(proj);
            if (projLen > 1e-5f) {
                frameN = proj / projLen;
            }
        }
        glm::vec3 frameB = glm::cross(frameT, frameN);

        for (size_t s = 0; s < ringCount; ++s) {
            const CurveSample& smp = samples[s];
            const glm::vec3 curT = smp.tangent;

            if (s > 0) {
                const glm::vec3 rotAxis = glm::cross(frameT, curT);
                const float axisLen = glm::length(rotAxis);
                if (axisLen > 1e-6f) {
                    const float cosA = std::clamp(glm::dot(frameT, curT), -1.0f, 1.0f);
                    const float angle = std::acos(cosA);
                    frameN = rotateVectorAroundAxis(frameN, rotAxis / axisLen, angle);
                }
                // Re-orthogonalize against curT
                frameN = frameN - curT * glm::dot(curT, frameN);
                const float nLen = glm::length(frameN);
                frameN = (nLen > 1e-6f) ? (frameN / nLen) : orthonormalPerp(curT);

                if (hasAuthoredNormals) {
                    const glm::vec3 proj = smp.authoredNormal - curT * glm::dot(curT, smp.authoredNormal);
                    const float projLen = glm::length(proj);
                    if (projLen > 1e-5f) {
                        frameN = proj / projLen;
                    }
                }
                frameT = curT;
                frameB = glm::cross(frameT, frameN);
            }

            for (uint32_t k = 0; k <= radSegs; ++k) {
                const float frac = static_cast<float>(k) / static_cast<float>(radSegs);
                const float theta = frac * glm::two_pi<float>();
                const glm::vec3 radialDir = std::cos(theta) * frameN + std::sin(theta) * frameB;
                const float rLen = glm::length(radialDir);
                const glm::vec3 unitDir = (rLen > 1e-6f) ? (radialDir / rLen) : frameN;

                vertices.push_back(smp.position + unitDir * smp.radius);
                normals.push_back(unitDir);
                uvs.push_back(hasAuthoredUVs ? smp.uv : glm::vec2(frac, smp.vParam));
                if (hasColors) {
                    colors.push_back(smp.color);
                }
                originalPointIndices.push_back(smp.sourcePointIdx);
            }
        }

        // Emit CCW outward side-wall triangles (with B = cross(T, N), dTheta x T points +radialDir)
        const size_t ringIntervals = isPeriodic ? ringCount : (ringCount - 1);
        for (size_t s = 0; s < ringIntervals; ++s) {
            const size_t nextS = (s + 1) % ringCount;
            const uint32_t row0 = curveBaseVert + static_cast<uint32_t>(s) * ringStride;
            const uint32_t row1 = curveBaseVert + static_cast<uint32_t>(nextS) * ringStride;

            for (uint32_t k = 0; k < radSegs; ++k) {
                const uint32_t v00 = row0 + k;
                const uint32_t v01 = row0 + k + 1u;
                const uint32_t v10 = row1 + k;
                const uint32_t v11 = row1 + k + 1u;

                indices.push_back(v00);
                indices.push_back(v01);
                indices.push_back(v11);

                indices.push_back(v00);
                indices.push_back(v11);
                indices.push_back(v10);
            }
        }

        // Emit closed start and end tip caps for non-periodic curves
        if (!isPeriodic) {
            const uint32_t startCenterIdx = static_cast<uint32_t>(vertices.size());
            const CurveSample& first = samples.front();
            vertices.push_back(first.position);
            normals.push_back(-first.tangent);
            uvs.push_back(hasAuthoredUVs ? first.uv : glm::vec2(0.5f, 0.0f));
            if (hasColors) {
                colors.push_back(first.color);
            }
            originalPointIndices.push_back(first.sourcePointIdx);

            for (uint32_t k = 0; k < radSegs; ++k) {
                indices.push_back(startCenterIdx);
                indices.push_back(curveBaseVert + k + 1u);
                indices.push_back(curveBaseVert + k);
            }

            const uint32_t endCenterIdx = static_cast<uint32_t>(vertices.size());
            const CurveSample& last = samples.back();
            vertices.push_back(last.position);
            normals.push_back(last.tangent);
            uvs.push_back(hasAuthoredUVs ? last.uv : glm::vec2(0.5f, 1.0f));
            if (hasColors) {
                colors.push_back(last.color);
            }
            originalPointIndices.push_back(last.sourcePointIdx);

            const uint32_t lastRow = curveBaseVert + static_cast<uint32_t>(ringCount - 1) * ringStride;
            for (uint32_t k = 0; k < radSegs; ++k) {
                indices.push_back(endCenterIdx);
                indices.push_back(lastRow + k);
                indices.push_back(lastRow + k + 1u);
            }
        }
    }

    // Pure micro-vellus groom suppression: if >=85% of evaluated strands are sub-mm micro-stubble
    // and even the few outlier longer strands remain microscopic (< 0.16 mm), drop the entire prim
    // so stray sub-pixel vellus hairs cannot stipple underlying geometry at 1-spp.
    if (enableMicroStubbleCull && evaluatedStrandCount >= 32u &&
        microStubbleStrandCount * 100u >= evaluatedStrandCount * 85u &&
        maxSurvivingWorldWidth < kMicroStubbleMaxWorldWidthMeters) {
        if (outKeepMask != nullptr) {
            std::fill(outKeepMask->begin(), outKeepMask->end(), 0u);
        }
        return false;
    }

    if (vertices.empty() || indices.empty()) {
        return false;
    }

    SubMesh sm;
    sm.indexOffset = 0;
    sm.indexCount = static_cast<uint32_t>(indices.size());
    sm.materialIndex = materialIndex;
    sm.name = "default";
    sm.materialPath = materialPath;

    outMesh = Mesh{};
    outMesh.setName(matQueryPrim.GetName().GetString());
    outMesh.setPrimPath(matQueryPrim.GetPath().GetString());
    outMesh.setMaterialIndex(materialIndex);
    outMesh.setMaterialPath(std::move(materialPath));
    outMesh.setVertices(std::move(vertices));
    outMesh.setIndices(std::move(indices));
    outMesh.setNormals(std::move(normals));
    outMesh.setUVs(std::move(uvs));
    if (hasColors) {
        outMesh.setColors(std::move(colors));
    }
    outMesh.setSubMeshes({std::move(sm)});
    outMesh.setOriginalPointIndices(std::move(originalPointIndices));
    outMesh.setIsBasisCurves(true);
    outMesh.computeTangents();
    outMesh.computeBounds();
    return outMesh.isValid();
}

bool MeshExtractor::extractBasisCurvesRibbon(const pxr::UsdGeomBasisCurves& usdCurves, Mesh& outMesh,
                                             pxr::UsdTimeCode timeCode, const MaterialResolver& materialResolver,
                                             const pxr::UsdPrim& bindingPrim, uint32_t subdivisionsPerSegment,
                                             uint32_t strandStride, bool crossRibbon, uint64_t maxVertices,
                                             const std::string& preferredUvPrimvar, float localToWorldScale,
                                             const std::vector<uint8_t>* lockedKeepMask,
                                             std::vector<uint8_t>* outKeepMask) {
    if (!usdCurves || !usdCurves.GetPrim().IsValid()) {
        return false;
    }

    const pxr::UsdPrim prim = usdCurves.GetPrim();
    const pxr::UsdPrim matQueryPrim = bindingPrim.IsValid() ? bindingPrim : prim;

    pxr::VtVec3fArray points;
    pxr::VtIntArray curveVertexCounts;
    if (!usdCurves.GetPointsAttr().Get(&points, timeCode) || points.empty() ||
        !usdCurves.GetCurveVertexCountsAttr().Get(&curveVertexCounts, timeCode) || curveVertexCounts.empty()) {
        return false;
    }

    pxr::TfToken curveType = pxr::UsdGeomTokens->cubic;
    usdCurves.GetTypeAttr().Get(&curveType);
    const bool isLinear = (curveType == pxr::UsdGeomTokens->linear);

    pxr::TfToken basis = pxr::UsdGeomTokens->bezier;
    usdCurves.GetBasisAttr().Get(&basis);

    pxr::TfToken wrap = pxr::UsdGeomTokens->nonperiodic;
    usdCurves.GetWrapAttr().Get(&wrap);
    const bool isPeriodic = (wrap == pxr::UsdGeomTokens->periodic);
    const bool isPinned = (!isLinear && wrap == pxr::UsdGeomTokens->pinned &&
                           (basis == pxr::UsdGeomTokens->bspline || basis == pxr::UsdGeomTokens->catmullRom));

    const size_t vstep = (!isLinear && basis == pxr::UsdGeomTokens->bezier) ? 3u : 1u;

    const pxr::UsdGeomPrimvarsAPI primvarsAPI(usdCurves);

    // Widths: primvars:widths takes precedence over widths attribute per USD spec
    PrimvarData<float> widthsData;
    if (!readFloatPrimvar(primvarsAPI.GetPrimvar(pxr::TfToken("widths")), timeCode, widthsData)) {
        pxr::VtFloatArray widthArr;
        if (usdCurves.GetWidthsAttr().Get(&widthArr, timeCode) && !widthArr.empty()) {
            widthsData.values.assign(widthArr.begin(), widthArr.end());
            widthsData.interp = parseInterpolation(usdCurves.GetWidthsInterpolation());
        }
    }

    // Optional normals for ribbon frame orientation
    PrimvarData<glm::vec3> normalsData;
    if (!readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("normals")), timeCode, normalsData)) {
        pxr::VtVec3fArray normalArr;
        if (usdCurves.GetNormalsAttr().Get(&normalArr, timeCode) && !normalArr.empty()) {
            normalsData.values.resize(normalArr.size());
            for (size_t i = 0; i < normalArr.size(); ++i) {
                normalsData.values[i] = glm::vec3(normalArr[i][0], normalArr[i][1], normalArr[i][2]);
            }
            normalsData.interp = parseInterpolation(usdCurves.GetNormalsInterpolation());
        }
    }

    // DisplayColor
    PrimvarData<glm::vec3> colorsData;
    readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("displayColor")), timeCode, colorsData);

    // UVs (prefer bound material's uvPrimvarName)
    PrimvarData<glm::vec2> uvsData;
    readPreferredUvPrimvar(primvarsAPI, timeCode, preferredUvPrimvar, matQueryPrim, !materialResolver, uvsData);

    int32_t materialIndex = -1;
    std::string materialPath;
    if (materialResolver) {
        auto [matIdx, matPath] = materialResolver(matQueryPrim);
        materialIndex = matIdx;
        materialPath = std::move(matPath);
    }

    const uint32_t subdivs = isLinear ? 1u : std::max(subdivisionsPerSegment, 1u);
    const uint32_t stride = std::max(strandStride, 1u);
    const float widthScale = std::sqrt(static_cast<float>(stride));
    const bool hasColors = colorsData.isValid();
    const bool hasAuthoredNormals = normalsData.isValid();
    const bool hasAuthoredUVs = uvsData.isValid();
    constexpr float kDefaultWidth = 0.02f;

    // Gate crossRibbon strictly against maxCurveVerticesBudget (maxVertices) so doubling strip
    // count never truncates half the groom or blows up dynamic BLAS refit budgets!
    uint64_t singleStripVerts = 0;
    uint64_t singleStripTris = 0;
    for (size_t i = 0; i < curveVertexCounts.size(); ++i) {
        if ((i % stride) != 0) {
            continue;
        }
        const size_t segs = computeCurveSegmentCount(curveVertexCounts[i], isLinear, isPeriodic, isPinned, vstep);
        if (segs == 0) {
            continue;
        }
        const uint64_t steps = static_cast<uint64_t>(segs) * subdivs;
        const uint64_t rings = isPeriodic ? steps : (steps + 1u);
        singleStripVerts += rings * 2u;
        singleStripTris += steps * 2u;
    }
    const bool effectiveCrossRibbon = crossRibbon && (maxVertices == 0u || (singleStripVerts * 2u <= maxVertices));
    const uint32_t stripsPerStrand = effectiveCrossRibbon ? 2u : 1u;
    uint64_t estimatedVerts = singleStripVerts * stripsPerStrand;
    uint64_t estimatedTris = singleStripTris * stripsPerStrand;
    if (maxVertices > 0 && estimatedVerts > maxVertices) {
        estimatedVerts = maxVertices;
        estimatedTris = maxVertices;
    }

    std::vector<glm::vec3> vertices;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec4> tangents;
    std::vector<glm::vec2> uvs;
    std::vector<glm::vec3> colors;
    std::vector<uint32_t> indices;
    std::vector<uint32_t> originalPointIndices;
    std::vector<float> curveHalfWidths;

    vertices.reserve(static_cast<size_t>(estimatedVerts));
    normals.reserve(static_cast<size_t>(estimatedVerts));
    tangents.reserve(static_cast<size_t>(estimatedVerts));
    uvs.reserve(static_cast<size_t>(estimatedVerts));
    if (hasColors) {
        colors.reserve(static_cast<size_t>(estimatedVerts));
    }
    indices.reserve(static_cast<size_t>(estimatedTris * 3u));
    originalPointIndices.reserve(static_cast<size_t>(estimatedVerts));
    curveHalfWidths.reserve(static_cast<size_t>(estimatedVerts));

    const bool useLockedMask = (lockedKeepMask != nullptr) && (lockedKeepMask->size() == curveVertexCounts.size());
    const bool enableMicroStubbleCull =
        !useLockedMask && std::isfinite(localToWorldScale) && (localToWorldScale > 0.0f);
    if (outKeepMask != nullptr) {
        outKeepMask->assign(curveVertexCounts.size(), 0u);
    }

    std::vector<CurveSample> samples;
    std::vector<glm::vec3> frameNs;
    std::vector<glm::vec3> frameBs;
    size_t vertexOffset = 0;
    size_t varyingOffset = 0;
    size_t evaluatedStrandCount = 0;
    size_t microStubbleStrandCount = 0;
    float maxSurvivingWorldWidth = 0.0f;

    for (size_t curveIdx = 0; curveIdx < curveVertexCounts.size(); ++curveIdx) {
        const int rawCount = curveVertexCounts[curveIdx];
        if (rawCount <= 0) {
            continue;
        }
        const size_t numVerts = static_cast<size_t>(rawCount);
        const size_t numSegments = computeCurveSegmentCount(rawCount, isLinear, isPeriodic, isPinned, vstep);
        const size_t varyingAdvance = (numSegments > 0) ? (isPeriodic ? numSegments : (numSegments + 1)) : 0;

        if (numSegments == 0 || vertexOffset + numVerts > points.size() ||
            (useLockedMask ? ((*lockedKeepMask)[curveIdx] == 0u) : ((curveIdx % stride) != 0))) {
            vertexOffset += numVerts;
            varyingOffset += varyingAdvance;
            continue;
        }

        const size_t totalSteps = numSegments * subdivs;
        const size_t expectedRings = isPeriodic ? totalSteps : (totalSteps + 1);
        const uint64_t strandVertCost = static_cast<uint64_t>(expectedRings) * 2u * stripsPerStrand;

        samples.clear();
        samples.reserve(expectedRings);
        float maxRawWidth = 0.0f;

        for (size_t seg = 0; seg < numSegments; ++seg) {
            const uint32_t stepEnd = (seg + 1 == numSegments && !isPeriodic) ? (subdivs + 1) : subdivs;
            for (uint32_t st = 0; st < stepEnd; ++st) {
                const float u = static_cast<float>(st) / static_cast<float>(subdivs);

                CurveSample smp{};
                if (isLinear) {
                    const size_t i0 = seg;
                    const size_t i1 = isPeriodic ? ((seg + 1) % numVerts) : (seg + 1);
                    const pxr::GfVec3f& gp0 = points[vertexOffset + i0];
                    const pxr::GfVec3f& gp1 = points[vertexOffset + i1];
                    const glm::vec3 p0(gp0[0], gp0[1], gp0[2]);
                    const glm::vec3 p1(gp1[0], gp1[1], gp1[2]);
                    smp.position = glm::mix(p0, p1, u);
                    smp.tangent = p1 - p0;
                    smp.sourcePointIdx = static_cast<uint32_t>(vertexOffset + ((u < 0.5f) ? i0 : i1));
                } else {
                    float w[4]{};
                    float dw[4]{};
                    evalCubicBasisWeights(basis, u, w, dw);
                    const int baseIdx = isPinned ? (static_cast<int>(seg) - 1) : static_cast<int>(seg * vstep);
                    const glm::vec3 p0 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 0, isPeriodic, isPinned);
                    const glm::vec3 p1 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 1, isPeriodic, isPinned);
                    const glm::vec3 p2 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 2, isPeriodic, isPinned);
                    const glm::vec3 p3 =
                        evalCurvePointControl(points, vertexOffset, numVerts, baseIdx + 3, isPeriodic, isPinned);

                    smp.position = p0 * w[0] + p1 * w[1] + p2 * w[2] + p3 * w[3];
                    smp.tangent = p0 * dw[0] + p1 * dw[1] + p2 * dw[2] + p3 * dw[3];
                    const size_t approxLocal = std::min(static_cast<size_t>(std::max(baseIdx + 1, 0)), numVerts - 1);
                    smp.sourcePointIdx = static_cast<uint32_t>(vertexOffset + approxLocal);
                }

                const float width =
                    sampleCurvePrimvar<float>(widthsData, curveIdx, vertexOffset, numVerts, varyingOffset, numSegments,
                                              seg, u, isLinear, isPeriodic, isPinned, basis, vstep, kDefaultWidth);
                if (std::isfinite(width) && width > maxRawWidth) {
                    maxRawWidth = width;
                }
                // Volume-preserving width compensation when striding strands: width * sqrt(strandStride)
                smp.radius = std::max(width * 0.5f * widthScale, 1e-4f);

                if (hasColors) {
                    smp.color = glm::max(sampleCurvePrimvar<glm::vec3>(
                                             colorsData, curveIdx, vertexOffset, numVerts, varyingOffset, numSegments,
                                             seg, u, isLinear, isPeriodic, isPinned, basis, vstep, glm::vec3(1.0f)),
                                         glm::vec3(0.0f));
                }

                if (hasAuthoredNormals) {
                    smp.authoredNormal = sampleCurvePrimvar<glm::vec3>(
                        normalsData, curveIdx, vertexOffset, numVerts, varyingOffset, numSegments, seg, u, isLinear,
                        isPeriodic, isPinned, basis, vstep, glm::vec3(0.0f));
                }

                if (hasAuthoredUVs) {
                    smp.uv = sampleCurvePrimvar<glm::vec2>(uvsData, curveIdx, vertexOffset, numVerts, varyingOffset,
                                                           numSegments, seg, u, isLinear, isPeriodic, isPinned, basis,
                                                           vstep, glm::vec2(0.0f));
                }

                samples.push_back(smp);
            }
        }

        vertexOffset += numVerts;
        varyingOffset += varyingAdvance;

        if (samples.size() < 2) {
            continue;
        }

        float totalArcLen = 0.0f;
        samples[0].vParam = 0.0f;
        for (size_t s = 1; s < samples.size(); ++s) {
            totalArcLen += glm::length(samples[s].position - samples[s - 1].position);
            samples[s].vParam = totalArcLen;
        }
        if (isPeriodic) {
            totalArcLen += glm::length(samples[0].position - samples.back().position);
        }

        if (enableMicroStubbleCull) {
            ++evaluatedStrandCount;
            const float worldArcLen = totalArcLen * localToWorldScale;
            const float worldMaxWidth = maxRawWidth * localToWorldScale;
            if (worldArcLen < kMicroStubbleMaxWorldLengthMeters && worldMaxWidth < kMicroStubbleMaxWorldWidthMeters) {
                ++microStubbleStrandCount;
                continue;
            }
            maxSurvivingWorldWidth = std::max(maxSurvivingWorldWidth, worldMaxWidth);
        }

        if (!useLockedMask && maxVertices > 0 && vertices.size() + strandVertCost > maxVertices) {
            break;
        }

        if (outKeepMask != nullptr) {
            (*outKeepMask)[curveIdx] = 1u;
        }
        if (totalArcLen > 1e-6f) {
            for (auto& smp : samples) {
                smp.vParam /= totalArcLen;
            }
        } else {
            for (size_t s = 0; s < samples.size(); ++s) {
                samples[s].vParam = static_cast<float>(s) / static_cast<float>(samples.size() - 1);
            }
        }

        glm::vec3 lastValidTangent(0.0f, 1.0f, 0.0f);
        for (size_t s = 0; s < samples.size(); ++s) {
            float tLen = glm::length(samples[s].tangent);
            if (tLen < 1e-6f) {
                if (s + 1 < samples.size()) {
                    samples[s].tangent = samples[s + 1].position - samples[s].position;
                } else {
                    samples[s].tangent = samples[s].position - samples[s - 1].position;
                }
                tLen = glm::length(samples[s].tangent);
            }
            if (tLen > 1e-6f) {
                samples[s].tangent /= tLen;
                lastValidTangent = samples[s].tangent;
            } else {
                samples[s].tangent = lastValidTangent;
            }
        }

        // Compute rotation-minimizing Bishop frames once per strand (reusing hoisted buffers)
        const size_t ringCount = samples.size();
        const size_t ringIntervals = isPeriodic ? ringCount : (ringCount - 1);

        frameNs.resize(ringCount);
        frameBs.resize(ringCount);

        glm::vec3 frameT = samples[0].tangent;
        glm::vec3 frameN = orthonormalPerp(frameT);
        if (hasAuthoredNormals) {
            const glm::vec3 proj = samples[0].authoredNormal - frameT * glm::dot(frameT, samples[0].authoredNormal);
            const float projLen = glm::length(proj);
            if (projLen > 1e-5f) {
                frameN = proj / projLen;
            }
        }
        glm::vec3 frameB = glm::cross(frameT, frameN);
        frameNs[0] = frameN;
        frameBs[0] = frameB;

        for (size_t s = 1; s < ringCount; ++s) {
            const glm::vec3 curT = samples[s].tangent;
            const glm::vec3 rotAxis = glm::cross(frameT, curT);
            const float axisLen = glm::length(rotAxis);
            if (axisLen > 1e-6f) {
                const float cosA = std::clamp(glm::dot(frameT, curT), -1.0f, 1.0f);
                const float angle = std::acos(cosA);
                frameN = rotateVectorAroundAxis(frameN, rotAxis / axisLen, angle);
            }
            frameN = frameN - curT * glm::dot(curT, frameN);
            const float nLen = glm::length(frameN);
            frameN = (nLen > 1e-6f) ? (frameN / nLen) : orthonormalPerp(curT);

            if (hasAuthoredNormals) {
                const glm::vec3 proj = samples[s].authoredNormal - curT * glm::dot(curT, samples[s].authoredNormal);
                const float projLen = glm::length(proj);
                if (projLen > 1e-5f) {
                    frameN = proj / projLen;
                }
            }
            frameT = curT;
            frameB = glm::cross(frameT, frameN);
            frameNs[s] = frameN;
            frameBs[s] = frameB;
        }

        // Emit Strip 0 (width along -frameB, un-tilted outward normal along +frameN = cross(T, sideAxis))
        // and optionally Strip 1 (orthogonal cross-ribbon: width along +frameN, outward normal along +frameB).
        // Locked cross-track handedness contract (matches gbuffer.vert centerline reconstruction):
        //   tangent.xyz = unit curve tangent frameT
        //   normal.xyz  = un-tilted faceNormal = normalize(cross(frameT, sideAxis))
        //   => cross(faceNormal, frameT) == +sideAxis
        //   left vertex  : pos = center - sideAxis * radius, curveHalfWidth = -radius
        //   right vertex : pos = center + sideAxis * radius, curveHalfWidth = +radius
        for (uint32_t strip = 0; strip < stripsPerStrand; ++strip) {
            const uint32_t stripBaseVert = static_cast<uint32_t>(vertices.size());
            for (size_t s = 0; s < ringCount; ++s) {
                const CurveSample& smp = samples[s];
                const glm::vec3& curT = smp.tangent;
                const glm::vec3 rawSide = (strip == 0) ? -frameBs[s] : frameNs[s];
                const glm::vec3 orthoSide = rawSide - curT * glm::dot(curT, rawSide);
                const float sideLen = glm::length(orthoSide);
                const glm::vec3 sideAxis = (sideLen > 1e-6f) ? (orthoSide / sideLen) : orthonormalPerp(curT);

                const glm::vec3 rawFaceN = glm::cross(curT, sideAxis);
                const float fnLen = glm::length(rawFaceN);
                const glm::vec3 faceNormal = (fnLen > 1e-6f) ? (rawFaceN / fnLen) : frameNs[s];
                const glm::vec4 strandTangent(curT, 1.0f);

                vertices.push_back(smp.position - sideAxis * smp.radius);
                normals.push_back(faceNormal);
                tangents.push_back(strandTangent);
                uvs.push_back(hasAuthoredUVs ? smp.uv : glm::vec2(0.0f, smp.vParam));
                if (hasColors) {
                    colors.push_back(smp.color);
                }
                curveHalfWidths.push_back(-smp.radius);
                originalPointIndices.push_back(smp.sourcePointIdx);

                vertices.push_back(smp.position + sideAxis * smp.radius);
                normals.push_back(faceNormal);
                tangents.push_back(strandTangent);
                uvs.push_back(hasAuthoredUVs ? smp.uv : glm::vec2(1.0f, smp.vParam));
                if (hasColors) {
                    colors.push_back(smp.color);
                }
                curveHalfWidths.push_back(+smp.radius);
                originalPointIndices.push_back(smp.sourcePointIdx);
            }

            // Triangle winding aligned with +faceNormal = cross(curT, sideAxis):
            //   Tri 1 (v00, v11, v01): cross(v11 - v00, v01 - v00) = +2r*ds * (T x S) = +faceNormal
            //   Tri 2 (v00, v10, v11): cross(v10 - v00, v11 - v00) = +2r*ds * (T x S) = +faceNormal
            for (size_t s = 0; s < ringIntervals; ++s) {
                const size_t nextS = (s + 1) % ringCount;
                const uint32_t row0 = stripBaseVert + static_cast<uint32_t>(s) * 2u;
                const uint32_t row1 = stripBaseVert + static_cast<uint32_t>(nextS) * 2u;

                indices.push_back(row0 + 0u);
                indices.push_back(row1 + 1u);
                indices.push_back(row0 + 1u);

                indices.push_back(row0 + 0u);
                indices.push_back(row1 + 0u);
                indices.push_back(row1 + 1u);
            }
        }
    }

    // Pure micro-vellus groom suppression: if >=85% of evaluated strands are sub-mm micro-stubble
    // and even the few outlier longer strands remain microscopic (< 0.16 mm), drop the entire prim
    // so stray sub-pixel vellus hairs cannot stipple underlying geometry at 1-spp.
    if (enableMicroStubbleCull && evaluatedStrandCount >= 32u &&
        microStubbleStrandCount * 100u >= evaluatedStrandCount * 85u &&
        maxSurvivingWorldWidth < kMicroStubbleMaxWorldWidthMeters) {
        if (outKeepMask != nullptr) {
            std::fill(outKeepMask->begin(), outKeepMask->end(), 0u);
        }
        return false;
    }

    if (vertices.empty() || indices.empty()) {
        return false;
    }

    SubMesh sm;
    sm.indexOffset = 0;
    sm.indexCount = static_cast<uint32_t>(indices.size());
    sm.materialIndex = materialIndex;
    sm.name = "default";
    sm.materialPath = materialPath;

    outMesh = Mesh{};
    outMesh.setName(matQueryPrim.GetName().GetString());
    outMesh.setPrimPath(matQueryPrim.GetPath().GetString());
    outMesh.setMaterialIndex(materialIndex);
    outMesh.setMaterialPath(std::move(materialPath));
    outMesh.setVertices(std::move(vertices));
    outMesh.setIndices(std::move(indices));
    outMesh.setNormals(std::move(normals));
    outMesh.setTangents(std::move(tangents));
    outMesh.setUVs(std::move(uvs));
    if (hasColors) {
        outMesh.setColors(std::move(colors));
    }
    outMesh.setCurveHalfWidths(std::move(curveHalfWidths));
    outMesh.setSubMeshes({std::move(sm)});
    outMesh.setOriginalPointIndices(std::move(originalPointIndices));
    outMesh.setIsBasisCurves(true);
    outMesh.computeBounds();
    return outMesh.isValid();
}

bool MeshExtractor::extractPoints(const pxr::UsdGeomPoints& usdPoints, Mesh& outMesh, pxr::UsdTimeCode timeCode,
                                  const MaterialResolver& materialResolver, const pxr::UsdPrim& bindingPrim) {
    if (!usdPoints || !usdPoints.GetPrim().IsValid()) {
        return false;
    }

    const pxr::UsdPrim prim = usdPoints.GetPrim();
    const pxr::UsdPrim matQueryPrim = bindingPrim.IsValid() ? bindingPrim : prim;

    pxr::VtVec3fArray points;
    if (!usdPoints.GetPointsAttr().Get(&points, timeCode) || points.empty()) {
        return false;
    }

    const pxr::UsdGeomPrimvarsAPI primvarsAPI(usdPoints);

    // Widths: primvars:widths has precedence over widths attribute
    PrimvarData<float> widthsData;
    if (!readFloatPrimvar(primvarsAPI.GetPrimvar(pxr::TfToken("widths")), timeCode, widthsData)) {
        pxr::VtFloatArray widthArr;
        if (usdPoints.GetWidthsAttr().Get(&widthArr, timeCode) && !widthArr.empty()) {
            widthsData.values.assign(widthArr.begin(), widthArr.end());
            widthsData.interp = parseInterpolation(usdPoints.GetWidthsInterpolation());
        }
    }

    // Optional normals
    PrimvarData<glm::vec3> normalsData;
    if (!readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("normals")), timeCode, normalsData)) {
        pxr::VtVec3fArray normalArr;
        if (usdPoints.GetNormalsAttr().Get(&normalArr, timeCode) && !normalArr.empty()) {
            normalsData.values.resize(normalArr.size());
            for (size_t i = 0; i < normalArr.size(); ++i) {
                normalsData.values[i] = glm::vec3(normalArr[i][0], normalArr[i][1], normalArr[i][2]);
            }
            normalsData.interp = parseInterpolation(usdPoints.GetNormalsInterpolation());
        }
    }

    // Optional per-point displayColor
    PrimvarData<glm::vec3> colorsData;
    readVec3Primvar(primvarsAPI.GetPrimvar(pxr::TfToken("displayColor")), timeCode, colorsData);

    int32_t materialIndex = -1;
    std::string materialPath;
    if (materialResolver) {
        auto [matIdx, matPath] = materialResolver(matQueryPrim);
        materialIndex = matIdx;
        materialPath = std::move(matPath);
    }

    // Unit icosahedron template (12 vertices, 20 CCW outward triangles)
    const float phi = 0.5f * (1.0f + std::sqrt(5.0f));
    const std::array<glm::vec3, 12> icoVerts = {{
        glm::normalize(glm::vec3(-1.0f, phi, 0.0f)),
        glm::normalize(glm::vec3(1.0f, phi, 0.0f)),
        glm::normalize(glm::vec3(-1.0f, -phi, 0.0f)),
        glm::normalize(glm::vec3(1.0f, -phi, 0.0f)),
        glm::normalize(glm::vec3(0.0f, -1.0f, phi)),
        glm::normalize(glm::vec3(0.0f, 1.0f, phi)),
        glm::normalize(glm::vec3(0.0f, -1.0f, -phi)),
        glm::normalize(glm::vec3(0.0f, 1.0f, -phi)),
        glm::normalize(glm::vec3(phi, 0.0f, -1.0f)),
        glm::normalize(glm::vec3(phi, 0.0f, 1.0f)),
        glm::normalize(glm::vec3(-phi, 0.0f, -1.0f)),
        glm::normalize(glm::vec3(-phi, 0.0f, 1.0f)),
    }};

    std::array<std::array<uint32_t, 3>, 20> icoTris = {{
        {0, 11, 5},  {0, 5, 1},  {0, 1, 7},  {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4},
        {11, 10, 2}, {10, 7, 6}, {7, 1, 8},  {3, 9, 4},  {3, 4, 2},   {3, 2, 6}, {3, 6, 8},
        {3, 8, 9},   {4, 9, 5},  {2, 4, 11}, {6, 2, 10}, {8, 6, 7},   {9, 8, 1},
    }};

    // Guarantee CCW outward winding for every icosahedron face
    for (auto& tri : icoTris) {
        const glm::vec3& p0 = icoVerts[tri[0]];
        const glm::vec3& p1 = icoVerts[tri[1]];
        const glm::vec3& p2 = icoVerts[tri[2]];
        if (glm::dot(glm::cross(p1 - p0, p2 - p0), p0 + p1 + p2) < 0.0f) {
            std::swap(tri[1], tri[2]);
        }
    }

    std::array<glm::vec2, 12> icoUVs{};
    for (size_t v = 0; v < icoVerts.size(); ++v) {
        const glm::vec3& p = icoVerts[v];
        icoUVs[v] = glm::vec2(0.5f + std::atan2(p.z, p.x) / glm::two_pi<float>(),
                              0.5f - std::asin(std::clamp(p.y, -1.0f, 1.0f)) / glm::pi<float>());
    }

    const size_t ptCount = points.size();
    const bool hasColors = colorsData.isValid();
    const bool hasNormals = normalsData.isValid();
    constexpr float kDefaultPointWidth = 0.05f;

    std::vector<glm::vec3> vertices;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec2> uvs;
    std::vector<glm::vec3> colors;
    std::vector<uint32_t> indices;
    std::vector<uint32_t> originalPointIndices;

    vertices.reserve(ptCount * icoVerts.size());
    normals.reserve(ptCount * icoVerts.size());
    uvs.reserve(ptCount * icoVerts.size());
    if (hasColors) {
        colors.reserve(ptCount * icoVerts.size());
    }
    indices.reserve(ptCount * icoTris.size() * 3u);
    originalPointIndices.reserve(ptCount * icoVerts.size());

    for (size_t i = 0; i < ptCount; ++i) {
        const pxr::GfVec3f& gp = points[i];
        const glm::vec3 center(gp[0], gp[1], gp[2]);
        if (!isFiniteVec3(center)) {
            continue;
        }

        const float rawWidth =
            widthsData.isValid() ? widthsData.sample(0, i, i, kDefaultPointWidth) : kDefaultPointWidth;
        const float width = std::isfinite(rawWidth) ? rawWidth : kDefaultPointWidth;
        const float radius = std::max(width * 0.5f, 1e-4f);

        const glm::mat3 basisRot =
            hasNormals ? buildRotationFromYToNormal(sanitizeVec3(
                             normalsData.sample(0, i, i, glm::vec3(0.0f, 1.0f, 0.0f)), glm::vec3(0.0f, 1.0f, 0.0f)))
                       : glm::mat3(1.0f);

        const glm::vec3 ptColor =
            hasColors
                ? glm::max(sanitizeVec3(colorsData.sample(0, i, i, glm::vec3(1.0f)), glm::vec3(1.0f)), glm::vec3(0.0f))
                : glm::vec3(1.0f);

        const uint32_t baseVert = static_cast<uint32_t>(vertices.size());

        for (size_t v = 0; v < icoVerts.size(); ++v) {
            const glm::vec3 dir = glm::normalize(basisRot * icoVerts[v]);
            vertices.push_back(center + dir * radius);
            normals.push_back(dir);
            uvs.push_back(icoUVs[v]);
            if (hasColors) {
                colors.push_back(ptColor);
            }
            originalPointIndices.push_back(static_cast<uint32_t>(i));
        }

        for (const auto& tri : icoTris) {
            indices.push_back(baseVert + tri[0]);
            indices.push_back(baseVert + tri[1]);
            indices.push_back(baseVert + tri[2]);
        }
    }

    if (vertices.empty() || indices.empty()) {
        return false;
    }

    SubMesh sm;
    sm.indexOffset = 0;
    sm.indexCount = static_cast<uint32_t>(indices.size());
    sm.materialIndex = materialIndex;
    sm.name = "default";
    sm.materialPath = materialPath;

    outMesh = Mesh{};
    outMesh.setName(matQueryPrim.GetName().GetString());
    outMesh.setPrimPath(matQueryPrim.GetPath().GetString());
    outMesh.setMaterialIndex(materialIndex);
    outMesh.setMaterialPath(std::move(materialPath));
    outMesh.setVertices(std::move(vertices));
    outMesh.setIndices(std::move(indices));
    outMesh.setNormals(std::move(normals));
    outMesh.setUVs(std::move(uvs));
    if (hasColors) {
        outMesh.setColors(std::move(colors));
    }
    outMesh.setSubMeshes({std::move(sm)});
    outMesh.setOriginalPointIndices(std::move(originalPointIndices));
    outMesh.computeTangents();
    outMesh.computeBounds();
    return outMesh.isValid();
}

} // namespace usd_vk
