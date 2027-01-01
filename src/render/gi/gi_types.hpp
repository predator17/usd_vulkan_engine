#pragma once

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace usd_vk {

// ============================================================================
// Render Modes, Debug Visualizations & Tonemappers
// ============================================================================

enum class RenderMode : uint8_t {
    Solid = 0,
    Wireframe = 1,
    OpenPBR = 2,
    LumenGI = 3,
    RayTracer = 4,
    PathTracer = 5,
    HybridGI = LumenGI // Alias for compatibility
};

enum class PathDenoiserMode : uint8_t {
    SvgfAtrous = 0, // 100% MIT Spatiotemporal SVGF / A-Trous
    Off = 1         // Raw unbiased output (zero denoiser bias)
};

enum class DebugView : uint8_t {
    Final = 0,
    Albedo = 1,
    Normals = 2,
    RoughnessMetallic = 3,
    DirectLighting = 4,
    IndirectGI = 5,
    Reflections = 6,
    SurfaceCache = 7,
    MotionVectors = 8
};

enum class TonemapMode : uint8_t { ACES = 0, AgX = 1, None = 2 };

// ============================================================================
// Configurable Lumen GI Pipeline Settings & Frame Telemetry
// ============================================================================

struct LumenGISettings {
    RenderMode renderMode = RenderMode::LumenGI;
    DebugView debugView = DebugView::Final;
    TonemapMode tonemapMode = TonemapMode::ACES;
    bool forceDisableRT = false;
    bool enableSSGI = true;
    bool enableSurfaceCache = true;
    bool enableDenoise = true;
    float exposure = 1.0f;
    float giIntensity = 1.0f;
    uint32_t giBounceCount = 2u;
    uint32_t raysPerPixel = 4u;
    float maxTraceDistance = 60.0f;
    float temporalBlendAlpha = 0.05f;
    float normalBias = 0.004f;

    // Phase 1 Ray Tracer & Phase 2A Unbiased Progressive Path Tracer controls
    uint32_t rtMaxBounces = 4u;
    uint32_t rtAoSamples = 2u;
    uint32_t ptMaxBounces = 8u;
    uint32_t ptSamplesPerFrame = 1u;
    uint32_t maxAccumulatedSamples = 256u; // Mandatory laptop thermal idle-sleep cap (0 = uncapped offline)
    bool ptEnableRussianRoulette = true;
    bool ptUseHardwareSER = true; // Auto-gated strictly on VulkanContext::hasHardwareSER()
    PathDenoiserMode ptDenoiserMode = PathDenoiserMode::SvgfAtrous;
    float ptFireflyClamp = 0.0f; // 0.0 = disabled (100% unbiased)
};

struct LumenGIStats {
    uint32_t prototypeCount = 0;
    uint32_t instanceCount = 0;
    uint32_t materialCount = 0;
    uint32_t proceduralMaterialCount = 0;
    uint32_t textureCount = 0;
    uint32_t udimSetCount = 0;
    uint32_t udimTileCount = 0;
    uint32_t lightCount = 0;
    uint32_t blasCount = 0;
    uint32_t frameIndex = 0;
    uint64_t triangleCount = 0;
    uint64_t prototypeTriangleCount = 0;
    uint64_t geometryVramBytes = 0;
    uint64_t accelStructVramBytes = 0;
    uint64_t blasUncompactedBytes = 0;
    uint64_t blasCompactedBytes = 0;
    uint32_t compactedBlasCount = 0;
    uint64_t modeExclusiveVramBytes = 0;
    uint64_t tlasAllocationCount = 0;
    uint64_t tlasInPlaceRebuildCount = 0;
    uint64_t blasRefitCount = 0;
    uint64_t blasPeriodicRebuildCount = 0;
    uint64_t lightUploadCount = 0;
    uint64_t instanceMappingRevision = 0;
    uint32_t ptAccumulatedSamples = 0;
    uint32_t ptMaxAccumulatedSamples = 256;
    uint64_t ptDispatchCount = 0;
    uint32_t emissiveTriangleCount = 0;
    bool envCdfActive = false;
    bool ptConvergedIdle = false;
    bool hardwareSERActive = false;
    bool hardwareSERSupported = false;
    bool rtActive = false;
    float surfaceCacheCellSize = 0.075f;
};

// ============================================================================
// Shared Constants (MUST match src/shaders/gi/gi_common.glsl)
// ============================================================================

inline constexpr uint32_t kMaxBindlessTextures = 8192u;
inline constexpr uint32_t kSurfaceCacheCapacity = 262144u; // 256K spatial hash entries
inline constexpr uint32_t kSurfaceCacheMask = kSurfaceCacheCapacity - 1u;

// Extended GpuOpenPBRMaterial::flags.x bits (bits 0..4 and bit 6 defined in openpbr_material.hpp)
inline constexpr uint32_t kGiMatFlagUseVertexColor = 1u << 5;
inline constexpr uint32_t kGiMatFlagBacklitTranslucent = 1u << 6;
inline constexpr uint32_t kGiMatFlagFuzzTintAlbedo = 1u << 7;

// Per-slot UsdUVTexture channel swizzle packing into GpuOpenPBRMaterial::flags.x bits 8..17
// (2 bits per scalar texture slot: 0 = R, 1 = G, 2 = B, 3 = A)
inline constexpr uint32_t kGiMatChanShiftMetallic = 8u;
inline constexpr uint32_t kGiMatChanShiftRoughness = 10u;
inline constexpr uint32_t kGiMatChanShiftOpacity = 12u;
inline constexpr uint32_t kGiMatChanShiftCoatRoughness = 14u;
inline constexpr uint32_t kGiMatChanShiftTransmission = 16u;
inline constexpr uint32_t kGiMatFlagBasisCurves = 1u << 18;
inline constexpr uint32_t kGiMatFlagOpaqueFabric = 1u << 19;
inline constexpr uint32_t kGiMatChanShiftIor = 20u;

// Instance flags packed into GpuInstanceData::meta.w
//   bit 0     : isEmissive
//   bit 1     : isBasisCurves
//   bit 2     : hasNonOpaqueMaterial (at least one submesh uses glass/backlit/cutout/opacity material)
//   bit 3     : isGaussianSplat (2028 socket aligned with UsdVolParticleField3DGaussianSplat / 3DGRT)
//   bits 8..15: shadowExcludeGroupMask (UsdLux shadowLink:excludes)
inline constexpr uint32_t kGpuInstFlagEmissive = 1u << 0;
inline constexpr uint32_t kGpuInstFlagBasisCurves = 1u << 1;
inline constexpr uint32_t kGpuInstFlagNonOpaqueMaterial = 1u << 2;
inline constexpr uint32_t kGpuInstFlagGaussianSplat = 1u << 3;

inline constexpr uint32_t kSurfaceCacheTombstone = 0xFFFFFFFEu;

// Light flags packed into GpuLight::domeRotRow1.w (via floatBitsToUint)
inline constexpr uint32_t kGpuLightFlagTwoSided = 1u << 0;
inline constexpr uint32_t kGpuLightFlagTreatAsPoint = 1u << 1;
inline constexpr uint32_t kGpuLightFlagTreatAsLine = 1u << 2;

// GPU Multi-UDIM Slot Encoding (packed into GpuOpenPBRMaterial texIndices0/1 int32_t fields):
//   -1                          : unbound
//   0 .. kMaxBindlessTextures-1 : direct bindless sampler2D index
//   bit 30 (0x40000000) set     : UDIM set index = (slot & 0x3FFFFFFF) into UdimTableBuffer[]
inline constexpr int32_t kUdimSlotFlag = 0x40000000;
inline constexpr int32_t kUdimSlotIndexMask = 0x3FFFFFFF;
inline constexpr uint32_t kUdimMaxTilesPerSet = 120u; // UDIM 1001..1120 (10x12 grid; covers ALab up to 1111)

inline constexpr int32_t encodeUdimSlot(uint32_t udimSetIndex) {
    return kUdimSlotFlag | static_cast<int32_t>(udimSetIndex & static_cast<uint32_t>(kUdimSlotIndexMask));
}

inline constexpr bool isUdimSlot(int32_t slotOrUdim) {
    return (slotOrUdim >= 0) && ((slotOrUdim & kUdimSlotFlag) != 0);
}

inline constexpr uint32_t decodeUdimSetIndex(int32_t slotOrUdim) {
    return static_cast<uint32_t>(slotOrUdim & kUdimSlotIndexMask);
}

struct alignas(16) GpuUdimTableEntry {
    int32_t tileSlots
        [kUdimMaxTilesPerSet]; // Index (tileV * 10 + tileU) for UDIM 1001 + tileV*10 + tileU -> bindless slot (-1 if absent)
    int32_t fallbackSlot = -1; // First valid tile bindless slot in this set (-1 if empty)
    int32_t pad[3] = {0, 0, 0};

    GpuUdimTableEntry() {
        for (uint32_t i = 0; i < kUdimMaxTilesPerSet; ++i) {
            tileSlots[i] = -1;
        }
    }
};

static_assert(std::is_trivially_copyable_v<GpuUdimTableEntry>);
static_assert(sizeof(GpuUdimTableEntry) == 496);
static_assert(offsetof(GpuUdimTableEntry, tileSlots) == 0);
static_assert(offsetof(GpuUdimTableEntry, fallbackSlot) == 480);

// ============================================================================
// GPU Geometry, Instance, Light, Surface Cache & Frame Uniform Structs
// (Exact std430 / std140 layout matching src/shaders/gi/gi_common.glsl)
// ============================================================================

struct alignas(16) GpuVertex {
    glm::vec4 posU{0.0f, 0.0f, 0.0f, 0.0f};    // xyz = local position, w = texCoord.x
    glm::vec4 normalV{0.0f, 1.0f, 0.0f, 0.0f}; // xyz = local normal,   w = texCoord.y
    glm::vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f}; // xyz = local tangent,  w = handedness
    glm::vec4 colorPad{1.0f, 1.0f, 1.0f,
                       0.0f}; // rgb = vertex color,   a = signed ribbon half-width (±radius, 0 for meshes/tubes)
};

