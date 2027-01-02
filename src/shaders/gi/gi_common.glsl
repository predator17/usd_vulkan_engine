// ============================================================================
// Shared Lumen-Style Hybrid GI Definitions & Radiometric Utilities (GLSL 460)
// ============================================================================
#ifndef USD_VK_GI_COMMON_GLSL
#define USD_VK_GI_COMMON_GLSL

#include "openpbr_bsdf.glsl"

const int   MAX_BINDLESS_TEXTURES   = 8192;
const int   UDIM_SLOT_FLAG          = 0x40000000;
const int   UDIM_SLOT_INDEX_MASK    = 0x3FFFFFFF;
const int   UDIM_MAX_TILES          = 120;
const uint  SURFACE_CACHE_CAPACITY  = 262144u;
const uint  SURFACE_CACHE_MASK      = 262143u;
const uint  SURFACE_CACHE_TOMBSTONE = 0xFFFFFFFEu;
const float OPENPBR_NIT_TO_RADIANCE = 0.01; // 100 nits <-> 1.0 linear scene radiance (matches USD scenes)
const uint  GI_MAT_FLAG_USE_VERTEX_COLOR    = 1u << 5; // Multiply baseColor by primvars:displayColor ONLY when explicitly enabled
const uint  GI_MAT_FLAG_BACKLIT_TRANSLUCENT = 1u << 6; // Thin-walled diffuse backlit translucent panel (e.g. corrugated skylight)
const uint  GI_MAT_FLAG_FUZZ_TINT_ALBEDO    = 1u << 7; // Tint auto-synthesized fur/knit fuzz by sampled G-Buffer albedo

const uint  GI_MAT_CHAN_SHIFT_METALLIC      = 8u;
const uint  GI_MAT_CHAN_SHIFT_ROUGHNESS     = 10u;
const uint  GI_MAT_CHAN_SHIFT_OPACITY       = 12u;
const uint  GI_MAT_CHAN_SHIFT_COAT_ROUGH    = 14u;
const uint  GI_MAT_CHAN_SHIFT_TRANSMISSION  = 16u;

const uint  GI_MAT_FLAG_BASIS_CURVES        = (1u << 18); // Material used by OpenUSD BasisCurves / micro-fiber strands
const uint  GI_MAT_FLAG_OPAQUE_FABRIC       = (1u << 19); // OpaqueFabric knit/cloth: dispersionCoatRotFabric.z holds matte roughness floor
const uint  GI_MAT_CHAN_SHIFT_IOR           = 20u;
const uint  GPU_INST_FLAG_BASIS_CURVES      = (1u << 1);  // GpuInstanceData.meta.w bit 1: BasisCurves instance
const uint  GPU_INST_FLAG_NON_OPAQUE_MAT    = (1u << 2);  // GpuInstanceData.meta.w bit 2: >=1 non-opaque submesh material
const uint  GPU_INST_FLAG_GAUSSIAN_SPLAT    = (1u << 3);  // GpuInstanceData.meta.w bit 3: 2028 socket (UsdVolParticleField3DGaussianSplat)
const uint  CURVE_MATID_BIT                 = 0x00800000u; // Bit 23 in gEmissiveMatId.a / historyGeo.w (normal positive float, <= 8.3M mats)

float packMatIdCurve(uint matIdPlusOne, bool isCurve) {
    uint bits = (matIdPlusOne & 0x007FFFFFu) | (isCurve ? CURVE_MATID_BIT : 0u);
    return uintBitsToFloat(bits);
}

uint unpackMatIdRaw(float packed) {
    return floatBitsToUint(packed) & 0x007FFFFFu;
}

bool unpackIsCurvePixel(float packed) {
    return (floatBitsToUint(packed) & CURVE_MATID_BIT) != 0u;
}

const uint  GPU_LIGHT_FLAG_TWO_SIDED        = 1u << 0;
const uint  GPU_LIGHT_FLAG_TREAT_AS_POINT   = 1u << 1;
const uint  GPU_LIGHT_FLAG_TREAT_AS_LINE    = 1u << 2;

