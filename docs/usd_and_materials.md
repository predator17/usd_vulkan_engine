# OpenUSD, MaterialX & OpenPBR Surface Pipeline

This document details the OpenUSD `v26.11.1` scene ingestion pipeline, ASWF MaterialX `v1.39.6` Vulkan ShaderGen & live G-Buffer specialization, the 8-lobe OpenPBR Surface `v1.1.2` BSDF contract, the `UsdPreviewSurface` fallback translator, and the VMA-backed 8192-slot bindless `TextureManager`. All engine symbols reside strictly inside **`namespace usd_vk`**.

---

## 1. End-to-End Scene & Material Data Flow

```text
  .usd / .usda / .usdc / .usdz / .mtlx
                 │
                 ▼
  ┌──────────────────────────────────────────────────────────────────────┐
  │  src/usd/ (links OpenUSD v26.11.1: usd, usdGeom, usdVol, usdShade,   │
  │            usdLux, usdSkel, usdMtlx, gf, vt, sdf, tf, arch)          │
  │                                                                      │
  │   usd_vk::USDStage          ──► LoadAll/LoadNone, VariantSets, units │
  │   usd_vk::stage_internal.hpp──► Isolates <pxr/usd/usd/stage.h>       │
  │   usd_vk::MeshExtractor     ──► n-gon Mesh, BasisCurves (Ribbon &    │
  │                                 Bishop Tube), Points, SubMesh, UVs   │
  │   usd_vk::VolumeExtractor   ──► UsdVolVolume / OpenVDBAsset metadata │
  │                                 + procedural 3D FBM voxel grids      │
  │   usd_vk::MaterialExtractor ──► MaterialBindingCaches (purpose),     │
  │                                 <UDIM> anchoring, OpenPBR/MtlX/Prev  │
  └──────────────────────────────────────────────────────────────────────┘
                 │  (strict Hydra-clean boundary: ZERO <pxr/...> leaks!)
                 ▼
  ┌──────────────────────────────────────────────────────────────────────┐
  │  src/scene/ & src/animation/                                         │
  │                                                                      │
  │   usd_vk::Scene           ──► Zero-copy prototype MeshData,          │
  │                               Instances (shadowLink + motion),       │
  │                               SceneLight (6 UsdLux), SceneCamera     │
  │                               (exact fovY & roll), SceneVolume,      │
  │                               SkelInfo, GpuSkinnedMeshData,          │
  │                               Hierarchy/Variants, USDZ ArAsset       │
  │   usd_vk::AnimationPlayer ──► Unified timecode <-> seconds playback  │
  └──────────────────────────────────────────────────────────────────────┘
                 │
                 ▼
  ┌──────────────────────────────────────────────────────────────────────┐
  │  src/material/ & src/render/ (ZERO <MaterialX*> leaks into render!)  │
  │                                                                      │
  │   usd_vk::OpenPBRParams   ──► 240 B GpuOpenPBRMaterial std430/std140 │
  │   usd_vk::MaterialXCompiler ─► VkShaderGenerator + Live G-Buffer MRT │
  │                                specialization + bakeProceduralMaps() │
  │   usd_vk::MaterialPipelineCache ─► FNV-1a SPIR-V + G-Buffer cache    │
  │   usd_vk::TextureManager  ──► 8192 Bindless + Sampler Dedup, Tiled   │
  │                               EXR (rgb.R / ACEScg), DDS BC7/BC4/BC6H,│
  │                               GPU Multi-UDIM 1001..1120, Fair VRAM   │
  │   src/shaders/openpbr_bsdf.glsl (shared 8-lobe GLSL 460 BSDF)        │
  └──────────────────────────────────────────────────────────────────────┘
```

---

## 2. OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`)

### 2.1 Stage Loading, Metrics, Payloads & Variants (`usd_vk::USDStage`)

[`src/usd/stage.hpp`](../src/usd/stage.hpp) wraps `pxr::UsdStageRefPtr` behind a pImpl boundary with `<pxr/usd/usd/stage.h>` isolated in [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp) (`USDStageInternal::getRawStage`) and clean `pxr::TfErrorMark` error handling:

- **Stage opening:** Supports `.usd`, `.usda`, `.usdc`, and `.usdz` with explicit `InitialLoadSet` (`loadPayloads = true` → `LoadAll`, `false` → `LoadNone`).
- **Canonical spatial transform (`getStageRootTransform()`):** Reads `metersPerUnit` and `upAxis` (`"Y"` or `"Z"`), normalizing every stage into right-handed **Y-up meters** (applying a `-90°` X-axis rotation for Z-up stages).
- **Timing & dynamic composition:** Exposes `startTimeCode`, `endTimeCode`, `timeCodesPerSecond`, `framesPerSecond`, live `loadPayloads()` / `unloadPayloads()`, and runtime `VariantSet` selection surfaced via `Scene::getVariantSets()` (`SceneVariantSetInfo`).

### 2.2 Meshes, `UsdGeomBasisCurves` & `UsdGeomPoints` (`usd_vk::MeshExtractor`)

[`src/usd/mesh_extractor.hpp`](../src/usd/mesh_extractor.hpp) converts USD geometry prims into indexed GPU-ready triangle meshes ([`src/usd/mesh.hpp`](../src/usd/mesh.hpp)):

- **Arbitrary n-gon `UsdGeomMesh` triangulation & `holeIndices`:** Triangulates triangles, quads, and arbitrary polygons (including concave 2D ear-clipping and authored `holeIndices`), honors `leftHanded` vs `rightHanded` winding (complemented by `gl_FrontFacing` in `gbuffer.frag` for mirrored negative-scale instances), sanitizes NaN/Inf positions/normals, and removes orphaned split vertices.
- **All 5 USD primvar interpolation modes & UV primvar matching:** Handles `constant`, `uniform`, `varying`, `vertex`, and `faceVarying` (indexed and non-indexed) normals, UVs, and `displayColor` with exact vertex splitting while preserving `originalPointIndices` for `UsdSkel` skinning and constant-topology geocache updates. Queries the bound material's upstream `UsdPrimvarReader_float2` `varname` first (`primvars:st`, `perfuv`, `st0`, `UVMap`, plus `primvars:surfaceU`+`surfaceV` fallback synthesis).
- **Derived frames & `UsdGeomSubset`:** Computes area-weighted smooth normals when unauthored, Gram-Schmidt `vec4` tangents (handedness in `w`), and contiguous `SubMesh` buckets for `familyName = "materialBind"` `UsdGeomSubset`s.
- **`UsdGeomBasisCurves` (`CurveTessellationMode`):**
  - `estimateBasisCurvesStats()` performs a fast metadata-only pre-scan for global budget planning.
  - **`Tubular` (`extractBasisCurves`):** Tessellates linear and cubic (`bezier`, `bspline`, `catmullRom`) curves (`nonperiodic`/`periodic`/`pinned`) via Duff et al. (2017) parallel-transport Bishop frames into closed CCW tubes with end caps.
  - **`Ribbon` (`extractBasisCurvesRibbon`):** Emits lean flat/cross ribbon strips with strand striding + `width * sqrt(strandStride)` volume compensation, hard `maxVertices` budget enforcement, `Mesh::isBasisCurves() == true`, signed per-vertex `m_curveHalfWidths` (`±radius` packed in `GpuVertex::colorPad.a`), and locked `cross(faceNormal, tangent) == +sideAxis` handedness for GPU camera-facing ribbon billboarding (`gbuffer.vert`) and Kajiya-Kay cylindrical normals (`gbuffer.frag` & `gi_rt_helpers.glsl`).
  - **`Auto` (default, `--curves auto`):** Uses `Tubular` for small bundles (`<= 20,000` segments) and switches dense production fur/hair (`> 20,000` segments) to `Ribbon` against `maxCurveVerticesBudget` (default `3,000,000`).
- **`UsdGeomPoints` (`extractPoints`):** Converts point clouds into per-point 12-vertex / 20-triangle CCW icosahedron splats scaled by `width * 0.5f`.

### 2.3 `UsdVolVolume` & `UsdVolOpenVDBAsset` (`usd_vk::VolumeExtractor`)

