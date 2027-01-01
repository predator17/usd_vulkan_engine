#pragma once

#include "core/bounds.hpp"
#include "scene/light.hpp"
#include "scene/selection.hpp"
#include "scene/volume.hpp"
#include "usd/mesh.hpp"
#include "usd/usd_material_data.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace usd_vk {

class USDStage;

/**
 * @brief UsdGeomImageable purpose filter controlling which geometry purposes are ingested.
 */
enum class RenderPurposeMode : uint32_t {
    Render = 0,        ///< Accept "default" and "render"; skip "guide" and "proxy"
    Proxy = 1,         ///< Accept "default" and "proxy"; skip "guide" and "render"
    RenderAndProxy = 2 ///< Accept "default", "render", and "proxy"; skip "guide" only
};

/**
 * @brief Production-scale USD scene ingestion options (all fields have backward-compatible defaults).
 */
struct SceneLoadOptions {
    bool loadPayloads = true;
    RenderPurposeMode purposeMode = RenderPurposeMode::Render;
    MaterialPurposeMode materialPurposeMode = MaterialPurposeMode::Full;
    CurveTessellationMode curveMode = CurveTessellationMode::Auto;
    uint64_t maxCurveVerticesBudget = 3000000u; ///< Global BasisCurves vertex cap (0 = unlimited)
    std::optional<double> initialTimeCode; ///< Override initial evaluation timeCode (defaults to stage startTimeCode)
};

/**
 * @brief Camera data extracted from UsdGeomCamera prims (canonical Y-up, meters).
 */
struct SceneCamera {
    std::string name;
    std::string primPath;

    glm::mat4 transform{1.0f};
    glm::vec3 position{0.0f, 0.0f, 5.0f};
    glm::vec3 forward{0.0f, 0.0f, -1.0f};
    glm::vec3 up{0.0f, 1.0f, 0.0f};
    glm::vec3 right{1.0f, 0.0f, 0.0f};

    float focalLength = 50.0f;             ///< Focal length in mm
    float horizontalAperture = 20.955f;    ///< Horizontal filmback aperture in mm
    float verticalAperture = 15.2908f;     ///< Vertical filmback aperture in mm
    float horizontalApertureOffset = 0.0f; ///< Horizontal aperture offset in mm
    float verticalApertureOffset = 0.0f;   ///< Vertical aperture offset in mm
    float fovYDegrees = 45.0f;             ///< Vertical field of view in degrees
    float fovXDegrees = 60.0f;             ///< Horizontal field of view in degrees
    float nearClip = 0.1f;                 ///< Near clipping distance in meters
    float farClip = 1000.0f;               ///< Far clipping distance in meters
    float orthoWidth = 0.0f;               ///< Orthographic horizontal world extent in meters (when isOrthographic)
    float orthoHeight = 0.0f;              ///< Orthographic vertical world extent in meters (when isOrthographic)
    bool isOrthographic = false;

    // 2028 zero-cost camera optics socket (thin-lens DoF & shutter motion blur, populated from UsdGeomCamera)
    float focusDistance = 0.0f; ///< Focus distance in meters (0 = pinhole / unspecified)
    float fStop = 0.0f;         ///< Lens aperture f-number (0 = pinhole / infinite DoF)
    double shutterOpen = 0.0;   ///< Camera shutter open offset in timeCodes
    double shutterClose = 0.0;  ///< Camera shutter close offset in timeCodes

    glm::mat4 getViewMatrix() const {
        const float fwdLen = glm::length(forward);
        const glm::vec3 safeFwd = (fwdLen > 1e-6f) ? (forward / fwdLen) : glm::vec3(0.0f, 0.0f, -1.0f);
        glm::vec3 safeUp = up;
        if (glm::length(glm::cross(safeFwd, safeUp)) <= 1e-5f) {
            safeUp = (std::abs(safeFwd.y) < 0.99f) ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(0.0f, 0.0f, -1.0f);
        } else {
            safeUp = glm::normalize(safeUp);
        }
        return glm::lookAt(position, position + safeFwd, safeUp);
    }
};

