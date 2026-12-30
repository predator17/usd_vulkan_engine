#pragma once

#include "usd/mesh.hpp"

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcpp"
#endif
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdGeom/basisCurves.h>
#include <pxr/usd/usdGeom/mesh.h>
#include <pxr/usd/usdGeom/points.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace usd_vk {

/**
 * @brief Extracts triangle Mesh geometry from OpenUSD UsdGeomMesh, UsdGeomBasisCurves,
 *        and UsdGeomPoints prims.
 *
 * Handles:
 *  - Arbitrary n-gon fan triangulation respecting orientation (leftHanded / rightHanded)
 *  - All USD primvar interpolation modes (constant, uniform, varying, vertex, faceVarying),
 *    both indexed and non-indexed, with exact vertex splitting & deduplication
 *  - Auto-computed smooth normals when missing and tangent+handedness (vec4) generation
 *  - Per-face UsdGeomSubset (familyName = "materialBind") SubMesh range extraction
 *  - UsdGeomBasisCurves (linear + cubic bezier/bspline/catmullRom) tubular tessellation
 *  - UsdGeomPoints per-point icosahedron splat tessellation preserving widths, normals, and colors
 */
class MeshExtractor {
public:
    /// World-space micro-stubble culling thresholds (in meters) suppressing sub-pixel fuzz
    /// strands (< 2.8 mm long AND < 0.16 mm wide) that alias to solid speckles at 1 spp.
    static constexpr float kMicroStubbleMaxWorldLengthMeters = 0.0028f;
    static constexpr float kMicroStubbleMaxWorldWidthMeters = 0.00016f;

    /**
     * @brief Callback resolving a USD prim (mesh, curves, points, or GeomSubset) into (materialIndex, materialPath).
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
     * @param preferredUvPrimvar Optional preferred UV primvar name (e.g. from bound material's UsdPrimvarReader).
     * @return true if valid non-empty triangle geometry was extracted.
     */
    static bool extract(const pxr::UsdGeomMesh& usdMesh, Mesh& outMesh,
                        pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default(),
                        const MaterialResolver& materialResolver = nullptr,
                        const pxr::UsdPrim& bindingPrim = pxr::UsdPrim(), const std::string& preferredUvPrimvar = {});

    /**
     * @brief Fast metadata-only pre-scan estimating total strand count and curve segment count
     *        without reading or tessellating curve control points.
     */
    static bool estimateBasisCurvesStats(const pxr::UsdGeomBasisCurves& usdCurves, pxr::UsdTimeCode timeCode,
                                         uint64_t& outCurveCount, uint64_t& outSegmentCount);

    /**
     * @brief Tessellate a UsdGeomBasisCurves prim (linear or cubic bezier/bspline/catmullRom)
     *        into a closed 3D tubular triangle Mesh with smooth normals, tangents, UVs, and colors.
     *
     * @param usdCurves Source UsdGeomBasisCurves prim.
     * @param outMesh Output Mesh populated with local-space tubular geometry and bounds.
     * @param timeCode Evaluation time code.
     * @param materialResolver Optional callback to resolve bound UsdShade material.
     * @param bindingPrim Optional prim to query material bindings on.
     * @param radialSegments Radial segments around each strand cross-section (clamped >= 4).
     * @param subdivisionsPerSegment Evaluation steps per cubic curve segment (clamped >= 1).
     * @param preferredUvPrimvar Optional preferred UV primvar name (e.g. from bound material).
     * @param localToWorldScale Effective linear local-to-world meters scale (stage metersPerUnit * prim scale)
     *                          for unit-invariant world-space micro-stubble culling (<= 0 disables culling).
     * @param lockedKeepMask Optional per-strand mask locked at timeCode0 to guarantee constant topology across animation.
     * @param outKeepMask Optional output per-strand mask populated with 1 for emitted strands and 0 for culled/skipped.
     * @return true if valid non-empty triangle geometry was produced.
     */
    static bool extractBasisCurves(const pxr::UsdGeomBasisCurves& usdCurves, Mesh& outMesh,
                                   pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default(),
                                   const MaterialResolver& materialResolver = nullptr,
                                   const pxr::UsdPrim& bindingPrim = pxr::UsdPrim(), uint32_t radialSegments = 6,
                                   uint32_t subdivisionsPerSegment = 4, const std::string& preferredUvPrimvar = {},
                                   float localToWorldScale = 1.0f, const std::vector<uint8_t>* lockedKeepMask = nullptr,
                                   std::vector<uint8_t>* outKeepMask = nullptr);

    /**
     * @brief Tessellate a UsdGeomBasisCurves prim into ultra-lean flat (or cross) ribbon strips
     *        (2 triangles per segment step for flat ribbons, 4 for cross ribbons).
     *
     * Supports strand striding (`strandStride >= 1`) with automatic `width * sqrt(strandStride)`
     * volume compensation, an optional hard `maxVertices` safety cap (0 = unlimited), and
     * unit-scaled topology-locked world-space micro-stubble culling.
     */
    static bool extractBasisCurvesRibbon(const pxr::UsdGeomBasisCurves& usdCurves, Mesh& outMesh,
                                         pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default(),
                                         const MaterialResolver& materialResolver = nullptr,
                                         const pxr::UsdPrim& bindingPrim = pxr::UsdPrim(),
                                         uint32_t subdivisionsPerSegment = 1, uint32_t strandStride = 1,
                                         bool crossRibbon = false, uint64_t maxVertices = 0,
                                         const std::string& preferredUvPrimvar = {}, float localToWorldScale = 1.0f,
                                         const std::vector<uint8_t>* lockedKeepMask = nullptr,
                                         std::vector<uint8_t>* outKeepMask = nullptr);

    /**
     * @brief Tessellate a UsdGeomPoints point cloud into per-point unit icosahedron splats
     *        scaled by `width * 0.5f`, preserving per-point colors, normals, ids, and materials.
     *
     * @param usdPoints Source UsdGeomPoints prim.
     * @param outMesh Output Mesh populated with splat triangle geometry and bounds.
     * @param timeCode Evaluation time code.
     * @param materialResolver Optional callback to resolve bound UsdShade material.
     * @param bindingPrim Optional prim to query material bindings on.
     * @return true if valid non-empty triangle geometry was produced.
     */
    static bool extractPoints(const pxr::UsdGeomPoints& usdPoints, Mesh& outMesh,
                              pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default(),
                              const MaterialResolver& materialResolver = nullptr,
                              const pxr::UsdPrim& bindingPrim = pxr::UsdPrim());
};

} // namespace usd_vk
