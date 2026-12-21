#include "scene.hpp"

#include "core/logger.hpp"
#include "usd/material_extractor.hpp"
#include "usd/mesh_extractor.hpp"
#include "usd/stage.hpp"

#include <pxr/base/gf/camera.h>
#include <pxr/base/gf/matrix4d.h>
#include <pxr/base/gf/range1f.h>
#include <pxr/base/gf/vec3f.h>
#include <pxr/base/tf/token.h>
#include <pxr/base/vt/array.h>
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
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/primvar.h>
#include <pxr/usd/usdGeom/primvarsAPI.h>
#include <pxr/usd/usdGeom/tokens.h>
#include <pxr/usd/usdGeom/xformCache.h>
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

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <unordered_map>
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

std::string resolveTextureAttributePath(const pxr::UsdAttribute& attr, pxr::UsdTimeCode timeCode) {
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
        return raw;
    }

    for (const auto& spec : attr.GetPropertyStack()) {
        if (spec && spec->GetLayer()) {
            const std::string absPath = spec->GetLayer()->ComputeAbsolutePath(raw);
            if (!absPath.empty()) {
                std::error_code ec;
                const std::filesystem::path p = std::filesystem::weakly_canonical(absPath, ec);
                return ec ? absPath : p.string();
            }
        }
    }
    return raw;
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
           prim.IsA<pxr::UsdLuxDomeLight>() ||
           prim.IsA<pxr::UsdLuxDomeLight_1>();
}

bool isPrimVisibleAndRenderable(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode) {
    if (!prim.IsValid()) {
        return false;
    }
    if (prim.IsA<pxr::UsdGeomImageable>()) {
        const pxr::UsdGeomImageable img(prim);
        if (img.ComputeVisibility(timeCode) == pxr::UsdGeomTokens->invisible) {
            return false;
        }
        const pxr::TfToken purpose = img.ComputePurpose();
        if (purpose == pxr::UsdGeomTokens->guide) {
            return false;
        }
    }
    return true;
}