/**
 * @brief Lightweight render/RT instance record referencing a shared prototype Mesh.
 *
 * Designed for Phase 3C BLAS/TLAS acceleration structure building and motion vectors:
 * multiple scenegraph instances or PointInstancer instances share a single prototypeId.
 */
struct SceneInstance {
    int32_t prototypeId = -1;
    uint32_t meshIndex = 0;
    int32_t materialIndex = -1;
    int32_t instanceIndex = -1;

    glm::mat4 transform{1.0f};
    glm::mat4 prevTransform{1.0f};
    usd_vk::Bounds worldBounds;

    std::string primPath;
    std::string prototypePath;

    bool isInstance = false;
    bool isPointInstance = false;
    bool isEmissive = false;
    bool isSkinned = false;
    bool isDynamicGeometry = false;
    bool isBasisCurves = false;
    bool visible = true;
    uint8_t shadowExcludeGroupMask =
        0u; ///< Bits 0..7 matching SceneLight::shadowExcludeMask (UsdLux shadowLink:excludes)
};

/**
 * @brief Skeletal rig state extracted from UsdSkelSkeleton + UsdSkelAnimation.
 */
struct SkelInfo {
    std::string name;
    std::string skeletonPath;
    std::string skelRootPath;
    std::vector<std::string> jointNames;
    std::vector<glm::mat4> jointWorldTransforms;
    std::vector<glm::mat4> skinningTransforms;
    bool hasAnimation = false;
};

/**
 * @brief Pure-STL scenegraph hierarchy node for UI Outliner and runtime prim visibility control.
 */
struct SceneHierarchyNode {
    std::string primPath;
    std::string name;
    std::string typeName;
    int32_t parentIndex = -1;
    std::vector<int32_t> childrenIndices;
    std::vector<uint32_t> meshIndices;
    bool visible = true;
    usd_vk::Bounds worldBounds;
    std::string materialPath;
};

/**
 * @brief Pure-STL USD VariantSet descriptor exposed to Application & UI without OpenUSD headers.
 */
struct SceneVariantSetInfo {
    std::string primPath;
    std::string variantSetName;
    std::vector<std::string> variants;
    std::string currentSelection;
};

/**
 * @brief Pure-STL skeleton hierarchy and animated world transforms for Skeleton Inspector & debug overlay.
 */
struct SkeletonInspectorData {
    std::string skeletonPath;
    std::string name;
    std::vector<std::string> jointNames;
    std::vector<int32_t> jointParents;              ///< Parent joint index per joint (-1 for root joints)
    std::vector<glm::mat4> animatedWorldTransforms; ///< Stage-canonical (Y-up, meters) joint world transforms
    uint32_t jointCount = 0;
};

/**
 * @brief GPU compute skinning vertex & joint matrix palette data for a skinned prototype Mesh.
 *
 * Rest geometry arrays (`restPositions`, `restNormals`, `restTangents`, `jointIndices`, `jointWeights`)
 * align 1:1 with `Scene::getPrototypes()[prototypeId]` vertices.
 *
 * `skinningMatrices` holds per-frame animated `S_j * geomBindTransform` in the mesh's local joint
 * order (computed via `UsdSkelSkeletonQuery::ComputeSkinningTransforms` and remapped via any
 * `skel:joints` mapper), so GPU LBS simply computes:
 *   mat4 M = w.x * skinningMatrices[i.x] + w.y * skinningMatrices[i.y]
 *          + w.z * skinningMatrices[i.z] + w.w * skinningMatrices[i.w];
 *   vec3 pos = (M * vec4(restPos, 1.0)).xyz;
 */
struct GpuSkinnedMeshData {
    int32_t prototypeId = -1;
    uint32_t meshIndex = 0;
    uint32_t skeletonIndex = 0;
    std::string primPath;
    std::string skeletonPath;

