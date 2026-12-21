# OpenUSD, MaterialX & OpenPBR Surface Pipeline

This document details the real OpenUSD `v26.11.1` scene ingestion pipeline (meshes, curves, points, volumes, `UsdSkel`, USDZ embedded assets), the official ASWF MaterialX `v1.39.6` Vulkan ShaderGen & live G-Buffer specialization pipeline, the full 8-lobe OpenPBR Surface `v1.1.2` BSDF contract, the `UsdPreviewSurface` fallback translator, and the VMA-backed bindless `TextureManager` (including BC7/BC6H, UDIM, and virtual mip residency caps). All engine symbols reside strictly inside **`namespace usd_vk`**.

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
  │   usd_vk::MeshExtractor     ──► n-gon Mesh, BasisCurves (Bishop),    │
  │                                 Points (icosahedron splats), SubMesh │
  │   usd_vk::VolumeExtractor   ──► UsdVolVolume / OpenVDBAsset grids    │
  │   usd_vk::MaterialExtractor ──► External .mtlx | Inline OpenPBR |    │
  │                                 UsdPreviewSurface -> UsdMaterialData │
  └──────────────────────────────────────────────────────────────────────┘
                 │  (verified boundary: ZERO <pxr/...> headers leak out!)
                 ▼
  ┌──────────────────────────────────────────────────────────────────────┐
  │  src/scene/ & src/animation/                                         │
  │                                                                      │
  │   usd_vk::Scene           ──► Prototypes (BLAS), Instances (TLAS +   │
  │                               motion), SceneLight (5 UsdLux),        │
  │                               SceneCamera, SceneVolume, SkelInfo,    │
  │                               GpuSkinnedMeshData, Hierarchy/Variants,│
  │                               USDZ ArAsset lookup, revisions         │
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
  │   usd_vk::TextureManager  ──► stb/tinyexr + USDZ memory + DDS/KTX2   │
  │                               BC7/BC6H + UDIM + VRAM mip cap         │
  │   src/shaders/openpbr_bsdf.glsl (shared 8-lobe GLSL 460 BSDF)        │
  └──────────────────────────────────────────────────────────────────────┘
```

---

## 2. OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`)

### 2.1 Stage Loading, Metrics, Payloads & Variants (`usd_vk::USDStage`)

[`src/usd/stage.hpp`](../src/usd/stage.hpp) wraps `pxr::UsdStageRefPtr` behind a pImpl boundary with clean `pxr::TfErrorMark` error handling:

- **Stage opening:** Supports `.usd`, `.usda`, `.usdc`, and `.usdz` with explicit `InitialLoadSet` (`loadPayloads = true` → `LoadAll`, `false` → `LoadNone`). Nonexistent or malformed files fail cleanly and return `false`.
- **Canonical spatial transform (`getStageRootTransform()`):** Reads `metersPerUnit` and `upAxis` (`"Y"` or `"Z"`) via `UsdGeomGetStageMetersPerUnit` and `UsdGeomGetStageUpAxis`. Automatically scales stage units into meters and applies a `-90°` X-axis rotation when `upAxis == "Z"`, normalizing every scene into right-handed **Y-up meters**.
- **Timing metadata:** Exposes `startTimeCode`, `endTimeCode`, `timeCodesPerSecond`, and `framesPerSecond`.
- **Dynamic composition controls:**
  - `loadPayloads()` / `unloadPayloads()` toggle payloads on a live stage.
  - `setVariantSelection(primPath, variantSet, variantName)`, `getVariantSelection()`, `getVariantSetNames()`, and `getVariantNames()` allow live switching of USD `VariantSet`s (e.g., `lodVariant` or `mtlxBindingMode`), exposed to UI/app cleanly via `Scene::getVariantSets()` (`SceneVariantSetInfo`, zero `<pxr/...>` required by callers).

### 2.2 Meshes, `UsdGeomBasisCurves` & `UsdGeomPoints` (`usd_vk::MeshExtractor`)

[`src/usd/mesh_extractor.hpp`](../src/usd/mesh_extractor.hpp) converts USD geometry prims into indexed GPU-ready triangle meshes ([`src/usd/mesh.hpp`](../src/usd/mesh.hpp)):

