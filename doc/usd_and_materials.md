# OpenUSD, MaterialX & OpenPBR Surface Pipeline

This document details the real OpenUSD `v26.11.1` scene ingestion pipeline, the official ASWF MaterialX `v1.39.6` Vulkan ShaderGen pipeline, the full 8-lobe OpenPBR Surface `v1.1.2` BSDF contract, the `UsdPreviewSurface` fallback translator, and the VMA-backed bindless `TextureManager`.

---

## 1. End-to-End Scene & Material Data Flow

```text
  .usd / .usda / .usdc / .usdz / .mtlx
                 │
                 ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │  src/usd/ (links OpenUSD v26.11.1: usd, usdGeom, usdShade, usdLux,  │
  │            usdSkel, usdMtlx, gf, vt, sdf, tf, arch)                 │
  │                                                                     │
  │   USDStage          ──► LoadAll/LoadNone, VariantSets, metrics      │
  │   MeshExtractor     ──► n-gon triangulation, 5 primvar modes,       │
  │                         normals/tangents, UsdGeomSubset SubMeshes   │
  │   MaterialExtractor ──► External .mtlx | Inline OpenPBR |           │
  │                         UsdPreviewSurface -> UsdMaterialData        │
  └─────────────────────────────────────────────────────────────────────┘
                 │  (clean boundary: ZERO <pxr/...> headers leak out!)
                 ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │  src/scene/ & src/animation/                                        │
  │                                                                     │
  │   Scene           ──► Prototypes (BLAS), Instances (TLAS+motion),   │
  │                       SceneLight (5 UsdLux), SceneCamera, SkelInfo, │
  │                       geometryRevision / transformRevision          │
  │   AnimationPlayer ──► Timecode <-> seconds, loop, speed, step       │
  └─────────────────────────────────────────────────────────────────────┘
                 │
                 ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │  src/material/ & src/render/                                        │
  │                                                                     │
  │   OpenPBRParams ──► packGpuOpenPBRMaterial() ──► GpuOpenPBRMaterial │
  │                     (exact 240 B std430/std140 POD for SSBO/BDA)    │
  │   MaterialXCompiler (MaterialX v1.39.6 VkShaderGenerator -> shaderc)│
  │   MaterialPipelineCache (FNV-1a 64-bit mem + disk SPIR-V cache)     │
  │   TextureManager (stb_image v2.34 + tinyexr v1.0.13 + VMA bindless) │
  │   src/shaders/openpbr_bsdf.glsl (shared 8-lobe GLSL 460 BSDF)       │
  └─────────────────────────────────────────────────────────────────────┘
```

---

## 2. OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`)

### 2.1 Stage Loading, Metrics, Payloads & Variants (`USDStage`)

[`src/usd/stage.hpp`](../src/usd/stage.hpp) wraps `pxr::UsdStageRefPtr` behind a pImpl boundary with clean `pxr::TfErrorMark` error handling:

- **Stage opening:** Supports `.usd`, `.usda`, `.usdc`, and `.usdz` with explicit `InitialLoadSet` (`loadPayloads = true` → `LoadAll`, `false` → `LoadNone`). Nonexistent or malformed files fail cleanly and return `false`.
- **Canonical spatial transform (`getStageRootTransform()`):** Reads `metersPerUnit` and `upAxis` (`"Y"` or `"Z"`) via `UsdGeomGetStageMetersPerUnit` and `UsdGeomGetStageUpAxis`. Automatically scales stage units into meters and applies a `-90°` X-axis rotation when `upAxis == "Z"`, normalizing every scene into right-handed **Y-up meters**.
- **Timing metadata:** Exposes `startTimeCode`, `endTimeCode`, `timeCodesPerSecond`, and `framesPerSecond`.
- **Dynamic composition controls:**
  - `loadPayloads()` / `unloadPayloads()` toggle payloads on a live stage.
  - `setVariantSelection(primPath, variantSet, variantName)`, `getVariantSelection()`, `getVariantSetNames()`, and `getVariantNames()` allow live switching of USD `VariantSet`s (e.g., `lodVariant` or `mtlxBindingMode`).