void cacheEmbeddedAssetIfNeeded(const std::string& resolvedPath,
                                std::unordered_map<std::string, std::vector<uint8_t>>& cache) {
    if (resolvedPath.empty() || cache.find(resolvedPath) != cache.end()) {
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

    struct SkinnedMeshBinding {
        uint32_t meshIndex = 0;
        uint32_t skeletonIndex = 0;
        int32_t prototypeId = -1;
        pxr::SdfPath meshPath;
        pxr::UsdSkelSkinningQuery skinningQuery;
        pxr::VtVec3fArray restPoints;
        pxr::VtVec3fArray restNormals;
        bool hasRestNormals = false;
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
    std::vector<SkeletonBinding> skeletonBindings;
    std::vector<SkinnedMeshBinding> skinnedMeshBindings;

    void clearBindings() {
        skelCache.Clear();
        animatedMeshes.clear();
        pointInstancers.clear();
        lightBindings.clear();
        cameraBindings.clear();
        skeletonBindings.clear();
        skinnedMeshBindings.clear();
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
    m_embeddedAssets.clear();

    if (m_impl) {
        m_impl->clearBindings();
    }
    if (m_stage) {
        m_stage->unload();
    }

    m_filePath.clear();
    m_loaded = false;
    m_bounds = usd_vk::Bounds{};
    m_minBounds = glm::vec3(0.0f);
    m_maxBounds = glm::vec3(1.0f);
    m_startTimeCode = 0.0;
    m_endTimeCode = 0.0;
    m_fps = 24.0;
    m_currentTimeCode = 0.0;

    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;
}

bool Scene::load(const std::string& filePath, bool loadPayloads) {
    clear();

    if (!m_stage) {
        m_stage = std::make_unique<USDStage>();
    }

    if (!m_stage->load(filePath, loadPayloads)) {
        usd_vk::Logger::error("Scene::load: Failed to open USD stage '{}'", filePath);
        return false;
    }

    m_filePath = filePath;
    m_startTimeCode = m_stage->getStartTimeCode();
    m_endTimeCode = m_stage->getEndTimeCode();
    m_fps = m_stage->getTimeCodesPerSecond();
    m_currentTimeCode = m_startTimeCode;

    if (!extractSceneAtTimeCode(m_currentTimeCode)) {
        usd_vk::Logger::error("Scene::load: Failed to extract scene data from '{}'", filePath);
        clear();
        return false;
    }

    m_loaded = true;
    ++m_geometryRevision;
    ++m_transformRevision;
    ++m_revision;

    usd_vk::Logger::info("Scene loaded '{}': {} meshes ({} prototypes, {} instances), {} materials, {} lights, {} cameras, {} skeletons",
                         m_filePath,
                         m_meshes.size(),
                         m_prototypes.size(),
                         m_instances.size(),
                         m_materials.size(),
                         m_lights.size(),
                         m_cameras.size(),
                         m_skeletons.size());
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
    m_embeddedAssets.clear();
    m_impl->clearBindings();

    const pxr::UsdTimeCode tc(timeCode);
    m_impl->stageRootTransform = m_stage->getStageRootTransform();
    m_impl->metersPerUnit = m_stage->getMetersPerUnit();
    const glm::mat4& stageRoot = m_impl->stageRootTransform;

    pxr::UsdGeomXformCache xformCache(tc);
    pxr::UsdShadeMaterialBindingAPI::BindingsCache bindingsCache;
    pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache collectionCache;

    // Deduplicated material cache: material prim path -> index in m_materials
    std::unordered_map<std::string, int32_t> materialPathToIndex;

    auto resolveOrAddMaterial = [&](const pxr::UsdPrim& prim) -> std::pair<int32_t, std::string> {
        const pxr::UsdShadeMaterial boundMat =
            MaterialExtractor::computeBoundMaterial(prim, &bindingsCache, &collectionCache);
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

    // Deduplicated prototype geometry cache: prototype mesh prim path -> prototypeId
    std::unordered_map<std::string, int32_t> protoPathToId;

    auto getOrExtractPrototype = [&](const pxr::UsdGeomMesh& usdMesh,
                                     const pxr::UsdPrim& bindingPrim) -> int32_t {
        const std::string key = usdMesh.GetPrim().GetPath().GetString();
        auto it = protoPathToId.find(key);
        if (it != protoPathToId.end()) {
            return it->second;
        }

        Mesh protoMesh;
        if (!MeshExtractor::extract(usdMesh, protoMesh, tc, resolveOrAddMaterial, bindingPrim)) {
            return -1;
        }

        const int32_t protoId = static_cast<int32_t>(m_prototypes.size());
        protoMesh.setPrototypeId(protoId);
        protoMesh.setPrototypePath(key);
        m_prototypes.push_back(std::move(protoMesh));
        protoPathToId.emplace(key, protoId);
        return protoId;
    };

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

        m_meshes.push_back(std::move(md));
        m_instances.push_back(std::move(inst));
        return meshIdx;
    };

    auto extractLightPrim = [&](const pxr::UsdPrim& prim) {
        SceneLight light;
        light.name = prim.GetName().GetString();
        light.primPath = prim.GetPath().GetString();

        const pxr::UsdLuxLightAPI lightAPI(prim);
        pxr::GfVec3f color(1.0f, 1.0f, 1.0f);
        if (lightAPI.GetColorAttr().Get(&color, tc)) {
            light.color = glm::vec3(color[0], color[1], color[2]);
        }
        float intensity = 1.0f;
        if (lightAPI.GetIntensityAttr().Get(&intensity, tc)) {
            light.intensity = intensity;
        }
        float exposure = 0.0f;
        if (lightAPI.GetExposureAttr().Get(&exposure, tc)) {
            light.exposure = exposure;
        }
        bool normalize = false;
        if (lightAPI.GetNormalizeAttr().Get(&normalize, tc)) {
            light.normalize = normalize;
        }

        float rawWidth = 1.0f;
        float rawHeight = 1.0f;
        float rawRadius = 0.5f;

        if (prim.IsA<pxr::UsdLuxDistantLight>()) {
            light.type = LightType::Distant;
            const pxr::UsdLuxDistantLight dl(prim);
            float angle = 0.53f;
            if (dl.GetAngleAttr().Get(&angle, tc)) {
                light.angle = angle;
            }
        } else if (prim.IsA<pxr::UsdLuxRectLight>()) {
            light.type = LightType::Rect;
            const pxr::UsdLuxRectLight rl(prim);
            rl.GetWidthAttr().Get(&rawWidth, tc);
            rl.GetHeightAttr().Get(&rawHeight, tc);
            light.texturePath = resolveTextureAttributePath(rl.GetTextureFileAttr(), tc);
        } else if (prim.IsA<pxr::UsdLuxSphereLight>()) {
            light.type = LightType::Sphere;
            const pxr::UsdLuxSphereLight sl(prim);
            sl.GetRadiusAttr().Get(&rawRadius, tc);
        } else if (prim.IsA<pxr::UsdLuxDiskLight>()) {
            light.type = LightType::Disk;
            const pxr::UsdLuxDiskLight dkl(prim);
            dkl.GetRadiusAttr().Get(&rawRadius, tc);
        } else if (prim.IsA<pxr::UsdLuxDomeLight>()) {
            light.type = LightType::Dome;
            const pxr::UsdLuxDomeLight dome(prim);
            light.texturePath = resolveTextureAttributePath(dome.GetTextureFileAttr(), tc);
        } else if (prim.IsA<pxr::UsdLuxDomeLight_1>()) {
            light.type = LightType::Dome;
            const pxr::UsdLuxDomeLight_1 dome1(prim);
            light.texturePath = resolveTextureAttributePath(dome1.GetTextureFileAttr(), tc);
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

    // Pre-pass: discover UsdSkelRoot prims and index bound skinned mesh paths
    std::unordered_map<std::string, std::pair<uint32_t, pxr::UsdSkelSkinningQuery>> skinnedMeshLookup;
    std::unordered_map<std::string, uint32_t> skeletonPathToIndex;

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

        if (!isPrimVisibleAndRenderable(prim, tc)) {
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
                if (!isPrimVisibleAndRenderable(proxyPrim, tc)) {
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
                        if (!pmPrim.IsA<pxr::UsdGeomMesh>()) {
                            continue;
                        }

                        const pxr::UsdPrim geomSource =
                            pmPrim.IsInstanceProxy() && pmPrim.GetPrimInPrototype().IsValid()
                                ? pmPrim.GetPrimInPrototype()
                                : pmPrim;

                        const int32_t protoId = getOrExtractPrototype(pxr::UsdGeomMesh(geomSource), pmPrim);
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

            if (isSkinned) {
                Impl::SkinnedMeshBinding smb;
                smb.meshIndex = meshIdx;
                smb.skeletonIndex = skelMatch->second.first;
                smb.prototypeId = protoId;
                smb.meshPath = prim.GetPath();
                smb.skinningQuery = skelMatch->second.second;
                usdMesh.GetPointsAttr().Get(&smb.restPoints, pxr::UsdTimeCode::Default());
                smb.hasRestNormals = extractRestVertexNormals(usdMesh, smb.restPoints.size(), smb.restNormals);
                m_impl->skinnedMeshBindings.push_back(std::move(smb));
            }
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

    // Apply initial skinning deformation at the extraction timeCode
    for (const auto& smb : m_impl->skinnedMeshBindings) {
        if (smb.skeletonIndex >= m_impl->skeletonBindings.size() || smb.meshIndex >= m_meshes.size()) {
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
            m_instances[smb.meshIndex].worldBounds = md.worldBounds;
        }
    }

    recomputeSceneBounds();
    return true;
}

void Scene::recomputeSceneBounds() {
    m_bounds = usd_vk::Bounds{};
    for (const auto& mesh : m_meshes) {
        if (mesh.worldBounds.isValid()) {
            m_bounds.expand(mesh.worldBounds);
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

void Scene::updateAnimationAtTimeCode(double timeCode) {
    if (!m_loaded || !m_stage || !m_stage->isValid()) {
        return;
    }

    pxr::UsdStageRefPtr rawStage = m_stage->getRawStage();
    if (!rawStage) {
        return;
    }

    m_currentTimeCode = timeCode;
    const pxr::UsdTimeCode tc(timeCode);
    const glm::mat4& stageRoot = m_impl->stageRootTransform;

    pxr::UsdGeomXformCache xformCache(tc);

    bool anyTransformChanged = false;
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
        }

        pxr::VtMatrix4dArray skinXforms;
        if (skelBinding.skelQuery.ComputeSkinningTransforms(&skinXforms, tc)) {
            info.skinningTransforms.resize(skinXforms.size());
            for (size_t j = 0; j < skinXforms.size(); ++j) {
                info.skinningTransforms[j] = gfMatrixToGlm(skinXforms[j]);
            }

            // Deform all meshes bound to this skeleton
            for (const auto& smb : m_impl->skinnedMeshBindings) {
                if (smb.skeletonIndex != skelBinding.skeletonIndex ||
                    smb.meshIndex >= m_meshes.size() ||
                    smb.prototypeId < 0 ||
                    static_cast<size_t>(smb.prototypeId) >= m_prototypes.size()) {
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

    // 5. Update animated cameras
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
    }

    if (anyTransformChanged || anyGeometryChanged) {
        recomputeSceneBounds();
        if (anyTransformChanged) {
            ++m_transformRevision;
        }
        if (anyGeometryChanged) {
            ++m_geometryRevision;
        }
        ++m_revision;
    }
}

} // namespace usd_vk