- **Arbitrary n-gon `UsdGeomMesh` triangulation:** Fan-triangulates triangles, quads, and arbitrary polygons while honoring `UsdGeomTokens->leftHanded` vs `rightHanded` face winding orientation (complemented by `gl_FrontFacing` normal orientation for negative-scale mirrored instances in `gbuffer.frag`).
- **All 5 USD primvar interpolation modes:** Extracts normals, UVs (`st` / `UVMap` / `texCoords`), and display colors (`displayColor`) across `constant`, `uniform`, `varying`, `vertex`, and `faceVarying` (indexed and non-indexed), performing exact vertex splitting/deduplication while preserving `originalPointIndices` for `UsdSkel` skinning.
- **Derived surface frames & `UsdGeomSubset`:** Auto-computes smooth area-weighted vertex normals when unauthored, computes Gram-Schmidt orthogonalized `glm::vec4` tangents (bitangent handedness in `w`), and buckets `familyName = "materialBind"` `UsdGeomSubset`s into contiguous `SubMesh` ranges.
- **`UsdGeomBasisCurves` (`MeshExtractor::extractBasisCurves`):** Tessellates linear and cubic (`bezier`, `bspline`, `catmullRom`) hair/fur/wire curves with `nonperiodic`, `periodic`, and `pinned` wraps (`curveVertexCounts`, `points`, `widths` / `primvars:widths` across all interpolation modes, `displayColor`, UVs, optional normals) using parallel-transport Bishop frames into closed CCW tubular meshes with end caps (`radialSegments >= 4`, default `6`) ready for native G-Buffer and RT BLAS/TLAS rendering.
- **`UsdGeomPoints` (`MeshExtractor::extractPoints`):** Converts point clouds (`points`, `widths`, `normals`, `displayColor`, `ids`) into per-point 12-vertex / 20-triangle CCW icosahedron splats scaled by `width * 0.5f`, preserving per-point colors and bound materials. Both curves and points work across direct prims, native scenegraph instances, and `UsdGeomPointInstancer` prototypes.

### 2.3 Volumes, Instancing, `UsdLux`, `UsdGeomCamera`, `UsdSkel`, USDZ & Outliner (`usd_vk::Scene`)

[`src/scene/scene.hpp`](../src/scene/scene.hpp) and [`src/scene/volume.hpp`](../src/scene/volume.hpp) expose a **100% `<pxr/...>`-free API** to the renderer, UI, and application:

- **`UsdVolVolume` & `UsdVolOpenVDBAsset` (`VolumeExtractor`, `SceneVolume`):**
  - [`src/usd/volume_extractor.hpp`](../src/usd/volume_extractor.hpp) extracts `field:density` and `field:emission` `UsdVolOpenVDBAsset` metadata (`filePath`, `fieldName`, `fieldClass`, `fieldDataType`, `vdbFileExists`, `vdbHeaderValid` via `validateOpenVDBHeader`), world/local bounds, scattering/absorption/anisotropy/emission parameters, and generates deterministic 3D voxel grids (`densityGrid`, `emissionGrid`, `32×32×32` X-major) consumed by `usd_vk::VolumetricPass`.
- **Prototype / Instance Split (Hardware RT BLAS/TLAS ready):**
  - `Scene::getPrototypes()` holds deduplicated unique local-space `Mesh` geometry (1 BLAS per `prototypeId`).
  - `Scene::getInstances()` holds the flat `SceneInstance` table (`prototypeId`, `meshIndex`, `materialIndex`, `transform`, `prevTransform`, `worldBounds`, `isEmissive`, `isSkinned`, `visible`).
  - Supports **USD Native Scenegraph Instancing** (`instanceable = true`) and **`UsdGeomPointInstancer`** (`ComputeMaskAtTime` honoring `invisibleIds`, `protoIndices`, `positions`, `orientations`, `scales`).
