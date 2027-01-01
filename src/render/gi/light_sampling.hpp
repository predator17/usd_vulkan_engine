#pragma once

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace usd_vk {

// ============================================================================
// GPU 2D HDRI Environment CDF & Emissive-Triangle Alias Table PODs
// (Exact std430 layout matching `src/shaders/rt/rt_light_sampling.glsl`)
// ============================================================================

struct alignas(16) GpuEnvCdfHeader {
    uint32_t width = 0u;
    uint32_t height = 0u;
    float totalWeight = 0.0f;    // Sum of lum(u,v) * sin(theta) * dTheta * dPhi over sphere
    int32_t domeLightIndex = -1; // Index into LightBuffer[], or -1 if inactive
};

static_assert(std::is_trivially_copyable_v<GpuEnvCdfHeader>);
static_assert(sizeof(GpuEnvCdfHeader) == 16);
static_assert(offsetof(GpuEnvCdfHeader, width) == 0);
static_assert(offsetof(GpuEnvCdfHeader, height) == 4);
static_assert(offsetof(GpuEnvCdfHeader, totalWeight) == 8);
static_assert(offsetof(GpuEnvCdfHeader, domeLightIndex) == 12);

struct alignas(16) GpuEmissiveTri {
    glm::vec4 v0Area{0.0f};       // xyz = world v0, w = triangle area (> 0)
    glm::vec4 v1Inst{0.0f};       // xyz = world v1, w = uintBitsToFloat(gpuInstId)
    glm::vec4 v2Sub{0.0f};        // xyz = world v2, w = uintBitsToFloat(subMeshRefIndex)
    glm::vec4 radiancePrim{0.0f}; // rgb = linear scene emissive radiance, w = uintBitsToFloat(primId)
};

static_assert(std::is_trivially_copyable_v<GpuEmissiveTri>);
static_assert(sizeof(GpuEmissiveTri) == 64);
static_assert(offsetof(GpuEmissiveTri, v0Area) == 0);
static_assert(offsetof(GpuEmissiveTri, v1Inst) == 16);
static_assert(offsetof(GpuEmissiveTri, v2Sub) == 32);
static_assert(offsetof(GpuEmissiveTri, radiancePrim) == 48);

struct alignas(16) GpuAliasEntry {
    float prob = 1.0f;          // Vose alias split threshold in [0, 1]
    uint32_t alias = 0u;        // Alias bucket index
    float pdfArea = 0.0f;       // Exact area PDF (selectionProb / area) for MIS
    float selectionProb = 0.0f; // Exact discrete probability P(i) = power_i / totalPower
};

static_assert(std::is_trivially_copyable_v<GpuAliasEntry>);
static_assert(sizeof(GpuAliasEntry) == 16);
static_assert(offsetof(GpuAliasEntry, prob) == 0);
static_assert(offsetof(GpuAliasEntry, alias) == 4);
static_assert(offsetof(GpuAliasEntry, pdfArea) == 8);
static_assert(offsetof(GpuAliasEntry, selectionProb) == 12);

/**
 * @brief Result of building a 2D equirectangular HDRI importance-sampling CDF.
 *
 * Layout:
 *  - `marginalCdf`: length `height`, monotonic in `(0, 1]` with `marginalCdf[height - 1] == 1.0f`.
 *  - `condCdf`: length `width * height`, row-major; each row monotonic in `(0, 1]` with last entry `1.0f`.
 *  - `pdfTable`: length `width * height`, exact normalized UV density `p(u, v)` whose integral over `[0,1]^2` is 1.
 */
struct EnvCdfBuildResult {
    GpuEnvCdfHeader header{};
    std::vector<float> marginalCdf;
    std::vector<float> condCdf;
    std::vector<float> pdfTable;
    bool valid = false;
};

/**
 * @brief Build a sin(theta)-weighted 2D equirectangular HDRI importance-sampling CDF
 *        from linear RGBA32F pixels (downsampling to `<= maxWidth x maxHeight` via box filter).
 */
EnvCdfBuildResult buildEnvCdfFromRgba32f(const float* rgbaPixels, uint32_t srcWidth, uint32_t srcHeight,
                                         uint32_t maxWidth, uint32_t maxHeight, int32_t domeLightIndex,
                                         const glm::vec3& colorTint = glm::vec3(1.0f), float intensity = 1.0f);

/**
 * @brief Build a matching 2D CDF for the procedural studio dome fallback (`evalStudioDomeRadiance`).
 */
EnvCdfBuildResult buildStudioDomeCdf(const glm::vec3& domeColor, float domeIntensity, int32_t domeLightIndex,
                                     uint32_t width = 128u, uint32_t height = 64u);

/**
 * @brief Build an O(1) Vose Alias Table over weighted emissive triangles.
 *
 * Returns exact `GpuAliasEntry` array (same size as `tris`) with exact discrete selection
 * probabilities and area PDFs for unbiased Veach balance-heuristic MIS.
 */
bool buildEmissiveAliasTable(const std::vector<GpuEmissiveTri>& tris, std::vector<GpuAliasEntry>& outAlias,
                             float& outTotalPower);

} // namespace usd_vk
