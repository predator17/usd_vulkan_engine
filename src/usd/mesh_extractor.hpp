#pragma once

#include "usd/mesh.hpp"

#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdGeom/mesh.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace usd_vk {

/**
 * @brief Extracts triangle Mesh geometry from OpenUSD UsdGeomMesh prims.
 *
 * Handles:
 *  - Arbitrary n-gon fan triangulation respecting orientation (leftHanded / rightHanded)
 *  - All USD primvar interpolation modes (constant, uniform, varying, vertex, faceVarying),
 *    both indexed and non-indexed, with exact vertex splitting & deduplication
 *  - Auto-computed smooth normals when missing and tangent+handedness (vec4) generation
 *  - Per-face UsdGeomSubset (familyName = "materialBind") SubMesh range extraction
 */
class MeshExtractor {
public:
    /**
     * @brief Callback resolving a USD prim (mesh or GeomSubset) into (materialIndex, materialPath).
     */
    using MaterialResolver = std::function<std::pair<int32_t, std::string>(const pxr::UsdPrim&)>;

    /**
     * @brief Extract a Mesh from a UsdGeomMesh at the specified timeCode.
     *
     * @param usdMesh The source UsdGeomMesh (may be a prototype mesh or scene mesh).
     * @param outMesh Output Mesh populated with local-space geometry, SubMeshes, and bounds.
     * @param timeCode Evaluation time code.
     * @param materialResolver Optional callback to resolve material bindings on mesh and GeomSubsets.
     * @param bindingPrim Optional prim to query material bindings on (e.g., instance proxy when extracting prototype).
     * @return true if valid non-empty triangle geometry was extracted.
     */
    static bool extract(const pxr::UsdGeomMesh& usdMesh,
                        Mesh& outMesh,
                        pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default(),
                        const MaterialResolver& materialResolver = nullptr,
                        const pxr::UsdPrim& bindingPrim = pxr::UsdPrim());
};

} // namespace usd_vk
