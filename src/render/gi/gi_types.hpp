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
    Solid     = 0,
    Wireframe = 1,
    OpenPBR   = 2,
    LumenGI   = 3,
    HybridGI  = LumenGI // Alias for compatibility
};

enum class DebugView : uint8_t {
    Final             = 0,
    Albedo            = 1,
    Normals           = 2,
    RoughnessMetallic = 3,
    DirectLighting    = 4,
    IndirectGI        = 5,
    Reflections       = 6,
    SurfaceCache      = 7,
    MotionVectors     = 8
};

enum class TonemapMode : uint8_t {
    ACES = 0,
    AgX  = 1,
    None = 2
};

// ============================================================================
// Configurable Lumen GI Pipeline Settings & Frame Telemetry
// ============================================================================

struct LumenGISettings {
    RenderMode  renderMode         = RenderMode::LumenGI;
    DebugView   debugView          = DebugView::Final;
    TonemapMode tonemapMode        = TonemapMode::ACES;
    bool        forceDisableRT     = false;
    bool        enableSSGI         = true;
    bool        enableSurfaceCache = true;
    bool        enableDenoise      = true;
    float       exposure           = 1.0f;
    float       giIntensity        = 1.0f;
    uint32_t    giBounceCount      = 2u;
    uint32_t    raysPerPixel       = 4u;
    float       maxTraceDistance   = 60.0f;
    float       temporalBlendAlpha = 0.05f;
    float       normalBias         = 0.004f;
};

struct LumenGIStats {
    uint32_t prototypeCount          = 0;
    uint32_t instanceCount           = 0;
    uint32_t materialCount           = 0;
    uint32_t proceduralMaterialCount = 0;
    uint32_t textureCount            = 0;
    uint32_t lightCount              = 0;
    uint32_t blasCount               = 0;
    uint32_t frameIndex              = 0;
    bool     rtActive                = false;
    float    surfaceCacheCellSize    = 0.075f;
};

// ============================================================================
// Shared Constants (MUST match src/shaders/gi/gi_common.glsl)
// ============================================================================

inline constexpr uint32_t kMaxBindlessTextures  = 256u;
inline constexpr uint32_t kSurfaceCacheCapacity = 262144u; // 256K spatial hash entries
inline constexpr uint32_t kSurfaceCacheMask     = kSurfaceCacheCapacity - 1u;

// ============================================================================
// GPU Geometry, Instance, Light, Surface Cache & Frame Uniform Structs
// (Exact std430 / std140 layout matching src/shaders/gi/gi_common.glsl)
// ============================================================================

struct alignas(16) GpuVertex {
    glm::vec4 posU{0.0f, 0.0f, 0.0f, 0.0f};      // xyz = local position, w = texCoord.x
    glm::vec4 normalV{0.0f, 1.0f, 0.0f, 0.0f};   // xyz = local normal,   w = texCoord.y
    glm::vec4 tangent{1.0f, 0.0f, 0.0f, 1.0f};   // xyz = local tangent,  w = handedness
    glm::vec4 colorPad{1.0f, 1.0f, 1.0f, 1.0f};  // rgb = vertex color,   a = 1.0
};

static_assert(std::is_trivially_copyable_v<GpuVertex>);
static_assert(sizeof(GpuVertex) == 64);
static_assert(offsetof(GpuVertex, posU)     == 0);
static_assert(offsetof(GpuVertex, normalV)  == 16);
static_assert(offsetof(GpuVertex, tangent)  == 32);
static_assert(offsetof(GpuVertex, colorPad) == 48);

struct alignas(16) GpuInstanceData {
    glm::mat4  model{1.0f};
    glm::mat4  prevModel{1.0f};
    glm::uvec4 meta{0u, 0u, 0u, 0u}; // x = prototypeId, y = submeshOffset, z = submeshCount, w = flags
};

static_assert(std::is_trivially_copyable_v<GpuInstanceData>);
static_assert(sizeof(GpuInstanceData) == 144);
static_assert(offsetof(GpuInstanceData, model)     == 0);
static_assert(offsetof(GpuInstanceData, prevModel) == 64);
static_assert(offsetof(GpuInstanceData, meta)      == 128);

struct alignas(16) GpuSubMeshRef {
    uint64_t vertexBDA     = 0;
    uint64_t indexBDA      = 0;
    uint32_t indexOffset   = 0;
    uint32_t indexCount    = 0;
    uint32_t materialIndex = 0;
    uint32_t flags         = 0;
};

