#pragma once

#include <cstdint>
#include <string>

namespace usd_vk {

/**
 * @brief Unified 3-way material opacity classification derived from paired opacity & roughness maps.
 *
 * Used identically across OpenUSD `MaterialExtractor` and GPU `SceneGpuBridge` / `Material`
 * on `.dds` (BC4), `.exr`, and `.png`/`.jpg` textures (including `<UDIM>` tiles):
 *  - `SolidGlass`: smooth low-opacity, low-roughness refractive dielectric (e.g., glassware/windows).
 *  - `BacklitTranslucent`: smooth matte/satin semi-opaque panel (e.g., corrugated fiberglass skylights).
 *  - `OpaqueFabric`: high-variance micro-weave knit/fabric opacity with rough matte fibers
 *    (e.g., wool knitwear where micro-holes must NOT trigger refractive glass or cutout pinholes).
 *  - `Unknown`: unreadable/missing textures or ambiguous statistics (caller keeps its default/scalar rule).
 */
enum class OpacityClassification : uint8_t { Unknown = 0, SolidGlass = 1, BacklitTranslucent = 2, OpaqueFabric = 3 };

/**
 * @brief Detailed opacity/roughness classification result including repaired yarn roughness floor
 *        for `OpaqueFabric` materials whose knit pores bake `roughness == 0.0` (Issue #5A-2).
 */
struct OpacityClassificationResult {
    OpacityClassification classification = OpacityClassification::Unknown;
    float solidRoughnessFloor = 0.0f; ///< >0 only for `OpaqueFabric`: safe matte floor for zeroed knit pores
};

/**
 * @brief Inspect paired opacity & roughness textures (`.dds` BC4, `.exr`, `.png`/`.jpg`,
 *        including `<UDIM>` tiles) using consistent 4x4 local block mean and spread (`> 24/255`)
 *        statistics to classify `UsdPreviewSurface` opacity-driven candidates and derive the
 *        matte yarn roughness floor for `OpaqueFabric` materials.
 */
OpacityClassificationResult classifyOpacityRoughnessDetailed(const std::string& opacityTexturePath,
                                                             const std::string& roughnessTexturePath,
                                                             float fallbackRoughness = -1.0f);

/**
 * @brief Inspect paired opacity & roughness textures (`.dds` BC4, `.exr`, `.png`/`.jpg`,
 *        including `<UDIM>` tiles) using consistent 4x4 local block mean and spread (`> 24/255`)
 *        statistics to classify `UsdPreviewSurface` opacity-driven candidates.
 *
 * @param opacityTexturePath Resolved path or `<UDIM>` pattern for opacity map (required).
 * @param roughnessTexturePath Resolved path or `<UDIM>` pattern for roughness map (optional if `fallbackRoughness >= 0`).
 * @param fallbackRoughness Optional scalar roughness in `[0, 1]` used when `roughnessTexturePath` is empty
 *                          (pass negative to require a paired roughness texture).
 */
OpacityClassification classifyOpacityRoughnessFromTextures(const std::string& opacityTexturePath,
                                                           const std::string& roughnessTexturePath,
                                                           float fallbackRoughness = -1.0f);

} // namespace usd_vk