[`src/usd/volume_extractor.hpp`](../src/usd/volume_extractor.hpp) and [`src/usd/volume_data.hpp`](../src/usd/volume_data.hpp) extract `UsdVolVolume` prims and their bound `field:density` / `field:emission` `UsdVolOpenVDBAsset` relationships:

- **What Is Extracted from OpenUSD:** Resolves authoring-layer-anchored `filePath` (evaluated at `timeCode`), `fieldName`, `fieldClass`, `fieldDataType`, local/world bounds (with singular `glm::inverse` guard), and authored scattering, absorption, anisotropy, emission, `vol:resolution` (clamped `[16, 64]`, default `32`), and `vol:plumeStyle` attributes.
- **OpenVDB Header Validation & Procedural Voxel Synthesis (Explicit Scope):** When a referenced `.vdb` file exists on disk, `VolumeExtractor::validateOpenVDBHeader()` validates the binary OpenVDB magic signature and reads the file format version into `VolumeFieldInfo::vdbHeaderValid`. **`usd_vulkan_engine` does NOT link `libopenvdb` and does NOT decode arbitrary sparse OpenVDB tree voxels.** Instead, `synthesizeProceduralVolume()` deterministically synthesizes dense 3D domain-warped FBM voxel grids (`densityGrid`, `emissionGrid`, `16³..64³`, default `32³`, X-major indexing) seeded from volume prim/field metadata and bounds, which `usd_vk::VolumetricPass` uploads as `R16_SFLOAT` 3D textures for real-time volumetric raymarching.

### 2.4 Purpose Filtering, Instancing, `UsdLux`, Geocaches, `UsdSkel` & USDZ (`usd_vk::Scene`)

[`src/scene/scene.hpp`](../src/scene/scene.hpp) exposes a 100% `<pxr/...>`-free API:

- **Purpose Filtering (`RenderPurposeMode`):** Filters regular meshes, scenegraph instances, and `PointInstancer` prototypes via `Render` (`default` + `render`, skipping `proxy`/`guide`; default `--purpose render`), `Proxy`, or `RenderAndProxy`.
- **Zero-Copy Prototype/Instance Split:** `Scene::getPrototypes()` stores deduplicated local-space `Mesh` geometry (1 BLAS per prototype); instanced `MeshData` holds a non-owning `const Mesh* prototype` pointer instead of deep-copying vertex/index arrays. Supports native scenegraph instancing (`instanceable = true`) and `UsdGeomPointInstancer` (`ComputeMaskAtTime`, `invisibleIds`).
- **All 6 `UsdLux` Light Schemas:** Extracts `DistantLight`, `RectLight`, `SphereLight`, `DiskLight`, `DomeLight` (with orthonormal `domeWorldToLocal` rotation), and two-sided radial `CylinderLight` (`2πrL` area), supporting `normalize=true` `mpu²` physical scaling, continuous `DistantLight` solid-angle integration, `enableColorTemperature`, `UsdLuxShapingAPI` cones, legacy pre-21.02 attributes, and per-light **`shadowLink:excludes`** packed into up to 8 equivalence-class bitmasks driving hardware TLAS cull masks.
- **Exact `UsdGeomCamera` `fovY` & Roll:** Computes $\text{fovY} = 2\arctan(\text{verticalAperture} / (2 \cdot \text{focalLength}))$ and preserves authored camera roll verbatim until interactive Maya tumble; supports lookup by index, name, or prim path (`findCameraByPathOrName`).
- **Parallel Dynamic Geocache & Fur Playback:** Time-sampled constant-topology meshes and animated `Ribbon` curves (`isDynamicGeometry = true`) update in parallel via `pxr::WorkParallelForN` (with a `~19 ns` early-out when timecode is unchanged), bumping `dynamicVertexRevision` without triggering structural BLAS/material rebuilds.
- **Skeletal Animation (`UsdSkel`):** Supports deterministic rest-pose CPU skinning (including `primvars:normals` and `Skeleton` prim transforms), ring-buffered GPU compute skinning (`GpuSkinnedMeshData`, `--gpu-skinning`), and `SkeletonInspectorData` for the UI inspector.
- **USDZ Embedded `ArAsset` Textures:** `Scene::findEmbeddedAsset()` extracts binary image payloads directly from `.usdz` archives via Pixar's `ArResolver`/`ArAsset` API for `TextureManager::loadTextureFromMemory()`.