    std::vector<glm::vec3> restPositions;
    std::vector<glm::vec3> restNormals;
    std::vector<glm::vec4> restTangents;
    std::vector<glm::uvec4> jointIndices;
    std::vector<glm::vec4> jointWeights;

    glm::mat4 geomBindTransform{1.0f};
    std::vector<glm::mat4> skinningMatrices;
};

/**
 * @brief Mesh data for rendering (backward-compatible with existing Renderer + extended for Phase 3C).
 */
struct MeshData {
    // Geometry buffers
    std::vector<glm::vec3> vertices;
    std::vector<uint32_t> indices;
    std::vector<glm::vec3> normals;
    std::vector<glm::vec4> tangents;
    std::vector<glm::vec2> texCoords;
    std::vector<glm::vec3> colors;
    std::vector<SubMesh> subMeshes;

    // Transforms (both exact 4x4 matrix and decomposed TRS for legacy Renderer)
    glm::mat4 transform{1.0f};
    glm::vec3 translation{0.0f};
    glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 scale{1.0f};

    // Material preview scalars + indexed material reference
    glm::vec3 baseColor{1.0f, 1.0f, 1.0f};
    float metallic = 0.0f;
    float roughness = 0.5f;
    int32_t materialIndex = -1;
    std::string materialPath;

    // USD identity, instancing & bounds metadata
    std::string name;
    std::string primPath;
    std::string prototypePath;
    int32_t prototypeId = -1;
    int32_t instanceIndex = -1;
    const Mesh* prototype = nullptr; ///< Non-owning pointer into Scene::m_prototypes (shared geometry for instances)
    usd_vk::Bounds localBounds;
    usd_vk::Bounds worldBounds;
    bool isInstance = false;
    bool isPointInstance = false;
    bool isEmissive = false;
    bool isSkinned = false;
    bool isDynamicGeometry = false;
    bool isBasisCurves = false;
    bool visible = true;
    uint8_t shadowExcludeGroupMask =
        0u; ///< Bits 0..7 matching SceneLight::shadowExcludeMask (UsdLux shadowLink:excludes)

    // Accessor helpers matching Mesh interface (transparently backed by `prototype` for instances)
    [[nodiscard]] const std::vector<glm::vec3>& getVertices() const noexcept {
        return (vertices.empty() && prototype != nullptr) ? prototype->getVertices() : vertices;
    }
    [[nodiscard]] const std::vector<uint32_t>& getIndices() const noexcept {
        return (indices.empty() && prototype != nullptr) ? prototype->getIndices() : indices;
    }
    [[nodiscard]] const std::vector<glm::vec3>& getNormals() const noexcept {
        return (normals.empty() && prototype != nullptr) ? prototype->getNormals() : normals;
    }
    [[nodiscard]] const std::vector<glm::vec4>& getTangents() const noexcept {
        return (tangents.empty() && prototype != nullptr) ? prototype->getTangents() : tangents;
    }
    [[nodiscard]] const std::vector<glm::vec2>& getUVs() const noexcept {
        return (texCoords.empty() && prototype != nullptr) ? prototype->getUVs() : texCoords;
    }
    [[nodiscard]] const std::vector<glm::vec3>& getColors() const noexcept {
        return (colors.empty() && prototype != nullptr) ? prototype->getColors() : colors;
    }
    [[nodiscard]] const std::vector<SubMesh>& getSubMeshes() const noexcept { return subMeshes; }
    [[nodiscard]] const glm::mat4& getTransform() const noexcept { return transform; }
    [[nodiscard]] int32_t getMaterialIndex() const noexcept { return materialIndex; }
    [[nodiscard]] int32_t getPrototypeId() const noexcept { return prototypeId; }
    [[nodiscard]] const std::string& getPrimPath() const noexcept { return primPath; }
    [[nodiscard]] const usd_vk::Bounds& getLocalBounds() const noexcept { return localBounds; }
    [[nodiscard]] const usd_vk::Bounds& getWorldBounds() const noexcept { return worldBounds; }
    [[nodiscard]] size_t getVertexCount() const noexcept { return getVertices().size(); }
    [[nodiscard]] size_t getIndexCount() const noexcept { return getIndices().size(); }
    [[nodiscard]] size_t getTriangleCount() const noexcept { return getIndices().size() / 3u; }
    [[nodiscard]] bool isValid() const noexcept { return !getVertices().empty() && !getIndices().empty(); }
};