- **`UsdLux` Lights (`src/scene/light.hpp`):** Extracts all 5 core USD light schemas (`DistantLight`, `RectLight`, `SphereLight`, `DiskLight`, `DomeLight`) into canonical Y-up world space with `effectiveRadiance = color * intensity * exp2(exposure)`.
- **`UsdGeomCamera` (`SceneCamera`):** Extracts world pose, focal length, apertures, FOV, clip planes, and orthographic flag.
- **Skeletal Animation (`UsdSkel`) — CPU + GPU Compute Skinning & Inspector:**
  - Evaluates `UsdSkelRoot`, `UsdSkelSkeleton`, and `UsdSkelAnimation` via `UsdSkelCache` / `UsdSkelSkinningQuery` from cached rest-pose points (zero-drift timeline scrubbing), including **`primvars:normals` skinning** and **`Skeleton` prim transforms** (verified on `BrainStem.usdz` and `walk_cycle.usda`).
  - Exposes **`GpuSkinnedMeshData`** (`Scene::getGpuSkinnedMeshes()`, `setGpuSkinningEnabled(bool)`) with rest vertices, `jointIndices` (`uvec4`), `jointWeights` (`vec4`), `geomBindTransform`, and pre-multiplied `skinningMatrices` (`S_j * geomBindTransform`) for `usd_vk::GpuSkinner` + in-place BLAS refit (updating only `transformRevision` without bumping `geometryRevision`).
  - Exposes **`SkeletonInspectorData`** (`Scene::getSkeletonInspectors()`) with joint names, parent indices, and animated world transforms for the ImGui Skeleton Joint Inspector.
- **USDZ Embedded `ArAsset` Textures (`Scene::findEmbeddedAsset`):** Resolves and reads binary texture payloads packaged directly inside `.usdz` archives via Pixar's `ArResolver` / `ArAsset` API (e.g., `CesiumMan.usdz`), handing raw memory buffers straight to `TextureManager::loadTextureFromMemory()`.
- **Scene Outliner & VariantSets (`SceneHierarchyNode`, `SceneVariantSetInfo`):** Exposes `Scene::getHierarchy()`, `setPrimVisible(primPath, bool)` (cascading visibility onto `SceneInstance::visible`), `isPrimVisible()`, and `Scene::getVariantSets()`.
- **Dirty Revision Counters & `AnimationPlayer`:** Watches `getGeometryRevision()` (load, variant/payload change, CPU skinning) vs `getTransformRevision()` (rigid animation, GPU skinning matrices, visibility). `usd_vk::AnimationPlayer` (`src/animation/player.hpp`) is the single unified playback clock used by both `Application` and tests.

---

## 3. Material Extraction & Authoring Modes (`usd_vk::MaterialExtractor`)

[`src/usd/material_extractor.hpp`](../src/usd/material_extractor.hpp) uses cached `UsdShadeMaterialBindingAPI::ComputeBoundMaterial` queries to resolve material bindings on meshes, curves, points, and `UsdGeomSubset`s into [`UsdMaterialData`](../src/usd/usd_material_data.hpp):

| Mode (`UsdMaterialSourceType`) | Trigger in USD Stage | Behavior |
| --- | --- | --- |
| **`MaterialXFile`** | External `.mtlx` via `SdfReference`, `UsdMtlx` layer, `sourceAsset`, or `mtlx:sourceDocument` | Records resolved `mtlxFilePath`, `mtlxMaterialName`, `mtlxConfigVersion`, `hasProceduralGraph`, and connected inputs for `MaterialXCompiler`. |
| **`OpenPBR`** | Inline `ND_open_pbr_surface_surfaceshader` / `open_pbr_surface` shader (with optional inline `UsdShadeNodeGraph`) | Extracts all 8 OpenPBR `v1.1.2` lobes, flags procedural nodegraphs (`connectedInputs`), and resolves image texture inputs. |
| **`UsdPreviewSurface`** | Pixar `UsdPreviewSurface` shader + `UsdUVTexture` nodes | Translates parameters and texture bindings into physically calibrated OpenPBR `v1.1.2` equivalents. |
| **`Default`** | Unbound prim | Neutral dielectric fallback (`baseColor = (0.8, 0.8, 0.8)`, `specularRoughness = 0.3`, `specularIOR = 1.5`). |

---