---

## 3. Material Extraction, Purpose Fallback, `<UDIM>` & Glass Classification (`usd_vk::MaterialExtractor`)

[`src/usd/material_extractor.hpp`](../src/usd/material_extractor.hpp) resolves material bindings into [`UsdMaterialData`](../src/usd/usd_material_data.hpp):

- **Purpose-Aware `MaterialBindingCaches`:** Maintains three separate `UsdShadeMaterialBindingAPI::BindingsCache` instances (`full`, `preview`, `allPurpose`) plus a shared `CollectionQueryCache` to avoid `SdfPath` cache aliasing across purposes. `MaterialPurposeMode::Full` (default) resolves `full` → falls back to `preview` → falls back to `allPurpose`.
- **UV Primvar, `scale`/`bias`, Color-Space & Channel Metadata (`UsdTextureInfo`):** Traces `UsdUVTexture` → `UsdPrimvarReader_float2` (through `UsdTransform2d` and Material interface inputs), preserves per-slot `UsdTextureChannel` swizzles (`flags.x` bits `8..17`), respects explicit `"raw"`/`"linear"` color-space metadata on EXRs, and anchors bare-relative `<UDIM>` paths against the authoring layer (`attr.GetPropertyStack(timeCode)`).
- **Unified OpenPBR Nits Emission, `useSpecularWorkflow` & Representative IOR:** Normalizes `UsdPreviewSurface` and MaterialX `standard_surface` emissions to OpenPBR linear nits (`* 100.0f` at extraction), maps `useSpecularWorkflow` dielectric $F_0 \to \text{IOR}$ and conductor blends, and runs cached 2D UV-grid `sampleRepresentativeDielectricIor()` on bound `iorTexture` maps (with bounded 2048-entry cache eviction).
- **Glass vs. Backlit Skylight vs. Alpha-Cutout & `useVertexColor` Guard:**
  - `opacityThreshold > 0` sets `isAlphaCutout = true`.
  - `refineTranslucentClassificationFromTextures()` distinguishes **closed solid refractive glass** (`isDielectricGlass = true`, `geometryThinWalled = false` → 8-bounce Snell loop + unblurred À-Trous bypass) from **backlit translucent panels** (`isBacklitTranslucent = true`, `geometryThinWalled = true`, `kOpenPBRFlagBacklitTranslucent` → warm amber sun transmission + thin-walled scattering).
  - `useVertexColor` defaults to `false` on textured assets to prevent groom-debug `displayColor` bleed; auto-synthesized fur/knit sheen sets `kGiMatFlagFuzzTintAlbedo` (`1u << 7`).

| Mode (`UsdMaterialSourceType`) | Trigger in USD Stage | Behavior |
| --- | --- | --- |
| **`MaterialXFile`** | External `.mtlx` via `SdfReference`, `UsdMtlx`, `sourceAsset`, or `mtlx:sourceDocument` | Records resolved `.mtlx` path, material name, version, and connected inputs for `MaterialXCompiler`. |
| **`OpenPBR`** | Inline `ND_open_pbr_surface_surfaceshader` / `open_pbr_surface` | Extracts all 8 OpenPBR `v1.1.2` lobes, flags procedural nodegraphs, and resolves image inputs. |
| **`UsdPreviewSurface`** | Pixar `UsdPreviewSurface` + `UsdUVTexture` | Translates into physically calibrated OpenPBR `v1.1.2` parameters and texture bindings. |
| **`Default`** | Unbound prim | Neutral dielectric fallback (`baseColor = (0.8, 0.8, 0.8)`, `specularRoughness = 0.3`, `specularIOR = 1.5`). |

---

## 4. ASWF MaterialX `v1.39.6` Vulkan ShaderGen & Live G-Buffer Specialization

