#include "mesh.hpp"

#include <cmath>
#include <cstddef>
#include <unordered_map>

namespace usd_vk {

namespace {

glm::vec3 buildOrthogonalTangent(const glm::vec3& normal) {
    const glm::vec3 up = (std::abs(normal.y) < 0.999f) ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
    glm::vec3 t = glm::cross(up, normal);
    const float len = glm::length(t);
    return (len > 1e-6f) ? (t / len) : glm::vec3(1.0f, 0.0f, 0.0f);
}

} // namespace

void decomposeTransformMatrix(const glm::mat4& matrix, glm::vec3& outTranslation, glm::quat& outRotation,
                              glm::vec3& outScale) {
    outTranslation = glm::vec3(matrix[3]);

    glm::vec3 col0(matrix[0]);
    glm::vec3 col1(matrix[1]);
    glm::vec3 col2(matrix[2]);

    float sx = glm::length(col0);
    float sy = glm::length(col1);
    float sz = glm::length(col2);

    const glm::mat3 upper3(col0, col1, col2);
    if (glm::determinant(upper3) < 0.0f) {
        sx = -sx;
    }

    outScale = glm::vec3(sx, sy, sz);

    glm::mat3 rotMat(1.0f);
    constexpr float eps = 1e-7f;
    if (std::abs(sx) > eps) {
        rotMat[0] = col0 / sx;
    }
    if (std::abs(sy) > eps) {
        rotMat[1] = col1 / sy;
    }
    if (std::abs(sz) > eps) {
        rotMat[2] = col2 / sz;
    }

    // Re-orthonormalize (handles mild shear gracefully)
    rotMat[0] = glm::normalize(rotMat[0]);
    rotMat[1] = rotMat[1] - rotMat[0] * glm::dot(rotMat[0], rotMat[1]);
    if (glm::length(rotMat[1]) > eps) {
        rotMat[1] = glm::normalize(rotMat[1]);
    } else {
        rotMat[1] = buildOrthogonalTangent(rotMat[0]);
    }
    rotMat[2] = glm::cross(rotMat[0], rotMat[1]);

    outRotation = glm::normalize(glm::quat_cast(rotMat));
}

usd_vk::Bounds transformBounds(const usd_vk::Bounds& localBounds, const glm::mat4& matrix) {
    usd_vk::Bounds world;
    if (!localBounds.isValid()) {
        return world;
    }

    const glm::vec3 mn = localBounds.getMin();
    const glm::vec3 mx = localBounds.getMax();

    for (int corner = 0; corner < 8; ++corner) {
        const glm::vec4 pt((corner & 1) ? mx.x : mn.x, (corner & 2) ? mx.y : mn.y, (corner & 4) ? mx.z : mn.z, 1.0f);
        const glm::vec4 transformed = matrix * pt;
        world.expand(glm::vec3(transformed));
    }

    return world;
}

void Mesh::setTransform(const glm::mat4& transform) {
    m_transform = transform;
    decomposeTransformMatrix(m_transform, m_translation, m_rotation, m_scale);
    if (m_localBounds.isValid()) {
        m_worldBounds = transformBounds(m_localBounds, m_transform);
    }
}

void Mesh::setLocalBounds(const usd_vk::Bounds& bounds) {
    m_localBounds = bounds;
    m_worldBounds = transformBounds(m_localBounds, m_transform);
}

void Mesh::computeNormals() {
    const size_t vertCount = m_vertices.size();
    m_normals.assign(vertCount, glm::vec3(0.0f));

    if (vertCount == 0 || m_indices.size() < 3) {
        return;
    }

    const size_t triCount = m_indices.size() / 3;

    // On smooth subdivision surfaces without authored normals, accumulate face normals per
    // original USD topological point so UV-seam & displayColor splits never carve hard creases.
    if (m_smoothNormalsAcrossSeams && m_originalPointIndices.size() == vertCount) {
        uint32_t maxOrigIdx = 0u;
        for (uint32_t idx : m_originalPointIndices) {
            if (idx > maxOrigIdx) {
                maxOrigIdx = idx;
            }
        }
        const bool denseOrigIndices = (static_cast<size_t>(maxOrigIdx) < vertCount * 4u + 64u);
        std::vector<uint32_t> compactOrigIndices;
        size_t weldedCount = 0u;
        if (denseOrigIndices) {
            weldedCount = static_cast<size_t>(maxOrigIdx) + 1u;
        } else {
            compactOrigIndices.resize(vertCount);
            std::unordered_map<uint32_t, uint32_t> sparseRemap;
            sparseRemap.reserve(vertCount);
            for (size_t v = 0; v < vertCount; ++v) {
                auto [it, inserted] =
                    sparseRemap.emplace(m_originalPointIndices[v], static_cast<uint32_t>(sparseRemap.size()));
                compactOrigIndices[v] = it->second;
            }
            weldedCount = sparseRemap.size();
        }

        const uint32_t* pointMap = denseOrigIndices ? m_originalPointIndices.data() : compactOrigIndices.data();
        const bool hasCreaseMask = (m_creasedVertexMask.size() == vertCount);
        std::vector<glm::vec3> unwelded(vertCount, glm::vec3(0.0f));
        std::vector<glm::vec3> welded(weldedCount, glm::vec3(0.0f));
        for (size_t t = 0; t < triCount; ++t) {
            const uint32_t i0 = m_indices[t * 3 + 0];
            const uint32_t i1 = m_indices[t * 3 + 1];
            const uint32_t i2 = m_indices[t * 3 + 2];
            if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount) {
                continue;
            }

            const glm::vec3 e1 = m_vertices[i1] - m_vertices[i0];
            const glm::vec3 e2 = m_vertices[i2] - m_vertices[i0];
            const glm::vec3 faceNormal = glm::cross(e1, e2); // area-weighted

            unwelded[i0] += faceNormal;
            unwelded[i1] += faceNormal;
            unwelded[i2] += faceNormal;

            if (!hasCreaseMask || m_creasedVertexMask[i0] == 0u) {
                welded[pointMap[i0]] += faceNormal;
            }
            if (!hasCreaseMask || m_creasedVertexMask[i1] == 0u) {
                welded[pointMap[i1]] += faceNormal;
            }
            if (!hasCreaseMask || m_creasedVertexMask[i2] == 0u) {
                welded[pointMap[i2]] += faceNormal;
            }
        }

        for (size_t v = 0; v < vertCount; ++v) {
            const float ownLen = glm::length(unwelded[v]);
            const glm::vec3 ownNormal = (ownLen > 1e-8f) ? (unwelded[v] / ownLen) : glm::vec3(0.0f, 1.0f, 0.0f);

            if (hasCreaseMask && m_creasedVertexMask[v] != 0u) {
                m_normals[v] = ownNormal;
                continue;
            }

            const glm::vec3& wSum = welded[pointMap[v]];
            const float wLen = glm::length(wSum);
            if (wLen > 1e-8f) {
                const glm::vec3 wDir = wSum / wLen;
                // Avoid cancelling or flipping opposite-winding double-sided shells that share
                // original USD points: fall back to the vertex's own face normal when welded cancels or opposes it.
                if (ownLen > 1e-8f && (wLen <= 1e-5f * ownLen || glm::dot(wDir, ownNormal) <= 0.0f)) {
                    m_normals[v] = ownNormal;
                } else {
                    m_normals[v] = wDir;
                }
            } else {
                m_normals[v] = ownNormal;
            }
        }
        return;
    }

