// ============================================================================
// Shared Lumen-Style Hybrid GI Definitions & Radiometric Utilities (GLSL 460)
// ============================================================================
#ifndef USD_VK_GI_COMMON_GLSL
#define USD_VK_GI_COMMON_GLSL

#include "openpbr_bsdf.glsl"

const uint  SURFACE_CACHE_CAPACITY  = 262144u;
const uint  SURFACE_CACHE_MASK      = 262143u;
const float OPENPBR_NIT_TO_RADIANCE = 0.01; // 100 nits <-> 1.0 linear scene radiance (matches USD scenes)

const uint FRAME_FLAG_RT_ACTIVE       = 1u << 0;
const uint FRAME_FLAG_SSGI_ENABLED    = 1u << 1;
const uint FRAME_FLAG_CACHE_ENABLED   = 1u << 2;
const uint FRAME_FLAG_DENOISE_ENABLED = 1u << 3;
const uint FRAME_FLAG_RESET_HISTORY   = 1u << 4;

const uint RENDER_MODE_SOLID     = 0u;
const uint RENDER_MODE_WIREFRAME = 1u;
const uint RENDER_MODE_OPENPBR   = 2u;
const uint RENDER_MODE_LUMEN_GI  = 3u;

const uint DEBUG_VIEW_FINAL              = 0u;
const uint DEBUG_VIEW_ALBEDO             = 1u;
const uint DEBUG_VIEW_NORMALS            = 2u;
const uint DEBUG_VIEW_ROUGHNESS_METALLIC = 3u;
const uint DEBUG_VIEW_DIRECT             = 4u;
const uint DEBUG_VIEW_INDIRECT_GI        = 5u;
const uint DEBUG_VIEW_REFLECTIONS        = 6u;
const uint DEBUG_VIEW_SURFACE_CACHE      = 7u;
const uint DEBUG_VIEW_MOTION_VECTORS     = 8u;

const uint LIGHT_TYPE_DISTANT = 0u;
const uint LIGHT_TYPE_RECT    = 1u;
const uint LIGHT_TYPE_SPHERE  = 2u;
const uint LIGHT_TYPE_DISK    = 3u;
const uint LIGHT_TYPE_DOME    = 4u;

struct GpuVertex {
    vec4 posU;
    vec4 normalV;
    vec4 tangent;
    vec4 colorPad;
};

struct GpuInstanceData {
    mat4  model;
    mat4  prevModel;
    uvec4 meta; // x=prototypeId, y=submeshOffset, z=submeshCount, w=flags
};

struct GpuSubMeshRef {
    uint64_t vertexBDA;
    uint64_t indexBDA;
    uint     indexOffset;
    uint     indexCount;
    uint     materialIndex;
    uint     flags;
};

struct GpuLight {
    vec4 positionType;       // xyz=pos, w=type (0..4)
    vec4 directionIntensity; // xyz=emitDir, w=effectiveIntensity
    vec4 colorParam;         // rgb=color, w=angleRad(Distant) or radius(Sphere/Disk)
    vec4 tangentUWidth;      // xyz=tangentU, w=width
    vec4 tangentVHeight;     // xyz=tangentV, w=height
    vec4 extra;              // x=normalize(0/1), y=envTexSlot(-1), z=area, w=pad
};

struct GpuSurfaceCacheCell {
    uvec4 keyAndMeta;   // x=packedKey, y=lastFrameStamp, z=sampleCount, w=packedAlbedo
    vec4  worldPosMat;  // xyz=worldPos, w=uintBitsToFloat(materialIndex)
    vec4  normalRough;  // xyz=worldNormal, w=roughness
    vec4  emissivePad;  // rgb=linear scene emission radiance, a=0
};

struct GpuFrameUniforms {
    mat4  view;
    mat4  proj;
    mat4  invView;
    mat4  invProj;
    mat4  viewProj;
    mat4  prevViewProj;
    vec4  cameraPosTime;
    vec4  viewportParams;  // w, h, 1/w, 1/h
    vec4  sceneCenterCell; // xyz=origin, w=cellSize
    vec4  giParams0;       // x=giIntensity, y=maxTraceDist, z=temporalAlpha, w=normalBias
    vec4  giParams1;       // x=exposure, y=bounceGain, z=nearPlane, w=farPlane
    uvec4 counts;          // x=lightCount, y=materialCount, z=instanceCount, w=frameIndex
    uvec4 flags;           // x=renderMode, y=debugView, z=bitFlags, w=raysPerPixel
};

// ============================================================================
// Sanitization, Octahedral Normals & PRNG
// ============================================================================

vec3 sanitizeColor(vec3 c) {
    bvec3 n = isnan(c);
    bvec3 inf = isinf(c);
    bvec3 bad = bvec3(n.x || inf.x, n.y || inf.y, n.z || inf.z);
    c = mix(c, vec3(0.0), bad);
    return max(c, vec3(0.0));
}

vec2 octEncodeNormal(vec3 n) {
    n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    if (n.z < 0.0) {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return n.xy;
}

vec3 octDecodeNormal(vec2 e) {
    vec3 n = vec3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0) {
        vec2 s = vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.xy = (1.0 - abs(n.yx)) * s;
    }
    return normalize(n);
}