static_assert(std::is_trivially_copyable_v<GpuVertex>);
static_assert(sizeof(GpuVertex) == 64);
static_assert(offsetof(GpuVertex, posU) == 0);
static_assert(offsetof(GpuVertex, normalV) == 16);
static_assert(offsetof(GpuVertex, tangent) == 32);
static_assert(offsetof(GpuVertex, colorPad) == 48);

struct alignas(16) GpuInstanceData {
    glm::mat4 model{1.0f};
    glm::mat4 prevModel{1.0f};
    glm::uvec4 meta{0u, 0u, 0u, 0u}; // x = prototypeId, y = submeshOffset, z = submeshCount, w = flags
    glm::uvec4 prevVertMeta{
        0u, 0u, 0u,
        0u}; // xy = BDA (lo,hi) of prev vec4(pos,halfW) slice (0=static), z = mergedVertexOffset, w = vertexCount
};

static_assert(std::is_trivially_copyable_v<GpuInstanceData>);
static_assert(sizeof(GpuInstanceData) == 160);
static_assert(offsetof(GpuInstanceData, model) == 0);
static_assert(offsetof(GpuInstanceData, prevModel) == 64);
static_assert(offsetof(GpuInstanceData, meta) == 128);
static_assert(offsetof(GpuInstanceData, prevVertMeta) == 144);