## 4. ASWF MaterialX `v1.39.6` Vulkan ShaderGen & Live G-Buffer Specialization

[`src/material/materialx_compiler.hpp`](../src/material/materialx_compiler.hpp) embeds the official ASWF MaterialX `v1.39.6` shader generation libraries (`MaterialXCore`, `MaterialXFormat`, `MaterialXGenShader`, `MaterialXGenGlsl`) behind a strict pImpl boundary:

1. **Standard Library Auto-Discovery (`initialize()`):** Searches explicit path → `MATERIALX_SEARCH_PATH` → compile-time `MATERIALX_STDLIB_DIR` → `OpenUSD/deps/materialx/1.39.6/libraries`.
2. **Standard Vulkan Shader Generation (`MaterialX::VkShaderGenerator` + `VkResourceBindingContext`):**
   - Compiles external `.mtlx` documents (`compileFromFile`), XML strings (`compileFromXmlString`), `OpenPBRParams` (`compileFromOpenPBR`), or `UsdPreviewSurfaceParams` (`compileFromUsdPreviewSurface`) into Vulkan GLSL 450 + SPIR-V 1.6 via in-process `shaderc`.
3. **Live MaterialX G-Buffer MRT Specialization (`compileGBufferShader`, `compileGBufferFromXml`):**
   - Subclasses `MaterialX::VkShaderGenerator` (`UsdVkGBufferShaderGenerator`) to inject real procedural MaterialX nodegraph GLSL 460 evaluation directly into our exact 5-MRT G-Buffer fragment interface (`locations 0..4`, object-space position/normal attributes, matching `gbuffer.vert` `locations 0..8` and Set 0 `binding 0/1/5` with zero binding collisions) and compiles to SPIR-V 1.6 via in-process `shaderc`.
   - Cached as live `vk::Pipeline` objects by `usd_vk::MaterialPipelineCache::getOrCreateGBufferPipeline(...)` and activated via `--mtlx-live-shaders` or the UI toggle (verified live on all 4 procedural materials in Scene 03).
4. **Decoupled Procedural Baking Fallback (`bakeProceduralMaps`):**
   - Evaluates procedural MaterialX NodeGraph DAGs inside `usd_vk_material` into 256×256 `BakedProceduralMaps` (albedo, metalness, roughness, normal, fuzz weight) so `SceneGpuBridge` never includes any `<MaterialX*>` headers.
5. **Two-Level SPIR-V & Pipeline Cache (`usd_vk::MaterialPipelineCache`):**
   - [`src/render/material_pipeline_cache.hpp`](../src/render/material_pipeline_cache.hpp) caches compiled SPIR-V, `vk::ShaderModule` pairs, and specialized G-Buffer `vk::Pipeline` objects keyed by deterministic 64-bit FNV-1a content hashes, with optional atomic on-disk `.spv` caching.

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

GLSL entry points exposed by `#include "openpbr_bsdf.glsl"`: `evalOpenPBR(...)`, `evalOpenPBRSimple(...)`, `evalOpenPBREmission(...)`, and `sampleOpenPBR(...)`.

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
| `UsdUVTexture` channels | `baseColorTex`, `metallicTex`, `roughnessTex`, `normalTex`, `emissionTex`, `coatRoughnessTex`, `opacityTex` | Resolved filesystem & USDZ embedded asset texture paths preserved. |

---

## 7. Bindless `usd_vk::TextureManager` (BC7/BC6H, UDIM, USDZ & VRAM Cap)

[`src/render/texture_manager.hpp`](../src/render/texture_manager.hpp) manages VMA-allocated GPU images, views, and anisotropic samplers for material textures, compressed BCn streams, UDIM tile sets, and HDR environment domes:

- **Uncompressed & USDZ In-Memory Formats:**
  - **LDR (PNG, JPG, TGA, BMP):** Decoded via `stb_image v2.34` (`src/material/image_io_impl.cpp`).
  - **Radiance HDR (`.hdr`) & OpenEXR (`.exr` fp16/fp32):** Decoded via `stb_image` (`stbi_loadf`) and `tinyexr v1.0.13`.
  - **USDZ In-Memory Decoding (`loadTextureFromMemory`):** Decodes raw image bytes extracted via `Scene::findEmbeddedAsset()` with cache-key deduplication and `TextureCreateParams::flipVertically` (honoring `UsdUVTexture`'s bottom-left UV origin).
- **Direct Hardware BC7 / BC6H Compressed Streaming (0 CPU Decompression):**
  - `loadCompressedFromMemory()` and `loadCompressedFile()` (also auto-detected by `loadTexture()` / `loadTextureFromMemory()`) parse **DDS DX10** (`DXGI_FORMAT_BC7_UNORM`/`SRGB`, `BC6H_UF16`/`SF16`, plus BC1/3/4/5) and **KTX2** (`eBc7UnormBlock`, `eBc7SrgbBlock`, `eBc6HUfloatBlock`, `eBc6HSfloatBlock`, plus BC1/3/4/5).
  - Verifies hardware `eSampledImage` support via `getFormatProperties` and uploads all resident mip levels through 16-byte-aligned VMA staging buffers directly into compressed GPU formats.
- **UDIM Tile Resolver:**
  - `TextureManager::resolveUdimTiles(pathPattern)` discovers `<UDIM>` and numbered `1001..1099` tiles into sorted maps, and `loadUdimTextureSet()` binds all discovered tiles into a `UdimTextureSet` (`pattern`, `tileSlots`, `baseSlot`).
- **VRAM Budget & Virtual Mip Residency Cap:**
  - `setVramBudgetBytes()` (default 4 GiB), `setMaxTextureDimension()`, and `getResidencyStats()` (`TextureResidencyStats`: `vramUsageBytes`, `vramBudgetBytes`, `residentTextureCount`, `droppedMipLevels`) automatically drop top mip levels (`GpuTexture::firstResidentMip`, `originalWidth/Height`, `vramBytes`, `isCompressed`) on both compressed and uncompressed uploads so 4K/UDIM production scenes stay safely inside 10 GB VRAM.
- **Strict Color-Space Handling & Default Reserved Slots:**
  - Color/albedo/emissive LDR → `eR8G8B8A8Srgb` (or `eBc7SrgbBlock`); data maps → `eR8G8B8A8Unorm` (or `eBc7UnormBlock`); HDR/EXR → `eR16G16B16A16Sfloat` / `eR32G32B32A32Sfloat` (or `eBc6HUfloatBlock`).
  - GPU `vkCmdBlitImage` mipmaps with automatic CPU float32 box-filter fallback; equirectangular `loadEnvironmentHDR()` (`eRepeat` U, `eClampToEdge` V).
  - Reserved default slots `0..3`: `0` = opaque white, `1` = flat tangent normal `(0.5, 0.5, 1.0)`, `2` = black, `3` = neutral linear HDR environment.

---

## 8. USD Authoring & `usdchecker --strict` Compliance

All **10 committed `.usda` files** under `data/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
./OpenUSD/install/26.11.1/bin/usdchecker --strict data/scenes/06_curves_points_volumes.usda
```

Key compliance rules enforced across our Tier-1 verification scenes (see [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md)):
- Explicit stage metadata: `metersPerUnit = 1.0`, `upAxis = "Y"`, valid `defaultPrim`.
- `UsdShadeMaterialBindingAPI` explicitly applied in `apiSchemas` on any prim with `rel material:binding`.
- `UsdGeomSubset` partitions use `uniform token familyName = "materialBind"` and non-overlapping face indices.
- `UsdSkel` hierarchies root under `def SkelRoot`, use slash-delimited `uniform token[] joints`, `quatf[] rotations`, and valid normalized `primvars:skel:jointWeights`.
- `UsdGeomBasisCurves`, `UsdGeomPoints`, and `UsdVolVolume` / `UsdVolOpenVDBAsset` fields use canonical typed schemas (`field:density`, `field:emission`).
- MaterialX `v1.39` graphs use `MaterialXConfigAPI` (`string config:mtlx:version = "1.39"`) and valid MaterialX `v1.39.6` nodedefs (`ND_open_pbr_surface_surfaceshader`, `ND_normalmap_float` without deprecated `space` input).