const uint FRAME_FLAG_RT_ACTIVE       = 1u << 0;
const uint FRAME_FLAG_SSGI_ENABLED    = 1u << 1;
const uint FRAME_FLAG_CACHE_ENABLED   = 1u << 2;
const uint FRAME_FLAG_DENOISE_ENABLED = 1u << 3;
const uint FRAME_FLAG_RESET_HISTORY   = 1u << 4;
const uint FRAME_FLAG_SCENE_DYNAMIC   = 1u << 5;
const uint FRAME_FLAG_LIGHTS_CHANGED  = 1u << 6;

const uint RENDER_MODE_SOLID       = 0u;
const uint RENDER_MODE_WIREFRAME   = 1u;
const uint RENDER_MODE_OPENPBR     = 2u;
const uint RENDER_MODE_LUMEN_GI    = 3u;
const uint RENDER_MODE_RAY_TRACER  = 4u;
const uint RENDER_MODE_PATH_TRACER = 5u;

const uint DEBUG_VIEW_FINAL              = 0u;
const uint DEBUG_VIEW_ALBEDO             = 1u;
const uint DEBUG_VIEW_NORMALS            = 2u;
const uint DEBUG_VIEW_ROUGHNESS_METALLIC = 3u;
const uint DEBUG_VIEW_DIRECT             = 4u;
const uint DEBUG_VIEW_INDIRECT_GI        = 5u;
const uint DEBUG_VIEW_REFLECTIONS        = 6u;
const uint DEBUG_VIEW_SURFACE_CACHE      = 7u;
const uint DEBUG_VIEW_MOTION_VECTORS     = 8u;

const uint LIGHT_TYPE_DISTANT  = 0u;
const uint LIGHT_TYPE_RECT     = 1u;
const uint LIGHT_TYPE_SPHERE   = 2u;
const uint LIGHT_TYPE_DISK     = 3u;
const uint LIGHT_TYPE_DOME     = 4u;
const uint LIGHT_TYPE_CYLINDER = 5u;

struct GpuVertex {
    vec4 posU;
    vec4 normalV;
    vec4 tangent;
    vec4 colorPad;
};

struct GpuInstanceData {
    mat4  model;
    mat4  prevModel;
    uvec4 meta;         // x=prototypeId, y=submeshOffset, z=submeshCount, w=flags
    uvec4 prevVertMeta; // xy=uint64 BDA of prev-frame vec4(localPos, halfWidth) slice (0 if static), z=mergedVertexOffset, w=vertexCount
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
    vec4 positionType;       // xyz=pos, w=type (0=Distant,1=Rect,2=Sphere,3=Disk,4=Dome,5=Cylinder)
    vec4 directionIntensity; // xyz=emitDir, w=physical effective intensity
    vec4 colorParam;         // rgb=color, w=angleRad(Distant) or radius(Sphere/Disk/Cylinder)
    vec4 tangentUWidth;      // xyz=tangentU, w=width(Rect) or length(Cylinder)
    vec4 tangentVHeight;     // xyz=tangentV, w=height(Rect)
    vec4 extra;              // x=normalize(0/1), y=env/rect TexSlot(-1), z=area, w=twoSided(0/1)
    vec4 domeRotRow0;        // xyz=domeWorldToLocal row 0, w=uintBitsToFloat(shadowExcludeMask)
    vec4 domeRotRow1;        // xyz=domeWorldToLocal row 1, w=uintBitsToFloat(lightFlags)
    vec4 domeRotRow2;        // xyz=domeWorldToLocal row 2, w=shapingConeCos
};

struct GpuUdimTableEntry {
    int tileSlots[120]; // UDIM 1001..1120 (tileV * 10 + tileU) -> bindless texture slot (-1 if absent)
    int fallbackSlot;   // First valid tile slot in this UDIM set (-1 if empty)
    int pad0;
    int pad1;
    int pad2;
};