struct alignas(16) GpuSubMeshRef {
    uint64_t vertexBDA = 0;
    uint64_t indexBDA = 0;
    uint32_t indexOffset = 0;
    uint32_t indexCount = 0;
    uint32_t materialIndex = 0;
    uint32_t flags = 0;
};

static_assert(std::is_trivially_copyable_v<GpuSubMeshRef>);
static_assert(sizeof(GpuSubMeshRef) == 32);
static_assert(offsetof(GpuSubMeshRef, vertexBDA) == 0);
static_assert(offsetof(GpuSubMeshRef, indexBDA) == 8);
static_assert(offsetof(GpuSubMeshRef, indexOffset) == 16);
static_assert(offsetof(GpuSubMeshRef, indexCount) == 20);
static_assert(offsetof(GpuSubMeshRef, materialIndex) == 24);
static_assert(offsetof(GpuSubMeshRef, flags) == 28);

struct alignas(16) GpuLight {
    glm::vec4 positionType{0.0f, 0.0f, 0.0f,
                           0.0f}; // xyz = pos,       w = type (0=Distant,1=Rect,2=Sphere,3=Disk,4=Dome,5=Cylinder)
    glm::vec4 directionIntensity{0.0f, 0.0f, -1.0f, 1.0f}; // xyz = emit dir,  w = physical effective intensity
    glm::vec4 colorParam{1.0f, 1.0f, 1.0f,
                         0.53f}; // rgb = color,     w = angleRad (Distant) or radius (Sphere/Disk/Cylinder)
    glm::vec4 tangentUWidth{1.0f, 0.0f, 0.0f, 1.0f};  // xyz = tangentU,  w = width (Rect) or length (Cylinder)
    glm::vec4 tangentVHeight{0.0f, 1.0f, 0.0f, 1.0f}; // xyz = tangentV,  w = height (Rect)
    glm::vec4 extra{0.0f, -1.0f, 1.0f,
                    0.0f}; // x = normalize(0/1), y = env/rect TexSlot(-1), z = area, w = twoSided(0/1)
    glm::vec4 domeRotRow0{1.0f, 0.0f, 0.0f,
                          0.0f}; // xyz = domeWorldToLocal row 0, w = uintBitsToFloat(shadowExcludeMask)
    glm::vec4 domeRotRow1{0.0f, 1.0f, 0.0f, 0.0f}; // xyz = domeWorldToLocal row 1, w = uintBitsToFloat(lightFlags)
    glm::vec4 domeRotRow2{0.0f, 0.0f, 1.0f, 0.0f}; // xyz = domeWorldToLocal row 2, w = shapingConeCos (-1 = unshaped)
};

