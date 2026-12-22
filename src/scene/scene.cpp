#include "scene.hpp"

#include "core/logger.hpp"
#include "usd/material_extractor.hpp"
#include "usd/mesh_extractor.hpp"
#include "usd/stage.hpp"
#include "usd/volume_extractor.hpp"

#include <pxr/base/gf/camera.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/range1f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
#include <pxr/base/work/loops.h>
#include <pxr/usd/ar/asset.h>
#include <pxr/usd/ar/resolvedPath.h>
#include <pxr/usd/ar/resolver.h>
#include <pxr/usd/sdf/assetPath.h>
#include <pxr/usd/sdf/layer.h>
#include <pxr/usd/sdf/path.h>
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/primFlags.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdGeom/basisCurves.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/points.h>
#include <pxr/usd/usdGeom/primvar.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdLux/blackbody.h>
#include <pxr/usd/usdLux/cylinderLight.h>
#include <pxr/usd/usdLux/diskLight.h>
#include <pxr/usd/usdLux/distantLight.h>
#include <pxr/usd/usdLux/domeLight.h>
#include <pxr/usd/usdLux/domeLight_1.h>
#include <pxr/usd/usdLux/lightAPI.h>
#include <pxr/usd/usdLux/rectLight.h>
#include <pxr/usd/usdLux/sphereLight.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#include <pxr/usd/usdSkel/binding.h>
#include <pxr/usd/usdSkel/cache.h>
#include <pxr/usd/usdSkel/root.h>
#include <pxr/usd/usdSkel/skeleton.h>
#include <pxr/usd/usdSkel/skeletonQuery.h>
#include <pxr/usd/usdSkel/skinningQuery.h>
#include <pxr/usd/usdSkel/topology.h>
#include <pxr/usd/usdVol/volume.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace usd_vk {

namespace {

glm::mat4 gfMatrixToGlm(const pxr::GfMatrix4d& m) {
    // OpenUSD uses row-vector multiplication (p' = p * M_usd, translation in row 3).
    // GLM uses column-vector multiplication (p' = M_glm * p, translation in col 3).
    // Copying m[c][r] -> out[c][r] transposes mathematically and maps exact USD transforms into GLM.
    glm::mat4 out(1.0f);
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            out[col][row] = static_cast<float>(m[col][row]);
        }
    }
    return out;
}

bool matricesDiffer(const glm::mat4& a, const glm::mat4& b, float eps = 1e-6f) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            if (std::abs(a[col][row] - b[col][row]) > eps) {
                return true;
            }
        }
    }
    return false;
}

std::string toLowerAsciiScene(const std::string& str) {
    std::string out;
    out.reserve(str.size());
    for (unsigned char c : str) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool containsUdimTokenScene(const std::string& str) {
    return str.size() >= 6 && toLowerAsciiScene(str).find("<udim>") != std::string::npos;
}

bool endsWithString(const std::string& str, const std::string& suffix) {
    return suffix.size() <= str.size() &&
           str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string anchorLightPathToLayer(const pxr::SdfLayerHandle& layer, const std::string& raw) {
    if (!layer || raw.empty()) {
        return {};
    }
    const std::string absPath = layer->ComputeAbsolutePath(raw);
    if (!absPath.empty() && std::filesystem::path(absPath).is_absolute()) {
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(absPath, ec);
        return ec ? std::filesystem::path(absPath).lexically_normal().string() : p.string();
    }
    const std::string layerRealPath = layer->GetRealPath();
    if (!layerRealPath.empty()) {
        const std::filesystem::path joined = std::filesystem::path(layerRealPath).parent_path() / raw;
        std::error_code ec;
        const std::filesystem::path p = std::filesystem::weakly_canonical(joined, ec);
        return ec ? joined.lexically_normal().string() : p.string();
    }
    return {};
}

std::string resolveTextureAttributePath(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode) {
    if (!attr.IsValid()) {
        return {};
    }
    pxr::SdfAssetPath assetPath;
    if (!attr.Get(&assetPath, timeCode)) {
        return {};
    }
    const std::string& raw = assetPath.GetAssetPath();
    const std::string& resolved = assetPath.GetResolvedPath();
    if (!resolved.empty() && (!containsUdimTokenScene(raw) || containsUdimTokenScene(resolved))) {
        return resolved;
    }
    if (raw.empty()) {
        return {};
    }
    if (std::filesystem::path(raw).is_absolute()) {
        return raw;
    }

    for (const auto& spec : attr.GetPropertyStack(timeCode)) {
        if (spec && spec->GetLayer() && !spec->GetLayer()->IsAnonymous()) {
            const std::string anchored = anchorLightPathToLayer(spec->GetLayer(), raw);
            if (!anchored.empty()) {
                return anchored;
            }
        }
    }

    if (pxr::UsdPrim prim = attr.GetPrim()) {
        if (pxr::UsdStagePtr stage = prim.GetStage()) {
            if (pxr::SdfLayerHandle rootLayer = stage->GetRootLayer()) {
                const std::string anchored = anchorLightPathToLayer(rootLayer, raw);
                if (!anchored.empty()) {
                    return anchored;
                }
            }
        }
    }
    return raw;
}

template <typename T>
bool readLightAttr(const pxr::UsdPrim& prim,
                   const pxr::UsdAttribute& modernAttr,
                   const char* legacyAttrName,
                   pxr::UsdTimeCode timeCode,
                   T& outValue) {
    if (modernAttr.IsValid() && modernAttr.HasAuthoredValue()) {
        if (modernAttr.Get(&outValue, timeCode)) {
            return true;
        }
    }
    if (legacyAttrName != nullptr) {
        const pxr::UsdAttribute legacyAttr = prim.GetAttribute(pxr::TfToken(legacyAttrName));
        if (legacyAttr.IsValid() && legacyAttr.HasAuthoredValue()) {
            if (legacyAttr.Get(&outValue, timeCode)) {
                return true;
            }
        }
    }
    if (modernAttr.IsValid()) {
        return modernAttr.Get(&outValue, timeCode);
    }
    return false;
}

std::string resolveLightTextureAttr(const pxr::UsdPrim& prim,
                                    const pxr::UsdAttribute& modernAttr,
                                    const char* legacyAttrName,
                                    pxr::UsdTimeCode timeCode) {
    if (modernAttr.IsValid() && modernAttr.HasAuthoredValue()) {
        const std::string p = resolveTextureAttributePath(modernAttr, timeCode);
        if (!p.empty()) {
            return p;
        }
    }
    if (legacyAttrName != nullptr) {
        const pxr::UsdAttribute legacyAttr = prim.GetAttribute(pxr::TfToken(legacyAttrName));
        if (legacyAttr.IsValid() && legacyAttr.HasAuthoredValue()) {
            const std::string p = resolveTextureAttributePath(legacyAttr, timeCode);
            if (!p.empty()) {
                return p;
            }
        }
    }
    if (modernAttr.IsValid()) {
        return resolveTextureAttributePath(modernAttr, timeCode);
    }
    return {};
}

void applyLightWorldTransform(SceneLight& light,
                              const glm::mat4& worldXf,
                              float rawWidth,
                              float rawHeight,
                              float rawRadius) {
    light.transform = worldXf;
    light.position = glm::vec3(worldXf[3]);

    const glm::vec3 axisX(worldXf[0]);
    const glm::vec3 axisY(worldXf[1]);
    const glm::vec3 axisZ(worldXf[2]);

    const float scaleX = glm::length(axisX);
    const float scaleY = glm::length(axisY);
    const float scaleZ = glm::length(axisZ);

    light.tangentU = (scaleX > 1e-6f) ? (axisX / scaleX) : glm::vec3(1.0f, 0.0f, 0.0f);
    light.tangentV = (scaleY > 1e-6f) ? (axisY / scaleY) : glm::vec3(0.0f, 1.0f, 0.0f);
    // UsdLux convention: lights emit along local -Z
    light.direction = (scaleZ > 1e-6f) ? (-axisZ / scaleZ) : glm::vec3(0.0f, 0.0f, -1.0f);

    light.width = rawWidth * ((scaleX > 1e-6f) ? scaleX : 1.0f);
    light.height = rawHeight * ((scaleY > 1e-6f) ? scaleY : 1.0f);
    const float avgScale = (scaleX + scaleY + scaleZ) / 3.0f;
    light.radius = rawRadius * ((avgScale > 1e-6f) ? avgScale : 1.0f);
}

void applyCameraWorldTransform(SceneCamera& cam, const glm::mat4& worldXf) {
    cam.transform = worldXf;
    cam.position = glm::vec3(worldXf[3]);

    const glm::vec3 axisX(worldXf[0]);
    const glm::vec3 axisY(worldXf[1]);
    const glm::vec3 axisZ(worldXf[2]);

    const float lenX = glm::length(axisX);
    const float lenY = glm::length(axisY);
    const float lenZ = glm::length(axisZ);

    cam.right = (lenX > 1e-6f) ? (axisX / lenX) : glm::vec3(1.0f, 0.0f, 0.0f);
    cam.up = (lenY > 1e-6f) ? (axisY / lenY) : glm::vec3(0.0f, 1.0f, 0.0f);
    // USD cameras look down local -Z
    cam.forward = (lenZ > 1e-6f) ? (-axisZ / lenZ) : glm::vec3(0.0f, 0.0f, -1.0f);
}

bool isUsdLuxLightPrim(const pxr::UsdPrim& prim) {
    return prim.IsA<pxr::UsdLuxDistantLight>() ||
           prim.IsA<pxr::UsdLuxRectLight>() ||
           prim.IsA<pxr::UsdLuxSphereLight>() ||
           prim.IsA<pxr::UsdLuxDiskLight>() ||
           prim.IsA<pxr::UsdLuxCylinderLight>() ||
           prim.IsA<pxr::UsdLuxDomeLight>() ||
           prim.IsA<pxr::UsdLuxDomeLight_1>();
}

bool isPurposeAllowed(const pxr::TfToken& purpose, RenderPurposeMode mode) {
    if (purpose == pxr::UsdGeomTokens->guide) {
        return false;
    }
    switch (mode) {
        case RenderPurposeMode::Render:
            return purpose != pxr::UsdGeomTokens->proxy;
        case RenderPurposeMode::Proxy:
            return purpose != pxr::UsdGeomTokens->render;
        case RenderPurposeMode::RenderAndProxy:
            return true;
    }
    return purpose != pxr::UsdGeomTokens->proxy;
}

bool isPrimVisibleAndRenderable(const pxr::UsdPrim& prim,
                                pxr::UsdTimeCode timeCode,
                                RenderPurposeMode purposeMode) {
    if (!prim.IsValid()) {
        return false;
    }
    if (prim.IsA<pxr::UsdGeomImageable>()) {
        const pxr::UsdGeomImageable img(prim);
        if (img.ComputeVisibility(timeCode) == pxr::UsdGeomTokens->invisible) {
            return false;
        }
        const pxr::TfToken purpose = img.ComputePurpose();
        if (!isPurposeAllowed(purpose, purposeMode)) {
            return false;
        }
    }
    return true;
}

bool isProtoSubtreePrimRenderable(const pxr::UsdPrim& pmPrim,
                                  const pxr::UsdPrim& protoRoot,
                                  pxr::UsdTimeCode timeCode,
                                  RenderPurposeMode purposeMode) {
    if (!pmPrim.IsValid()) {
        return false;
    }
    if (pmPrim.IsA<pxr::UsdGeomImageable>()) {
        const pxr::UsdGeomImageable img(pmPrim);
        // Check local visibility inside the prototype subtree without rejecting
        // prototypes housed under an intentionally hidden Prototypes container.
        pxr::UsdPrim cur = pmPrim;
        while (cur.IsValid()) {
            if (cur.IsA<pxr::UsdGeomImageable>()) {
                pxr::TfToken vis = pxr::UsdGeomTokens->inherited;
                if (pxr::UsdGeomImageable(cur).GetVisibilityAttr().Get(&vis, timeCode) &&
                    vis == pxr::UsdGeomTokens->invisible) {
                    return false;
                }
            }
            if (cur == protoRoot) {
                break;
            }
            cur = cur.GetParent();
        }
        const pxr::TfToken purpose = img.ComputePurpose();
        if (!isPurposeAllowed(purpose, purposeMode)) {
            return false;
        }
    }
    return true;
}

void cacheEmbeddedAssetIfNeeded(const std::string& resolvedPath,
                                std::unordered_map<std::string, std::vector<uint8_t>>& cache) {
    if (resolvedPath.empty() ||
        containsUdimTokenScene(resolvedPath) ||
        cache.find(resolvedPath) != cache.end()) {
        return;
    }

    // Only read through OpenUSD ArResolver for packaged assets (e.g. `.usdz[inner/tex.jpg]`)
    // or non-regular filesystem paths that std::filesystem / stb_image cannot open directly.
    const bool isPackagePath = (resolvedPath.find('[') != std::string::npos);
    if (!isPackagePath) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(resolvedPath, ec) && !ec) {
            return;
        }
    }

    auto& resolver = pxr::ArGetResolver();
    pxr::ArResolvedPath arPath(resolvedPath);
    std::shared_ptr<pxr::ArAsset> asset = resolver.OpenAsset(arPath);
    if (!asset) {
        arPath = resolver.Resolve(resolvedPath);
        if (!arPath.empty()) {
            asset = resolver.OpenAsset(arPath);
        }
    }
    if (!asset) {
        return;
    }

    const size_t assetSize = asset->GetSize();
    if (assetSize == 0) {
        return;
    }

    std::vector<uint8_t> bytes(assetSize);
    const size_t bytesRead = asset->Read(bytes.data(), assetSize, 0);
    if (bytesRead == assetSize) {
        cache.emplace(resolvedPath, std::move(bytes));
    }
}

void cacheMaterialEmbeddedAssets(const UsdMaterialData& mat,
                                 std::unordered_map<std::string, std::vector<uint8_t>>& cache) {
    cacheEmbeddedAssetIfNeeded(mat.baseColorTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.metallicTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.roughnessTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.normalTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.emissionTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.coatRoughnessTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.transmissionTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.opacityTexture, cache);
    cacheEmbeddedAssetIfNeeded(mat.occlusionTexture, cache);
}

bool extractRestVertexNormals(const pxr::UsdGeomMesh& usdMesh,
                              size_t expectedPointCount,
                              pxr::VtVec3fArray& outNormals) {
    outNormals.clear();
    if (expectedPointCount == 0) {
        return false;
    }

    // 1. Check primvars:normals first (standard for glTF/USDZ assets such as BrainStem, CesiumMan, RiggedFigure)
    const pxr::UsdGeomPrimvarsAPI primvarsAPI(usdMesh);
    const pxr::UsdGeomPrimvar normalsPv = primvarsAPI.GetPrimvar(pxr::TfToken("normals"));
    if (normalsPv && normalsPv.HasValue()) {
        const pxr::TfToken interp = normalsPv.GetInterpolation();
        if (interp == pxr::UsdGeomTokens->vertex || interp == pxr::UsdGeomTokens->varying) {
            pxr::VtVec3fArray flattened;
            if (normalsPv.ComputeFlattened(&flattened, pxr::UsdTimeCode::Default()) &&
                flattened.size() == expectedPointCount) {
                outNormals = std::move(flattened);
                return true;
            }
        }
    }

    // 2. Fallback to legacy UsdGeomPointBased `normals` attribute
    const pxr::TfToken attrInterp = usdMesh.GetNormalsInterpolation();
    if (attrInterp == pxr::UsdGeomTokens->vertex || attrInterp == pxr::UsdGeomTokens->varying) {
        pxr::VtVec3fArray attrNormals;
        if (usdMesh.GetNormalsAttr().Get(&attrNormals, pxr::UsdTimeCode::Default()) &&
            attrNormals.size() == expectedPointCount) {
            outNormals = std::move(attrNormals);
            return true;
        }
    }

    return false;
}