/**
 * @brief Real OpenUSD v26.11.1 Scene manager.
 *
 * Loads USD stages, extracts geometry/submeshes/instances/materials/lights/cameras/skeletons,
 * evaluates time-sampled hierarchies & UsdSkel skinning, and handles variant/payload switching.
 */
class Scene {
public:
    Scene();
    ~Scene();

    // Non-copyable
    Scene(const Scene&) = delete;
    Scene& operator=(const Scene&) = delete;

    /**
     * @brief Clear previous state and load a USD scene from file.
     * @param filePath Path to .usda/.usdc/.usd/.usdz file.
     * @param loadPayloads Whether to load stage payloads immediately.
     * @return true if loaded successfully.
     */
    [[nodiscard]] bool load(const std::string& filePath, bool loadPayloads = true);

    /**
     * @brief Clear previous state and load a USD scene with explicit ingestion options.
     */
    [[nodiscard]] bool load(const std::string& filePath, const SceneLoadOptions& options);

    /**
     * @brief Clear previous state and load a USD scene from file with explicit ingestion options.
     */
    [[nodiscard]] bool loadFromFile(const std::string& filePath, const SceneLoadOptions& options = {});

    /**
     * @brief Returns the SceneLoadOptions used for the currently loaded scene.
     */
    const SceneLoadOptions& getLoadOptions() const { return m_loadOptions; }

    /**
     * @brief Clear all scene data and unload the stage.
     */
    void clear();

    bool isLoaded() const { return m_loaded; }
    const std::string& getFilePath() const { return m_filePath; }

    // Geometry, prototypes & instancing
    const std::vector<MeshData>& getMeshes() const { return m_meshes; }
    size_t getMeshCount() const { return m_meshes.size(); }

    const std::vector<Mesh>& getPrototypes() const { return m_prototypes; }
    size_t getPrototypeCount() const { return m_prototypes.size(); }

    const std::vector<SceneInstance>& getInstances() const { return m_instances; }
    size_t getInstanceCount() const { return m_instances.size(); }

    // Materials, lights, cameras & skeletons
    const std::vector<UsdMaterialData>& getMaterials() const { return m_materials; }
    size_t getMaterialCount() const { return m_materials.size(); }

    const std::vector<SceneLight>& getLights() const { return m_lights; }
    size_t getLightCount() const { return m_lights.size(); }

    const std::vector<SceneCamera>& getCameras() const { return m_cameras; }
    size_t getCameraCount() const { return m_cameras.size(); }

    const std::vector<SkelInfo>& getSkeletons() const { return m_skeletons; }
    size_t getSkeletonCount() const { return m_skeletons.size(); }

    // Volumetric media (UsdVolVolume + UsdVolOpenVDBAsset)
    const std::vector<SceneVolume>& getVolumes() const { return m_volumes; }
    size_t getVolumeCount() const { return m_volumes.size(); }

    // Scene Hierarchy Outliner & VariantSets (pure STL — no <pxr/...> needed by UI/App)
    const std::vector<SceneHierarchyNode>& getHierarchy() const { return m_hierarchy; }
    const std::vector<SceneVariantSetInfo>& getVariantSets() const { return m_variantSets; }
    bool setPrimVisible(const std::string& primPath, bool visible);
    bool isPrimVisible(const std::string& primPath) const;

    // Skeleton Inspector & GPU Compute Skinning Palette Data
    const std::vector<SkeletonInspectorData>& getSkeletonInspectors() const { return m_skeletonInspectors; }
    const std::vector<GpuSkinnedMeshData>& getGpuSkinnedMeshes() const { return m_gpuSkinnedMeshes; }
    void setGpuSkinningEnabled(bool enabled);
    bool isGpuSkinningEnabled() const { return m_gpuSkinningEnabled; }

