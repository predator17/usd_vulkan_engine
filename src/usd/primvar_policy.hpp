#pragma once

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcpp"
#endif
#include <pxr/usd/usd/prim.h>
#include <pxr/usd/usd/timeCode.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace usd_vk {

/**
 * @brief Returns true if a UsdGeomGprim is explicitly suppressed from both primary camera
 *        and shadow rays via inherited `primvars:glimpse:visibility:primary = 0` and
 *        `primvars:glimpse:visibility:shadow = 0` (respecting OpenUSD v26.11.1 attribute
 *        blocking `= None` and `constant`-only ancestor primvar inheritance).
 *
 * @param prim Candidate prim to evaluate (non-gprim prims return false).
 * @param timeCode Evaluation time code.
 * @param stopAtPrim Optional inclusive ancestor bound (e.g. PointInstancer prototype root).
 * @param fallbackContextPrim Optional fallback context prim (e.g. UsdGeomPointInstancer)
 *        consulted when neither `prim` nor ancestors up to `stopAtPrim` author or block a value.
 */
[[nodiscard]] bool isHiddenByRendererVisibilityPrimvars(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode,
                                                        const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim(),
                                                        const pxr::UsdPrim& fallbackContextPrim = pxr::UsdPrim());

/**
 * @brief Same renderer visibility primvar check as `isHiddenByRendererVisibilityPrimvars`,
 *        without restricting to `UsdGeomGprim` (used for PointInstancer Outliner sync).
 */
[[nodiscard]] bool isPrimHiddenByRendererVisibilityPrimvars(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode,
                                                            const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim(),
                                                            const pxr::UsdPrim& fallbackContextPrim = pxr::UsdPrim());

/**
 * @brief Detects explicit transparent-shell primvars (`primvars:glimpse:mode:shadow = "transparent"`
 *        paired with partial `primvars:displayOpacity < 0.99`) on a gprim or `UsdGeomSubset`.
 *
 * For `UsdGeomSubset` prims with `uniform` `displayOpacity`, restricts evaluation strictly to the
 * subset's face `indices` so partial opacity never bleeds across sibling subsets.
 *
 * @param prim Candidate `UsdGeomGprim` or `UsdGeomSubset`.
 * @param timeCode Evaluation time code.
 * @param outRepresentativeOpacity Mean partial opacity in `[0, 0.99)` when returning true, else `1.0f`.
 * @param stopAtPrim Optional inclusive ancestor bound (e.g. PointInstancer prototype root).
 */
[[nodiscard]] bool hasTransparentShellPrimvars(const pxr::UsdPrim& prim, pxr::UsdTimeCode timeCode,
                                               float& outRepresentativeOpacity,
                                               const pxr::UsdPrim& stopAtPrim = pxr::UsdPrim());

} // namespace usd_vk
