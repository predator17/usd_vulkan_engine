#include "bounds.hpp"

#include <algorithm>
#include <cmath>

namespace usd_vk {

namespace {

inline bool isFiniteVec3(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

} // namespace

void Bounds::computeFromVertices(const std::vector<glm::vec3>& vertices) {
    m_min = glm::vec3(0.0f);
    m_max = glm::vec3(0.0f);
    m_valid = false;

    for (const auto& v : vertices) {
        if (!isFiniteVec3(v)) {
            continue;
        }
        if (!m_valid) {
            m_min = m_max = v;
            m_valid = true;
        } else {
            m_min = glm::min(m_min, v);
            m_max = glm::max(m_max, v);
        }
    }
}

void Bounds::expand(const glm::vec3& point) {
    if (!isFiniteVec3(point)) {
        return;
    }
    if (!m_valid) {
        m_min = m_max = point;
        m_valid = true;
    } else {
        m_min = glm::min(m_min, point);
        m_max = glm::max(m_max, point);
    }
}

void Bounds::expand(const Bounds& other) {
    if (other.isValid()) {
        expand(other.m_min);
        expand(other.m_max);
    }
}

glm::vec3 Bounds::getCenter() const {
    if (!m_valid) {
        return glm::vec3(0.0f);
    }
    // Overflow-safe midpoint computation for extreme bounds near FLT_MAX
    const glm::dvec3 center = 0.5 * (glm::dvec3(m_min) + glm::dvec3(m_max));
    return glm::vec3(center);
}

glm::vec3 Bounds::getSize() const {
    if (!m_valid) {
        return glm::vec3(0.0f);
    }
    const glm::dvec3 diff = glm::dvec3(m_max) - glm::dvec3(m_min);
    const double maxFloat = static_cast<double>(std::numeric_limits<float>::max());
    return glm::vec3(
        static_cast<float>(std::clamp(diff.x, 0.0, maxFloat)),
        static_cast<float>(std::clamp(diff.y, 0.0, maxFloat)),
        static_cast<float>(std::clamp(diff.z, 0.0, maxFloat)));
}

float Bounds::getRadius() const {
    if (!m_valid) {
        return 0.0f;
    }
    const glm::dvec3 halfExtent = 0.5 * (glm::dvec3(m_max) - glm::dvec3(m_min));
    const double radius = glm::length(halfExtent);
    const double maxFloat = static_cast<double>(std::numeric_limits<float>::max());
    return static_cast<float>(std::clamp(radius, 0.0, maxFloat));
}

bool Bounds::contains(const glm::vec3& point) const {
    if (!m_valid || !isFiniteVec3(point)) {
        return false;
    }
    return point.x >= m_min.x && point.x <= m_max.x &&
           point.y >= m_min.y && point.y <= m_max.y &&
           point.z >= m_min.z && point.z <= m_max.z;
}

bool Bounds::intersects(const Bounds& other) const {
    if (!m_valid || !other.isValid()) {
        return false;
    }
    return m_min.x <= other.m_max.x && m_max.x >= other.m_min.x &&
           m_min.y <= other.m_max.y && m_max.y >= other.m_min.y &&
           m_min.z <= other.m_max.z && m_max.z >= other.m_min.z;
}

} // namespace usd_vk