MeshData buildMeshDataFromPrototype(const Mesh& proto,
                                    const glm::mat4& worldTransform,
                                    const std::string& primPath,
                                    const std::string& name,
                                    int32_t materialIndex,
                                    const std::string& materialPath,
                                    const std::vector<SubMesh>& subMeshes,
                                    const std::vector<UsdMaterialData>& materials,
                                    bool isInstance,
                                    bool isPointInstance,
                                    int32_t instanceIndex,
                                    bool isSkinned) {
    MeshData md;
    md.vertices = proto.getVertices();
    md.indices = proto.getIndices();
    md.normals = proto.getNormals();
    md.tangents = proto.getTangents();
    md.texCoords = proto.getUVs();
    md.colors = proto.getColors();
    md.subMeshes = subMeshes;

    md.transform = worldTransform;
    decomposeTransformMatrix(md.transform, md.translation, md.rotation, md.scale);

    md.name = name;
    md.primPath = primPath;
    md.prototypePath = proto.getPrimPath();
    md.prototypeId = proto.getPrototypeId();
    md.materialIndex = materialIndex;
    md.materialPath = materialPath;
    md.instanceIndex = instanceIndex;
    md.isInstance = isInstance;
    md.isPointInstance = isPointInstance;
    md.isSkinned = isSkinned;
    md.isDynamicGeometry = proto.isDynamicGeometry();

    md.localBounds = proto.getLocalBounds();
    md.worldBounds = transformBounds(md.localBounds, md.transform);

    // Populate convenience preview PBR fields & emissive flag from bound material(s)
    bool emissive = false;
    if (materialIndex >= 0 && static_cast<size_t>(materialIndex) < materials.size()) {
        const UsdMaterialData& mat = materials[static_cast<size_t>(materialIndex)];
        md.baseColor = mat.baseColor;
        md.metallic = mat.baseMetalness;
        md.roughness = mat.specularRoughness;
        emissive = mat.isEmissive();
    }
    for (const auto& sm : md.subMeshes) {
        if (sm.materialIndex >= 0 && static_cast<size_t>(sm.materialIndex) < materials.size()) {
            if (materials[static_cast<size_t>(sm.materialIndex)].isEmissive()) {
                emissive = true;
            }
        }
    }
    md.isEmissive = emissive;

    return md;
}

std::vector<glm::mat4> computeMeshSkinningMatrices(const pxr::VtMatrix4dArray& skelSkinXforms,
                                                   const pxr::UsdSkelSkinningQuery& skinningQuery,
                                                   const glm::mat4& geomBindTransform) {
    if (skelSkinXforms.empty()) {
        return {};
    }

    pxr::VtMatrix4dArray effectiveXforms = skelSkinXforms;
    const pxr::UsdSkelAnimMapperRefPtr& mapper = skinningQuery.GetJointMapper();
    if (mapper && !mapper->IsIdentity() && !mapper->IsNull()) {
        pxr::VtMatrix4dArray remapped;
        if (mapper->RemapTransforms(skelSkinXforms, &remapped) && !remapped.empty()) {
            effectiveXforms = std::move(remapped);
        }
    }

    std::vector<glm::mat4> result;
    result.reserve(effectiveXforms.size());
    for (const pxr::GfMatrix4d& sm : effectiveXforms) {
        result.push_back(gfMatrixToGlm(sm) * geomBindTransform);
    }
    return result;
}

} // namespace

struct Scene::Impl {
    struct AnimatedMeshBinding {
        uint32_t meshIndex = 0;
        pxr::SdfPath primPath;
    };

    struct PointInstancerProtoMesh {
        int32_t prototypeId = -1;
        pxr::SdfPath protoRootPath;
        pxr::SdfPath protoMeshPath;
        glm::mat4 relToProtoRoot{1.0f};
        int32_t materialIndex = -1;
        std::string materialPath;
        std::vector<SubMesh> subMeshes;
    };

    struct PointInstancerInstanceSlot {
        uint32_t meshIndex = 0;
        size_t rawInstanceIndex = 0;
        size_t protoGroupIndex = 0;
        size_t protoSubMeshEntryIndex = 0;
    };

    struct PointInstancerBinding {
        pxr::SdfPath instancerPath;
        std::vector<std::vector<PointInstancerProtoMesh>> protoGroups;
        std::vector<PointInstancerInstanceSlot> slots;
    };

    struct LightBinding {
        uint32_t lightIndex = 0;
        pxr::SdfPath primPath;
        float rawWidth = 1.0f;
        float rawHeight = 1.0f;
        float rawRadius = 0.5f;
    };

    struct CameraBinding {
        uint32_t cameraIndex = 0;
        pxr::SdfPath primPath;
    };

    struct VolumeBinding {
        uint32_t volumeIndex = 0;
        pxr::SdfPath primPath;
    };

    struct SkinnedMeshBinding {
        uint32_t meshIndex = 0;
        uint32_t skeletonIndex = 0;
        uint32_t gpuSkinnedIndex = 0;
        int32_t prototypeId = -1;
        pxr::SdfPath meshPath;
        pxr::UsdSkelSkinningQuery skinningQuery;
        pxr::VtVec3fArray restPoints;
        pxr::VtVec3fArray restNormals;
        bool hasRestNormals = false;
    };

    struct TimeSampledMeshPrototype {
        int32_t prototypeId = -1;
        pxr::SdfPath geomPrimPath;
        pxr::SdfPath bindingPrimPath;
        std::string preferredUvPrimvar;
        bool topologyTimeVarying = false;
        bool normalsTimeVarying = false;
        bool normalsVertexAligned = false;
        bool normalsFromPrimvar = false;
        std::vector<uint32_t> meshIndices;
    };

    struct TimeSampledCurvePrototype {
        int32_t prototypeId = -1;
        pxr::SdfPath geomPrimPath;
        pxr::SdfPath bindingPrimPath;
        std::string preferredUvPrimvar;
        bool topologyTimeVarying = false;
        bool useRibbon = false;
        uint32_t radialSegments = 6;
        uint32_t subdivisionsPerSegment = 4;
        uint32_t strandStride = 1;
        uint64_t maxVertices = 0;
        std::vector<uint32_t> meshIndices;
    };

    struct SkeletonBinding {
        uint32_t skeletonIndex = 0;
        pxr::SdfPath skeletonPath;
        pxr::UsdSkelSkeletonQuery skelQuery;
    };

    glm::mat4 stageRootTransform{1.0f};
    double metersPerUnit = 1.0;

    pxr::UsdSkelCache skelCache;
    std::vector<AnimatedMeshBinding> animatedMeshes;
    std::vector<PointInstancerBinding> pointInstancers;
    std::vector<LightBinding> lightBindings;
    std::vector<CameraBinding> cameraBindings;
    std::vector<VolumeBinding> volumeBindings;
    std::vector<SkeletonBinding> skeletonBindings;
    std::vector<SkinnedMeshBinding> skinnedMeshBindings;
    std::vector<TimeSampledMeshPrototype> timeSampledMeshes;
    std::vector<TimeSampledCurvePrototype> timeSampledCurves;
    std::unordered_map<int32_t, size_t> protoIdToTimeSampledMeshIdx;
    std::unordered_map<int32_t, size_t> protoIdToTimeSampledCurveIdx;
    std::unordered_map<std::string, int32_t> hierarchyPathToIndex;
    std::vector<bool> hierarchyLocalVisible;
    std::unordered_map<std::string, bool> primVisibilityOverrides;

    void clearBindings() {
        skelCache.Clear();
        animatedMeshes.clear();
        pointInstancers.clear();
        lightBindings.clear();
        cameraBindings.clear();
        volumeBindings.clear();
        skeletonBindings.clear();
        skinnedMeshBindings.clear();
        timeSampledMeshes.clear();
        timeSampledCurves.clear();
        protoIdToTimeSampledMeshIdx.clear();
        protoIdToTimeSampledCurveIdx.clear();
        hierarchyPathToIndex.clear();
        hierarchyLocalVisible.clear();
        stageRootTransform = glm::mat4(1.0f);
        metersPerUnit = 1.0;
    }
};

Scene::Scene()
    : m_impl(std::make_unique<Impl>())
    , m_stage(std::make_unique<USDStage>())
{}

Scene::~Scene() {
    clear();
}

void Scene::clear() {
    m_meshes.clear();
    m_prototypes.clear();
    m_instances.clear();
    m_materials.clear();
    m_lights.clear();
    m_cameras.clear();
    m_skeletons.clear();
    m_volumes.clear();
    m_hierarchy.clear();
    m_variantSets.clear();
    m_skeletonInspectors.clear();
    m_gpuSkinnedMeshes.clear();
    m_dynamicPrototypeIds.clear();
    m_dirtyDynamicPrototypeIds.clear();
    m_prototypeVertexRevisions.clear();
    m_embeddedAssets.clear();

    if (m_impl) {
        m_impl->clearBindings();
        m_impl->primVisibilityOverrides.clear();
    }
    if (m_stage) {
        m_stage->unload();
    }

    m_filePath.clear();
    m_loadOptions = SceneLoadOptions{};
    m_loaded = false;
    m_hasEvaluatedTimeCode = false;
    m_totalCurveVertexCount = 0;
    m_totalCurveSegmentCount = 0;
    m_bounds = usd_vk::Bounds{};
    m_minBounds = glm::vec3(0.0f);
    m_maxBounds = glm::vec3(1.0f);
    m_startTimeCode = 0.0;
    m_endTimeCode = 0.0;
    m_fps = 24.0;
    m_currentTimeCode = 0.0;

    ++m_geometryRevision;
    ++m_dynamicVertexRevision;
    ++m_transformRevision;
    ++m_revision;
}

bool Scene::load(const std::string& filePath, bool loadPayloads) {
    SceneLoadOptions options;
    options.loadPayloads = loadPayloads;
    return load(filePath, options);
}

bool Scene::loadFromFile(const std::string& filePath, const SceneLoadOptions& options) {
    return load(filePath, options);
}

bool Scene::load(const std::string& filePath, const SceneLoadOptions& options) {
    clear();

    if (!m_stage) {
        m_stage = std::make_unique<USDStage>();
    }

    if (!m_stage->load(filePath, options.loadPayloads)) {
        usd_vk::Logger::error("Scene::load: Failed to open USD stage '{}'", filePath);
        return false;
    }

    m_filePath = filePath;
    m_loadOptions = options;
    m_startTimeCode = m_stage->getStartTimeCode();
    m_endTimeCode = m_stage->getEndTimeCode();
    m_fps = m_stage->getTimeCodesPerSecond();
    m_currentTimeCode = options.initialTimeCode.value_or(m_startTimeCode);

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        usd_vk::Logger::error("Scene::load: Failed to extract scene data from '{}'", filePath);
        clear();
        return false;
    }

    m_loaded = true;
    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;

    usd_vk::Logger::info("Scene loaded '{}': {} meshes ({} prototypes, {} instances), {} materials, {} lights, {} cameras, {} skeletons, {} volumes (timeCode={})",
                         m_filePath,
                         m_meshes.size(),
                         m_prototypes.size(),
                         m_instances.size(),
                         m_materials.size(),
                         m_lights.size(),
                         m_cameras.size(),
                         m_skeletons.size(),
                         m_volumes.size(),
                         m_currentTimeCode);
    return true;
}

bool Scene::setVariantSelection(const std::string& primPath,
                                const std::string& variantSet,
                                const std::string& variantName) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return false;
    }

    if (!m_stage->setVariantSelection(primPath, variantSet, variantName)) {
        return false;
    }

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        return false;
    }

    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;
    return true;
}

bool Scene::setPayloadsLoaded(bool loaded) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return false;
    }

    const bool ok = loaded ? m_stage->loadPayloads() : m_stage->unloadPayloads();
    if (!ok) {
        return false;
    }

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        return false;
    }

    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;
    return true;
}

bool Scene::arePayloadsLoaded() const {
    return m_stage && m_stage->arePayloadsLoaded();
}

const MeshData* Scene::findMeshByPath(const std::string& primPath) const {
    for (const auto& m : m_meshes) {
        if (m.primPath == primPath) {
            return &m;
        }
    }
    return nullptr;
}

const UsdMaterialData* Scene::findMaterialByPath(const std::string& primPath) const {
    for (const auto& mat : m_materials) {
        if (mat.primPath == primPath) {
            return &mat;
        }
    }
    return nullptr;
}

const SceneLight* Scene::findLightByPath(const std::string& primPath) const {
    for (const auto& light : m_lights) {
        if (light.primPath == primPath) {
            return &light;
        }
    }
    return nullptr;
}

const SceneCamera* Scene::findCameraByPath(const std::string& primPath) const {
    for (const auto& cam : m_cameras) {
        if (cam.primPath == primPath) {
            return &cam;
        }
    }
    return nullptr;
}

const SceneCamera* Scene::findCameraByPathOrName(const std::string& pathOrName) const {
    if (pathOrName.empty()) {
        return nullptr;
    }

    // 1. Exact prim path match
    for (const auto& cam : m_cameras) {
        if (cam.primPath == pathOrName) {
            return &cam;
        }
    }
    // 2. Exact prim name match
    for (const auto& cam : m_cameras) {
        if (cam.name == pathOrName) {
            return &cam;
        }
    }
    // 3. Exact path suffix match (e.g. "cameras/shot_cam" -> "/root/cameras/shot_cam")
    const std::string slashSuffix = (pathOrName.front() == '/') ? pathOrName : ("/" + pathOrName);
    for (const auto& cam : m_cameras) {
        if (endsWithString(cam.primPath, slashSuffix)) {
            return &cam;
        }
    }
    // 4. Case-insensitive path / name / suffix match
    const std::string lowerQuery = toLowerAsciiScene(pathOrName);
    const std::string lowerSlashSuffix = toLowerAsciiScene(slashSuffix);
    for (const auto& cam : m_cameras) {
        const std::string lowerPath = toLowerAsciiScene(cam.primPath);
        const std::string lowerName = toLowerAsciiScene(cam.name);
        if (lowerPath == lowerQuery || lowerName == lowerQuery ||
            endsWithString(lowerPath, lowerSlashSuffix)) {
            return &cam;
        }
    }
    return nullptr;
}

const SceneVolume* Scene::findVolumeByPath(const std::string& primPath) const {
    for (const auto& vol : m_volumes) {
        if (vol.primPath == primPath) {
            return &vol;
        }
    }
    return nullptr;
}

bool Scene::setPrimVisible(const std::string& primPath, bool visible) {
    if (!m_loaded || !m_impl) {
        return false;
    }
    const auto it = m_impl->hierarchyPathToIndex.find(primPath);
    if (it == m_impl->hierarchyPathToIndex.end()) {
        return false;
    }

    const size_t idx = static_cast<size_t>(it->second);
    if (idx >= m_impl->hierarchyLocalVisible.size()) {
        return false;
    }

    m_impl->hierarchyLocalVisible[idx] = visible;
    m_impl->primVisibilityOverrides[primPath] = visible;

    if (refreshHierarchyVisibility()) {
        recomputeSceneBounds();
        ++m_transformRevision;
        ++m_revision;
    }
    return true;
}