static_assert(std::is_trivially_copyable_v<GpuSubMeshRef>);
static_assert(sizeof(GpuSubMeshRef) == 32);
static_assert(offsetof(GpuSubMeshRef, vertexBDA)     == 0);
static_assert(offsetof(GpuSubMeshRef, indexBDA)      == 8);
static_assert(offsetof(GpuSubMeshRef, indexOffset)   == 16);
static_assert(offsetof(GpuSubMeshRef, indexCount)    == 20);
static_assert(offsetof(GpuSubMeshRef, materialIndex) == 24);
static_assert(offsetof(GpuSubMeshRef, flags)         == 28);

struct alignas(16) GpuLight {
    glm::vec4 positionType{0.0f, 0.0f, 0.0f, 0.0f};        // xyz = pos,       w = type (0..4)
    glm::vec4 directionIntensity{0.0f, 0.0f, -1.0f, 1.0f}; // xyz = emit dir,  w = effectiveIntensity
    glm::vec4 colorParam{1.0f, 1.0f, 1.0f, 0.53f};         // rgb = color,     w = angleRad (Distant) or radius (Sphere/Disk)
    glm::vec4 tangentUWidth{1.0f, 0.0f, 0.0f, 1.0f};       // xyz = tangentU,  w = width (Rect)
    glm::vec4 tangentVHeight{0.0f, 1.0f, 0.0f, 1.0f};      // xyz = tangentV,  w = height (Rect)
    glm::vec4 extra{0.0f, -1.0f, 1.0f, 0.0f};              // x = normalize(0/1), y = envTexSlot(-1), z = area, w = pad
};

static_assert(std::is_trivially_copyable_v<GpuLight>);
static_assert(sizeof(GpuLight) == 96);
static_assert(offsetof(GpuLight, positionType)       == 0);
static_assert(offsetof(GpuLight, directionIntensity) == 16);
static_assert(offsetof(GpuLight, colorParam)         == 32);
static_assert(offsetof(GpuLight, tangentUWidth)      == 48);
static_assert(offsetof(GpuLight, tangentVHeight)     == 64);
static_assert(offsetof(GpuLight, extra)              == 80);

struct alignas(16) GpuSurfaceCacheCell {
    glm::uvec4 keyAndMeta{0u, 0u, 0u, 0u}; // x = packedKey, y = lastFrameStamp, z = sampleCount, w = packedAlbedoUnorm4x8
    glm::vec4  worldPosMat{0.0f};          // xyz = worldPos, w = uintBitsToFloat(materialIndex)
    glm::vec4  normalRough{0.0f};          // xyz = worldNormal, w = roughness
    glm::vec4  emissivePad{0.0f};          // rgb = linear scene emission radiance, a = 0
};

static_assert(std::is_trivially_copyable_v<GpuSurfaceCacheCell>);
static_assert(sizeof(GpuSurfaceCacheCell) == 64);

struct alignas(16) GpuFrameUniforms {
    glm::mat4  view{1.0f};
    glm::mat4  proj{1.0f};
    glm::mat4  invView{1.0f};
    glm::mat4  invProj{1.0f};
    glm::mat4  viewProj{1.0f};
    glm::mat4  prevViewProj{1.0f};
    glm::vec4  cameraPosTime{0.0f, 0.0f, 5.0f, 0.0f};        // xyz = camPos, w = timeSec
    glm::vec4  viewportParams{1280.0f, 720.0f, 1.0f / 1280.0f, 1.0f / 720.0f}; // w, h, 1/w, 1/h
    glm::vec4  sceneCenterCell{0.0f, 0.0f, 0.0f, 0.075f};    // xyz = cache origin, w = cellSize
    glm::vec4  giParams0{1.0f, 60.0f, 0.08f, 0.004f};        // x=giIntensity, y=maxTraceDist, z=temporalAlpha, w=normalBias
    glm::vec4  giParams1{1.0f, 2.0f, 0.05f, 500.0f};         // x=exposure, y=bounceGain, z=nearPlane, w=farPlane
    glm::uvec4 counts{0u, 0u, 0u, 0u};                       // x=lightCount, y=materialCount, z=instanceCount, w=frameIndex
    glm::uvec4 flags{3u, 0u, 0u, 0u};                        // x=renderMode, y=debugView, z=bitFlags, w=raysPerPixel
};

// Bit flags packed into GpuFrameUniforms::flags.z
inline constexpr uint32_t kFrameFlagRTActive       = 1u << 0;
inline constexpr uint32_t kFrameFlagSSGIEnabled    = 1u << 1;
inline constexpr uint32_t kFrameFlagCacheEnabled   = 1u << 2;
inline constexpr uint32_t kFrameFlagDenoiseEnabled = 1u << 3;
inline constexpr uint32_t kFrameFlagResetHistory   = 1u << 4;

static_assert(std::is_trivially_copyable_v<GpuFrameUniforms>);
static_assert(sizeof(GpuFrameUniforms) == 496);
static_assert(sizeof(GpuFrameUniforms) % 16 == 0);

} // namespace usd_vk
