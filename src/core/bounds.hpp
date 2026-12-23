#pragma once

#include <glm/glm.hpp>

#include <limits>
#include <vector>

namespace usd_vk {

class Bounds {
public:
    Bounds() = default;

    void computeFromVertices(const std::vector<glm::vec3>& vertices);
    void expand(const glm::vec3& point);
    void expand(const Bounds& other);

    [[nodiscard]] glm::vec3 getMin() const noexcept { return m_min; }
    [[nodiscard]] glm::vec3 getMax() const noexcept { return m_max; }
    [[nodiscard]] glm::vec3 getCenter() const;
    [[nodiscard]] glm::vec3 getSize() const;
    [[nodiscard]] float getRadius() const;

    [[nodiscard]] bool isValid() const noexcept { return m_valid; }
    [[nodiscard]] bool contains(const glm::vec3& point) const;
    [[nodiscard]] bool intersects(const Bounds& other) const;

private:
    glm::vec3 m_min{std::numeric_limits<float>::max()};
    glm::vec3 m_max{std::numeric_limits<float>::lowest()};
    bool m_valid = false;
};

} // namespace usd_vk