bool Scene::isPrimVisible(const std::string& primPath) const {
    if (!m_impl) {
        return false;
    }
    const auto it = m_impl->hierarchyPathToIndex.find(primPath);
    if (it == m_impl->hierarchyPathToIndex.end()) {
        return false;
    }
    const size_t idx = static_cast<size_t>(it->second);
    return (idx < m_hierarchy.size()) ? m_hierarchy[idx].visible : false;
}

bool Scene::refreshHierarchyVisibility() {
    if (!m_impl) {
        return false;
    }

    bool anyChanged = false;
    for (size_t i = 0; i < m_hierarchy.size() && i < m_impl->hierarchyLocalVisible.size(); ++i) {
        SceneHierarchyNode& node = m_hierarchy[i];
        const bool parentVis = (node.parentIndex >= 0 &&
                                static_cast<size_t>(node.parentIndex) < m_hierarchy.size())
                                   ? m_hierarchy[static_cast<size_t>(node.parentIndex)].visible
                                   : true;
        const bool effectiveVis = parentVis && m_impl->hierarchyLocalVisible[i];
        if (node.visible != effectiveVis) {
            node.visible = effectiveVis;
            anyChanged = true;
        }

        for (uint32_t mIdx : node.meshIndices) {
            if (mIdx < m_meshes.size() && m_meshes[mIdx].visible != effectiveVis) {
                m_meshes[mIdx].visible = effectiveVis;
                anyChanged = true;
            }
            if (mIdx < m_instances.size() && m_instances[mIdx].visible != effectiveVis) {
                m_instances[mIdx].visible = effectiveVis;
                anyChanged = true;
            }
        }
    }

    for (auto& vol : m_volumes) {
        const auto it = m_impl->hierarchyPathToIndex.find(vol.primPath);
        if (it != m_impl->hierarchyPathToIndex.end()) {
            const size_t idx = static_cast<size_t>(it->second);
            if (idx < m_hierarchy.size() && vol.visible != m_hierarchy[idx].visible) {
                vol.visible = m_hierarchy[idx].visible;
                anyChanged = true;
            }
        }
    }

    return anyChanged;
}

void Scene::setGpuSkinningEnabled(bool enabled) {
    if (m_gpuSkinningEnabled == enabled) {
        return;
    }
    m_gpuSkinningEnabled = enabled;

    if (!m_loaded || m_gpuSkinnedMeshes.empty()) {
        return;
    }

    if (m_gpuSkinningEnabled) {
        restoreRestPoseForSkinnedMeshes();
    } else {
        applyCpuSkinningAtTimeCode(m_currentTimeCode);
    }

    recomputeSceneBounds();
    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;
}

void Scene::restoreRestPoseForSkinnedMeshes() {
    for (const auto& gpuData : m_gpuSkinnedMeshes) {
        if (gpuData.meshIndex >= m_meshes.size() ||
            gpuData.prototypeId < 0 ||
            static_cast<size_t>(gpuData.prototypeId) >= m_prototypes.size()) {
            continue;
        }

        MeshData& md = m_meshes[gpuData.meshIndex];
        Mesh& proto = m_prototypes[static_cast<size_t>(gpuData.prototypeId)];

        md.vertices = gpuData.restPositions;
        md.normals = gpuData.restNormals;
        md.tangents = gpuData.restTangents;

        proto.setVertices(gpuData.restPositions);
        proto.setNormals(gpuData.restNormals);
        proto.setTangents(gpuData.restTangents);
        proto.computeBounds();

        md.localBounds = proto.getLocalBounds();
        md.worldBounds = transformBounds(md.localBounds, md.transform);
        if (gpuData.meshIndex < m_instances.size()) {
            m_instances[gpuData.meshIndex].worldBounds = md.worldBounds;
        }
    }
}

void Scene::applyCpuSkinningAtTimeCode(double timeCode) {
    if (!m_impl) {
        return;
    }

    const pxr::UsdTimeCode tc(timeCode);
    for (const auto& smb : m_impl->skinnedMeshBindings) {
        if (smb.skeletonIndex >= m_impl->skeletonBindings.size() ||
            smb.meshIndex >= m_meshes.size() ||
            smb.prototypeId < 0 ||
            static_cast<size_t>(smb.prototypeId) >= m_prototypes.size()) {
            continue;
        }
        const auto& skelBinding = m_impl->skeletonBindings[smb.skeletonIndex];
        pxr::VtMatrix4dArray skinXforms;
        if (!skelBinding.skelQuery.ComputeSkinningTransforms(&skinXforms, tc) || skinXforms.empty()) {
            continue;
        }

        pxr::VtVec3fArray skinnedPts = smb.restPoints;
        if (smb.skinningQuery.ComputeSkinnedPoints(skinXforms, &skinnedPts, tc)) {
            auto& md = m_meshes[smb.meshIndex];
            auto& proto = m_prototypes[static_cast<size_t>(smb.prototypeId)];
            const auto& ptMap = proto.getOriginalPointIndices();
            for (size_t v = 0; v < md.vertices.size() && v < ptMap.size(); ++v) {
                const uint32_t origIdx = ptMap[v];
                if (origIdx < skinnedPts.size()) {
                    const pxr::GfVec3f& p = skinnedPts[origIdx];
                    md.vertices[v] = glm::vec3(p[0], p[1], p[2]);
                }
            }
            proto.setVertices(md.vertices);

            bool normalsUpdated = false;
            if (smb.hasRestNormals) {
                pxr::VtVec3fArray skinnedNormals = smb.restNormals;
                if (smb.skinningQuery.ComputeSkinnedNormals(skinXforms, &skinnedNormals, tc)) {
                    for (size_t v = 0; v < md.normals.size() && v < ptMap.size(); ++v) {
                        const uint32_t origIdx = ptMap[v];
                        if (origIdx < skinnedNormals.size()) {
                            const pxr::GfVec3f& n = skinnedNormals[origIdx];
                            glm::vec3 nv(n[0], n[1], n[2]);
                            const float len = glm::length(nv);
                            md.normals[v] = (len > 1e-6f) ? (nv / len) : glm::vec3(0.0f, 1.0f, 0.0f);
                        }
                    }
                    proto.setNormals(md.normals);
                    normalsUpdated = true;
                }
            }
            if (!normalsUpdated) {
                proto.computeNormals();
                md.normals = proto.getNormals();
            }
            proto.computeTangents();
            md.tangents = proto.getTangents();
            proto.computeBounds();
            md.localBounds = proto.getLocalBounds();
            md.worldBounds = transformBounds(md.localBounds, md.transform);
            if (smb.meshIndex < m_instances.size()) {
                m_instances[smb.meshIndex].worldBounds = md.worldBounds;
            }
        }
    }
}