    for (size_t t = 0; t < triCount; ++t) {
        const uint32_t i0 = m_indices[t * 3 + 0];
        const uint32_t i1 = m_indices[t * 3 + 1];
        const uint32_t i2 = m_indices[t * 3 + 2];
        if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount) {
            continue;
        }

        const glm::vec3 e1 = m_vertices[i1] - m_vertices[i0];
        const glm::vec3 e2 = m_vertices[i2] - m_vertices[i0];
        const glm::vec3 faceNormal = glm::cross(e1, e2); // area-weighted

        m_normals[i0] += faceNormal;
        m_normals[i1] += faceNormal;
        m_normals[i2] += faceNormal;
    }

    for (auto& n : m_normals) {
        const float len = glm::length(n);
        if (len > 1e-8f) {
            n /= len;
        } else {
            n = glm::vec3(0.0f, 1.0f, 0.0f);
        }
    }
}

void Mesh::computeTangents() {
    const size_t vertCount = m_vertices.size();
    m_tangents.assign(vertCount, glm::vec4(1.0f, 0.0f, 0.0f, 1.0f));
    if (vertCount == 0) {
        return;
    }

    if (m_normals.size() != vertCount) {
        computeNormals();
    }

    const bool hasUVs = (m_uvs.size() == vertCount);
    std::vector<glm::vec3> tan1(vertCount, glm::vec3(0.0f));
    std::vector<glm::vec3> tan2(vertCount, glm::vec3(0.0f));

    if (hasUVs && m_indices.size() >= 3) {
        const size_t triCount = m_indices.size() / 3;
        for (size_t t = 0; t < triCount; ++t) {
            const uint32_t i0 = m_indices[t * 3 + 0];
            const uint32_t i1 = m_indices[t * 3 + 1];
            const uint32_t i2 = m_indices[t * 3 + 2];
            if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount) {
                continue;
            }

            const glm::vec3& p0 = m_vertices[i0];
            const glm::vec3& p1 = m_vertices[i1];
            const glm::vec3& p2 = m_vertices[i2];

            const glm::vec2& uv0 = m_uvs[i0];
            const glm::vec2& uv1 = m_uvs[i1];
            const glm::vec2& uv2 = m_uvs[i2];

            const glm::vec3 e1 = p1 - p0;
            const glm::vec3 e2 = p2 - p0;
            const glm::vec2 dUV1 = uv1 - uv0;
            const glm::vec2 dUV2 = uv2 - uv0;

            const float det = dUV1.x * dUV2.y - dUV2.x * dUV1.y;
            if (std::abs(det) < 1e-8f) {
                continue;
            }

            const float invDet = 1.0f / det;
            const glm::vec3 sdir = (e1 * dUV2.y - e2 * dUV1.y) * invDet;
            const glm::vec3 tdir = (e2 * dUV1.x - e1 * dUV2.x) * invDet;

            tan1[i0] += sdir;
            tan1[i1] += sdir;
            tan1[i2] += sdir;

            tan2[i0] += tdir;
            tan2[i1] += tdir;
            tan2[i2] += tdir;
        }
    }

    for (size_t i = 0; i < vertCount; ++i) {
        const glm::vec3 n =
            (glm::length(m_normals[i]) > 1e-6f) ? glm::normalize(m_normals[i]) : glm::vec3(0.0f, 1.0f, 0.0f);
        const glm::vec3& t = tan1[i];

        // Gram-Schmidt orthogonalize T against N
        const glm::vec3 ortho = t - n * glm::dot(n, t);
        const float orthoLen = glm::length(ortho);
        if (orthoLen > 1e-6f) {
            const glm::vec3 tangent = ortho / orthoLen;
            const float handedness = (glm::dot(glm::cross(n, tangent), tan2[i]) < 0.0f) ? -1.0f : 1.0f;
            m_tangents[i] = glm::vec4(tangent, handedness);
        } else {
            m_tangents[i] = glm::vec4(buildOrthogonalTangent(n), 1.0f);
        }
    }
}

void Mesh::computeBounds() {
    m_localBounds = usd_vk::Bounds{};
    m_localBounds.computeFromVertices(m_vertices);
    m_worldBounds = transformBounds(m_localBounds, m_transform);
}

} // namespace usd_vk