struct GpuSurfaceCacheCell {
    uvec4 keyAndMeta;   // x=packedKey, y=lastFrameStamp, z=sampleCount, w=packedAlbedo
    vec4  worldPosMat;  // xyz=worldPos, w=uintBitsToFloat(materialIndex)
    vec4  normalRough;  // xyz=worldNormal, w=roughness
    vec4  emissivePad;  // rgb=linear scene emission radiance, a=0
};

struct GpuEnvCdfHeader {
    uint  width;
    uint  height;
    float totalWeight;
    int   domeLightIndex;
};

struct GpuEmissiveTri {
    vec4 v0Area;       // xyz = world v0, w = area
    vec4 v1Inst;       // xyz = world v1, w = uintBitsToFloat(gpuInstId)
    vec4 v2Sub;        // xyz = world v2, w = uintBitsToFloat(subMeshRefIndex)
    vec4 radiancePrim; // rgb = linear scene radiance, w = uintBitsToFloat(primId)
};

struct GpuAliasEntry {
    float prob;
    uint  alias;
    float pdfArea;
    float selectionProb;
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
    vec4  jitterParams;    // xy=currJitterUV, zw=prevJitterUV
};

float extractTexChannel(vec4 texSample, uint matFlags, uint shiftBits) {
    uint ch = (matFlags >> shiftBits) & 3u;
    if (ch == 1u) return texSample.g;
    if (ch == 2u) return texSample.b;
    if (ch == 3u) return texSample.a;
    return texSample.r;
}

// ============================================================================
// Sanitization, Octahedral Normals & PRNG
// ============================================================================

vec3 safeNormalize(vec3 v, vec3 fallback) {
    float len2 = dot(v, v);
    return (len2 > 1e-12) ? (v * inversesqrt(len2)) : fallback;
}

vec3 safeNormalize(vec3 v) {
    return safeNormalize(v, vec3(0.0, 1.0, 0.0));
}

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
    return safeNormalize(n, vec3(0.0, 1.0, 0.0));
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
    float cellSize = max(sceneCenterCell.w, 1e-4);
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
    vec3 n = safeNormalize(d, vec3(0.0, 1.0, 0.0));
    float u = atan(n.z, n.x) / OPENPBR_TWO_PI + 0.5;
    float v = acos(clamp(n.y, -1.0, 1.0)) / OPENPBR_PI;
    return vec2(u, v);
}