bool Scene::extractSceneAtTimeCode(double timeCode) {
    if (!m_stage || !m_stage->isValid()) {
        return false;
    }

    pxr::UsdStageRefPtr rawStage = m_stage->getRawStage();
    if (!rawStage) {
        return false;
    }

    m_meshes.clear();
    m_prototypes.clear();
    m_instances.clear();
    m_materials.clear();
    m_lights.clear();
    m_cameras.clear();
    m_skeletons.clear();
    m_volumes.clear();
    m_hierarchy.clear();
    m_variantSets.clear();
    m_skeletonInspectors.clear();
    m_gpuSkinnedMeshes.clear();
    m_dynamicPrototypeIds.clear();
    m_dirtyDynamicPrototypeIds.clear();
    m_prototypeVertexRevisions.clear();
    m_embeddedAssets.clear();
    m_impl->clearBindings();

    m_totalCurveVertexCount = 0;
    m_totalCurveSegmentCount = 0;

    const pxr::UsdTimeCode tc(timeCode);
    m_impl->stageRootTransform = m_stage->getStageRootTransform();
    m_impl->metersPerUnit = m_stage->getMetersPerUnit();
    const glm::mat4& stageRoot = m_impl->stageRootTransform;

    pxr::UsdGeomXformCache xformCache(tc);
    MaterialBindingCaches materialBindingCaches;

    // Deduplicated material cache: material prim path -> index in m_materials
    std::unordered_map<std::string, int32_t> materialPathToIndex;

    auto resolveOrAddMaterial = [&](const pxr::UsdPrim& prim) -> std::pair<int32_t, std::string> {
        const pxr::UsdShadeMaterial boundMat =
            MaterialExtractor::computeBoundMaterial(
                prim, &materialBindingCaches, m_loadOptions.materialPurposeMode);
        if (!boundMat || !boundMat.GetPrim().IsValid()) {
            return {-1, {}};
        }

        const std::string matPath = boundMat.GetPrim().GetPath().GetString();
        auto it = materialPathToIndex.find(matPath);
        if (it != materialPathToIndex.end()) {
            return {it->second, matPath};
        }

        const int32_t newIdx = static_cast<int32_t>(m_materials.size());
        UsdMaterialData matData = MaterialExtractor::extract(boundMat, tc);
        cacheMaterialEmbeddedAssets(matData, m_embeddedAssets);
        m_materials.push_back(std::move(matData));
        materialPathToIndex.emplace(matPath, newIdx);
        return {newIdx, matPath};
    };

    auto resolvePreferredUvPrimvar = [&](const pxr::UsdPrim& bindingPrim) -> std::string {
        if (!bindingPrim.IsValid()) {
            return {};
        }
        const int32_t matIdx = resolveOrAddMaterial(bindingPrim).first;
        if (matIdx >= 0 && static_cast<size_t>(matIdx) < m_materials.size() &&
            !m_materials[static_cast<size_t>(matIdx)].uvPrimvarName.empty()) {
            return m_materials[static_cast<size_t>(matIdx)].uvPrimvarName;
        }
        const pxr::UsdGeomImageable img(bindingPrim);
        const std::vector<pxr::UsdGeomSubset> subsets = pxr::UsdGeomSubset::GetGeomSubsets(
            img, pxr::UsdGeomTokens->face, pxr::UsdShadeTokens->materialBind);
        for (const auto& s : subsets) {
            const int32_t sIdx = resolveOrAddMaterial(s.GetPrim()).first;
            if (sIdx >= 0 && static_cast<size_t>(sIdx) < m_materials.size() &&
                !m_materials[static_cast<size_t>(sIdx)].uvPrimvarName.empty()) {
                return m_materials[static_cast<size_t>(sIdx)].uvPrimvarName;
            }
        }
        return {};
    };

    // Lightweight BasisCurves pre-pass to compute global curve segment counts & budget plan
    // WITHOUT reading/tessellating control points (prevents OOM on multi-GB fur caches like ALab).
    struct CurveBudgetPlan {
        bool useRibbon = false;
        uint32_t radialSegments = 6;
        uint32_t subdivisionsPerSegment = 4;
        uint32_t strandStride = 1;
        uint64_t totalCurves = 0;
        uint64_t totalSegments = 0;
        uint64_t globalVertexBudget = 0;
        uint64_t emittedVertices = 0;
        uint32_t curvePrimCount = 0;
    };
    CurveBudgetPlan curvePlan;
    curvePlan.globalVertexBudget = m_loadOptions.maxCurveVerticesBudget;
    {
        std::unordered_set<std::string> countedCurveProtos;
        auto countCurveProto = [&](const pxr::UsdPrim& curvePrim) {
            const std::string key = curvePrim.GetPath().GetString();
            if (!countedCurveProtos.insert(key).second) {
                return;
            }
            uint64_t cCount = 0;
            uint64_t sCount = 0;
            if (MeshExtractor::estimateBasisCurvesStats(
                    pxr::UsdGeomBasisCurves(curvePrim), tc, cCount, sCount)) {
                curvePlan.totalCurves += cCount;
                curvePlan.totalSegments += sCount;
                ++curvePlan.curvePrimCount;
            }
        };

        pxr::UsdPrimRange scanRange = rawStage->Traverse();
        for (auto sIt = scanRange.begin(); sIt != scanRange.end(); ++sIt) {
            const pxr::UsdPrim& p = *sIt;
            if (!isPrimVisibleAndRenderable(p, tc, m_loadOptions.purposeMode)) {
                sIt.PruneChildren();
                continue;
            }
            if (p.IsInstance()) {
                pxr::UsdPrimRange pr(p, pxr::UsdTraverseInstanceProxies());
                for (auto pi = pr.begin(); pi != pr.end(); ++pi) {
                    if (*pi == p) {
                        continue;
                    }
                    if (!isPrimVisibleAndRenderable(*pi, tc, m_loadOptions.purposeMode)) {
                        pi.PruneChildren();
                        continue;
                    }
                    if (pi->IsA<pxr::UsdGeomBasisCurves>()) {
                        const pxr::UsdPrim protoP = pi->GetPrimInPrototype();
                        countCurveProto(protoP.IsValid() ? protoP : *pi);
                    }
                }
                sIt.PruneChildren();
                continue;
            }
            if (p.IsA<pxr::UsdGeomPointInstancer>()) {
                const pxr::UsdGeomPointInstancer instancer(p);
                pxr::SdfPathVector protoTargets;
                instancer.GetPrototypesRel().GetTargets(&protoTargets);
                for (const auto& targetPath : protoTargets) {
                    const pxr::UsdPrim protoRoot = rawStage->GetPrimAtPath(targetPath);
                    if (!protoRoot.IsValid()) {
                        continue;
                    }
                    pxr::UsdPrimRange pr(protoRoot, pxr::UsdTraverseInstanceProxies());
                    for (auto pi = pr.begin(); pi != pr.end(); ++pi) {
                        if (!isProtoSubtreePrimRenderable(*pi, protoRoot, tc, m_loadOptions.purposeMode)) {
                            pi.PruneChildren();
                            continue;
                        }
                        if (pi->IsA<pxr::UsdGeomBasisCurves>()) {
                            const pxr::UsdPrim src =
                                pi->IsInstanceProxy() && pi->GetPrimInPrototype().IsValid()
                                    ? pi->GetPrimInPrototype()
                                    : *pi;
                            countCurveProto(src);
                        }
                    }
                }
                sIt.PruneChildren();
                continue;
            }
            if (p.IsA<pxr::UsdGeomBasisCurves>()) {
                countCurveProto(p);
            }
        }

        m_totalCurveSegmentCount = curvePlan.totalSegments;

        if (curvePlan.totalSegments > 0) {
            constexpr uint64_t kAutoRibbonSegmentThreshold = 20000u;
            const uint64_t budget = curvePlan.globalVertexBudget;
            const uint64_t estTubularFull =
                7u * (4u * curvePlan.totalSegments + curvePlan.totalCurves) + 2u * curvePlan.totalCurves;
            const uint64_t estTubularLean =
                5u * (curvePlan.totalSegments + curvePlan.totalCurves) + 2u * curvePlan.totalCurves;
            const uint64_t estRibbonSubdiv2 = 2u * (2u * curvePlan.totalSegments + curvePlan.totalCurves);
            const uint64_t estRibbonSubdiv1 = 2u * (curvePlan.totalSegments + curvePlan.totalCurves);

            auto configureRibbonForBudget = [&]() {
                curvePlan.useRibbon = true;
                if (budget == 0 || estRibbonSubdiv2 <= budget) {
                    curvePlan.subdivisionsPerSegment = 2u;
                    curvePlan.strandStride = 1u;
                } else if (estRibbonSubdiv1 <= budget) {
                    curvePlan.subdivisionsPerSegment = 1u;
                    curvePlan.strandStride = 1u;
                } else {
                    curvePlan.subdivisionsPerSegment = 1u;
                    const uint64_t stride = (estRibbonSubdiv1 + budget - 1u) / budget;
                    curvePlan.strandStride = static_cast<uint32_t>(std::max<uint64_t>(stride, 2u));
                }
            };

            switch (m_loadOptions.curveMode) {
                case CurveTessellationMode::Auto:
                    if (curvePlan.totalSegments <= kAutoRibbonSegmentThreshold &&
                        (budget == 0 || estTubularFull <= budget)) {
                        curvePlan.useRibbon = false;
                        curvePlan.radialSegments = 6u;
                        curvePlan.subdivisionsPerSegment = 4u;
                        curvePlan.strandStride = 1u;
                    } else {
                        configureRibbonForBudget();
                    }
                    break;
                case CurveTessellationMode::Ribbon:
                    configureRibbonForBudget();
                    break;
                case CurveTessellationMode::Tubular:
                    if (budget == 0 || estTubularFull <= budget) {
                        curvePlan.useRibbon = false;
                        curvePlan.radialSegments = 6u;
                        curvePlan.subdivisionsPerSegment = 4u;
                        curvePlan.strandStride = 1u;
                    } else if (estTubularLean <= budget) {
                        curvePlan.useRibbon = false;
                        curvePlan.radialSegments = 4u;
                        curvePlan.subdivisionsPerSegment = 1u;
                        curvePlan.strandStride = 1u;
                    } else {
                        usd_vk::Logger::warn(
                            "Scene: Tubular BasisCurves estimate ({} verts) exceeds maxCurveVerticesBudget ({}); "
                            "falling back to strided Ribbon tessellation to prevent OOM",
                            estTubularLean, budget);
                        configureRibbonForBudget();
                    }
                    break;
            }
        }
    }

    // Pre-pass: discover UsdSkelRoot prims and index bound skinned mesh paths BEFORE mesh extraction
    // so time-sampled vertex cache tracking never double-updates UsdSkel-deformed meshes.
    std::unordered_map<std::string, std::pair<uint32_t, pxr::UsdSkelSkinningQuery>> skinnedMeshLookup;
    std::unordered_map<std::string, uint32_t> skeletonPathToIndex;

    // Deduplicated prototype geometry cache: prototype key -> prototypeId
    std::unordered_map<std::string, int32_t> protoPathToId;

    auto getOrExtractPrototype = [&](const pxr::UsdGeomMesh& usdMesh,
                                     const pxr::UsdPrim& bindingPrim) -> int32_t {
        const pxr::UsdPrim matPrim = bindingPrim.IsValid() ? bindingPrim : usdMesh.GetPrim();
        const std::string preferredUv = resolvePreferredUvPrimvar(matPrim);
        const std::string rawPath = usdMesh.GetPrim().GetPath().GetString();
        const std::string key = preferredUv.empty() ? rawPath : (rawPath + "|uv:" + preferredUv);

        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        Mesh protoMesh;
        if (!MeshExtractor::extract(usdMesh, protoMesh, tc, resolveOrAddMaterial, bindingPrim, preferredUv)) {
            return -1;
        }

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(rawPath);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);

        // Register time-sampled non-skinned UsdGeomMesh caches (e.g. ALab geocache / CharFxCaches)
        const std::string bindingPathStr = matPrim.GetPath().GetString();
        if (skinnedMeshLookup.find(bindingPathStr) == skinnedMeshLookup.end()) {
            const bool pointsVary = usdMesh.GetPointsAttr().ValueMightBeTimeVarying();
            const bool topoVary = usdMesh.GetFaceVertexCountsAttr().ValueMightBeTimeVarying() ||
                                  usdMesh.GetFaceVertexIndicesAttr().ValueMightBeTimeVarying();
            bool normalsVary = false;
            bool normalsVertexAligned = false;
            bool normalsFromPrimvar = false;

            const pxr::UsdGeomPrimvarsAPI pvApi(usdMesh);
            const pxr::UsdGeomPrimvar npv = pvApi.GetPrimvar(pxr::TfToken("normals"));
            if (npv && npv.HasValue()) {
                normalsVary = npv.ValueMightBeTimeVarying();
                normalsFromPrimvar = true;
                const pxr::TfToken interp = npv.GetInterpolation();
                normalsVertexAligned = (interp == pxr::UsdGeomTokens->vertex ||
                                        interp == pxr::UsdGeomTokens->varying);
            } else if (usdMesh.GetNormalsAttr().IsValid() && usdMesh.GetNormalsAttr().HasValue()) {
                normalsVary = usdMesh.GetNormalsAttr().ValueMightBeTimeVarying();
                normalsFromPrimvar = false;
                const pxr::TfToken interp = usdMesh.GetNormalsInterpolation();
                normalsVertexAligned = (interp == pxr::UsdGeomTokens->vertex ||
                                        interp == pxr::UsdGeomTokens->varying);
            }

            if (pointsVary || topoVary || normalsVary) {
                if (!topoVary) {
                    m_prototypes[static_cast<size_t>(protoId)].setIsDynamicGeometry(true);
                    m_dynamicPrototypeIds.push_back(static_cast<uint32_t>(protoId));
                }

                const pxr::UsdPrim addressableGeom =
                    usdMesh.GetPrim().IsInPrototype() ? matPrim : usdMesh.GetPrim();
                Impl::TimeSampledMeshPrototype ts;
                ts.prototypeId = protoId;
                ts.geomPrimPath = addressableGeom.GetPath();
                ts.bindingPrimPath = matPrim.GetPath();
                ts.preferredUvPrimvar = preferredUv;
                ts.topologyTimeVarying = topoVary;
                ts.normalsTimeVarying = normalsVary;
                ts.normalsVertexAligned = normalsVertexAligned;
                ts.normalsFromPrimvar = normalsFromPrimvar;
                m_impl->protoIdToTimeSampledMeshIdx.emplace(protoId, m_impl->timeSampledMeshes.size());
                m_impl->timeSampledMeshes.push_back(std::move(ts));
            }
        }

        return protoId;
    };

    auto getOrExtractCurvesPrototype = [&](const pxr::UsdGeomBasisCurves& usdCurves,
                                           const pxr::UsdPrim& bindingPrim) -> int32_t {
        const pxr::UsdPrim matPrim = bindingPrim.IsValid() ? bindingPrim : usdCurves.GetPrim();
        const std::string preferredUv = resolvePreferredUvPrimvar(matPrim);
        const std::string rawPath = usdCurves.GetPrim().GetPath().GetString();
        const std::string key = preferredUv.empty() ? rawPath : (rawPath + "|uv:" + preferredUv);

        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        const uint64_t budget = curvePlan.globalVertexBudget;
        uint64_t remainingBudget = 0;
        if (budget > 0) {
            if (curvePlan.emittedVertices >= budget) {
                return -1;
            }
            remainingBudget = budget - curvePlan.emittedVertices;
        }

        Mesh protoMesh;
        bool ok = false;
        if (curvePlan.useRibbon) {
            ok = MeshExtractor::extractBasisCurvesRibbon(
                usdCurves, protoMesh, tc, resolveOrAddMaterial, bindingPrim,
                curvePlan.subdivisionsPerSegment,
                curvePlan.strandStride,
                false,
                remainingBudget,
                preferredUv);
        } else {
            ok = MeshExtractor::extractBasisCurves(
                usdCurves, protoMesh, tc, resolveOrAddMaterial, bindingPrim,
                curvePlan.radialSegments,
                curvePlan.subdivisionsPerSegment,
                preferredUv);
        }
        if (!ok) {
            return -1;
        }

        curvePlan.emittedVertices += protoMesh.getVertexCount();
        m_totalCurveVertexCount = curvePlan.emittedVertices;

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(rawPath);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);

        const bool countsVary = usdCurves.GetCurveVertexCountsAttr().ValueMightBeTimeVarying();
        const bool curvesVary =
            usdCurves.GetPointsAttr().ValueMightBeTimeVarying() ||
            countsVary ||
            usdCurves.GetWidthsAttr().ValueMightBeTimeVarying();
        if (curvesVary) {
            if (!countsVary) {
                m_prototypes[static_cast<size_t>(protoId)].setIsDynamicGeometry(true);
                m_dynamicPrototypeIds.push_back(static_cast<uint32_t>(protoId));
            }
            const pxr::UsdPrim addressableGeom =
                usdCurves.GetPrim().IsInPrototype() ? matPrim : usdCurves.GetPrim();
            Impl::TimeSampledCurvePrototype tsc;
            tsc.prototypeId = protoId;
            tsc.geomPrimPath = addressableGeom.GetPath();
            tsc.bindingPrimPath = matPrim.GetPath();
            tsc.preferredUvPrimvar = preferredUv;
            tsc.topologyTimeVarying = countsVary;
            tsc.useRibbon = curvePlan.useRibbon;
            tsc.radialSegments = curvePlan.radialSegments;
            tsc.subdivisionsPerSegment = curvePlan.subdivisionsPerSegment;
            tsc.strandStride = curvePlan.strandStride;
            tsc.maxVertices = remainingBudget;
            m_impl->protoIdToTimeSampledCurveIdx.emplace(protoId, m_impl->timeSampledCurves.size());
            m_impl->timeSampledCurves.push_back(std::move(tsc));
        }

        return protoId;
    };

    auto getOrExtractPointsPrototype = [&](const pxr::UsdGeomPoints& usdPoints,
                                           const pxr::UsdPrim& bindingPrim) -> int32_t {
        const std::string key = usdPoints.GetPrim().GetPath().GetString();
        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        Mesh protoMesh;
        if (!MeshExtractor::extractPoints(usdPoints, protoMesh, tc, resolveOrAddMaterial, bindingPrim)) {
            return -1;
        }

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(key);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);
        return protoId;
    };

    std::unordered_map<std::string, std::vector<uint32_t>> primPathToMeshIndices;

    // Resolve per-proxy material & subset bindings when an instance reuses an existing prototype
    auto resolveInstanceMaterials = [&](const pxr::UsdPrim& queryPrim,
                                        const Mesh& proto,
                                        int32_t& outMatIdx,
                                        std::string& outMatPath,
                                        std::vector<SubMesh>& outSubMeshes) {
        outSubMeshes = proto.getSubMeshes();
        auto [mIdx, mPath] = resolveOrAddMaterial(queryPrim);
        outMatIdx = mIdx;
        outMatPath = std::move(mPath);

        // If the query prim itself has GeomSubsets, resolve each subset's material binding
        const pxr::UsdGeomImageable img(queryPrim);
        const std::vector<pxr::UsdGeomSubset> subsets = pxr::UsdGeomSubset::GetGeomSubsets(
            img, pxr::UsdGeomTokens->face, pxr::UsdShadeTokens->materialBind
        );
        if (!subsets.empty()) {
            std::unordered_map<std::string, std::pair<int32_t, std::string>> subsetMatMap;
            for (const auto& s : subsets) {
                subsetMatMap.emplace(s.GetPrim().GetName().GetString(), resolveOrAddMaterial(s.GetPrim()));
            }
            for (auto& sm : outSubMeshes) {
                auto found = subsetMatMap.find(sm.name);
                if (found != subsetMatMap.end() && found->second.first >= 0) {
                    sm.materialIndex = found->second.first;
                    sm.materialPath = found->second.second;
                } else if (outMatIdx >= 0 && sm.materialIndex < 0) {
                    sm.materialIndex = outMatIdx;
                    sm.materialPath = outMatPath;
                }
            }
        } else if (outMatIdx >= 0) {
            for (auto& sm : outSubMeshes) {
                if (sm.name == "default" || sm.materialIndex < 0) {
                    sm.materialIndex = outMatIdx;
                    sm.materialPath = outMatPath;
                }
            }
        }

        if (outMatIdx < 0 && !outSubMeshes.empty()) {
            outMatIdx = outSubMeshes[0].materialIndex;
            outMatPath = outSubMeshes[0].materialPath;
        }
    };

    auto emitMeshInstance = [&](int32_t protoId,
                                const glm::mat4& worldTransform,
                                const std::string& primPath,
                                const std::string& name,
                                int32_t materialIndex,
                                const std::string& materialPath,
                                const std::vector<SubMesh>& subMeshes,
                                bool isInstance,
                                bool isPointInstance,
                                int32_t instanceIndex,
                                bool isSkinned) -> uint32_t {
        const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
        MeshData md = buildMeshDataFromPrototype(
            proto, worldTransform, primPath, name,
            materialIndex, materialPath, subMeshes, m_materials,
            isInstance, isPointInstance, instanceIndex, isSkinned
        );

        const uint32_t meshIdx = static_cast<uint32_t>(m_meshes.size());

        SceneInstance inst;
        inst.prototypeId = protoId;
        inst.meshIndex = meshIdx;
        inst.materialIndex = md.materialIndex;
        inst.instanceIndex = instanceIndex;
        inst.transform = md.transform;
        inst.prevTransform = md.transform;
        inst.worldBounds = md.worldBounds;
        inst.primPath = md.primPath;
        inst.prototypePath = md.prototypePath;
        inst.isInstance = isInstance;
        inst.isPointInstance = isPointInstance;
        inst.isEmissive = md.isEmissive;
        inst.isSkinned = isSkinned;
        inst.isDynamicGeometry = md.isDynamicGeometry;

        m_meshes.push_back(std::move(md));
        m_instances.push_back(std::move(inst));

        if (auto tsIt = m_impl->protoIdToTimeSampledMeshIdx.find(protoId);
            tsIt != m_impl->protoIdToTimeSampledMeshIdx.end()) {
            m_impl->timeSampledMeshes[tsIt->second].meshIndices.push_back(meshIdx);
        }
        if (auto tscIt = m_impl->protoIdToTimeSampledCurveIdx.find(protoId);
            tscIt != m_impl->protoIdToTimeSampledCurveIdx.end()) {
            m_impl->timeSampledCurves[tscIt->second].meshIndices.push_back(meshIdx);
        }
        return meshIdx;
    };

    auto extractLightPrim = [&](const pxr::UsdPrim& prim) {
        SceneLight light;
        light.name = prim.GetName().GetString();
        light.primPath = prim.GetPath().GetString();

        const pxr::UsdLuxLightAPI lightAPI(prim);
        pxr::GfVec3f color(1.0f, 1.0f, 1.0f);
        if (readLightAttr(prim, lightAPI.GetColorAttr(), "color", tc, color)) {
            light.color = glm::vec3(color[0], color[1], color[2]);
        }

        bool enableColorTemp = false;
        if (readLightAttr(prim, lightAPI.GetEnableColorTemperatureAttr(), "enableColorTemperature", tc, enableColorTemp) &&
            enableColorTemp) {
            float colorTemp = 6500.0f;
            readLightAttr(prim, lightAPI.GetColorTemperatureAttr(), "colorTemperature", tc, colorTemp);
            const pxr::GfVec3f bb = pxr::UsdLuxBlackbodyTemperatureAsRgb(colorTemp);
            light.color *= glm::vec3(bb[0], bb[1], bb[2]);
        }

        float intensity = 1.0f;
        if (readLightAttr(prim, lightAPI.GetIntensityAttr(), "intensity", tc, intensity)) {
            light.intensity = intensity;
        }
        float exposure = 0.0f;
        if (readLightAttr(prim, lightAPI.GetExposureAttr(), "exposure", tc, exposure)) {
            light.exposure = exposure;
        }
        bool normalize = false;
        if (readLightAttr(prim, lightAPI.GetNormalizeAttr(), "normalize", tc, normalize)) {
            light.normalize = normalize;
        }

        float rawWidth = 1.0f;
        float rawHeight = 1.0f;
        float rawRadius = 0.5f;

        if (prim.IsA<pxr::UsdLuxDistantLight>()) {
            light.type = LightType::Distant;
            const pxr::UsdLuxDistantLight dl(prim);
            float angle = 0.53f;
            if (readLightAttr(prim, dl.GetAngleAttr(), "angle", tc, angle)) {
                light.angle = angle;
            }
        } else if (prim.IsA<pxr::UsdLuxRectLight>()) {
            light.type = LightType::Rect;
            const pxr::UsdLuxRectLight rl(prim);
            readLightAttr(prim, rl.GetWidthAttr(), "width", tc, rawWidth);
            readLightAttr(prim, rl.GetHeightAttr(), "height", tc, rawHeight);
            light.texturePath = resolveLightTextureAttr(prim, rl.GetTextureFileAttr(), "texture:file", tc);
        } else if (prim.IsA<pxr::UsdLuxSphereLight>()) {
            light.type = LightType::Sphere;
            const pxr::UsdLuxSphereLight sl(prim);
            readLightAttr(prim, sl.GetRadiusAttr(), "radius", tc, rawRadius);
        } else if (prim.IsA<pxr::UsdLuxDiskLight>()) {
            light.type = LightType::Disk;
            const pxr::UsdLuxDiskLight dkl(prim);
            readLightAttr(prim, dkl.GetRadiusAttr(), "radius", tc, rawRadius);
        } else if (prim.IsA<pxr::UsdLuxCylinderLight>()) {
            // Approximate UsdLuxCylinderLight cleanly as two-sided RectLight (length x 2*radius)
            light.type = LightType::Rect;
            light.twoSided = true;
            const pxr::UsdLuxCylinderLight cl(prim);
            float cylLength = 1.0f;
            float cylRadius = 0.5f;
            readLightAttr(prim, cl.GetLengthAttr(), "length", tc, cylLength);
            readLightAttr(prim, cl.GetRadiusAttr(), "radius", tc, cylRadius);
            rawWidth = std::max(cylLength, 1e-4f);
            rawHeight = std::max(2.0f * cylRadius, 1e-4f);
            rawRadius = std::max(cylRadius, 1e-4f);
        } else if (prim.IsA<pxr::UsdLuxDomeLight>()) {
            light.type = LightType::Dome;
            const pxr::UsdLuxDomeLight dome(prim);
            light.texturePath = resolveLightTextureAttr(prim, dome.GetTextureFileAttr(), "texture:file", tc);
        } else if (prim.IsA<pxr::UsdLuxDomeLight_1>()) {
            light.type = LightType::Dome;
            const pxr::UsdLuxDomeLight_1 dome1(prim);
            light.texturePath = resolveLightTextureAttr(prim, dome1.GetTextureFileAttr(), "texture:file", tc);
        }

        const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        applyLightWorldTransform(light, worldXf, rawWidth, rawHeight, rawRadius);
        cacheEmbeddedAssetIfNeeded(light.texturePath, m_embeddedAssets);

        const uint32_t lightIdx = static_cast<uint32_t>(m_lights.size());
        m_lights.push_back(std::move(light));
        m_impl->lightBindings.push_back(Impl::LightBinding{
            lightIdx, prim.GetPath(), rawWidth, rawHeight, rawRadius
        });
    };

    auto extractCameraPrim = [&](const pxr::UsdPrim& prim) {
        const pxr::UsdGeomCamera usdCam(prim);
        const pxr::GfCamera gfCam = usdCam.GetCamera(tc);

        SceneCamera cam;
        cam.name = prim.GetName().GetString();
        cam.primPath = prim.GetPath().GetString();
        cam.focalLength = gfCam.GetFocalLength();
        cam.horizontalAperture = gfCam.GetHorizontalAperture();
        cam.verticalAperture = gfCam.GetVerticalAperture();
        cam.fovYDegrees = gfCam.GetFieldOfView(pxr::GfCamera::FOVVertical);
        cam.fovXDegrees = gfCam.GetFieldOfView(pxr::GfCamera::FOVHorizontal);

        const pxr::GfRange1f clipRange = gfCam.GetClippingRange();
        const float mpu = static_cast<float>(m_impl->metersPerUnit);
        cam.nearClip = clipRange.GetMin() * mpu;
        cam.farClip = clipRange.GetMax() * mpu;
        cam.isOrthographic = (gfCam.GetProjection() == pxr::GfCamera::Orthographic);

        const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        applyCameraWorldTransform(cam, worldXf);

        const uint32_t camIdx = static_cast<uint32_t>(m_cameras.size());
        m_cameras.push_back(std::move(cam));
        m_impl->cameraBindings.push_back(Impl::CameraBinding{camIdx, prim.GetPath()});
    };

    auto extractVolumePrim = [&](const pxr::UsdPrim& prim) {
        const pxr::UsdVolVolume usdVol(prim);
        const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneVolume vol;
        if (!VolumeExtractor::extract(usdVol, vol, worldXf, tc)) {
            return;
        }
        const uint32_t volIdx = static_cast<uint32_t>(m_volumes.size());
        m_volumes.push_back(std::move(vol));
        m_impl->volumeBindings.push_back(Impl::VolumeBinding{volIdx, prim.GetPath()});
    };

    // Populate UsdSkelRoot skeletons & bound skinned mesh lookup
    for (const pxr::UsdPrim& prim : rawStage->Traverse()) {
        if (!prim.IsA<pxr::UsdSkelRoot>()) {
            continue;
        }
        const pxr::UsdSkelRoot skelRoot(prim);
        if (!m_impl->skelCache.Populate(skelRoot, pxr::UsdTraverseInstanceProxies())) {
            continue;
        }

        std::vector<pxr::UsdSkelBinding> bindings;
        if (!m_impl->skelCache.ComputeSkelBindings(skelRoot, &bindings, pxr::UsdTraverseInstanceProxies())) {
            continue;
        }

        for (const pxr::UsdSkelBinding& binding : bindings) {
            const pxr::UsdSkelSkeleton skel = binding.GetSkeleton();
            if (!skel || !skel.GetPrim().IsValid()) {
                continue;
            }
            const pxr::UsdSkelSkeletonQuery skelQuery = m_impl->skelCache.GetSkelQuery(skel);
            if (!skelQuery.IsValid()) {
                continue;
            }

            const std::string skelPath = skel.GetPrim().GetPath().GetString();
            uint32_t skelIdx = 0;
            auto skelIt = skeletonPathToIndex.find(skelPath);
            if (skelIt == skeletonPathToIndex.end()) {
                skelIdx = static_cast<uint32_t>(m_skeletons.size());
                SkelInfo info;
                info.name = skel.GetPrim().GetName().GetString();
                info.skeletonPath = skelPath;
                info.skelRootPath = prim.GetPath().GetString();
                info.hasAnimation = skelQuery.HasBindPose() && skelQuery.GetAnimQuery().IsValid();

                const pxr::VtTokenArray jointOrder = skelQuery.GetJointOrder();
                info.jointNames.reserve(jointOrder.size());
                for (const pxr::TfToken& jTok : jointOrder) {
                    info.jointNames.push_back(jTok.GetString());
                }

                pxr::VtMatrix4dArray jointWorldXforms;
                if (skelQuery.ComputeJointWorldTransforms(&jointWorldXforms, &xformCache)) {
                    info.jointWorldTransforms.reserve(jointWorldXforms.size());
                    for (const pxr::GfMatrix4d& jm : jointWorldXforms) {
                        info.jointWorldTransforms.push_back(stageRoot * gfMatrixToGlm(jm));
                    }
                }

                pxr::VtMatrix4dArray skinXforms;
                if (skelQuery.ComputeSkinningTransforms(&skinXforms, tc)) {
                    info.skinningTransforms.reserve(skinXforms.size());
                    for (const pxr::GfMatrix4d& sm : skinXforms) {
                        info.skinningTransforms.push_back(gfMatrixToGlm(sm));
                    }
                }

                m_skeletons.push_back(std::move(info));

                // Populate pure-STL SkeletonInspectorData (with parent indices via UsdSkelTopology)
                const SkelInfo& storedInfo = m_skeletons.back();
                SkeletonInspectorData insp;
                insp.skeletonPath = storedInfo.skeletonPath;
                insp.name = storedInfo.name;
                insp.jointNames = storedInfo.jointNames;
                insp.jointCount = static_cast<uint32_t>(storedInfo.jointNames.size());
                insp.animatedWorldTransforms = storedInfo.jointWorldTransforms;
                const pxr::UsdSkelTopology& topo = skelQuery.GetTopology();
                insp.jointParents.resize(insp.jointCount, -1);
                for (uint32_t j = 0; j < insp.jointCount; ++j) {
                    insp.jointParents[j] = (j < topo.size()) ? static_cast<int32_t>(topo.GetParent(j)) : -1;
                }
                m_skeletonInspectors.push_back(std::move(insp));

                skeletonPathToIndex.emplace(skelPath, skelIdx);
                m_impl->skeletonBindings.push_back(Impl::SkeletonBinding{
                    skelIdx, skel.GetPrim().GetPath(), skelQuery
                });
            } else {
                skelIdx = skelIt->second;
            }

            for (const pxr::UsdSkelSkinningQuery& sq : binding.GetSkinningTargets()) {
                if (sq.IsValid() && sq.GetPrim().IsValid()) {
                    skinnedMeshLookup.emplace(sq.GetPrim().GetPath().GetString(), std::make_pair(skelIdx, sq));
                }
            }
        }
    }

    // Main stage traversal (default predicate automatically skips class/abstract & inactive prims)
    pxr::UsdPrimRange range = rawStage->Traverse();
    for (auto it = range.begin(); it != range.end(); ++it) {
        const pxr::UsdPrim& prim = *it;

        if (!isPrimVisibleAndRenderable(prim, tc, m_loadOptions.purposeMode)) {
            it.PruneChildren();
            continue;
        }

        // 1. Native USD Scenegraph Instancing (instanceable = true)
        if (prim.IsInstance()) {
            pxr::UsdPrimRange proxyRange(prim, pxr::UsdTraverseInstanceProxies());
            for (auto pIt = proxyRange.begin(); pIt != proxyRange.end(); ++pIt) {
                const pxr::UsdPrim& proxyPrim = *pIt;
                if (proxyPrim == prim) {
                    continue;
                }
                if (!isPrimVisibleAndRenderable(proxyPrim, tc, m_loadOptions.purposeMode)) {
                    pIt.PruneChildren();
                    continue;
                }

                if (proxyPrim.IsA<pxr::UsdGeomMesh>()) {
                    const pxr::UsdPrim protoMeshPrim = proxyPrim.GetPrimInPrototype();
                    const pxr::UsdGeomMesh protoUsdMesh(protoMeshPrim.IsValid() ? protoMeshPrim : proxyPrim);
                    const int32_t protoId = getOrExtractPrototype(protoUsdMesh, proxyPrim);
                    if (protoId < 0) {
                        continue;
                    }

                    int32_t matIdx = -1;
                    std::string matPath;
                    std::vector<SubMesh> subMeshes;
                    resolveInstanceMaterials(proxyPrim,
                                             m_prototypes[static_cast<size_t>(protoId)],
                                             matIdx, matPath, subMeshes);

                    const glm::mat4 worldXf =
                        stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(proxyPrim));

                    const uint32_t meshIdx = emitMeshInstance(
                        protoId,
                        worldXf,
                        proxyPrim.GetPath().GetString(),
                        proxyPrim.GetName().GetString(),
                        matIdx,
                        matPath,
                        subMeshes,
                        true,  // isInstance
                        false, // isPointInstance
                        -1,
                        false
                    );

                    m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{
                        meshIdx, proxyPrim.GetPath()
                    });
                    primPathToMeshIndices[proxyPrim.GetPath().GetString()].push_back(meshIdx);
                } else if (proxyPrim.IsA<pxr::UsdGeomBasisCurves>()) {
                    const pxr::UsdPrim protoCurvesPrim = proxyPrim.GetPrimInPrototype();
                    const pxr::UsdGeomBasisCurves protoCurves(protoCurvesPrim.IsValid() ? protoCurvesPrim : proxyPrim);
                    const int32_t protoId = getOrExtractCurvesPrototype(protoCurves, proxyPrim);
                    if (protoId < 0) {
                        continue;
                    }

                    int32_t matIdx = -1;
                    std::string matPath;
                    std::vector<SubMesh> subMeshes;
                    resolveInstanceMaterials(proxyPrim,
                                             m_prototypes[static_cast<size_t>(protoId)],
                                             matIdx, matPath, subMeshes);

                    const glm::mat4 worldXf =
                        stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(proxyPrim));
                    const uint32_t meshIdx = emitMeshInstance(
                        protoId, worldXf,
                        proxyPrim.GetPath().GetString(), proxyPrim.GetName().GetString(),
                        matIdx, matPath, subMeshes,
                        true, false, -1, false
                    );
                    m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, proxyPrim.GetPath()});
                    primPathToMeshIndices[proxyPrim.GetPath().GetString()].push_back(meshIdx);
                } else if (proxyPrim.IsA<pxr::UsdGeomPoints>()) {
                    const pxr::UsdPrim protoPtsPrim = proxyPrim.GetPrimInPrototype();
                    const pxr::UsdGeomPoints protoPts(protoPtsPrim.IsValid() ? protoPtsPrim : proxyPrim);
                    const int32_t protoId = getOrExtractPointsPrototype(protoPts, proxyPrim);
                    if (protoId < 0) {
                        continue;
                    }

                    int32_t matIdx = -1;
                    std::string matPath;
                    std::vector<SubMesh> subMeshes;
                    resolveInstanceMaterials(proxyPrim,
                                             m_prototypes[static_cast<size_t>(protoId)],
                                             matIdx, matPath, subMeshes);

                    const glm::mat4 worldXf =
                        stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(proxyPrim));
                    const uint32_t meshIdx = emitMeshInstance(
                        protoId, worldXf,
                        proxyPrim.GetPath().GetString(), proxyPrim.GetName().GetString(),
                        matIdx, matPath, subMeshes,
                        true, false, -1, false
                    );
                    m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, proxyPrim.GetPath()});
                    primPathToMeshIndices[proxyPrim.GetPath().GetString()].push_back(meshIdx);
                } else if (proxyPrim.IsA<pxr::UsdVolVolume>()) {
                    extractVolumePrim(proxyPrim);
                } else if (isUsdLuxLightPrim(proxyPrim)) {
                    extractLightPrim(proxyPrim);
                } else if (proxyPrim.IsA<pxr::UsdGeomCamera>()) {
                    extractCameraPrim(proxyPrim);
                }
            }

            it.PruneChildren();
            continue;
        }

        // 2. UsdGeomPointInstancer (ComputeInstanceTransformsAtTime + ComputeMaskAtTime)
        if (prim.IsA<pxr::UsdGeomPointInstancer>()) {
            const pxr::UsdGeomPointInstancer instancer(prim);
            pxr::SdfPathVector protoTargets;
            instancer.GetPrototypesRel().GetTargets(&protoTargets);

            pxr::VtIntArray protoIndices;
            instancer.GetProtoIndicesAttr().Get(&protoIndices, tc);

            pxr::VtMatrix4dArray instanceXforms;
            const bool xformsOk = instancer.ComputeInstanceTransformsAtTime(
                &instanceXforms,
                tc,
                tc,
                pxr::UsdGeomPointInstancer::IncludeProtoXform,
                pxr::UsdGeomPointInstancer::IgnoreMask
            );

            // ComputeMaskAtTime accurately honors invisibleIds (empty mask means all visible)
            const std::vector<bool> mask = instancer.ComputeMaskAtTime(tc);

            if (xformsOk && !protoTargets.empty() && !protoIndices.empty()) {
                Impl::PointInstancerBinding piBinding;
                piBinding.instancerPath = prim.GetPath();
                piBinding.protoGroups.resize(protoTargets.size());

                for (size_t pIdx = 0; pIdx < protoTargets.size(); ++pIdx) {
                    const pxr::UsdPrim protoRoot = rawStage->GetPrimAtPath(protoTargets[pIdx]);
                    if (!protoRoot.IsValid()) {
                        continue;
                    }

                    pxr::UsdPrimRange protoRange(protoRoot, pxr::UsdTraverseInstanceProxies());
                    for (auto prIt = protoRange.begin(); prIt != protoRange.end(); ++prIt) {
                        const pxr::UsdPrim& pmPrim = *prIt;
                        if (!isProtoSubtreePrimRenderable(pmPrim, protoRoot, tc, m_loadOptions.purposeMode)) {
                            prIt.PruneChildren();
                            continue;
                        }
                        const bool isMesh = pmPrim.IsA<pxr::UsdGeomMesh>();
                        const bool isCurves = pmPrim.IsA<pxr::UsdGeomBasisCurves>();
                        const bool isPoints = pmPrim.IsA<pxr::UsdGeomPoints>();
                        if (!isMesh && !isCurves && !isPoints) {
                            continue;
                        }

                        const pxr::UsdPrim geomSource =
                            pmPrim.IsInstanceProxy() && pmPrim.GetPrimInPrototype().IsValid()
                                ? pmPrim.GetPrimInPrototype()
                                : pmPrim;

                        int32_t protoId = -1;
                        if (isMesh) {
                            protoId = getOrExtractPrototype(pxr::UsdGeomMesh(geomSource), pmPrim);
                        } else if (isCurves) {
                            protoId = getOrExtractCurvesPrototype(pxr::UsdGeomBasisCurves(geomSource), pmPrim);
                        } else if (isPoints) {
                            protoId = getOrExtractPointsPrototype(pxr::UsdGeomPoints(geomSource), pmPrim);
                        }
                        if (protoId < 0) {
                            continue;
                        }

                        int32_t matIdx = -1;
                        std::string matPath;
                        std::vector<SubMesh> subMeshes;
                        resolveInstanceMaterials(pmPrim,
                                                 m_prototypes[static_cast<size_t>(protoId)],
                                                 matIdx, matPath, subMeshes);

                        glm::mat4 relToRoot(1.0f);
                        if (pmPrim != protoRoot) {
                            bool resetsStack = false;
                            relToRoot = gfMatrixToGlm(
                                xformCache.ComputeRelativeTransform(pmPrim, protoRoot, &resetsStack)
                            );
                        }

                        Impl::PointInstancerProtoMesh entry;
                        entry.prototypeId = protoId;
                        entry.protoRootPath = protoRoot.GetPath();
                        entry.protoMeshPath = pmPrim.GetPath();
                        entry.relToProtoRoot = relToRoot;
                        entry.materialIndex = matIdx;
                        entry.materialPath = std::move(matPath);
                        entry.subMeshes = std::move(subMeshes);
                        piBinding.protoGroups[pIdx].push_back(std::move(entry));
                    }
                }

                const glm::mat4 instancerWorldXf =
                    stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
                const std::string instancerPathStr = prim.GetPath().GetString();

                const size_t instanceCount = std::min(protoIndices.size(), instanceXforms.size());
                for (size_t instIdx = 0; instIdx < instanceCount; ++instIdx) {
                    if (!mask.empty() && instIdx < mask.size() && !mask[instIdx]) {
                        continue; // Hidden by invisibleIds
                    }

                    const int pGroupIdx = protoIndices[instIdx];
                    if (pGroupIdx < 0 || static_cast<size_t>(pGroupIdx) >= piBinding.protoGroups.size()) {
                        continue;
                    }

                    const glm::mat4 instLocalXf = gfMatrixToGlm(instanceXforms[instIdx]);
                    const auto& groupEntries = piBinding.protoGroups[static_cast<size_t>(pGroupIdx)];

                    for (size_t eIdx = 0; eIdx < groupEntries.size(); ++eIdx) {
                        const auto& entry = groupEntries[eIdx];
                        const glm::mat4 worldXf = instancerWorldXf * instLocalXf * entry.relToProtoRoot;
                        const std::string instMeshPath =
                            instancerPathStr + "[" + std::to_string(instIdx) + "]/" +
                            entry.protoMeshPath.GetName();
                        const std::string instMeshName =
                            entry.protoMeshPath.GetName() + "_" + std::to_string(instIdx);

                        const uint32_t meshIdx = emitMeshInstance(
                            entry.prototypeId,
                            worldXf,
                            instMeshPath,
                            instMeshName,
                            entry.materialIndex,
                            entry.materialPath,
                            entry.subMeshes,
                            true, // isInstance
                            true, // isPointInstance
                            static_cast<int32_t>(instIdx),
                            false
                        );

                        piBinding.slots.push_back(Impl::PointInstancerInstanceSlot{
                            meshIdx, instIdx, static_cast<size_t>(pGroupIdx), eIdx
                        });
                        primPathToMeshIndices[instancerPathStr].push_back(meshIdx);
                    }
                }

                m_impl->pointInstancers.push_back(std::move(piBinding));
            }

            // Prune children so Prototypes/* are NOT also emitted as standalone world meshes
            it.PruneChildren();
            continue;
        }

        // 3. Regular UsdGeomMesh
        if (prim.IsA<pxr::UsdGeomMesh>()) {
            const pxr::UsdGeomMesh usdMesh(prim);
            const int32_t protoId = getOrExtractPrototype(usdMesh, prim);
            if (protoId < 0) {
                continue;
            }

            const std::string primPathStr = prim.GetPath().GetString();
            const auto skelMatch = skinnedMeshLookup.find(primPathStr);
            const bool isSkinned = (skelMatch != skinnedMeshLookup.end()) &&
                                   (skelMatch->second.first < m_impl->skeletonBindings.size());

            // Per OpenUSD UsdSkel specification, ComputeSkinnedPoints/Normals emit vertices
            // in the bound Skeleton prim's local coordinate space.
            const pxr::UsdPrim xformPrim =
                isSkinned ? m_impl->skeletonBindings[skelMatch->second.first].skelQuery.GetPrim()
                          : prim;

            const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
            const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(xformPrim));

            const uint32_t meshIdx = emitMeshInstance(
                protoId,
                worldXf,
                primPathStr,
                prim.GetName().GetString(),
                proto.getMaterialIndex(),
                proto.getMaterialPath(),
                proto.getSubMeshes(),
                false,
                false,
                -1,
                isSkinned
            );

            m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, xformPrim.GetPath()});
            primPathToMeshIndices[primPathStr].push_back(meshIdx);

            if (isSkinned) {
                const uint32_t skelIdx = skelMatch->second.first;
                const pxr::UsdSkelSkinningQuery& sq = skelMatch->second.second;

                Impl::SkinnedMeshBinding smb;
                smb.meshIndex = meshIdx;
                smb.skeletonIndex = skelIdx;
                smb.prototypeId = protoId;
                smb.meshPath = prim.GetPath();
                smb.skinningQuery = sq;
                usdMesh.GetPointsAttr().Get(&smb.restPoints, pxr::UsdTimeCode::Default());
                smb.hasRestNormals = extractRestVertexNormals(usdMesh, smb.restPoints.size(), smb.restNormals);

                // Build GPU Compute Skinning rest geometry & 4-bone influence payload BEFORE CPU skinning mutates proto
                GpuSkinnedMeshData gpuData;
                gpuData.prototypeId = protoId;
                gpuData.meshIndex = meshIdx;
                gpuData.skeletonIndex = skelIdx;
                gpuData.primPath = primPathStr;
                gpuData.skeletonPath = m_skeletons[skelIdx].skeletonPath;

                const Mesh& restProto = m_prototypes[static_cast<size_t>(protoId)];
                gpuData.restPositions = restProto.getVertices();
                gpuData.restNormals = restProto.getNormals();
                gpuData.restTangents = restProto.getTangents();
                gpuData.geomBindTransform = gfMatrixToGlm(sq.GetGeomBindTransform(tc));

                const size_t restPtCount = smb.restPoints.size();
                pxr::VtIntArray rawIndices;
                pxr::VtFloatArray rawWeights;
                const int numInfPerPt = std::max(sq.GetNumInfluencesPerComponent(), 1);
                const bool hasInfluences =
                    restPtCount > 0 &&
                    sq.ComputeVaryingJointInfluences(restPtCount, &rawIndices, &rawWeights, tc) &&
                    rawIndices.size() == restPtCount * static_cast<size_t>(numInfPerPt) &&
                    rawWeights.size() == restPtCount * static_cast<size_t>(numInfPerPt);

                const size_t vertCount = restProto.getVertexCount();
                const auto& ptMap = restProto.getOriginalPointIndices();
                gpuData.jointIndices.assign(vertCount, glm::uvec4(0u));
                gpuData.jointWeights.assign(vertCount, glm::vec4(1.0f, 0.0f, 0.0f, 0.0f));

                if (hasInfluences) {
                    std::vector<std::pair<float, uint32_t>> infs;
                    for (size_t v = 0; v < vertCount; ++v) {
                        const size_t ptIdx = (v < ptMap.size()) ? static_cast<size_t>(ptMap[v]) : v;
                        if (ptIdx >= restPtCount) {
                            continue;
                        }
                        const size_t base = ptIdx * static_cast<size_t>(numInfPerPt);
                        infs.clear();
                        for (int k = 0; k < numInfPerPt; ++k) {
                            const int jIdx = rawIndices[base + static_cast<size_t>(k)];
                            const float w = rawWeights[base + static_cast<size_t>(k)];
                            if (jIdx >= 0 && std::isfinite(w) && w > 0.0f) {
                                infs.emplace_back(w, static_cast<uint32_t>(jIdx));
                            }
                        }
                        if (infs.size() > 4) {
                            std::sort(infs.begin(), infs.end(),
                                      [](const auto& a, const auto& b) { return a.first > b.first; });
                            infs.resize(4);
                        }

                        glm::uvec4 packedIdx(0u);
                        glm::vec4 packedW(0.0f);
                        float wSum = 0.0f;
                        for (size_t k = 0; k < infs.size(); ++k) {
                            packedIdx[static_cast<glm::length_t>(k)] = infs[k].second;
                            packedW[static_cast<glm::length_t>(k)] = infs[k].first;
                            wSum += infs[k].first;
                        }
                        if (wSum > 1e-6f && numInfPerPt > 4) {
                            packedW /= wSum;
                        } else if (wSum <= 1e-6f) {
                            packedIdx = glm::uvec4(0u);
                            packedW = glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);
                        }
                        gpuData.jointIndices[v] = packedIdx;
                        gpuData.jointWeights[v] = packedW;
                    }
                }

                // Populate initial animated skinning matrix palette
                pxr::VtMatrix4dArray initSkinXforms;
                if (m_impl->skeletonBindings[skelIdx].skelQuery.ComputeSkinningTransforms(&initSkinXforms, tc)) {
                    gpuData.skinningMatrices = computeMeshSkinningMatrices(
                        initSkinXforms, sq, gpuData.geomBindTransform);
                }

                smb.gpuSkinnedIndex = static_cast<uint32_t>(m_gpuSkinnedMeshes.size());
                m_gpuSkinnedMeshes.push_back(std::move(gpuData));
                m_impl->skinnedMeshBindings.push_back(std::move(smb));
            }
            continue;
        }

        // 3b. UsdGeomBasisCurves (hair/fur/grass tubular tessellation)
        if (prim.IsA<pxr::UsdGeomBasisCurves>()) {
            const pxr::UsdGeomBasisCurves usdCurves(prim);
            const int32_t protoId = getOrExtractCurvesPrototype(usdCurves, prim);
            if (protoId < 0) {
                continue;
            }

            const std::string primPathStr = prim.GetPath().GetString();
            const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
            const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));

            const uint32_t meshIdx = emitMeshInstance(
                protoId,
                worldXf,
                primPathStr,
                prim.GetName().GetString(),
                proto.getMaterialIndex(),
                proto.getMaterialPath(),
                proto.getSubMeshes(),
                false,
                false,
                -1,
                false
            );
            m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, prim.GetPath()});
            primPathToMeshIndices[primPathStr].push_back(meshIdx);
            continue;
        }

        // 3c. UsdGeomPoints (point cloud icosahedron splat tessellation)
        if (prim.IsA<pxr::UsdGeomPoints>()) {
            const pxr::UsdGeomPoints usdPoints(prim);
            const int32_t protoId = getOrExtractPointsPrototype(usdPoints, prim);
            if (protoId < 0) {
                continue;
            }

            const std::string primPathStr = prim.GetPath().GetString();
            const Mesh& proto = m_prototypes[static_cast<size_t>(protoId)];
            const glm::mat4 worldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));

            const uint32_t meshIdx = emitMeshInstance(
                protoId,
                worldXf,
                primPathStr,
                prim.GetName().GetString(),
                proto.getMaterialIndex(),
                proto.getMaterialPath(),
                proto.getSubMeshes(),
                false,
                false,
                -1,
                false
            );
            m_impl->animatedMeshes.push_back(Impl::AnimatedMeshBinding{meshIdx, prim.GetPath()});
            primPathToMeshIndices[primPathStr].push_back(meshIdx);
            continue;
        }

        // 3d. UsdVolVolume (3D volumetric cloud/fog/plume)
        if (prim.IsA<pxr::UsdVolVolume>()) {
            extractVolumePrim(prim);
            continue;
        }

        // 4. UsdLux Lights
        if (isUsdLuxLightPrim(prim)) {
            extractLightPrim(prim);
            continue;
        }

        // 5. UsdGeomCamera
        if (prim.IsA<pxr::UsdGeomCamera>()) {
            extractCameraPrim(prim);
            continue;
        }
    }

    // Apply initial CPU skinning deformation when GPU skinning is disabled
    if (!m_gpuSkinningEnabled) {
        applyCpuSkinningAtTimeCode(timeCode);
    }

    if (curvePlan.totalSegments > 0) {
        usd_vk::Logger::info(
            "Scene: BasisCurves summary — {} prims, {} curves, {} segments, mode={} (subdiv={}, stride={}), emitted {} / {} verts",
            curvePlan.curvePrimCount,
            curvePlan.totalCurves,
            curvePlan.totalSegments,
            curvePlan.useRibbon ? "Ribbon" : "Tubular",
            curvePlan.subdivisionsPerSegment,
            curvePlan.strandStride,
            curvePlan.emittedVertices,
            curvePlan.globalVertexBudget);
    }

    // Collect pure-STL USD VariantSets across stage
    for (const pxr::UsdPrim& prim : rawStage->Traverse()) {
        if (!prim.HasVariantSets()) {
            continue;
        }
        const std::string primPathStr = prim.GetPath().GetString();
        for (const std::string& setName : m_stage->getVariantSetNames(primPathStr)) {
            SceneVariantSetInfo vInfo;
            vInfo.primPath = primPathStr;
            vInfo.variantSetName = setName;
            vInfo.variants = m_stage->getVariantNames(primPathStr, setName);
            vInfo.currentSelection = m_stage->getVariantSelection(primPathStr, setName);
            if (!vInfo.variants.empty()) {
                m_variantSets.push_back(std::move(vInfo));
            }
        }
    }

    // Build pure-STL SceneHierarchyNode tree (with parent/child links, meshIndices, bounds & visibility)
    std::unordered_map<std::string, uint32_t> volumePathToIndex;
    for (uint32_t vi = 0; vi < static_cast<uint32_t>(m_volumes.size()); ++vi) {
        volumePathToIndex.emplace(m_volumes[vi].primPath, vi);
    }

    pxr::UsdPrimRange hierRange = rawStage->Traverse(pxr::UsdTraverseInstanceProxies());
    for (auto hIt = hierRange.begin(); hIt != hierRange.end(); ++hIt) {
        const pxr::UsdPrim& hPrim = *hIt;
        const std::string hPath = hPrim.GetPath().GetString();

        int32_t parentIdx = -1;
        const pxr::UsdPrim parentPrim = hPrim.GetParent();
        if (parentPrim.IsValid() && !parentPrim.IsPseudoRoot()) {
            const auto pIt = m_impl->hierarchyPathToIndex.find(parentPrim.GetPath().GetString());
            if (pIt != m_impl->hierarchyPathToIndex.end()) {
                parentIdx = pIt->second;
            }
        }

        const int32_t nodeIdx = static_cast<int32_t>(m_hierarchy.size());
        SceneHierarchyNode node;
        node.primPath = hPath;
        node.name = hPrim.GetName().GetString();
        node.typeName = hPrim.GetTypeName().GetString();
        node.parentIndex = parentIdx;

        bool localVis = true;
        if (hPrim.IsA<pxr::UsdGeomImageable>()) {
            const pxr::UsdGeomImageable img(hPrim);
            pxr::TfToken visTok = pxr::UsdGeomTokens->inherited;
            if (img.GetVisibilityAttr().Get(&visTok, tc) && visTok == pxr::UsdGeomTokens->invisible) {
                localVis = false;
            }
        }
        const auto ovIt = m_impl->primVisibilityOverrides.find(hPath);
        if (ovIt != m_impl->primVisibilityOverrides.end()) {
            localVis = ovIt->second;
        }
        node.visible = localVis;

        const auto meshIt = primPathToMeshIndices.find(hPath);
        if (meshIt != primPathToMeshIndices.end()) {
            node.meshIndices = meshIt->second;
            for (uint32_t mIdx : node.meshIndices) {
                if (mIdx < m_meshes.size()) {
                    if (m_meshes[mIdx].worldBounds.isValid()) {
                        node.worldBounds.expand(m_meshes[mIdx].worldBounds);
                    }
                    if (node.materialPath.empty() && !m_meshes[mIdx].materialPath.empty()) {
                        node.materialPath = m_meshes[mIdx].materialPath;
                    }
                }
            }
        }

        const auto volIt = volumePathToIndex.find(hPath);
        if (volIt != volumePathToIndex.end()) {
            const SceneVolume& vol = m_volumes[volIt->second];
            if (vol.worldBounds.isValid()) {
                node.worldBounds.expand(vol.worldBounds);
            }
        }

        m_impl->hierarchyPathToIndex.emplace(hPath, nodeIdx);
        m_impl->hierarchyLocalVisible.push_back(localVis);
        m_hierarchy.push_back(std::move(node));

        if (parentIdx >= 0 && static_cast<size_t>(parentIdx) < m_hierarchy.size()) {
            m_hierarchy[static_cast<size_t>(parentIdx)].childrenIndices.push_back(nodeIdx);
        }

        if (hPrim.IsA<pxr::UsdGeomPointInstancer>()) {
            hIt.PruneChildren();
        }
    }

    // Propagate world bounds bottom-up from children to parent nodes (DFS pre-order: parent < child)
    for (size_t i = m_hierarchy.size(); i > 0; --i) {
        const SceneHierarchyNode& child = m_hierarchy[i - 1];
        if (child.parentIndex >= 0 &&
            static_cast<size_t>(child.parentIndex) < m_hierarchy.size() &&
            child.worldBounds.isValid()) {
            m_hierarchy[static_cast<size_t>(child.parentIndex)].worldBounds.expand(child.worldBounds);
        }
    }

    refreshHierarchyVisibility();
    recomputeSceneBounds();
    m_prototypeVertexRevisions.assign(m_prototypes.size(), m_dynamicVertexRevision);
    m_hasEvaluatedTimeCode = true;
    return true;
}