[`src/material/materialx_compiler.hpp`](../src/material/materialx_compiler.hpp) encapsulates MaterialX `v1.39.6` (`MaterialXCore`, `MaterialXFormat`, `MaterialXGenShader`, `MaterialXGenGlsl`) behind a pImpl boundary:

1. **Standard Library Auto-Discovery (`initialize()`):** Searches explicit path → `MATERIALX_SEARCH_PATH` → compile-time `MATERIALX_STDLIB_DIR` → `third_party/openusd/deps/materialx/1.39.6/libraries` (with legacy fallback).
2. **Standard Vulkan Shader Generation:** Compiles `.mtlx` files, XML strings, `OpenPBRParams`, or `UsdPreviewSurfaceParams` via `MaterialX::VkShaderGenerator` + `VkResourceBindingContext` → in-process `shaderc` (SPIR-V 1.6).
3. **Aligned Live MaterialX G-Buffer Specialization (`--mtlx-live-shaders`):** Subclasses `MaterialX::VkShaderGenerator` (`UsdVkGBufferShaderGenerator`) to emit live procedural `open_pbr_surface` / `standard_surface` GLSL 460 directly matching `LumenGIPipeline`'s Set 0 (`bindings 3..6`) and 5-MRT G-Buffer interface, compiled via in-process `shaderc` and cached in `MaterialPipelineCache::getOrCreateGBufferPipeline(...)`.
4. **Decoupled Procedural Baking Fallback (`bakeProceduralMaps`):** Evaluates procedural MaterialX NodeGraphs inside `usd_vk_material` into 256×256 `BakedProceduralMaps` so `src/render/` never includes any `<MaterialX*>` headers.
5. **Two-Level RAII Cache (`usd_vk::MaterialPipelineCache`):** Uses RAII `vk::ShaderModule` wrappers, deterministic 64-bit FNV-1a content hashes, PID+counter atomic temp files, portable `uint64_t` `VkRenderPass`/`VkPipelineLayout` keys, and `.meta` reflection sidecars.

---

## 5. Full 8-Lobe OpenPBR Surface `v1.1.2` BSDF

### 5.1 Shared 240-Byte GPU Material Contract (`GpuOpenPBRMaterial`)

[`src/material/openpbr_material.hpp`](../src/material/openpbr_material.hpp) and [`src/shaders/openpbr_bsdf.glsl`](../src/shaders/openpbr_bsdf.glsl) share a compile-time `static_assert`-verified **240-byte** `std430`/`std140` POD struct (15× 16-byte vectors):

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
| `176` | `subsurfaceColorPad` | `rgb = subsurface_color`, `a = opacityThreshold` (clamped `[0, 1]` when `isAlphaCutout \|\| opacityThreshold > 0`, else `0.0`) |
| `192` | `texIndices0` | `ivec4(baseColor, metallic, roughness, normal)` (`-1` = unbound; `0..8191` = direct bindless slot; bit 30 `0x40000000` = `GpuUdimTableEntry` index) |
| `208` | `texIndices1` | `ivec4(emission, coatRoughness, transmission, opacity)` (`-1` = unbound; direct slot or `0x40000000` UDIM table index) |
| `224` | `flags` | `uvec4(bitFlags, sourceKind, shaderPipelineId, materialId)` |

Bit flags in `flags.x`: `bit 0 = thinWalled`, `bit 1 = procedural`, `bit 2 = emissive`, `bit 3 = transmissive`, `bit 4 = alphaCutout`, `bit 5 = kGiMatFlagUseVertexColor`, `bit 6 = kOpenPBRFlagBacklitTranslucent`, `bit 7 = kGiMatFlagFuzzTintAlbedo`, `bits 8..17` = 2-bit per-slot `UsdUVTexture` channel swizzles (`0=R, 1=G, 2=B, 3=A` for metallic, roughness, opacity, coatRoughness, transmission), and `bit 18 = kGiMatFlagBasisCurves`.

### 5.2 Physical Lobe Models in `src/shaders/openpbr_bsdf.glsl`