uint pcgHash(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

uint initRng(uvec2 pixel, uint frameIndex, uint salt) {
    uint h = pixel.x * 1973u + pixel.y * 9277u + (frameIndex + 1u) * 26699u + salt * 31337u;
    return pcgHash(h);
}

float nextFloat(inout uint rng) {
    rng = pcgHash(rng);
    return float(rng & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

vec2 nextFloat2(inout uint rng) {
    return vec2(nextFloat(rng), nextFloat(rng));
}

vec3 sampleCosineHemisphere(vec2 xi, vec3 N) {
    float r   = sqrt(clamp(xi.x, 0.0, 1.0));
    float phi = OPENPBR_TWO_PI * xi.y;
    vec3 localDir = vec3(r * cos(phi), r * sin(phi), sqrt(max(0.0, 1.0 - xi.x)));
    vec3 T, B;
    openpbrBuildONB(N, T, B);
    return normalize(localDir.x * T + localDir.y * B + localDir.z * N);
}

// ============================================================================
// World-Space Surface Cache Spatial Hashing (Lossless 31-bit Key, 6-Face Card)
// ============================================================================

uint dominantFaceDir6(vec3 n) {
    vec3 a = abs(n);
    if (a.x >= a.y && a.x >= a.z) {
        return (n.x >= 0.0) ? 0u : 1u;
    } else if (a.y >= a.x && a.y >= a.z) {
        return (n.y >= 0.0) ? 2u : 3u;
    } else {
        return (n.z >= 0.0) ? 4u : 5u;
    }
}

// Returns 0u if outside representable 9-bit volume; otherwise bit31=1 | face6 | cz | cy | cx
uint packSurfaceCacheKey(vec3 worldPos, vec3 worldNormal, vec4 sceneCenterCell) {
    float cellSize = max(sceneCenterCell.w, 0.02);
    // Offset slightly along surface normal so thin-wall faces snap cleanly to their own side
    vec3 p = worldPos + worldNormal * (cellSize * 0.15) - sceneCenterCell.xyz;
    ivec3 c = ivec3(floor(p / cellSize)) + ivec3(256);
    if (any(lessThan(c, ivec3(0))) || any(greaterThanEqual(c, ivec3(512)))) {
        return 0u;
    }
    uint face6 = dominantFaceDir6(worldNormal);
    return 0x80000000u |
           (face6 << 27u) |
           (uint(c.z) << 18u) |
           (uint(c.y) << 9u) |
           uint(c.x);
}

uint surfaceCacheBucket(uint packedKey) {
    return pcgHash(packedKey ^ 0xA511E9B3u) & SURFACE_CACHE_MASK;
}

// ============================================================================
// Equirectangular UV & Studio/Dome Environment Evaluation
// ============================================================================

vec2 dirToEquirectUV(vec3 d) {
    vec3 n = normalize(d);
    float u = atan(n.z, n.x) / OPENPBR_TWO_PI + 0.5;
    float v = acos(clamp(n.y, -1.0, 1.0)) / OPENPBR_PI;
    return vec2(u, v);
}

vec3 evalStudioDomeRadiance(vec3 dir, vec3 domeColor, float domeIntensity) {
    vec3 d = normalize(dir);
    // Smooth studio sky/ground gradient with subtle overhead softbox key so smooth metals &
    // thin-film spheres display clear specular & Fresnel structure while preserving mean energy ~ 1.0
    float upMask = smoothstep(-0.35, 0.85, d.y);
    float grad   = mix(0.45, 1.25, upMask);
    vec3 softboxDir = normalize(vec3(0.45, 0.78, 0.42));
    float softbox   = pow(max(dot(d, softboxDir), 0.0), 12.0) * 0.9;
    vec3 rimDir     = normalize(vec3(-0.65, 0.45, -0.55));
    float rimBox    = pow(max(dot(d, rimDir), 0.0), 10.0) * 0.45;
    return domeColor * domeIntensity * (grad + softbox + rimBox);
}

// ============================================================================
// ACES & AgX Filmic Tonemappers (Linear HDR -> Linear [0,1] for SRGB Swapchain)
// ============================================================================

vec3 tonemapACES(vec3 x) {
    x = max(x, vec3(0.0));
    const float a = 2.51;
    const float b = 0.03;
    const float c = 2.43;
    const float d = 0.59;
    const float e = 0.14;
    return clamp((x * (a * x + b)) / (x * (c * x + d) + e), 0.0, 1.0);
}

vec3 agxDefaultContrastApprox(vec3 x) {
    vec3 x2 = x * x;
    vec3 x4 = x2 * x2;
    return + 15.5     * x4 * x2
           - 40.14    * x4 * x
           + 31.96    * x4
           - 6.868    * x2 * x
           + 0.4298   * x2
           + 0.1191   * x
           - 0.00232;
}

vec3 tonemapAgX(vec3 val) {
    val = max(val, vec3(1e-6));
    const mat3 agxMat = mat3(
        0.842479062253094,  0.0423282422610123, 0.0423756549057051,
        0.0784335999999992, 0.878468636469772,  0.0784336,
        0.0792237451477643, 0.0791661274605434, 0.879142973793104
    );
    const mat3 agxMatInv = mat3(
         1.19687900512017,   -0.0528968517574562, -0.0529716355144438,
        -0.0980208811401368,  1.15190312990417,   -0.0980434501171241,
        -0.0990297440797205, -0.0989611768448433,  1.15107367264116
    );
    const float minEv = -12.47393;
    const float maxEv = 4.026069;

    val = agxMat * val;
    val = clamp(log2(max(val, vec3(1e-10))), minEv, maxEv);
    val = (val - minEv) / (maxEv - minEv);
    val = agxDefaultContrastApprox(val);
    val = agxMatInv * val;
    // AgX curve outputs display-encoded ~gamma 2.2; convert back to linear for SRGB swapchain
    val = clamp(val, 0.0, 1.0);
    return pow(val, vec3(2.2));
}

#endif // USD_VK_GI_COMMON_GLSL