std::vector<uint32_t> Scene::getDirtyDynamicPrototypeIdsSince(uint64_t sinceDynamicVertexRevision) const {
    std::vector<uint32_t> result;
    for (uint32_t protoId : m_dynamicPrototypeIds) {
        if (protoId < m_prototypeVertexRevisions.size() &&
            m_prototypeVertexRevisions[protoId] > sinceDynamicVertexRevision) {
            result.push_back(protoId);
        }
    }
    return result;
}

void Scene::recomputeSceneBounds() {
    m_bounds = usd_vk::Bounds{};
    for (const auto& mesh : m_meshes) {
        if (mesh.visible && mesh.worldBounds.isValid()) {
            m_bounds.expand(mesh.worldBounds);
        }
    }
    for (const auto& vol : m_volumes) {
        if (vol.visible && vol.worldBounds.isValid()) {
            m_bounds.expand(vol.worldBounds);
        }
    }

    if (m_bounds.isValid()) {
        m_minBounds = m_bounds.getMin();
        m_maxBounds = m_bounds.getMax();
    } else {
        m_minBounds = glm::vec3(0.0f);
        m_maxBounds = glm::vec3(1.0f);
    }
}

void Scene::updateAnimation(double timeSeconds) {
    if (!m_loaded) {
        return;
    }
    const double fps = (m_fps > 0.0) ? m_fps : 24.0;
    updateAnimationAtTimeCode(timeSeconds * fps);
}

