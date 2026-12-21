#pragma once

#include "usd/usd_material_data.hpp"

#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>

#include <string>

namespace usd_vk {

/**
 * @brief Extracts structured UsdMaterialData from OpenUSD UsdShadeMaterial prims.
 *
 * Supports all 3 authoring modes:
 *  (a) External MaterialX .mtlx reference (SdfReference / UsdMtlx layer / sourceAsset / mtlx:sourceDocument)
 *  (b) Inline OpenPBR Surface v1.1.2 (ND_open_pbr_surface_surfaceshader / open_pbr_surface + NodeGraphs)
 *  (c) UsdPreviewSurface fallback mapped cleanly into OpenPBR parameters + UsdUVTexture paths
 */
class MaterialExtractor {
public:
    /**
     * @brief Resolve the bound UsdShadeMaterial for a prim using cached binding queries.
     */
    static pxr::UsdShadeMaterial computeBoundMaterial(
        const pxr::UsdPrim& prim,
        pxr::UsdShadeMaterialBindingAPI::BindingsCache* bindingsCache = nullptr,
        pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache = nullptr);

    /**
     * @brief Extract full UsdMaterialData from a UsdShadeMaterial prim.
     */
    static UsdMaterialData extract(
        const pxr::UsdShadeMaterial& material,
        pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default());

    /**
     * @brief Create a default neutral UsdMaterialData with an optional name.
     */
    static UsdMaterialData makeDefault(const std::string& name = "DefaultMaterial");
};

} // namespace usd_vk
