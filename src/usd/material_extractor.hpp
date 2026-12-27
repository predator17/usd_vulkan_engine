#pragma once

#include "usd/usd_material_data.hpp"

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcpp"
#endif
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/timeCode.h>
#include <pxr/usd/usdShade/material.h>
#include <pxr/usd/usdShade/materialBindingAPI.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <string>

namespace usd_vk {

/**
 * @brief Separate per-purpose UsdShadeMaterialBindingAPI caches.
 *
 * OpenUSD's BindingsCache maps SdfPath -> BindingsAtPrim without keying by materialPurpose,
 * so separate caches MUST be used for full, preview, and allPurpose queries to avoid cache aliasing.
 */
struct MaterialBindingCaches {
    pxr::UsdShadeMaterialBindingAPI::BindingsCache fullBindingsCache;
    pxr::UsdShadeMaterialBindingAPI::BindingsCache previewBindingsCache;
    pxr::UsdShadeMaterialBindingAPI::BindingsCache allPurposeBindingsCache;
    pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache collectionCache;
};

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
     * @brief Resolve the bound UsdShadeMaterial for a prim using cached binding queries
     *        and purpose fallback semantics.
     */
    static pxr::UsdShadeMaterial
    computeBoundMaterial(const pxr::UsdPrim& prim,
                         pxr::UsdShadeMaterialBindingAPI::BindingsCache* bindingsCache = nullptr,
                         pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache = nullptr,
                         MaterialPurposeMode purposeMode = MaterialPurposeMode::Full);

    /**
     * @brief Resolve the bound UsdShadeMaterial using dedicated per-purpose binding caches.
     */
    static pxr::UsdShadeMaterial computeBoundMaterial(const pxr::UsdPrim& prim, MaterialBindingCaches* caches,
                                                      MaterialPurposeMode purposeMode = MaterialPurposeMode::Full);

    /**
     * @brief Alias for computeBoundMaterial with explicit purpose-aware resolution.
     */
    static pxr::UsdShadeMaterial
    resolveBoundMaterial(const pxr::UsdPrim& prim,
                         pxr::UsdShadeMaterialBindingAPI::BindingsCache* bindingsCache = nullptr,
                         pxr::UsdShadeMaterialBindingAPI::CollectionQueryCache* collectionCache = nullptr,
                         MaterialPurposeMode purposeMode = MaterialPurposeMode::Full) {
        return computeBoundMaterial(prim, bindingsCache, collectionCache, purposeMode);
    }

    /**
     * @brief Alias for computeBoundMaterial using dedicated per-purpose binding caches.
     */
    static pxr::UsdShadeMaterial resolveBoundMaterial(const pxr::UsdPrim& prim, MaterialBindingCaches* caches,
                                                      MaterialPurposeMode purposeMode = MaterialPurposeMode::Full) {
        return computeBoundMaterial(prim, caches, purposeMode);
    }

    /**
     * @brief Inspect a UsdShadeMaterial's texture graph for its primary UV primvar name
     *        (e.g. "st", "perfuv", "UVMap") without running full material extraction.
     */
    static std::string extractUvPrimvarName(const pxr::UsdShadeMaterial& material,
                                            pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default());

    /**
     * @brief Extract full UsdMaterialData from a UsdShadeMaterial prim.
     */
    static UsdMaterialData extract(const pxr::UsdShadeMaterial& material,
                                   pxr::UsdTimeCode timeCode = pxr::UsdTimeCode::Default());

    /**
     * @brief Create a default neutral UsdMaterialData with an optional name.
     */
    static UsdMaterialData makeDefault(const std::string& name = "DefaultMaterial");
};

} // namespace usd_vk
