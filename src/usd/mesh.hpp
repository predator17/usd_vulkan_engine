#pragma once

#include "core/bounds.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace usd_vk {

/**
 * @brief Tessellation strategy for OpenUSD UsdGeomBasisCurves prims.
 */
enum class CurveTessellationMode : uint32_t {
    Auto =
        0, ///< Tubular for small curve bundles (<= 20k segments within budget), lean Ribbon + stride for large fur/hair
    Tubular = 1, ///< Closed 3D tubular cross-section tessellation (clamped if exceeding vertex budget)
    Ribbon = 2   ///< Lean flat ribbon strips (2 tris/step) with width-compensated strand striding
};

/**
 * @brief Contiguous triangle index range sharing a single material binding (from UsdGeomSubset).
 */
struct SubMesh {
    uint32_t indexOffset = 0;
    uint32_t indexCount = 0;
    int32_t materialIndex = -1;
    std::string name;
    std::string materialPath;
};

/**
 * @brief Decompose a 4x4 affine transform matrix into translation, rotation quaternion, and scale.
 *
 * Handles reflections (negative determinant) safely so rotation stays a proper right-handed rotation.
 */
void decomposeTransformMatrix(const glm::mat4& matrix, glm::vec3& outTranslation, glm::quat& outRotation,
                              glm::vec3& outScale);

/**
 * @brief Transform a local AABB by a 4x4 world matrix into a conservative world-space AABB.
 */
usd_vk::Bounds transformBounds(const usd_vk::Bounds& localBounds, const glm::mat4& matrix);

/**
 * @brief Rich triangle mesh container extracted from OpenUSD UsdGeomMesh.
 *
 * Supports positions, normals (auto-computed if missing), tangents (vec4 with handedness w),
 * UVs, vertex colors, per-face material SubMeshes, instancing metadata, and local/world bounds.
 */
class Mesh {
public:
    Mesh() = default;

    // Geometry data accessors
    const std::vector<glm::vec3>& getVertices() const { return m_vertices; }
    const std::vector<glm::vec3>& getPositions() const { return m_vertices; }
    const std::vector<uint32_t>& getIndices() const { return m_indices; }
    const std::vector<glm::vec3>& getNormals() const { return m_normals; }
    const std::vector<glm::vec4>& getTangents() const { return m_tangents; }
    const std::vector<glm::vec2>& getUVs() const { return m_uvs; }
    const std::vector<glm::vec3>& getColors() const { return m_colors; }
    const std::vector<SubMesh>& getSubMeshes() const { return m_subMeshes; }
    const std::vector<uint32_t>& getOriginalPointIndices() const { return m_originalPointIndices; }
    const std::vector<uint8_t>& getCreasedVertexMask() const { return m_creasedVertexMask; }
    const std::vector<float>& getCurveHalfWidths() const { return m_curveHalfWidths; }

    std::vector<glm::vec3>& getVerticesMutable() { return m_vertices; }
    std::vector<glm::vec3>& getNormalsMutable() { return m_normals; }
    std::vector<glm::vec4>& getTangentsMutable() { return m_tangents; }
    std::vector<SubMesh>& getSubMeshesMutable() { return m_subMeshes; }
    std::vector<float>& getCurveHalfWidthsMutable() { return m_curveHalfWidths; }

    void setVertices(const std::vector<glm::vec3>& v) {
        m_vertices = v;
        m_originalPointIndices.clear();
        m_creasedVertexMask.clear();
    }
    void setVertices(std::vector<glm::vec3>&& v) {
        m_vertices = std::move(v);
        m_originalPointIndices.clear();
        m_creasedVertexMask.clear();
    }
    void setIndices(const std::vector<uint32_t>& i) { m_indices = i; }
    void setIndices(std::vector<uint32_t>&& i) { m_indices = std::move(i); }
    void setNormals(const std::vector<glm::vec3>& n) { m_normals = n; }
    void setNormals(std::vector<glm::vec3>&& n) { m_normals = std::move(n); }
    void setTangents(const std::vector<glm::vec4>& t) { m_tangents = t; }
    void setTangents(std::vector<glm::vec4>&& t) { m_tangents = std::move(t); }
    void setUVs(const std::vector<glm::vec2>& u) { m_uvs = u; }
    void setUVs(std::vector<glm::vec2>&& u) { m_uvs = std::move(u); }
    void setColors(const std::vector<glm::vec3>& c) { m_colors = c; }
    void setColors(std::vector<glm::vec3>&& c) { m_colors = std::move(c); }
    void setSubMeshes(const std::vector<SubMesh>& s) { m_subMeshes = s; }
    void setSubMeshes(std::vector<SubMesh>&& s) { m_subMeshes = std::move(s); }
    void setOriginalPointIndices(std::vector<uint32_t>&& map) { m_originalPointIndices = std::move(map); }
    void setCreasedVertexMask(const std::vector<uint8_t>& mask) { m_creasedVertexMask = mask; }
    void setCreasedVertexMask(std::vector<uint8_t>&& mask) { m_creasedVertexMask = std::move(mask); }
    void setCurveHalfWidths(const std::vector<float>& w) { m_curveHalfWidths = w; }
    void setCurveHalfWidths(std::vector<float>&& w) { m_curveHalfWidths = std::move(w); }

