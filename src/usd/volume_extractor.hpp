#pragma once

#include "usd/volume_data.hpp"

#include <glm/glm.hpp>
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wcpp"
#endif
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdVol/volume.h>
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif

#include <cstdint>
#include <string>

namespace usd_vk {

/**
 * @brief Extracts 3D volumetric medium data from OpenUSD UsdVolVolume + UsdVolOpenVDBAsset prims.
 *
 * Inspects bound field relationships (`field:density`, `field:emission`, etc.), resolves
 * `UsdVolOpenVDBAsset` file paths (validating OpenVDB binary headers when present on disk),
 * reads volume bounds and scattering/emission metadata, and populates deterministic dense
 * 3D density + emission voxel grids ready for GPU volumetric raymarching.
 */
class VolumeExtractor {
public:
    /**
     * @brief Extract a SceneVolume from a UsdVolVolume prim at the specified timeCode.
     *
     * @param usdVolume Source UsdVolVolume prim.
     * @param outVolume Output SceneVolume populated with transforms, bounds, fields, and 3D grids.
     * @param worldTransform Canonical Y-up meters world transform of the volume prim.
     * @param timeCode Evaluation time code.
     * @param defaultResolution Default cubic voxel grid resolution (clamped to [16, 64]).
     * @return true if a valid SceneVolume was extracted.
     */
    static bool extract(const pxr::UsdVolVolume& usdVolume,
                        SceneVolume& outVolume,
                        const glm::mat4& worldTransform,
                        pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default(),
                        uint32_t defaultResolution = 32);

    /**
     * @brief Check whether a file on disk begins with the 8-byte OpenVDB binary magic header.
     *
     * @param filePath Filesystem path to inspect.
     * @param outFileVersion Optional output receiving the OpenVDB file format version.
     * @return true if the file exists, can be read, and has a valid OpenVDB magic header.
     */
    static bool validateOpenVDBHeader(const std::string& filePath,
                                      uint32_t* outFileVersion = nullptr);
};

} // namespace usd_vk