| # | OpenPBR Lobe | Physical Model Implemented | Key Parameters |
| :-: | --- | --- | --- |
| **1** | **Base Diffuse** | Energy-preserving Oren-Nayar (EON) diffuse | `base_weight`, `base_color`, `base_diffuse_roughness` |
| **2** | **Specular / Metal** | Anisotropic GGX microfacet + Turquin multi-scattering compensation; dielectric Fresnel + Hoffman-Schlick F82 conductor | `specular_weight`, `specular_color`, `specular_roughness`, `specular_ior`, `specular_anisotropy`, `specular_rotation`, `base_metalness` |
| **3** | **Transmission** | Dielectric refraction (`thin_walled` sheets and solid volumes with `hitT`-wired Beer-Lambert attenuation) | `transmission_weight`, `transmission_color`, `transmission_depth`, `geometry_thin_walled` |
| **4** | **Subsurface** | Subsurface scattering parameter storage & diffuse-subsurface blending | `subsurface_weight`, `subsurface_color`, `subsurface_radius`, `subsurface_scatter_anisotropy` |
| **5** | **Coat** | Anisotropic dielectric GGX clearcoat with physical `coat_darkening` over substrate | `coat_weight`, `coat_color`, `coat_roughness`, `coat_ior`, `coat_darkening`, `coat_anisotropy` |
| **6** | **Fuzz / Sheen** | Zeltner LTC microfiber sheen layer on top of coat/base | `fuzz_weight`, `fuzz_color`, `fuzz_roughness` |
| **7** | **Thin-Film** | Belcour/Airy 2-order spectral interference iridescence | `thin_film_weight`, `thin_film_thickness` (μm, default `0.5`), `thin_film_ior` |
| **8** | **Emission** | Coat-modulated linear HDR emission | `emission_color`, `emission_luminance` (nits) |

GLSL entry points: `evalOpenPBR(...)`, `evalOpenPBRSimple(...)`, `evalOpenPBREmission(...)`, and `sampleOpenPBR(...)`.

---

## 6. `UsdPreviewSurface` → OpenPBR Fallback Mapping

`usd_vk::translateUsdPreviewSurfaceToOpenPBR()` ([`src/material/openpbr_material.hpp`](../src/material/openpbr_material.hpp)) maps `UsdPreviewSurface` bindings into calibrated OpenPBR `v1.1.2`:

| `UsdPreviewSurface` Input | OpenPBR `v1.1.2` Output | Mapping Rule |
| --- | --- | --- |
| `diffuseColor` | `baseColor`, `baseWeight = 1.0`, `baseDiffuseRoughness = 0.0` | Linear RGB direct copy. |
| `metallic` (`useSpecularWorkflow == false`) | `baseMetalness`, `specularWeight = 1.0`, `specularColor = (1,1,1)` | Direct metallic workflow mapping. |
| `specularColor` (`useSpecularWorkflow == true`) | `specularIOR`, `specularColor`, `baseMetalness` | Maps dielectric $F_0$ to IOR via $n = (1 + \sqrt{F_0}) / (1 - \sqrt{F_0})$, handles high-$F_0$ conductor blends, preserves `specularColorTexture`. |
| `roughness` | `specularRoughness` | Clamped `[0, 1]`. |
| `ior` | `specularIOR`, `coatIOR` | Clamped `>= 1.0`; representative 2D UV-grid sampling when `iorTexture` is bound. |
| `clearcoat`, `clearcoatRoughness` | `coatWeight`, `coatRoughness`, `coatDarkening = 1.0` | Direct clearcoat mapping. |
| `emissiveColor` | `emissionColor`, `emissionLuminance` | Unified OpenPBR nits scaling (`* 100.0f` at extraction), decomposed into normalized color + luminance. |
| `opacity`, `opacityThreshold` | `geometryOpacity` / `transmissionWeight` / `isBacklitTranslucent` / `opacityThreshold` | Binary `isAlphaCutout` when `opacityThreshold > 0`; closed solid refractive glass vs. `isBacklitTranslucent` refined via texture inspection. |
| `UsdUVTexture` channels | `baseColorTex`, `metallicTex`, `roughnessTex`, `normalTex`, `emissionTex`, `coatRoughnessTex`, `transmissionTex`, `transmissionColorTex`, `specularColorTex`, `iorTex`, `opacityTex` | Preserves filesystem & USDZ embedded paths, `scale`/`bias`, and per-slot channel swizzles. |

