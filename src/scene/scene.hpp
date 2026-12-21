#pragma once

#include "core/bounds.hpp"
#include "scene/light.hpp"
#include "usd/mesh.hpp"
#include "usd/usd_material_data.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace usd_vk {

class USDStage;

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

    float focalLength = 50.0f;          ///< Focal length in mm
    float horizontalAperture = 20.955f; ///< Horizontal filmback aperture in mm
    float verticalAperture = 15.2908f;  ///< Vertical filmback aperture in mm
    float fovYDegrees = 45.0f;          ///< Vertical field of view in degrees
    float fovXDegrees = 60.0f;          ///< Horizontal field of view in degrees
    float nearClip = 0.1f;              ///< Near clipping distance in meters
    float farClip = 1000.0f;            ///< Far clipping distance in meters
    bool isOrthographic = false;

    glm::mat4 getViewMatrix() const {
        return glm::lookAt(position, position + forward, up);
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
    usd_vk::Bounds localBounds;
    usd_vk::Bounds worldBounds;
    bool isInstance = false;
    bool isPointInstance = false;
    bool isEmissive = false;
    bool isSkinned = false;

    // Accessor helpers matching Mesh interface
    const std::vector<glm::vec3>& getVertices() const { return vertices; }
    const std::vector<uint32_t>& getIndices() const { return indices; }
    const std::vector<glm::vec3>& getNormals() const { return normals; }
    const std::vector<glm::vec4>& getTangents() const { return tangents; }
    const std::vector<glm::vec2>& getUVs() const { return texCoords; }
    const std::vector<glm::vec3>& getColors() const { return colors; }
    const std::vector<SubMesh>& getSubMeshes() const { return subMeshes; }
    const glm::mat4& getTransform() const { return transform; }
    int32_t getMaterialIndex() const { return materialIndex; }
    int32_t getPrototypeId() const { return prototypeId; }
    const std::string& getPrimPath() const { return primPath; }
    const usd_vk::Bounds& getLocalBounds() const { return localBounds; }
    const usd_vk::Bounds& getWorldBounds() const { return worldBounds; }
    size_t getVertexCount() const { return vertices.size(); }
    size_t getIndexCount() const { return indices.size(); }
    size_t getTriangleCount() const { return indices.size() / 3; }
    bool isValid() const { return !vertices.empty() && !indices.empty(); }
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
    bool load(const std::string& filePath, bool loadPayloads = true);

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

    // Composition controls (automatically re-extract scene and bump revision counters)
    bool setVariantSelection(const std::string& primPath,
                             const std::string& variantSet,
                             const std::string& variantName);
    bool setPayloadsLoaded(bool loaded);
    bool arePayloadsLoaded() const;

    // Animation evaluation
    void updateAnimation(double timeSeconds);
    void updateAnimationAtTimeCode(double timeCode);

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
    uint64_t getTransformRevision() const { return m_transformRevision; }

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::unique_ptr<USDStage> m_stage;

    bool extractSceneAtTimeCode(double timeCode);
    void recomputeSceneBounds();

    std::string m_filePath;
    bool m_loaded = false;

    std::vector<MeshData> m_meshes;
    std::vector<Mesh> m_prototypes;
    std::vector<SceneInstance> m_instances;
    std::vector<UsdMaterialData> m_materials;
    std::vector<SceneLight> m_lights;
    std::vector<SceneCamera> m_cameras;
    std::vector<SkelInfo> m_skeletons;
    std::unordered_map<std::string, std::vector<uint8_t>> m_embeddedAssets;

    usd_vk::Bounds m_bounds;
    glm::vec3 m_minBounds{0.0f};
    glm::vec3 m_maxBounds{1.0f};

    double m_startTimeCode = 0.0;
    double m_endTimeCode = 0.0;
    double m_fps = 24.0;
    double m_currentTimeCode = 0.0;

    uint64_t m_revision = 0;
    uint64_t m_geometryRevision = 0;
    uint64_t m_transformRevision = 0;
};

} // namespace usd_vk