    // Metadata & instancing accessors
    const std::string& getName() const { return m_name; }
    void setName(std::string name) { m_name = std::move(name); }

    const std::string& getPrimPath() const { return m_primPath; }
    void setPrimPath(std::string path) { m_primPath = std::move(path); }

    const std::string& getPrototypePath() const { return m_prototypePath; }
    void setPrototypePath(std::string path) { m_prototypePath = std::move(path); }

    int32_t getPrototypeId() const { return m_prototypeId; }
    void setPrototypeId(int32_t id) { m_prototypeId = id; }

    int32_t getMaterialIndex() const { return m_materialIndex; }
    void setMaterialIndex(int32_t index) { m_materialIndex = index; }

    const std::string& getMaterialPath() const { return m_materialPath; }
    void setMaterialPath(std::string path) { m_materialPath = std::move(path); }

    bool isInstance() const { return m_isInstance; }
    void setIsInstance(bool value) { m_isInstance = value; }

    bool isPointInstance() const { return m_isPointInstance; }
    void setIsPointInstance(bool value) { m_isPointInstance = value; }

    int32_t getInstanceIndex() const { return m_instanceIndex; }
    void setInstanceIndex(int32_t index) { m_instanceIndex = index; }

    bool isEmissive() const { return m_isEmissive; }
    void setIsEmissive(bool value) { m_isEmissive = value; }

    bool isSkinned() const { return m_isSkinned; }
    void setIsSkinned(bool value) { m_isSkinned = value; }

    bool isDynamicGeometry() const { return m_isDynamicGeometry; }
    void setIsDynamicGeometry(bool value) { m_isDynamicGeometry = value; }

    bool isBasisCurves() const { return m_isBasisCurves; }
    void setIsBasisCurves(bool value) { m_isBasisCurves = value; }

    bool smoothNormalsAcrossSeams() const { return m_smoothNormalsAcrossSeams; }
    void setSmoothNormalsAcrossSeams(bool value) { m_smoothNormalsAcrossSeams = value; }

    /// Reset all geometry buffers (including m_curveHalfWidths), bounds, transforms, and metadata flags (including m_isBasisCurves).
    void clear() { *this = Mesh{}; }

    // Transforms
    const glm::mat4& getTransform() const { return m_transform; }
    const glm::mat4& getWorldTransform() const { return m_transform; }
    const glm::vec3& getTranslation() const { return m_translation; }
    const glm::quat& getRotation() const { return m_rotation; }
    const glm::vec3& getScale() const { return m_scale; }
    void setTransform(const glm::mat4& transform);

    // Bounds
    const usd_vk::Bounds& getLocalBounds() const { return m_localBounds; }
    const usd_vk::Bounds& getWorldBounds() const { return m_worldBounds; }
    void setLocalBounds(const usd_vk::Bounds& bounds);

    // Geometry derivation helpers
    void computeNormals();
    void computeTangents();
    void computeBounds();

    // Counts & validity
    size_t getVertexCount() const { return m_vertices.size(); }
    size_t getIndexCount() const { return m_indices.size(); }
    size_t getTriangleCount() const { return m_indices.size() / 3; }
    bool isValid() const { return !m_vertices.empty(); }

private:
    std::vector<glm::vec3> m_vertices;
    std::vector<uint32_t> m_indices;
    std::vector<glm::vec3> m_normals;
    std::vector<glm::vec4> m_tangents;
    std::vector<glm::vec2> m_uvs;
    std::vector<glm::vec3> m_colors;
    std::vector<SubMesh> m_subMeshes;
    std::vector<uint32_t> m_originalPointIndices;
    std::vector<uint8_t> m_creasedVertexMask;
    std::vector<float> m_curveHalfWidths;

    std::string m_name;
    std::string m_primPath;
    std::string m_prototypePath;
    std::string m_materialPath;
    int32_t m_prototypeId = -1;
    int32_t m_materialIndex = -1;
    int32_t m_instanceIndex = -1;

    glm::mat4 m_transform{1.0f};
    glm::vec3 m_translation{0.0f};
    glm::quat m_rotation{1.0f, 0.0f, 0.0f, 0.0f};
    glm::vec3 m_scale{1.0f};

    usd_vk::Bounds m_localBounds;
    usd_vk::Bounds m_worldBounds;

    bool m_isInstance = false;
    bool m_isPointInstance = false;
    bool m_isEmissive = false;
    bool m_isSkinned = false;
    bool m_isDynamicGeometry = false;
    bool m_isBasisCurves = false;
    bool m_smoothNormalsAcrossSeams = false;
};

} // namespace usd_vk
