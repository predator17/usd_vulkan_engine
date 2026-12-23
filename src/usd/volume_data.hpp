#pragma once

#include "core/bounds.hpp"

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace usd_vk {

/**
 * @brief Metadata for a bound OpenUSD volume field (e.g., UsdVolOpenVDBAsset for density or emission).
 */
struct VolumeFieldInfo {
    std::string relationshipName; ///< Relationship name on UsdVolVolume (e.g. "density", "emission")
    std::string primPath;         ///< USD prim path of the field prim
    std::string fieldName;        ///< Grid name inside the volume asset (e.g. "density", "temperature")
    std::string fieldClass;       ///< OpenVDB grid class (e.g. "fogVolume", "levelSet")
    std::string fieldDataType;    ///< Field data type token (e.g. "float", "half")
    std::string filePath;         ///< Resolved asset path from UsdVolOpenVDBAsset::filePath
    int32_t fieldIndex = 0;       ///< Optional disambiguation index for duplicate grid names
    bool vdbFileExists = false;   ///< True if resolved filePath exists on disk
    bool vdbHeaderValid = false;  ///< True if filePath begins with valid OpenVDB binary magic header
};

/**
 * @brief Pure-STL 3D volumetric medium extracted from UsdVolVolume + UsdVolOpenVDBAsset.
 *
 * Voxel grids use X-major linear indexing:
 *   index(x, y, z) = x + dimX * (y + dimY * z)
 * Ready for direct 3D R16_SFLOAT / R32_SFLOAT texture upload in VolumetricPass.
 */
struct SceneVolume {
    std::string name;
    std::string primPath;

    glm::mat4 transform{1.0f};
    glm::mat4 invTransform{1.0f};
    usd_vk::Bounds localBounds;
    usd_vk::Bounds worldBounds;

    // Scattering, absorption & emission parameters
    glm::vec3 scatteringAlbedo{0.92f, 0.94f, 0.97f};
    glm::vec3 emissionColor{1.0f, 0.55f, 0.2f};
    float densityScale = 1.0f;      ///< Extinction / density multiplier
    float absorptionScale = 0.15f;  ///< Absorption coefficient multiplier
    float anisotropy = 0.35f;       ///< Henyey-Greenstein phase asymmetry g in (-1, 1)
    float emissionIntensity = 0.0f; ///< Emissive radiance multiplier

    // Bound USD field asset records (field:density, field:emission, ...)
    std::string densityFilePath;
    std::string emissionFilePath;
    std::vector<VolumeFieldInfo> fields;

    // Dense 3D voxel grids (dimX * dimY * dimZ floats)
    uint32_t dimX = 0;
    uint32_t dimY = 0;
    uint32_t dimZ = 0;
    std::vector<float> densityGrid;
    std::vector<float> emissionGrid;

    bool visible = true;

    [[nodiscard]] size_t voxelCount() const noexcept {
        return static_cast<size_t>(dimX) * static_cast<size_t>(dimY) * static_cast<size_t>(dimZ);
    }

    [[nodiscard]] bool isValid() const noexcept {
        const size_t n = voxelCount();
        return n > 0 && densityGrid.size() == n && worldBounds.isValid();
    }
};

} // namespace usd_vk