---

## 7. Bindless `usd_vk::TextureManager` (8192 Slots, BC7/BC4/BC6H, Tiled EXR + ACEScg, UDIM `1001..1120`)

[`src/render/texture_manager.hpp`](../src/render/texture_manager.hpp) manages VMA-allocated GPU images, views, and deduplicated samplers (`kMaxBindlessTextures = 8192`, clamped to device bindless limits):

- **Sampler Deduplication & Zero-Leak Slot Recycling:** `m_samplerCache` shares immutable samplers (~3 samplers for thousands of textures, staying well below hardware sampler limits); `evictUnreferenced()` / `resetToDefaults()` recycle freed bindless slots with zero leaked VMA allocations.
- **LDR, HDR & Tiled/Mipmapped OpenEXR (`stb_image v2.34`, `tinyexr v1.0.13`):** Uses `std::jthread` worker pools with RAII `tinyexr` deleters and deduplicated level decoding (`extractDecodedExrImageLevel`) supporting scanline, `64×64` tiled, pre-mipmapped, and multipart EXRs (`rgb.R` uploaded as `R16_SFLOAT` `{R,R,R,1}` for 4× VRAM savings, `rgb.R,G,B`, `R,G,B,A`, `Y`). Supports `--acescg-exr` (AP1 → Linear Rec.709 Bradford CAT strictly on color maps), normal-map `(0,0,0)` UV-gutter remapping, and USDZ in-memory decoding (`loadTextureFromMemory`).
- **Direct Hardware BC7 / BC4 / BC6H Streaming:** Parses **DDS DX10** (`BC7_UNORM`/`SRGB`, `BC6H_UF16`/`SF16`, `BC4_UNORM` `{R,R,R,1}`, BC1/BC3/BC5) and **KTX2** directly into GPU compressed formats with zero CPU decompression.
- **True GPU Multi-UDIM Table (`1001..1120`):** Resolves `<UDIM>` and numbered **`1001..1120`** tiles (10×12 UDIM grid, 120 slots per `GpuUdimTableEntry`), uploading tiles with `eClampToEdge` addressing and sampling in `gbuffer.frag` via uniform-control-flow `textureGrad`.
- **Fair Batch VRAM Budget & Reserved Slots:** Defaults to `clamp(35% VRAM, 256 MiB, 3.5 GiB)` (`--vram-budget-mb`, `--max-tex-dim`), pre-scanning EXR batches in parallel to compute a uniform fair downsampling cap. Reserved slots `0..3`: `0` = white, `1` = flat tangent normal `(0.5, 0.5, 1.0)`, `2` = black, `3` = neutral linear HDR environment.

---

## 8. USD Authoring & `usdchecker --strict` Compliance

All **10 committed `.usda` files** under `data/scenes/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
for f in data/scenes/*.usda data/scenes/lib/*.usda; do
  ./third_party/openusd/install/26.11.1/bin/usdchecker --strict "$f"
done
```

Key compliance rules enforced across our Tier-1 verification scenes (see [`docs/usd_test_datasets.md`](usd_test_datasets.md)):
- Explicit stage metadata: `metersPerUnit = 1.0`, `upAxis = "Y"`, valid `defaultPrim`.
- `UsdLuxDistantLight` prims author `bool inputs:normalize = true`, and `UsdGeomCamera` prims author explicit `verticalAperture` alongside `focalLength`.
- `UsdShadeMaterialBindingAPI` is explicitly listed in `apiSchemas` on any prim with `rel material:binding`.
- `UsdGeomSubset` partitions use `uniform token familyName = "materialBind"` with non-overlapping face indices.
- `UsdSkel` hierarchies root under `def SkelRoot` with slash-delimited `joints`, `quatf[] rotations`, and normalized `primvars:skel:jointWeights`.
- MaterialX `v1.39` graphs use `MaterialXConfigAPI` (`string config:mtlx:version = "1.39"`) and valid `v1.39.6` nodedefs.