### 2.2 Geometry & Primvar Extraction (`Mesh` & `MeshExtractor`)

[`src/usd/mesh_extractor.hpp`](../src/usd/mesh_extractor.hpp) converts arbitrary `pxr::UsdGeomMesh` prims into indexed GPU-ready triangle meshes ([`src/usd/mesh.hpp`](../src/usd/mesh.hpp)):

- **Arbitrary n-gon triangulation:** Fan-triangulates triangles, quads, and arbitrary polygons while honoring `UsdGeomTokens->leftHanded` vs `rightHanded` face winding orientation.
- **All 5 USD primvar interpolation modes:** Correctly extracts normals, UVs (`st` / `UVMap` / `texCoords`), and display colors (`displayColor`) across `constant`, `uniform`, `varying`, `vertex`, and `faceVarying` (both indexed and non-indexed), performing exact vertex splitting and deduplication while preserving `originalPointIndices` so `UsdSkel` skinning maps cleanly back to source control points.
- **Derived surface frames:** Auto-computes smooth area-weighted vertex normals when unauthored, and computes Gram-Schmidt orthogonalized `glm::vec4` tangents (with bitangent handedness in `w`) for normal mapping and anisotropic OpenPBR specular/coat lobes.
- **Per-face material partitions (`UsdGeomSubset`):** Reads `familyName = "materialBind"` subsets and buckets triangle indices into contiguous `SubMesh` ranges (`indexOffset`, `indexCount`, `materialIndex`, `materialPath`).

### 2.3 Instancing, `UsdLux`, `UsdGeomCamera`, `UsdSkel` & Animation (`Scene` & `AnimationPlayer`)

[`src/scene/scene.hpp`](../src/scene/scene.hpp) exposes a completely `<pxr/...>`-free API to the renderer:

- **Prototype / Instance Split (Hardware RT BLAS/TLAS ready):**
  - `Scene::getPrototypes()` holds deduplicated unique local-space `Mesh` geometry (1 BLAS per `prototypeId`).
  - `Scene::getInstances()` holds the flat `SceneInstance` table (`prototypeId`, `meshIndex`, `materialIndex`, `transform`, `prevTransform` for screen-space motion vectors, `worldBounds`, `isEmissive`, `isSkinned`).
  - Supports **USD Native Scenegraph Instancing** (`instanceable = true`, sharing a single prototype across instances) and **`UsdGeomPointInstancer`** (evaluating `ComputeMaskAtTime` to honor `invisibleIds`, `protoIndices`, `positions`, `orientations`, and `scales`).
- **`UsdLux` Lights (`src/scene/light.hpp`):** Extracts all 5 core USD light schemas into canonical Y-up world space (honoring local `-Z` emission):
  - `DistantLight` (`angle` angular diameter)
  - `RectLight` (`width`, `height`, optional area `texture:file`)
  - `SphereLight` (`radius`)
  - `DiskLight` (`radius`)
  - `DomeLight` (equirectangular HDRI `texture:file`)
  - Physical radiance calculation: `effectiveIntensity = intensity * exp2(exposure)`, `effectiveRadiance = color * effectiveIntensity`.