vec3 evalStudioDomeRadiance(vec3 dir, vec3 domeColor, float domeIntensity) {
    vec3 d = safeNormalize(dir, vec3(0.0, 1.0, 0.0));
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

// ============================================================================
// Bindless Texture Array & GPU Multi-UDIM Tile Sampling Helpers
// ============================================================================
#ifdef GI_HAS_BINDLESS_TEXTURES
layout(set = 0, binding = 5) uniform sampler2D bindlessTextures[];
layout(std430, set = 0, binding = 6) readonly buffer UdimTableBuffer {
    GpuUdimTableEntry udimSets[];
};

bool hasSceneTexture(int slotOrUdim) {
    return slotOrUdim >= 0;
}

int resolveSceneTextureSlot(int slotOrUdim, vec2 uv, out vec2 resolvedUV) {
    if (slotOrUdim < 0) {
        resolvedUV = uv;
        return -1;
    }
    if ((slotOrUdim & UDIM_SLOT_FLAG) == 0) {
        resolvedUV = uv;
        return (slotOrUdim < MAX_BINDLESS_TEXTURES) ? slotOrUdim : -1;
    }

    uint setIdx = uint(slotOrUdim & UDIM_SLOT_INDEX_MASK);
    if (setIdx >= uint(udimSets.length())) {
        resolvedUV = uv;
        return -1;
    }

    int uTile = int(floor(uv.x));
    int vTile = int(floor(uv.y));
    vec2 localUV = uv - vec2(float(uTile), float(vTile));

    int tileSlot = -1;
    if (uTile >= 0 && uTile < 10 && vTile >= 0 && vTile < 12) {
        tileSlot = udimSets[setIdx].tileSlots[vTile * 10 + uTile];
    }

    // Handle exact boundary UVs (e.g. u == 1.0 on right edge of tile 1001 when tile 1002 is absent)
    if (tileSlot < 0 && uTile > 0 && uTile <= 10 && localUV.x < 1e-4 && vTile >= 0 && vTile < 12) {
        int prevSlot = udimSets[setIdx].tileSlots[vTile * 10 + (uTile - 1)];
        if (prevSlot >= 0) {
            tileSlot = prevSlot;
            localUV.x = 1.0;
        }
    }
    if (tileSlot < 0 && vTile > 0 && localUV.y < 1e-4 && uTile >= 0 && uTile < 10 && vTile <= 12) {
        int prevSlot = udimSets[setIdx].tileSlots[(vTile - 1) * 10 + uTile];
        if (prevSlot >= 0) {
            tileSlot = prevSlot;
            localUV.y = 1.0;
        }
    }

    if (tileSlot < 0) {
        tileSlot = udimSets[setIdx].fallbackSlot;
        localUV = fract(uv);
    }

    resolvedUV = localUV;
    return (tileSlot >= 0 && tileSlot < MAX_BINDLESS_TEXTURES) ? tileSlot : -1;
}

bool trySampleSceneTexture(int slotOrUdim, vec2 uv, out vec4 outSample) {
    vec2 resolvedUV;
    int slot = resolveSceneTextureSlot(slotOrUdim, uv, resolvedUV);
    if (slot < 0) {
        outSample = vec4(1.0);
        return false;
    }
    outSample = textureLod(bindlessTextures[nonuniformEXT(slot)], resolvedUV, 0.0);
    return true;
}

bool trySampleSceneTextureGrad(int slotOrUdim, vec2 uv, vec2 ddx, vec2 ddy, out vec4 outSample) {
    vec2 resolvedUV;
    int slot = resolveSceneTextureSlot(slotOrUdim, uv, resolvedUV);
    if (slot < 0) {
        outSample = vec4(1.0);
        return false;
    }
    outSample = textureGrad(bindlessTextures[nonuniformEXT(slot)], resolvedUV, ddx, ddy);
    return true;
}

vec4 sampleSceneTexture(int slotOrUdim, vec2 uv) {
    vec4 s;
    trySampleSceneTexture(slotOrUdim, uv, s);
    return s;
}

vec4 sampleSceneTextureGrad(int slotOrUdim, vec2 uv, vec2 ddx, vec2 ddy) {
    vec4 s;
    trySampleSceneTextureGrad(slotOrUdim, uv, ddx, ddy, s);
    return s;
}
#endif // GI_HAS_BINDLESS_TEXTURES

// Gate auto-synthesized fur/knit velvet sheen to matte/rough texels strictly above the
// G-Buffer specular AA roughness cap (sqrt(0.18) ~= 0.424) so glossy curved silhouettes
// never leak grazing-rim auto-fuzz lift.
float evalAutoFuzzWeight(float baseWeight, float roughness) {
    return clamp(baseWeight, 0.0, 1.0) * smoothstep(0.45, 0.65, roughness);
}

// Smoothly demodulates matte dielectric direct lighting by baseColor before temporal/spatial denoising
// so fine painted/printed text (e.g. chalkboard, ceramic "SYD 0992/9") stays razor-sharp under
// zero-diffusion static temporal accumulation while glossy dielectrics & metals keep factor = 1.0 (zero halos).
vec3 computeDirectDemodFactor(vec3 baseColor, float roughness, float metalness, float transWeight, bool isCurve) {
    if (isCurve || transWeight > 0.15) {
        return vec3(1.0);
    }
    float matteMask = (1.0 - metalness) * smoothstep(0.35, 0.65, roughness);
    vec3 safeAlb = max(baseColor, vec3(0.08));
    return mix(vec3(1.0), safeAlb, matteMask);
}

#endif // USD_VK_GI_COMMON_GLSL