    /**
     * @brief Look up raw bytes for an embedded USD asset (e.g., textures packaged inside `.usdz`).
     * @return Pointer to raw asset bytes if cached, or nullptr for regular filesystem paths.
     */
    const std::vector<uint8_t>* findEmbeddedAsset(const std::string& resolvedPath) const {
        const auto it = m_embeddedAssets.find(resolvedPath);
        return (it != m_embeddedAssets.end() && !it->second.empty()) ? &it->second : nullptr;
    }

    // Underlying USD stage access
    const USDStage* getStage() const { return m_stage.get(); }
    USDStage* getStage() { return m_stage.get(); }

    // Lookup helpers
    const MeshData* findMeshByPath(const std::string& primPath) const;
    const UsdMaterialData* findMaterialByPath(const std::string& primPath) const;
    const SceneLight* findLightByPath(const std::string& primPath) const;
    const SceneCamera* findCameraByPath(const std::string& primPath) const;
    const SceneCamera* findCameraByPathOrName(const std::string& pathOrName) const;
    const SceneVolume* findVolumeByPath(const std::string& primPath) const;

    // Selection & CPU raycast helpers
    [[nodiscard]] static std::string canonicalPrimPath(const SceneInstance& inst);
    [[nodiscard]] SelectionItem selectionItemForInstance(uint32_t sceneInstanceIndex) const;
    [[nodiscard]] Bounds computeSelectionBounds(const SelectionSet& selection) const;
    [[nodiscard]] std::optional<RaycastPickHit> raycastPickCPU(const glm::vec3& rayOrigin, const glm::vec3& rayDir,
                                                               const RaycastPickFilter& filter = {}) const;

    // Composition controls (automatically re-extract scene and bump revision counters)
    bool setVariantSelection(const std::string& primPath, const std::string& variantSet,
                             const std::string& variantName);
    bool setPayloadsLoaded(bool loaded);
    bool arePayloadsLoaded() const;

    // Animation evaluation
    void updateAnimation(double timeSeconds);
    bool updateAnimationAtTimeCode(double timeCode);
    bool setTimeCode(double timeCode) { return updateAnimationAtTimeCode(timeCode); }

    /**
     * @brief Flush pending per-instance transform motion history (`prevTransform = transform`)
     *        across all instances (regular, scenegraph-instanced, and PointInstancer) without
     *        bumping geometry or transform revisions.
     *
     * O(1) no-op when no pending transform velocity exists.
     * @param suppressDynamicVertexMotion When true (discontinuous timeline seek/step/loop wrap),
     *        also suppresses per-vertex dynamic geocache velocity on the next GPU sync.
     * @return true if any instance had pending velocity cleared, false if already at rest.
     */
    bool clearTransformMotionHistory(bool suppressDynamicVertexMotion = false);
    bool isDynamicVertexMotionSuppressed() const { return m_dynamicVertexMotionSuppressed; }

    // Dynamic vertex-cache prototypes (constant-topology geocaches for fast VB upload + BLAS refit)
    const std::vector<uint32_t>& getDynamicPrototypeIds() const { return m_dynamicPrototypeIds; }
    const std::vector<uint32_t>& getDirtyDynamicPrototypeIds() const { return m_dirtyDynamicPrototypeIds; }
    std::vector<uint32_t> getDirtyDynamicPrototypeIdsSince(uint64_t sinceDynamicVertexRevision) const;

    // Curve budget diagnostics
    uint64_t getTotalCurveVertexCount() const { return m_totalCurveVertexCount; }
    uint64_t getTotalCurveSegmentCount() const { return m_totalCurveSegmentCount; }

    // UsdLux shadow-linking exclusion groups (up to 8 distinct bitmask groups across lights/instances)
    static constexpr uint32_t kMaxShadowExcludeGroups = 8u;
    uint32_t getShadowExcludeGroupCount() const { return m_shadowExcludeGroupCount; }

