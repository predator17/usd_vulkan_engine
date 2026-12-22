#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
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
    bool twoSided = false;            ///< True for double-sided / radial area lights (e.g. UsdLuxCylinderLight)
    bool isCylinder = false;          ///< True for UsdLuxCylinderLight (axis along tangentU, length=width, radius=radius, area=2*pi*r*L)
    bool treatAsPoint = false;        ///< UsdLuxSphereLight inputs:treatAsPoint
    bool treatAsLine = false;         ///< UsdLuxCylinderLight inputs:treatAsLine
    bool visibleInPrimaryRay = true;  ///< UsdLuxLightAPI inputs:visibleInPrimaryRay
    float diffuseScale = 1.0f;        ///< UsdLuxLightAPI inputs:diffuse multiplier
    float specularScale = 1.0f;       ///< UsdLuxLightAPI inputs:specular multiplier
    float normalizeAreaScale = 1.0f;  ///< metersPerUnit^2 scale factor for normalize=true area lights (1.0 when unnormalized/non-area)

    // World-space transform & derived pose
    glm::mat4 transform{1.0f};
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::vec3 direction{0.0f, 0.0f, -1.0f};
    glm::vec3 tangentU{1.0f, 0.0f, 0.0f};
    glm::vec3 tangentV{0.0f, 1.0f, 0.0f};

    // DomeLight world-to-local rotation & metadata (compensates stage Z-up when poleAxis=="Y")
    glm::mat3 domeWorldToLocal{1.0f};
    std::string domePoleAxis;      ///< UsdLuxDomeLight_1 poleAxis ("scene", "Y", "Z", or empty)
    std::string domeTextureFormat; ///< UsdLuxDomeLight inputs:texture:format ("latlong", "automatic", etc.)

    // Type-specific parameters
    float angle = 0.53f;  ///< DistantLight angular diameter in degrees (UsdLux default 0.53)
    float width = 1.0f;   ///< RectLight width (or CylinderLight length) in meters
    float height = 1.0f;  ///< RectLight height (or CylinderLight 2*radius) in meters
    float radius = 0.5f;  ///< SphereLight / DiskLight / CylinderLight radius in meters

    // UsdLuxShapingAPI spotlight / IES parameters
    float shapingConeAngle = 180.0f;   ///< Cone half-angle in degrees (180 = unshaped)
    float shapingConeSoftness = 0.0f;  ///< Cone edge softness in [0, 1]
    float shapingFocus = 0.0f;         ///< Directional focus exponent (>= 0)
    std::string shapingIesFile;        ///< Resolved IES profile path (empty if none)

    // UsdLux shadow-linking exclusion bitmask (bits 0..7 match SceneInstance::shadowExcludeGroupMask)
    uint32_t shadowExcludeMask = 0u;

    // Optional environment or area texture path (resolved filesystem path)
    std::string texturePath;

    /**
     * @brief Raw stage-space effective intensity (intensity * 2^exposure).
     */
    float getEffectiveIntensity() const {
        return intensity * std::exp2(exposure);
    }

    /**
     * @brief Physical meter-space effective intensity accounting for normalize=true metersPerUnit^2 scaling.
     */
    float getPhysicalEffectiveIntensity() const {
        return intensity * std::exp2(exposure) * (normalize ? normalizeAreaScale : 1.0f);
    }

    /**
     * @brief Effective linear RGB radiance/irradiance factor (color * intensity * 2^exposure).
     */
    glm::vec3 getEffectiveRadiance() const {
        return color * getEffectiveIntensity();
    }

    /**
     * @brief Physical meter-space effective linear RGB radiance/irradiance factor.
     */
    glm::vec3 getPhysicalEffectiveRadiance() const {
        return color * getPhysicalEffectiveIntensity();
    }

    /**
     * @brief Physical emitting surface area in square meters.
     */
    float getSurfaceArea() const {
        if (isCylinder) {
            return std::max(2.0f * glm::pi<float>() * std::max(radius, 1e-4f) * std::max(width, 1e-4f), 1e-4f);
        }
        switch (type) {
            case LightType::Rect:
                return std::max(width * height, 1e-4f);
            case LightType::Sphere: {
                const float r = std::max(radius, 1e-3f);
                return 4.0f * glm::pi<float>() * r * r;
            }
            case LightType::Disk: {
                const float r = std::max(radius, 1e-3f);
                return glm::pi<float>() * r * r;
            }
            case LightType::Distant:
            case LightType::Dome:
            default:
                return 1.0f;
        }
    }
};

} // namespace usd_vk