bool Scene::updateAnimationAtTimeCode(double timeCode) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return false;
    }

    if (m_hasEvaluatedTimeCode && std::abs(timeCode - m_currentTimeCode) <= 1e-6) {
        return false;
    }

    pxr::UsdStageRefPtr rawStage = m_stage->getRawStage();
    if (!rawStage) {
        return false;
    }

    m_currentTimeCode = timeCode;
    m_hasEvaluatedTimeCode = true;
    m_dirtyDynamicPrototypeIds.clear();

    const pxr::UsdTimeCode tc(timeCode);
    const glm::mat4& stageRoot = m_impl->stageRootTransform;

    pxr::UsdGeomXformCache xformCache(tc);

    bool anyTransformChanged = false;
    bool anyDynamicVertexChanged = false;
    bool anyGeometryChanged = false;

    // 1. Update regular & scenegraph-instanced meshes
    for (const auto& binding : m_impl->animatedMeshes) {
        if (binding.meshIndex >= m_meshes.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(binding.primPath);
        if (!prim.IsValid()) {
            continue;
        }

        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        MeshData& md = m_meshes[binding.meshIndex];
        SceneInstance& inst = m_instances[binding.meshIndex];
        inst.prevTransform = inst.transform;

        if (matricesDiffer(md.transform, newWorldXf)) {
            md.transform = newWorldXf;
            decomposeTransformMatrix(md.transform, md.translation, md.rotation, md.scale);
            md.worldBounds = transformBounds(md.localBounds, md.transform);
            inst.transform = md.transform;
            inst.worldBounds = md.worldBounds;
            anyTransformChanged = true;
        }
    }

    // 2. Update PointInstancers
    for (const auto& piBinding : m_impl->pointInstancers) {
        const pxr::UsdPrim instPrim = rawStage->GetPrimAtPath(piBinding.instancerPath);
        if (!instPrim.IsValid()) {
            continue;
        }
        const pxr::UsdGeomPointInstancer instancer(instPrim);
        pxr::VtMatrix4dArray instanceXforms;
        if (!instancer.ComputeInstanceTransformsAtTime(
                &instanceXforms,
                tc,
                tc,
                pxr::UsdGeomPointInstancer::IncludeProtoXform,
                pxr::UsdGeomPointInstancer::IgnoreMask)) {
            continue;
        }

        const glm::mat4 instancerWorldXf =
            stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(instPrim));

        for (const auto& slot : piBinding.slots) {
            if (slot.meshIndex >= m_meshes.size() ||
                slot.rawInstanceIndex >= instanceXforms.size() ||
                slot.protoGroupIndex >= piBinding.protoGroups.size()) {
                continue;
            }
            const auto& group = piBinding.protoGroups[slot.protoGroupIndex];
            if (slot.protoSubMeshEntryIndex >= group.size()) {
                continue;
            }

            const glm::mat4 newWorldXf =
                instancerWorldXf *
                gfMatrixToGlm(instanceXforms[slot.rawInstanceIndex]) *
                group[slot.protoSubMeshEntryIndex].relToProtoRoot;

            MeshData& md = m_meshes[slot.meshIndex];
            SceneInstance& inst = m_instances[slot.meshIndex];
            inst.prevTransform = inst.transform;

            if (matricesDiffer(md.transform, newWorldXf)) {
                md.transform = newWorldXf;
                decomposeTransformMatrix(md.transform, md.translation, md.rotation, md.scale);
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                inst.transform = md.transform;
                inst.worldBounds = md.worldBounds;
                anyTransformChanged = true;
            }
        }
    }

    // 3. Update UsdSkel skeletons and skinned meshes
    for (const auto& skelBinding : m_impl->skeletonBindings) {
        if (skelBinding.skeletonIndex >= m_skeletons.size()) {
            continue;
        }
        SkelInfo& info = m_skeletons[skelBinding.skeletonIndex];

        pxr::VtMatrix4dArray jointWorldXforms;
        if (skelBinding.skelQuery.ComputeJointWorldTransforms(&jointWorldXforms, &xformCache)) {
            info.jointWorldTransforms.resize(jointWorldXforms.size());
            for (size_t j = 0; j < jointWorldXforms.size(); ++j) {
                const glm::mat4 newM = stageRoot * gfMatrixToGlm(jointWorldXforms[j]);
                if (matricesDiffer(info.jointWorldTransforms[j], newM)) {
                    info.jointWorldTransforms[j] = newM;
                    anyTransformChanged = true;
                }
            }
            if (skelBinding.skeletonIndex < m_skeletonInspectors.size()) {
                m_skeletonInspectors[skelBinding.skeletonIndex].animatedWorldTransforms = info.jointWorldTransforms;
            }
        }

        pxr::VtMatrix4dArray skinXforms;
        if (skelBinding.skelQuery.ComputeSkinningTransforms(&skinXforms, tc)) {
            info.skinningTransforms.resize(skinXforms.size());
            for (size_t j = 0; j < skinXforms.size(); ++j) {
                info.skinningTransforms[j] = gfMatrixToGlm(skinXforms[j]);
            }

            // Update GPU skinning matrix palettes & optionally deform CPU meshes bound to this skeleton
            for (const auto& smb : m_impl->skinnedMeshBindings) {
                if (smb.skeletonIndex != skelBinding.skeletonIndex ||
                    smb.meshIndex >= m_meshes.size() ||
                    smb.prototypeId < 0 ||
                    static_cast<size_t>(smb.prototypeId) >= m_prototypes.size()) {
                    continue;
                }

                if (smb.gpuSkinnedIndex < m_gpuSkinnedMeshes.size()) {
                    GpuSkinnedMeshData& gpuData = m_gpuSkinnedMeshes[smb.gpuSkinnedIndex];
                    std::vector<glm::mat4> newPalette = computeMeshSkinningMatrices(
                        skinXforms, smb.skinningQuery, gpuData.geomBindTransform);
                    bool paletteChanged = (newPalette.size() != gpuData.skinningMatrices.size());
                    if (!paletteChanged) {
                        for (size_t j = 0; j < newPalette.size(); ++j) {
                            if (matricesDiffer(gpuData.skinningMatrices[j], newPalette[j])) {
                                paletteChanged = true;
                                break;
                            }
                        }
                    }
                    if (paletteChanged) {
                        gpuData.skinningMatrices = std::move(newPalette);
                        anyTransformChanged = true;
                    }
                }

                if (m_gpuSkinningEnabled) {
                    continue;
                }

                pxr::VtVec3fArray skinnedPts = smb.restPoints;
                if (smb.skinningQuery.ComputeSkinnedPoints(skinXforms, &skinnedPts, tc)) {
                    MeshData& md = m_meshes[smb.meshIndex];
                    Mesh& proto = m_prototypes[static_cast<size_t>(smb.prototypeId)];
                    const auto& ptMap = proto.getOriginalPointIndices();
                    bool vertsMoved = false;

                    for (size_t v = 0; v < md.vertices.size() && v < ptMap.size(); ++v) {
                        const uint32_t origIdx = ptMap[v];
                        if (origIdx < skinnedPts.size()) {
                            const pxr::GfVec3f& p = skinnedPts[origIdx];
                            const glm::vec3 newPos(p[0], p[1], p[2]);
                            if (glm::length(newPos - md.vertices[v]) > 1e-6f) {
                                md.vertices[v] = newPos;
                                vertsMoved = true;
                            }
                        }
                    }

                    if (vertsMoved) {
                        proto.setVertices(md.vertices);
                        bool normalsUpdated = false;
                        if (smb.hasRestNormals) {
                            pxr::VtVec3fArray skinnedNormals = smb.restNormals;
                            if (smb.skinningQuery.ComputeSkinnedNormals(skinXforms, &skinnedNormals, tc)) {
                                for (size_t v = 0; v < md.normals.size() && v < ptMap.size(); ++v) {
                                    const uint32_t origIdx = ptMap[v];
                                    if (origIdx < skinnedNormals.size()) {
                                        const pxr::GfVec3f& n = skinnedNormals[origIdx];
                                        glm::vec3 nv(n[0], n[1], n[2]);
                                        const float len = glm::length(nv);
                                        md.normals[v] = (len > 1e-6f) ? (nv / len) : glm::vec3(0.0f, 1.0f, 0.0f);
                                    }
                                }
                                proto.setNormals(md.normals);
                                normalsUpdated = true;
                            }
                        }
                        if (!normalsUpdated) {
                            proto.computeNormals();
                            md.normals = proto.getNormals();
                        }
                        proto.computeTangents();
                        md.tangents = proto.getTangents();
                        proto.computeBounds();
                        md.localBounds = proto.getLocalBounds();
                        md.worldBounds = transformBounds(md.localBounds, md.transform);
                        m_instances[smb.meshIndex].worldBounds = md.worldBounds;
                        anyGeometryChanged = true;
                    }
                }
            }
        }
    }

    // 3b. Update time-sampled non-skinned UsdGeomMesh caches (geocache / CharFxCaches) in parallel
    // Each TimeSampledMeshPrototype owns a unique prototypeId, so per-prototype updates are 100% disjoint.
    if (!m_impl->timeSampledMeshes.empty()) {
        const size_t tsCount = m_impl->timeSampledMeshes.size();
        enum class TsUpdateStatus : uint8_t { Unchanged = 0, DynamicVerts = 1, Structural = 2 };
        std::vector<TsUpdateStatus> statuses(tsCount, TsUpdateStatus::Unchanged);

        auto processMeshAt = [&](size_t idx) {
            const auto& ts = m_impl->timeSampledMeshes[idx];
            if (ts.prototypeId < 0 || static_cast<size_t>(ts.prototypeId) >= m_prototypes.size()) {
                return;
            }
            const pxr::UsdPrim geomPrim = rawStage->GetPrimAtPath(ts.geomPrimPath);
            if (!geomPrim.IsValid() || !geomPrim.IsA<pxr::UsdGeomMesh>()) {
                return;
            }
            const pxr::UsdGeomMesh usdMesh(geomPrim);
            Mesh& proto = m_prototypes[static_cast<size_t>(ts.prototypeId)];

            if (!ts.topologyTimeVarying && (!ts.normalsTimeVarying || ts.normalsVertexAligned)) {
                pxr::VtVec3fArray newPts;
                if (!usdMesh.GetPointsAttr().Get(&newPts, tc) || newPts.empty()) {
                    return;
                }
                auto& protoVerts = proto.getVerticesMutable();
                const auto& ptMap = proto.getOriginalPointIndices();
                bool moved = false;
                for (size_t v = 0; v < protoVerts.size() && v < ptMap.size(); ++v) {
                    const uint32_t origIdx = ptMap[v];
                    if (origIdx < newPts.size()) {
                        const pxr::GfVec3f& p = newPts[origIdx];
                        const glm::vec3 newPos(p[0], p[1], p[2]);
                        if (glm::length(newPos - protoVerts[v]) > 1e-6f) {
                            protoVerts[v] = newPos;
                            moved = true;
                        }
                    }
                }

                bool normalsUpdated = false;
                bool normalsChanged = false;
                if (ts.normalsTimeVarying && ts.normalsVertexAligned) {
                    pxr::VtVec3fArray newNormals;
                    bool readOk = false;
                    if (ts.normalsFromPrimvar) {
                        const pxr::UsdGeomPrimvarsAPI pvApi(usdMesh);
                        const pxr::UsdGeomPrimvar npv = pvApi.GetPrimvar(pxr::TfToken("normals"));
                        if (npv && npv.HasValue()) {
                            readOk = npv.ComputeFlattened(&newNormals, tc) && !newNormals.empty();
                        }
                    } else {
                        readOk = usdMesh.GetNormalsAttr().Get(&newNormals, tc) && !newNormals.empty();
                    }

                    if (readOk) {
                        auto& protoNormals = proto.getNormalsMutable();
                        if (protoNormals.size() != protoVerts.size()) {
                            protoNormals.resize(protoVerts.size(), glm::vec3(0.0f, 1.0f, 0.0f));
                        }
                        for (size_t v = 0; v < protoNormals.size() && v < ptMap.size(); ++v) {
                            const uint32_t origIdx = ptMap[v];
                            if (origIdx < newNormals.size()) {
                                const pxr::GfVec3f& n = newNormals[origIdx];
                                glm::vec3 nv(n[0], n[1], n[2]);
                                const float len = glm::length(nv);
                                nv = (len > 1e-6f) ? (nv / len) : glm::vec3(0.0f, 1.0f, 0.0f);
                                if (glm::length(nv - protoNormals[v]) > 1e-5f) {
                                    protoNormals[v] = nv;
                                    normalsChanged = true;
                                }
                            }
                        }
                        normalsUpdated = true;
                    }
                }

                if (moved || normalsChanged) {
                    if (!normalsUpdated && moved) {
                        proto.computeNormals();
                    }
                    proto.computeTangents();
                    proto.computeBounds();
                    statuses[idx] = TsUpdateStatus::DynamicVerts;
                }
            } else {
                const pxr::UsdPrim bindPrim = rawStage->GetPrimAtPath(ts.bindingPrimPath);
                Mesh updatedProto;
                if (!MeshExtractor::extract(usdMesh, updatedProto, tc, nullptr, bindPrim, ts.preferredUvPrimvar)) {
                    return;
                }

                std::unordered_map<std::string, std::pair<int32_t, std::string>> oldSubMeshMats;
                for (const auto& osm : proto.getSubMeshes()) {
                    oldSubMeshMats.emplace(osm.name, std::make_pair(osm.materialIndex, osm.materialPath));
                }
                for (auto& sm : updatedProto.getSubMeshesMutable()) {
                    auto found = oldSubMeshMats.find(sm.name);
                    if (found != oldSubMeshMats.end()) {
                        sm.materialIndex = found->second.first;
                        sm.materialPath = found->second.second;
                    } else {
                        sm.materialIndex = proto.getMaterialIndex();
                        sm.materialPath = proto.getMaterialPath();
                    }
                }
                updatedProto.setPrototypeId(proto.getPrototypeId());
                updatedProto.setPrototypePath(proto.getPrototypePath());
                updatedProto.setMaterialIndex(proto.getMaterialIndex());
                updatedProto.setMaterialPath(proto.getMaterialPath());
                updatedProto.setIsDynamicGeometry(proto.isDynamicGeometry());

                const bool topoChanged = (updatedProto.getVertexCount() != proto.getVertexCount()) ||
                                         (updatedProto.getIndexCount() != proto.getIndexCount());
                bool changed = topoChanged;
                if (!changed) {
                    const auto& oldV = proto.getVertices();
                    const auto& newV = updatedProto.getVertices();
                    const auto& oldN = proto.getNormals();
                    const auto& newN = updatedProto.getNormals();
                    for (size_t v = 0; v < newV.size(); ++v) {
                        if (glm::length(newV[v] - oldV[v]) > 1e-6f ||
                            (v < oldN.size() && v < newN.size() && glm::length(newN[v] - oldN[v]) > 1e-5f)) {
                            changed = true;
                            break;
                        }
                    }
                }
                if (changed) {
                    proto = std::move(updatedProto);
                    statuses[idx] = (topoChanged || !proto.isDynamicGeometry())
                                        ? TsUpdateStatus::Structural
                                        : TsUpdateStatus::DynamicVerts;
                }
            }
        };

        if (tsCount >= 4u) {
            pxr::WorkParallelForN(tsCount, [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i) {
                    processMeshAt(i);
                }
            }, 4u);
        } else {
            for (size_t i = 0; i < tsCount; ++i) {
                processMeshAt(i);
            }
        }

        // Sequentially mirror updated prototypes into MeshData / SceneInstance & dirty list
        for (size_t i = 0; i < tsCount; ++i) {
            if (statuses[i] == TsUpdateStatus::Unchanged) {
                continue;
            }
            const auto& ts = m_impl->timeSampledMeshes[i];
            const Mesh& proto = m_prototypes[static_cast<size_t>(ts.prototypeId)];
            const bool isStructural = (statuses[i] == TsUpdateStatus::Structural);
            for (uint32_t meshIdx : ts.meshIndices) {
                if (meshIdx >= m_meshes.size()) {
                    continue;
                }
                MeshData& md = m_meshes[meshIdx];
                md.vertices = proto.getVertices();
                md.normals = proto.getNormals();
                md.tangents = proto.getTangents();
                if (isStructural) {
                    md.indices = proto.getIndices();
                    md.texCoords = proto.getUVs();
                    md.colors = proto.getColors();
                    md.subMeshes = proto.getSubMeshes();
                }
                md.localBounds = proto.getLocalBounds();
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                if (meshIdx < m_instances.size()) {
                    m_instances[meshIdx].worldBounds = md.worldBounds;
                }
            }
            if (isStructural) {
                anyGeometryChanged = true;
            } else {
                m_dirtyDynamicPrototypeIds.push_back(static_cast<uint32_t>(ts.prototypeId));
                anyDynamicVertexChanged = true;
            }
        }
    }

    // 3c. Update time-sampled UsdGeomBasisCurves caches (baked_procedurals / animated hair & fur) in parallel
    if (!m_impl->timeSampledCurves.empty()) {
        const size_t curveCount = m_impl->timeSampledCurves.size();
        struct CurveUpdateResult {
            Mesh updatedProto;
            bool changed = false;
            bool topoChanged = false;
        };
        std::vector<CurveUpdateResult> results(curveCount);

        auto processCurveAt = [&](size_t idx) {
            const auto& tsc = m_impl->timeSampledCurves[idx];
            if (tsc.prototypeId < 0 || static_cast<size_t>(tsc.prototypeId) >= m_prototypes.size()) {
                return;
            }
            const pxr::UsdPrim geomPrim = rawStage->GetPrimAtPath(tsc.geomPrimPath);
            if (!geomPrim.IsValid() || !geomPrim.IsA<pxr::UsdGeomBasisCurves>()) {
                return;
            }
            const pxr::UsdGeomBasisCurves usdCurves(geomPrim);
            const pxr::UsdPrim bindPrim = rawStage->GetPrimAtPath(tsc.bindingPrimPath);
            const Mesh& proto = m_prototypes[static_cast<size_t>(tsc.prototypeId)];

            Mesh updatedProto;
            bool ok = false;
            if (tsc.useRibbon) {
                ok = MeshExtractor::extractBasisCurvesRibbon(
                    usdCurves, updatedProto, tc, nullptr, bindPrim,
                    tsc.subdivisionsPerSegment, tsc.strandStride, false,
                    tsc.maxVertices, tsc.preferredUvPrimvar);
            } else {
                ok = MeshExtractor::extractBasisCurves(
                    usdCurves, updatedProto, tc, nullptr, bindPrim,
                    tsc.radialSegments, tsc.subdivisionsPerSegment, tsc.preferredUvPrimvar);
            }
            if (!ok) {
                return;
            }

            updatedProto.setPrototypeId(proto.getPrototypeId());
            updatedProto.setPrototypePath(proto.getPrototypePath());
            updatedProto.setMaterialIndex(proto.getMaterialIndex());
            updatedProto.setMaterialPath(proto.getMaterialPath());
            updatedProto.setIsDynamicGeometry(proto.isDynamicGeometry());
            for (auto& sm : updatedProto.getSubMeshesMutable()) {
                sm.materialIndex = proto.getMaterialIndex();
                sm.materialPath = proto.getMaterialPath();
            }

            const bool topoChanged = (updatedProto.getVertexCount() != proto.getVertexCount()) ||
                                     (updatedProto.getIndexCount() != proto.getIndexCount());
            bool changed = topoChanged;
            if (!changed) {
                const auto& oldV = proto.getVertices();
                const auto& newV = updatedProto.getVertices();
                for (size_t v = 0; v < newV.size(); ++v) {
                    if (glm::length(newV[v] - oldV[v]) > 1e-6f) {
                        changed = true;
                        break;
                    }
                }
            }
            if (changed) {
                results[idx].updatedProto = std::move(updatedProto);
                results[idx].changed = true;
                results[idx].topoChanged = topoChanged;
            }
        };

        if (curveCount > 1u) {
            pxr::WorkParallelForN(curveCount, [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i) {
                    processCurveAt(i);
                }
            }, 1u);
        } else {
            processCurveAt(0);
        }

        for (size_t i = 0; i < curveCount; ++i) {
            if (!results[i].changed) {
                continue;
            }
            const auto& tsc = m_impl->timeSampledCurves[i];
            Mesh& proto = m_prototypes[static_cast<size_t>(tsc.prototypeId)];
            proto = std::move(results[i].updatedProto);
            for (uint32_t meshIdx : tsc.meshIndices) {
                if (meshIdx >= m_meshes.size()) {
                    continue;
                }
                MeshData& md = m_meshes[meshIdx];
                md.vertices = proto.getVertices();
                md.indices = proto.getIndices();
                md.normals = proto.getNormals();
                md.tangents = proto.getTangents();
                md.texCoords = proto.getUVs();
                md.colors = proto.getColors();
                md.subMeshes = proto.getSubMeshes();
                md.localBounds = proto.getLocalBounds();
                md.worldBounds = transformBounds(md.localBounds, md.transform);
                if (meshIdx < m_instances.size()) {
                    m_instances[meshIdx].worldBounds = md.worldBounds;
                }
            }
            if (results[i].topoChanged || !proto.isDynamicGeometry()) {
                anyGeometryChanged = true;
            } else {
                m_dirtyDynamicPrototypeIds.push_back(static_cast<uint32_t>(tsc.prototypeId));
                anyDynamicVertexChanged = true;
            }
        }
    }

    // 4. Update animated lights
    for (const auto& lb : m_impl->lightBindings) {
        if (lb.lightIndex >= m_lights.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(lb.primPath);
        if (!prim.IsValid()) {
            continue;
        }
        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneLight& light = m_lights[lb.lightIndex];
        if (matricesDiffer(light.transform, newWorldXf)) {
            applyLightWorldTransform(light, newWorldXf, lb.rawWidth, lb.rawHeight, lb.rawRadius);
            anyTransformChanged = true;
        }
    }

    // 5. Update animated cameras (transforms AND time-sampled lens optics)
    for (const auto& cb : m_impl->cameraBindings) {
        if (cb.cameraIndex >= m_cameras.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(cb.primPath);
        if (!prim.IsValid()) {
            continue;
        }
        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneCamera& cam = m_cameras[cb.cameraIndex];
        if (matricesDiffer(cam.transform, newWorldXf)) {
            applyCameraWorldTransform(cam, newWorldXf);
            anyTransformChanged = true;
        }

        const pxr::UsdGeomCamera usdCam(prim);
        const pxr::GfCamera gfCam = usdCam.GetCamera(tc);
        const float newFocal = gfCam.GetFocalLength();
        const float newHAp = gfCam.GetHorizontalAperture();
        const float newVAp = gfCam.GetVerticalAperture();
        const float newFovY = gfCam.GetFieldOfView(pxr::GfCamera::FOVVertical);
        const float newFovX = gfCam.GetFieldOfView(pxr::GfCamera::FOVHorizontal);
        const pxr::GfRange1f clipRange = gfCam.GetClippingRange();
        const float mpu = static_cast<float>(m_impl->metersPerUnit);
        const float newNear = clipRange.GetMin() * mpu;
        const float newFar = clipRange.GetMax() * mpu;

        if (std::abs(cam.focalLength - newFocal) > 1e-5f ||
            std::abs(cam.horizontalAperture - newHAp) > 1e-5f ||
            std::abs(cam.verticalAperture - newVAp) > 1e-5f ||
            std::abs(cam.nearClip - newNear) > 1e-5f ||
            std::abs(cam.farClip - newFar) > 1e-5f) {
            cam.focalLength = newFocal;
            cam.horizontalAperture = newHAp;
            cam.verticalAperture = newVAp;
            cam.fovYDegrees = newFovY;
            cam.fovXDegrees = newFovX;
            cam.nearClip = newNear;
            cam.farClip = newFar;
            anyTransformChanged = true;
        }
    }

    // 6. Update animated volumes
    for (const auto& vb : m_impl->volumeBindings) {
        if (vb.volumeIndex >= m_volumes.size()) {
            continue;
        }
        const pxr::UsdPrim prim = rawStage->GetPrimAtPath(vb.primPath);
        if (!prim.IsValid()) {
            continue;
        }
        const glm::mat4 newWorldXf = stageRoot * gfMatrixToGlm(xformCache.GetLocalToWorldTransform(prim));
        SceneVolume& vol = m_volumes[vb.volumeIndex];
        if (matricesDiffer(vol.transform, newWorldXf)) {
            vol.transform = newWorldXf;
            vol.invTransform = glm::inverse(newWorldXf);
            vol.worldBounds = transformBounds(vol.localBounds, newWorldXf);
            anyTransformChanged = true;
        }
    }

    if (anyDynamicVertexChanged) {
        ++m_dynamicVertexRevision;
        if (m_prototypeVertexRevisions.size() < m_prototypes.size()) {
            m_prototypeVertexRevisions.resize(m_prototypes.size(), 0u);
        }
        for (uint32_t pid : m_dirtyDynamicPrototypeIds) {
            if (pid < m_prototypeVertexRevisions.size()) {
                m_prototypeVertexRevisions[pid] = m_dynamicVertexRevision;
            }
        }
    }

    if (anyTransformChanged || anyDynamicVertexChanged || anyGeometryChanged) {
        recomputeSceneBounds();
        if (anyTransformChanged || anyDynamicVertexChanged) {
            ++m_transformRevision;
        }
        if (anyGeometryChanged) {
            ++m_geometryRevision;
        }
        ++m_revision;
        return true;
    }
    return false;
}

} // namespace usd_vk