    // Bounds
    const usd_vk::Bounds& getBounds() const { return m_bounds; }
    const glm::vec3& getMinBounds() const { return m_minBounds; }
    const glm::vec3& getMaxBounds() const { return m_maxBounds; }

    // Time range & FPS metadata
    double getStartTimeCode() const { return m_startTimeCode; }
    double getEndTimeCode() const { return m_endTimeCode; }
    double getTimeCodesPerSecond() const { return m_fps; }
    double getFps() const { return m_fps; }
    double getStartTime() const { return (m_fps > 0.0) ? (m_startTimeCode / m_fps) : 0.0; }
    double getEndTime() const { return (m_fps > 0.0) ? (m_endTimeCode / m_fps) : 0.0; }
    double getDuration() const { return (m_fps > 0.0) ? ((m_endTimeCode - m_startTimeCode) / m_fps) : 0.0; }
    double getCurrentTimeCode() const { return m_currentTimeCode; }
    double getCurrentTimeSeconds() const { return (m_fps > 0.0) ? (m_currentTimeCode / m_fps) : 0.0; }

    // Dirty / revision tracking for Renderer GPU synchronization
    uint64_t getRevision() const { return m_revision; }
    uint64_t getGeometryRevision() const { return m_geometryRevision; }
    uint64_t getDynamicVertexRevision() const { return m_dynamicVertexRevision; }
    uint64_t getTransformRevision() const { return m_transformRevision; }
    uint64_t getLightRevision() const { return m_lightRevision; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::unique_ptr<USDStage> m_stage;

    bool extractSceneAtTimeCode(double timeCode);
    void recomputeSceneBounds();
    bool refreshHierarchyVisibility(bool* outAnyLightVisChanged = nullptr, bool* outAnyNonLightVisChanged = nullptr);
    void applyCpuSkinningAtTimeCode(double timeCode);
    void restoreRestPoseForSkinnedMeshes();

    std::string m_filePath;
    SceneLoadOptions m_loadOptions;
    bool m_loaded = false;
    bool m_gpuSkinningEnabled = false;
    uint64_t m_totalCurveVertexCount = 0;
    uint64_t m_totalCurveSegmentCount = 0;
    uint32_t m_shadowExcludeGroupCount = 0;

    std::vector<MeshData> m_meshes;
    std::vector<Mesh> m_prototypes;
    std::vector<SceneInstance> m_instances;
    std::vector<UsdMaterialData> m_materials;
    std::vector<SceneLight> m_lights;
    std::vector<SceneCamera> m_cameras;
    std::vector<SkelInfo> m_skeletons;
    std::vector<SceneVolume> m_volumes;
    std::vector<SceneHierarchyNode> m_hierarchy;
    std::vector<SceneVariantSetInfo> m_variantSets;
    std::vector<SkeletonInspectorData> m_skeletonInspectors;
    std::vector<GpuSkinnedMeshData> m_gpuSkinnedMeshes;
    std::vector<uint32_t> m_dynamicPrototypeIds;
    std::vector<uint32_t> m_dirtyDynamicPrototypeIds;
    std::vector<uint64_t> m_prototypeVertexRevisions;
    std::unordered_map<std::string, std::vector<uint8_t>> m_embeddedAssets;

    usd_vk::Bounds m_bounds;
    glm::vec3 m_minBounds{0.0f};
    glm::vec3 m_maxBounds{1.0f};

    double m_startTimeCode = 0.0;
    double m_endTimeCode = 0.0;
    double m_fps = 24.0;
    double m_currentTimeCode = 0.0;
    bool m_hasEvaluatedTimeCode = false;
    bool m_hasPendingTransformVelocity = false;
    bool m_dynamicVertexMotionSuppressed = false;

    uint64_t m_revision = 0;
    uint64_t m_geometryRevision = 0;
    uint64_t m_dynamicVertexRevision = 0;
    uint64_t m_transformRevision = 0;
    uint64_t m_lightRevision = 0;
};

} // namespace usd_vk