static_assert(std::is_trivially_copyable_v<GpuLight>);
static_assert(sizeof(GpuLight) == 144);
static_assert(offsetof(GpuLight, positionType) == 0);
static_assert(offsetof(GpuLight, directionIntensity) == 16);
static_assert(offsetof(GpuLight, colorParam) == 32);
static_assert(offsetof(GpuLight, tangentUWidth) == 48);
static_assert(offsetof(GpuLight, tangentVHeight) == 64);
static_assert(offsetof(GpuLight, extra) == 80);
static_assert(offsetof(GpuLight, domeRotRow0) == 96);
static_assert(offsetof(GpuLight, domeRotRow1) == 112);
static_assert(offsetof(GpuLight, domeRotRow2) == 128);

struct alignas(16) GpuSurfaceCacheCell {
    glm::uvec4 keyAndMeta{0u, 0u, 0u,
                          0u};   // x = packedKey, y = lastFrameStamp, z = sampleCount, w = packedAlbedoUnorm4x8
    glm::vec4 worldPosMat{0.0f}; // xyz = worldPos, w = uintBitsToFloat(materialIndex)
    glm::vec4 normalRough{0.0f}; // xyz = worldNormal, w = roughness
    glm::vec4 emissivePad{0.0f}; // rgb = linear scene emission radiance, a = 0
};

static_assert(std::is_trivially_copyable_v<GpuSurfaceCacheCell>);
static_assert(sizeof(GpuSurfaceCacheCell) == 64);

struct alignas(16) GpuFrameUniforms {
    glm::mat4 view{1.0f};
    glm::mat4 proj{1.0f};
    glm::mat4 invView{1.0f};
    glm::mat4 invProj{1.0f};
    glm::mat4 viewProj{1.0f};
    glm::mat4 prevViewProj{1.0f};
    glm::vec4 cameraPosTime{0.0f, 0.0f, 5.0f, 0.0f};                          // xyz = camPos, w = timeSec
    glm::vec4 viewportParams{1280.0f, 720.0f, 1.0f / 1280.0f, 1.0f / 720.0f}; // w, h, 1/w, 1/h
    glm::vec4 sceneCenterCell{0.0f, 0.0f, 0.0f, 0.075f};                      // xyz = cache origin, w = cellSize
    glm::vec4 giParams0{1.0f, 60.0f, 0.08f, 0.004f}; // x=giIntensity, y=maxTraceDist, z=temporalAlpha, w=normalBias
    glm::vec4 giParams1{1.0f, 2.0f, 0.05f, 500.0f};  // x=exposure, y=bounceGain, z=nearPlane, w=farPlane
    glm::uvec4 counts{0u, 0u, 0u, 0u};               // x=lightCount, y=materialCount, z=instanceCount, w=frameIndex
    glm::uvec4 flags{3u, 0u, 0u, 0u};                // x=renderMode, y=debugView, z=bitFlags, w=raysPerPixel
    glm::vec4 jitterParams{0.0f, 0.0f, 0.0f, 0.0f};  // xy=currJitterUV, zw=prevJitterUV (render-res UV shift)
};

// Bit flags packed into GpuFrameUniforms::flags.z
inline constexpr uint32_t kFrameFlagRTActive = 1u << 0;
inline constexpr uint32_t kFrameFlagSSGIEnabled = 1u << 1;
inline constexpr uint32_t kFrameFlagCacheEnabled = 1u << 2;
inline constexpr uint32_t kFrameFlagDenoiseEnabled = 1u << 3;
inline constexpr uint32_t kFrameFlagResetHistory = 1u << 4;
inline constexpr uint32_t kFrameFlagSceneDynamic = 1u << 5;
inline constexpr uint32_t kFrameFlagLightsChanged = 1u << 6;

static_assert(std::is_trivially_copyable_v<GpuFrameUniforms>);
static_assert(sizeof(GpuFrameUniforms) == 512);
static_assert(sizeof(GpuFrameUniforms) % 16 == 0);

} // namespace usd_vk