- **`UsdGeomCamera` (`SceneCamera`):** Extracts world pose (`position`, `forward`, `up`, `right`), `focalLength`, `horizontalAperture`, `verticalAperture`, derived vertical/horizontal FOV, clip planes (`nearClip`, `farClip`), and orthographic flag.
- **Skeletal Animation (`UsdSkel`):** Evaluates `UsdSkelRoot`, `UsdSkelSkeleton`, and `UsdSkelAnimation` via `UsdSkelCache` / `UsdSkelSkinningQuery`. Skinning is always evaluated from cached rest-pose points, guaranteeing deterministic zero-drift timeline scrubbing.
- **Dirty Revision Counters:** Downstream GPU systems watch `Scene::getGeometryRevision()` (bumped on load, variant/payload change, or skeletal deformation — triggers vertex buffer / BLAS rebuild) and `Scene::getTransformRevision()` (bumped on rigid transform animation — triggers instance SSBO / TLAS update only).
- **`AnimationPlayer` (`src/animation/player.hpp`):** Timecode-aware controller supporting play/pause/stop, positive/negative playback speed, looping/clamping, single-frame stepping, normalized/seconds/timecode seeking, and exact `timeCode <-> seconds` conversions.

---

## 3. Material Extraction & Authoring Modes (`MaterialExtractor`)

[`src/usd/material_extractor.hpp`](../src/usd/material_extractor.hpp) uses cached `UsdShadeMaterialBindingAPI::ComputeBoundMaterial` queries to resolve material bindings on meshes and `UsdGeomSubset`s into [`UsdMaterialData`](../src/usd/usd_material_data.hpp) across all three USD authoring modes:

| Mode (`UsdMaterialSourceType`) | Trigger in USD Stage | Behavior |
| --- | --- | --- |
| **`MaterialXFile`** | External `.mtlx` via `SdfReference`, `UsdMtlx` layer, `sourceAsset`, or `mtlx:sourceDocument` | Records resolved `mtlxFilePath`, `mtlxMaterialName`, `mtlxConfigVersion`, `hasProceduralGraph`, and connected inputs for `MaterialXCompiler` compilation. |
| **`OpenPBR`** | Inline `ND_open_pbr_surface_surfaceshader` / `open_pbr_surface` shader (with optional inline `UsdShadeNodeGraph`) | Extracts all 8 OpenPBR `v1.1.2` lobes, flags procedural nodegraphs (`connectedInputs`), and resolves image texture inputs. |
| **`UsdPreviewSurface`** | Pixar `UsdPreviewSurface` shader + `UsdUVTexture` nodes | Translates parameters and texture bindings into physically calibrated OpenPBR `v1.1.2` equivalents. |
| **`Default`** | Unbound prim | Neutral dielectric fallback (`baseColor = (0.8, 0.8, 0.8)`, `specularRoughness = 0.3`, `specularIOR = 1.5`). |

---

## 4. ASWF MaterialX `v1.39.6` Vulkan ShaderGen Pipeline

[`src/material/materialx_compiler.hpp`](../src/material/materialx_compiler.hpp) embeds the official ASWF MaterialX `v1.39.6` shader generation libraries (`MaterialXCore`, `MaterialXFormat`, `MaterialXGenShader`, `MaterialXGenGlsl`):

1. **Standard Library Auto-Discovery (`initialize()`):** Searches in order:
   1. Explicit `stdlibSearchPath` argument
   2. `MATERIALX_SEARCH_PATH` environment variable
   3. Compile-time `MATERIALX_STDLIB_DIR` macro (set by `cmake/UsdConfig.cmake`)
   4. Repository walk for `OpenUSD/deps/materialx/1.39.6/libraries`
2. **Code Generation (`MaterialX::VkShaderGenerator` + `MaterialX::VkResourceBindingContext`):**
   - Compiles external `.mtlx` documents (`compileFromFile`), raw MaterialX XML strings (`compileFromXmlString`), programmatic `OpenPBRParams` (`compileFromOpenPBR`), or `UsdPreviewSurfaceParams` (`compileFromUsdPreviewSurface`) into Vulkan GLSL 450 vertex and fragment shaders.
   - Extracts full shader reflection metadata (`ShaderVertexInputInfo`, `ShaderUniformBlockInfo`, `ShaderSamplerBindingInfo`, `referencedTextures`, transparency flag) and optional constant `OpenPBRParams` (`extractOpenPBRParams`).
   - Also provides `compileSurfaceEvalGLSL()` for G-Buffer / ray-query evaluation helpers.
