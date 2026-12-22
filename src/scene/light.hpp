#pragma once

#include <glm/glm.hpp>

#include <cmath>
#include <string>

namespace usd_vk {

/**
 * @brief Supported OpenUSD UsdLux light types.
 */
enum class LightType {
    Distant = 0,
    Rect,
    Sphere,
    Disk,
    Dome
};

/**
 * @brief World-space light representation extracted from UsdLux prims.
 *
 * Canonical coordinate system: right-handed Y-up, meters.
 * Per UsdLux specification, DistantLight, RectLight, and DiskLight emit along local -Z.
 */
struct SceneLight {
    std::string name;
    std::string primPath;
    LightType type = LightType::Distant;

    glm::vec3 color{1.0f, 1.0f, 1.0f};
    float intensity = 1.0f;
    float exposure = 0.0f;
    bool normalize = false;
    bool twoSided = false; ///< True for double-sided area approximations (e.g. UsdLuxCylinderLight)

    // World-space transform & derived pose
    glm::mat4 transform{1.0f};
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::vec3 direction{0.0f, 0.0f, -1.0f};
    glm::vec3 tangentU{1.0f, 0.0f, 0.0f};
    glm::vec3 tangentV{0.0f, 1.0f, 0.0f};

    // Type-specific parameters
    float angle = 0.53f;  ///< DistantLight angular diameter in degrees (UsdLux default 0.53)
    float width = 1.0f;   ///< RectLight width in meters
    float height = 1.0f;  ///< RectLight height in meters
    float radius = 0.5f;  ///< SphereLight / DiskLight radius in meters

    // Optional environment or area texture path (resolved filesystem path)
    std::string texturePath;

    /**
     * @brief Physical light intensity accounting for USD exposure (intensity * 2^exposure).
     */
    float getEffectiveIntensity() const {
        return intensity * std::exp2(exposure);
    }

    /**
     * @brief Effective linear RGB radiance/irradiance factor (color * intensity * 2^exposure).
     */
    glm::vec3 getEffectiveRadiance() const {
        return color * getEffectiveIntensity();
    }
};

} // namespace usd_vk