3. **In-Process SPIR-V Compilation (`shaderc`):**
   - Invokes `libshaderc_shared.so` directly in-process targeting **Vulkan 1.3 / SPIR-V 1.6** (no external subprocesses, no shell invocation).
   - Supports an optional `GlslCompileHook` override for custom compilation or testing.
4. **Two-Level SPIR-V & `vk::ShaderModule` Cache (`MaterialPipelineCache`):**
   - [`src/render/material_pipeline_cache.hpp`](../src/render/material_pipeline_cache.hpp) caches compiled SPIR-V and `vk::ShaderModule` pairs keyed by deterministic **64-bit FNV-1a content hashes**.
   - Supports an optional atomic on-disk cache (`<diskCacheDir>/<hash16>.vert.spv` and `<hash16>.frag.spv`) with hit/miss/compilation telemetry (`MaterialCacheStats`).

---

## 5. Full 8-Lobe OpenPBR Surface `v1.1.2` BSDF

### 5.1 Shared 240-Byte GPU Material Contract (`GpuOpenPBRMaterial`)

[`src/material/openpbr_material.hpp`](../src/material/openpbr_material.hpp) and [`src/shaders/openpbr_bsdf.glsl`](../src/shaders/openpbr_bsdf.glsl) share a byte-identical, compile-time `static_assert`-verified **240-byte** `std430`/`std140` POD struct (15× 16-byte aligned 4-component vectors):

| Byte Offset | Field | Components |
| ---: | --- | --- |
| `0` | `baseColorWeight` | `rgb = base_color`, `a = base_weight` |
| `16` | `baseRoughMetalSpecWeightIor` | `x = base_diffuse_roughness`, `y = base_metalness`, `z = specular_weight`, `w = specular_ior` |
| `32` | `specularColorRoughness` | `rgb = specular_color`, `a = specular_roughness` |
| `48` | `specularAnisoTransWeightDepth` | `x = specular_anisotropy`, `y = specular_rotation`, `z = transmission_weight`, `w = transmission_depth` |
| `64` | `transmissionColorOpacity` | `rgb = transmission_color`, `a = geometry_opacity` |
| `80` | `coatColorWeight` | `rgb = coat_color`, `a = coat_weight` |
| `96` | `coatRoughIorDarkAniso` | `x = coat_roughness`, `y = coat_ior`, `z = coat_darkening`, `w = coat_anisotropy` |
| `112` | `fuzzColorWeight` | `rgb = fuzz_color`, `a = fuzz_weight` |
| `128` | `fuzzRoughThinFilm` | `x = fuzz_roughness`, `y = thin_film_weight`, `z = thin_film_thickness` (**μm**), `w = thin_film_ior` |
| `144` | `emissionColorLuminance` | `rgb = emission_color`, `a = emission_luminance` (**nits / cd·m⁻²**) |
| `160` | `geometryParams` | `x = normal_scale`, `y = subsurface_weight`, `z = subsurface_radius`, `w = subsurface_scatter_anisotropy` |
| `176` | `subsurfaceColorPad` | `rgb = subsurface_color`, `a = reserved` |
| `192` | `texIndices0` | `ivec4(baseColor, metallic, roughness, normal)` (`-1` = unbound) |
| `208` | `texIndices1` | `ivec4(emission, coatRoughness, transmission, opacity)` (`-1` = unbound) |
| `224` | `flags` | `uvec4(bitFlags, sourceKind, shaderPipelineId, materialId)` |

Bit flags in `flags.x`: `bit 0 = thinWalled`, `bit 1 = procedural`, `bit 2 = emissive`, `bit 3 = transmissive`, `bit 4 = alphaCutout`.

### 5.2 Physical Lobe Models in `src/shaders/openpbr_bsdf.glsl`

| # | OpenPBR Lobe | Physical Model Implemented | Key Parameters |
| :-: | --- | --- | --- |
| **1** | **Base Diffuse** | Energy-preserving Oren-Nayar (EON) diffuse | `base_weight`, `base_color`, `base_diffuse_roughness` |
| **2** | **Specular / Metal** | Anisotropic GGX microfacet + Turquin multi-scattering energy compensation; dielectric Fresnel (`specular_ior`) + Hoffman-Schlick F82 conductor (`base_metalness`) | `specular_weight`, `specular_color`, `specular_roughness`, `specular_ior`, `specular_anisotropy`, `specular_rotation`, `base_metalness` |
| **3** | **Transmission** | Dielectric refraction supporting both `thin_walled` sheets and solid volumes with Beer-Lambert attenuation | `transmission_weight`, `transmission_color`, `transmission_depth`, `geometry_thin_walled` |
| **4** | **Subsurface** | Subsurface scattering parameter storage & diffuse-subsurface blending | `subsurface_weight`, `subsurface_color`, `subsurface_radius`, `subsurface_scatter_anisotropy` |
| **5** | **Coat** | Anisotropic dielectric GGX clearcoat with exact physical `coat_darkening` internal reflection darkening over substrate | `coat_weight`, `coat_color`, `coat_roughness`, `coat_ior`, `coat_darkening`, `coat_anisotropy` |
| **6** | **Fuzz / Sheen** | Zeltner LTC microfiber sheen layer on top of coat/base | `fuzz_weight`, `fuzz_color`, `fuzz_roughness` |
| **7** | **Thin-Film** | Belcour/Airy 2-order spectral interference iridescence modulating Fresnel reflectance | `thin_film_weight`, `thin_film_thickness` (μm, default `0.5`), `thin_film_ior` |
| **8** | **Emission** | Coat-modulated linear HDR emission | `emission_color`, `emission_luminance` (nits) |

GLSL entry points exposed by `#include "openpbr_bsdf.glsl"`:
- `evalOpenPBR(...)` → `OpenPBREvalResult` (per-lobe breakdown + combined BSDF & PDF)
- `evalOpenPBRSimple(...)` → combined BSDF `vec3`
- `evalOpenPBREmission(...)` → coat-attenuated linear HDR radiance `vec3`
- `sampleOpenPBR(...)` → importance-sampled `OpenPBRSample` across diffuse, specular, coat, fuzz, and transmission lobes

---

## 6. `UsdPreviewSurface` → OpenPBR Fallback Mapping

`usd_vk::translateUsdPreviewSurfaceToOpenPBR()` ([`src/material/openpbr_material.hpp`](../src/material/openpbr_material.hpp)) performs a physically calibrated translation whenever a USD scene binds `UsdPreviewSurface` without a MaterialX/OpenPBR shader:

| `UsdPreviewSurface` Input | OpenPBR `v1.1.2` Output | Mapping Rule |
| --- | --- | --- |
| `diffuseColor` | `baseColor`, `baseWeight = 1.0`, `baseDiffuseRoughness = 0.0` | Linear RGB direct copy (Lambertian diffuse). |
| `metallic` (`useSpecularWorkflow == false`) | `baseMetalness`, `specularWeight = 1.0`, `specularColor = (1,1,1)` | Direct metallic workflow correspondence. |
| `specularColor` (`useSpecularWorkflow == true`) | `specularIOR`, `specularColor`, `baseMetalness = 0.0` | Converts max reflectance $F_0$ to dielectric IOR via $n = (1 + \sqrt{F_0}) / (1 - \sqrt{F_0})$ and normalizes tint. |
| `roughness` | `specularRoughness` | Clamped `[0, 1]`. |
| `ior` | `specularIOR`, `coatIOR` | Clamped `>= 1.0`. |
| `clearcoat`, `clearcoatRoughness` | `coatWeight`, `coatRoughness`, `coatDarkening = 1.0` | Direct clearcoat layer mapping. |
| `emissiveColor` | `emissionColor`, `emissionLuminance` | Exact HDR decomposition: `luminance = max(r,g,b)`, `color = emissive / luminance` so `color * luminance == emissiveColor`. |
| `opacity` | `geometryOpacity` (or `transmissionWeight = 1 - opacity`) | Alpha/presence by default, or dielectric transmission when `mapTransparentToTransmission` is enabled. |
| `UsdUVTexture` channels | `baseColorTex`, `metallicTex`, `roughnessTex`, `normalTex`, `emissionTex`, `coatRoughnessTex`, `opacityTex` | Resolved filesystem texture paths preserved. |

---

## 7. Bindless `TextureManager` (`src/render/texture_manager.hpp`)

`usd_vk::TextureManager` manages VMA-allocated GPU images, views, and anisotropic samplers for both material textures and HDR environment domes:

- **Supported Formats:**
  - **LDR (PNG, JPG, TGA, BMP):** Decoded via `stb_image v2.34` (`src/material/image_io_impl.cpp`).
  - **Radiance HDR (`.hdr`):** Decoded via `stb_image v2.34` (`stbi_loadf`).
  - **OpenEXR (`.exr` fp16 / fp32):** Decoded via `tinyexr v1.0.13` (with `miniz.c` compiled at `-std=gnu17`).
- **Strict Color-Space Handling:**
  - Color/albedo/emissive LDR textures upload as **`vk::Format::eR8G8B8A8Srgb`** (hardware sRGB→linear decode on sample).
  - Linear data textures (normal, roughness, metallic, opacity) upload as **`vk::Format::eR8G8B8A8Unorm`**.
  - HDR/EXR maps upload as **`vk::Format::eR16G16B16A16Sfloat`** (or **`eR32G32B32A32Sfloat`** when `preferFloat32 = true`).
- **Mipmaps & Samplers:** Generates full mip chains via GPU `vkCmdBlitImage` after checking `vk::FormatFeatureFlagBits::eSampledImageFilterLinear`, falling back automatically to CPU float32 box downsampling if a device format lacks linear blit support. Supports equirectangular `loadEnvironmentHDR()` (`eRepeat` U, `eClampToEdge` V).
- **Default Reserved Bindless Slots:** Slots `0..3` are always populated upon `initialize()`:
  - `0`: 1×1 opaque white (`defaultWhite`)
  - `1`: 1×1 flat tangent-space normal `(0.5, 0.5, 1.0)` (`defaultNormal`)
  - `2`: 1×1 black (`defaultBlack`)
  - `3`: neutral linear HDR environment (`defaultEnvHDR`)
- **Path Deduplication & Descriptor Export:** Deduplicates repeated texture file loads and exposes `getDescriptorImageInfos(padToSlotCount)` (all `eShaderReadOnlyOptimal`, padded with `defaultWhite`) for bindless descriptor sets.

---

## 8. USD Authoring & `usdchecker --strict` Compliance

All committed `.usda` scenes in `data/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
./OpenUSD/install/26.11.1/bin/usdchecker --strict data/scenes/01_cornell_box_gi.usda
```

Key compliance rules enforced across our Tier-1 verification scenes (see [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md)):
- Explicit stage metadata: `metersPerUnit = 1.0`, `upAxis = "Y"`, valid `defaultPrim`.
- `UsdShadeMaterialBindingAPI` explicitly applied in `apiSchemas` on any prim with `rel material:binding`.
- `UsdGeomSubset` partitions use `uniform token familyName = "materialBind"` and non-overlapping face indices.
- `UsdSkel` hierarchies root under `def SkelRoot`, use slash-delimited `uniform token[] joints`, `quatf[] rotations`, and valid normalized `primvars:skel:jointWeights`.
- MaterialX `v1.39` graphs use `MaterialXConfigAPI` (`string config:mtlx:version = "1.39"`) and valid MaterialX `v1.39.6` nodedefs (e.g., `ND_open_pbr_surface_surfaceshader`, `ND_normalmap_float` without deprecated `space` input).
