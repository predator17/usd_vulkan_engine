# OpenUSD, MaterialX & OpenPBR Surface Pipeline

This document details the real OpenUSD `v26.11.1` scene ingestion pipeline (purpose filtering, meshes, Ribbon & Tubular curves, points, volumes, parallel geocache/fur playback, `UsdSkel`, USDZ embedded assets), the official ASWF MaterialX `v1.39.6` Vulkan ShaderGen & live G-Buffer specialization pipeline, the full 8-lobe OpenPBR Surface `v1.1.2` BSDF contract, the `UsdPreviewSurface` fallback translator (with dielectric glass vs. alpha-cutout classification), and the VMA-backed 8192-slot bindless `TextureManager` (including BC7/BC4/BC6H DDS DX10, tiled/mipmapped OpenEXR + ACEScg, true GPU multi-UDIM `1001..1120`, sampler deduplication, and fair batch VRAM caps). All engine symbols reside strictly inside **`namespace usd_vk`**.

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
  │   usd_vk::MeshExtractor     ──► n-gon Mesh, BasisCurves (Ribbon &    │
  │                                 Bishop Tube), Points, SubMesh, UVs   │
  │   usd_vk::VolumeExtractor   ──► UsdVolVolume / OpenVDBAsset grids    │
  │   usd_vk::MaterialExtractor ──► MaterialBindingCaches (purpose),     │
  │                                 <UDIM> anchoring, OpenPBR/MtlX/Prev  │
  └──────────────────────────────────────────────────────────────────────┘
                 │  (verified boundary: ZERO <pxr/...> headers leak out!)
                 ▼
  ┌──────────────────────────────────────────────────────────────────────┐
  │  src/scene/ & src/animation/                                         │
  │                                                                      │
  │   usd_vk::Scene           ──► Prototypes (BLAS), Instances (TLAS +   │
  │                               shadowLink + motion), SceneLight       │
  │                               (6 UsdLux: 5 + twoSided CylinderLight),│
  │                               SceneCamera (exact fovY & roll),       │
  │                               SceneVolume, SkelInfo,                 │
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
  │   usd_vk::TextureManager  ──► 8192 Bindless + Sampler Dedup, Tiled   │
  │                               EXR (rgb.R / ACEScg), DDS BC7/BC4/BC6H,│
  │                               GPU Multi-UDIM 1001..1120, Fair VRAM   │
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

- **Arbitrary n-gon `UsdGeomMesh` triangulation & `holeIndices`:** Triangulates triangles, quads, and arbitrary polygons (including concave 2D ear-clipping triangulation and skipping authored `holeIndices`) while honoring `UsdGeomTokens->leftHanded` vs `rightHanded` face winding orientation (complemented by `gl_FrontFacing` normal orientation for negative-scale mirrored instances in `gbuffer.frag`), with NaN/Inf position/normal sanitization and orphaned split-vertex cleanup.
- **All 5 USD primvar interpolation modes & UV Primvar Matching:** Extracts normals, UVs, and display colors (`displayColor`) across `constant` (including scalar constants), `uniform`, `varying`, `vertex`, and `faceVarying` (indexed and non-indexed), performing exact vertex splitting/deduplication while preserving `originalPointIndices` for `UsdSkel` skinning and constant-topology geocache updates. Queries the bound material's upstream `UsdPrimvarReader_float2` `varname` first (supporting `primvars:st`, `perfuv`, `st0`, `UVMap`, plus runtime `primvars:surfaceU`+`surfaceV` synthesis fallback on curves/meshes lacking `st`).
- **Derived surface frames & `UsdGeomSubset`:** Auto-computes smooth area-weighted vertex normals when unauthored, computes Gram-Schmidt orthogonalized `glm::vec4` tangents (bitangent handedness in `w`), and buckets `familyName = "materialBind"` `UsdGeomSubset`s into contiguous `SubMesh` ranges.
- **`UsdGeomBasisCurves` — Tubular & Production Ribbon Tessellation (`CurveTessellationMode`):**
  - `MeshExtractor::estimateBasisCurvesStats()` performs a fast metadata-only pre-scan across curves without reading control points so `Scene` can plan global budgets ahead of extraction.
  - **`CurveTessellationMode::Tubular` (`extractBasisCurves`):** Tessellates linear and cubic (`bezier`, `bspline`, `catmullRom`) curves with `nonperiodic`, `periodic`, and `pinned` wraps using continuous branchless Duff et al. (2017) parallel-transport Bishop frames into closed CCW tubular meshes with end caps (`radialSegments >= 4`, default `6`) and tags `Mesh::isBasisCurves() == true` (`m_curveHalfWidths` empty → `0.0`).
  - **`CurveTessellationMode::Ribbon` (`extractBasisCurvesRibbon`):** Ultra-lean flat ribbon strips (2 tris/step) or cross-ribbons (4 tris/step) with analytic along-strand tangents, hoisted per-strand frame buffers, strand striding (`strandStride >= 1`) with automatic `width * sqrt(strandStride)` volume compensation, and a hard `maxVertices` safety cap. Tags `Mesh::isBasisCurves() == true`, stores signed per-vertex `m_curveHalfWidths` (`-radius` left / `+radius` right, packed into `GpuVertex::colorPad.a`), and emits un-tilted `faceNormal = normalize(cross(tangent, sideAxis))` with CCW front-face winding locking `cross(faceNormal, tangent) == +sideAxis` — enabling exact local centerline recovery for GPU camera-facing ribbon billboarding (`gbuffer.vert`) and Kajiya-Kay cylindrical normals (`gbuffer.frag` & `gi_rt_helpers.glsl`) while preserving 3D expanded ribbons for RT BLAS traversal.
  - **`CurveTessellationMode::Auto` (default, `--curves auto`):** Uses closed tubes for small curve bundles (`<= 20,000` segments) and automatically switches dense production fur/hair (`> 20,000` segments) to `Ribbon` with stride computed against `SceneLoadOptions::maxCurveVerticesBudget` (default `3,000,000`, `--max-curve-verts`).
- **`UsdGeomPoints` (`MeshExtractor::extractPoints`):** Converts point clouds (`points`, `widths`, `normals`, `displayColor`, `ids`) into per-point 12-vertex / 20-triangle CCW icosahedron splats scaled by `width * 0.5f`, preserving per-point colors and bound materials. Both curves and points work across direct prims, native scenegraph instances, and `UsdGeomPointInstancer` prototypes.

### 2.3 Purpose Filtering, Volumes, Instancing, `UsdLux`, Dynamic Geocaches, `UsdSkel` & USDZ (`usd_vk::Scene`)

[`src/scene/scene.hpp`](../src/scene/scene.hpp) and [`src/scene/volume.hpp`](../src/scene/volume.hpp) expose a **100% `<pxr/...>`-free API** to the renderer, UI, and application via `Scene::load(path, SceneLoadOptions)` / `Scene::loadFromFile(path, opts)`:

- **`UsdGeomImageable` Purpose Filtering (`RenderPurposeMode`):** Filters regular meshes, native scenegraph instances, AND `UsdGeomPointInstancer` prototypes via `Render` (`default` + `render`, skipping `proxy`/`guide` to eliminate studio proxy duplication and Z-fighting; default `--purpose render`), `Proxy` (`default` + `proxy`), or `RenderAndProxy` (`default` + `render` + `proxy`).
- **`UsdVolVolume` & `UsdVolOpenVDBAsset` (`VolumeExtractor`, `SceneVolume`):**
  - [`src/usd/volume_extractor.hpp`](../src/usd/volume_extractor.hpp) extracts `field:density` and `field:emission` `UsdVolOpenVDBAsset` metadata (`filePath` anchored against authoring layer + evaluated at `timeCode`, `fieldName`, `fieldClass`, `fieldDataType`, `vdbFileExists`, `vdbHeaderValid` via `validateOpenVDBHeader`), world/local bounds (with singular `glm::inverse` guard), scattering/absorption/anisotropy/emission parameters (with emission decoupled from density), and generates deterministic 3D voxel grids (`densityGrid`, `emissionGrid`, `32×32×32` X-major) consumed by `usd_vk::VolumetricPass`.
- **Prototype / Instance Split (Hardware RT BLAS/TLAS ready):**
  - `Scene::getPrototypes()` holds deduplicated unique local-space `Mesh` geometry (1 BLAS per `prototypeId`).
  - `Scene::getInstances()` holds the flat `SceneInstance` table (`prototypeId`, `meshIndex`, `materialIndex`, `transform`, `prevTransform`, `worldBounds`, `shadowExcludeGroupMask`, `isEmissive`, `isSkinned`, `isDynamicGeometry`, `isBasisCurves`, `visible`).
  - Supports **USD Native Scenegraph Instancing** (`instanceable = true`) and **`UsdGeomPointInstancer`** (`ComputeMaskAtTime` honoring `invisibleIds`, `protoIndices`, `positions`, `orientations`, `scales`, `resetsStack`, child xforms, and per-frame animated updates).
- **All 6 `UsdLux` Light Schemas & Physical Radiometry (`src/scene/light.hpp`, `src/scene/scene.cpp`):**
  - Extracts `DistantLight`, `RectLight`, `SphereLight`, `DiskLight` (XY scale), `DomeLight`, and **`UsdLuxCylinderLight`** (`isCylinder = true`, true radial surface area `2πrL`, YZ scale, `height = 2r`, `SceneLight::twoSided = true`) into canonical Y-up meter world space (`metersPerUnit` scaling applied cleanly, including `0.01` cm studio stages), supporting modern `inputs:` and legacy pre-21.02 attributes, `enableColorTemperature` blackbody tinting, `UsdLuxShapingAPI` cones, and `diffuseScale`/`specularScale`/`treatAsPoint`/`treatAsLine`/`visibleInPrimaryRay`.
  - **Physical `normalize=true` `mpu²` Scaling & Continuous `DistantLight` Solid Angle:** Computes `normalizeAreaScale = mpu²` and exposes `getPhysicalEffectiveIntensity()` / `getPhysicalEffectiveRadiance()` so `normalize=true` lights preserve exact physical illuminance across centimeter/meter stages. `DistantLight` integrates continuously over its authored solid angle (`angleRad`), matching OpenUSD `UsdLuxDistantLight` radiometry.
  - **`DomeLight` World Rotation:** Computes orthonormal `domeWorldToLocal` handling `poleAxis` (`"scene"` / `"Y"` / `"Z"`) and Z-up stage rotation so rotated HDRIs align accurately with world lighting.
  - **Per-Light `UsdLux` `shadowLink:excludes`:** Evaluates `UsdLuxLightAPI::GetShadowLinkCollectionAPI()` (`collection:shadowLink:excludes`/`includes`/`includeRoot` via `ComputeMembershipQuery()`) into up to **8 equivalence-class bitmasks** (`shadowExcludeGroupMask` on `SceneInstance`/`MeshData`, `shadowExcludeMask` on `SceneLight`, `Scene::getShadowExcludeGroupCount()`), driving 8-bit hardware TLAS cull masks in `AccelStructureManager` (verified live on ALab's 143 excluded louver/skydome instances across 6 lights).
- **Exact `UsdGeomCamera` `verticalAperture → fovY` & Roll Contract (`SceneCamera`):** Extracts world pose (including animated time-sampled cameras across non-zero start frames like `1004..1057`), focal length, horizontal/vertical apertures, **exact vertical FOV** $\text{fovY} = 2\arctan(\text{verticalAperture} / (2 \cdot \text{focalLength}))$ (never `max(fovY, fovX)`), **authored USD camera roll** (preserved verbatim on camera select/`Home` until interactive Maya `Tumble`), `metersPerUnit`-scaled clip planes, and orthographic flag, with lookup via `Scene::findCameraByPathOrName()`.
- **Parallel Dynamic Geocache & Fur Playback + Paused No-Op Guard:**
  - Time-sampled non-skinned `UsdGeomMesh` geocaches with constant topology and animated `UsdGeomBasisCurves` are tagged `isDynamicGeometry = true` at load time.
  - During animation stepping (`Scene::setTimeCode()` / `updateAnimationAtTimeCode()`, returning `bool`), an exact `std::abs(timeCode - m_currentTimeCode) <= 1e-6` guard short-circuits unchanged paused frames in **~19 ns** (zero revision bumps).
  - When time changes, `pxr::WorkParallelForN` updates dynamic `UsdGeomMesh` vertices/normals in-place via `originalPointIndices` (`O(V)`, bypassing full `MeshExtractor::extract`) and re-tessellates animated `Ribbon` curves in parallel (preserving `isBasisCurves`, `m_curveHalfWidths`, and width-delta dirty checks) — bumping `getDynamicVertexRevision()` + `getTransformRevision()` **without** bumping structural `getGeometryRevision()`, enabling `SceneGpuBridge` to stream only dirty vertex slices, update the compact `m_prevDynamicPosBuffer` BDA for exact per-vertex motion vectors (with a pause catch-up guard zeroing `prevVertMeta.xy -> 0` on static frames), and `UPDATE_KHR`-refit BLASes.
- **Skeletal Animation (`UsdSkel`) — CPU + GPU Compute Skinning & Inspector:**
  - Evaluates `UsdSkelRoot`, `UsdSkelSkeleton`, and `UsdSkelAnimation` via `UsdSkelCache` / `UsdSkelSkinningQuery` from cached rest-pose points (zero-drift timeline scrubbing), including **`primvars:normals` skinning** and **`Skeleton` prim transforms** (verified on `BrainStem.usdz` and `walk_cycle.usda`).
  - Exposes **`GpuSkinnedMeshData`** (`Scene::getGpuSkinnedMeshes()`, `setGpuSkinningEnabled(bool)`) with rest vertices, `jointIndices` (`uvec4`), `jointWeights` (`vec4`), `geomBindTransform`, and pre-multiplied `skinningMatrices` (`S_j * geomBindTransform`) for `usd_vk::GpuSkinner` + in-place BLAS refit (updating only `transformRevision` without bumping `geometryRevision`).
  - Exposes **`SkeletonInspectorData`** (`Scene::getSkeletonInspectors()`) with joint names, parent indices, and animated world transforms for the ImGui Skeleton Joint Inspector.
- **USDZ Embedded `ArAsset` Textures (`Scene::findEmbeddedAsset`):** Resolves and reads binary texture payloads packaged directly inside `.usdz` archives via Pixar's `ArResolver` / `ArAsset` API (e.g., `CesiumMan.usdz`), handing raw memory buffers straight to `TextureManager::loadTextureFromMemory()`.
- **Scene Outliner & VariantSets (`SceneHierarchyNode`, `SceneVariantSetInfo`):** Exposes `Scene::getHierarchy()`, `setPrimVisible(primPath, bool)` (cascading visibility onto `SceneInstance::visible`), `isPrimVisible()`, and `Scene::getVariantSets()`.
- **Dirty Revision Counters & `AnimationPlayer`:** Watches `getGeometryRevision()` (structural load, variant/payload change, CPU skinning, topology-changing caches), `getDynamicVertexRevision()` (in-place geocache/fur vertex updates), and `getTransformRevision()` (rigid animation, GPU skinning matrices, visibility). `usd_vk::AnimationPlayer` (`src/animation/player.hpp`) is the single unified playback clock used by both `Application` and tests.

---

## 3. Material Extraction, Purpose Fallback, `<UDIM>` Anchoring & Glass Classification (`usd_vk::MaterialExtractor`)

[`src/usd/material_extractor.hpp`](../src/usd/material_extractor.hpp) resolves material bindings on meshes, curves, points, and `UsdGeomSubset`s into pure-C++/GLM [`UsdMaterialData`](../src/usd/usd_material_data.hpp):

- **Purpose-Aware Resolution & `MaterialBindingCaches`:** Because OpenUSD's `UsdShadeMaterialBindingAPI::BindingsCache` keys only on `SdfPath` (not `materialPurpose`), `MaterialBindingCaches` maintains **three separate caches** (`fullBindingsCache`, `previewBindingsCache`, `allPurposeBindingsCache`) plus a shared `CollectionQueryCache`. `MaterialPurposeMode::Full` (default, `--mat-purpose full`) resolves `full` → falls back to `preview` when absent or RenderMan-only → falls back to `allPurpose`.
- **Upstream UV Primvar, `scale`/`bias`, Color-Space & Channel Metadata (`UsdTextureInfo`):** Traces `UsdUVTexture` → `inputs:st` → `UsdPrimvarReader_float2` (including `UsdTransform2d` passthrough and Material interface inputs) to record `uvPrimvarName`, `inputs:scale` / `inputs:bias` (applied in shader for color/scalar maps, never on normal maps), per-slot `UsdTextureChannel` (`RGB`/`R`/`G`/`B`/`A`/`RGBA`, packed into `GpuOpenPBRMaterial::flags.x` bits `8..17`), `sourceColorSpace` (`Auto`/`Raw`/`SRGB`/`LinearHDR`/`ACEScg` — EXRs explicitly marked `"raw"`/`"linear"` are no longer flagged as `isAcesCgCandidate`), `isUdim`, `isExr`, plus full `iorTexture`, `specularColorTexture`, and `transmissionColorTexture` bindings.
- **Sublayer & Bare-Relative `<UDIM>` Layer Anchoring:** Preserves the `<UDIM>` token verbatim while anchoring relative asset paths against the authoring layer via `attr.GetPropertyStack(timeCode)` → `layer->ComputeAbsolutePath()` (plus bare-relative fallback against `layer->GetRealPath()` parent directory when paths omit `./`, e.g., `@textures/stoat_outfit01/...<UDIM>.dds@`) and `inputs:file.connect` to Material interface inputs; `detectExternalMtlxReference()` also resolves bare-relative `.mtlx` references and `HasPayloads()`.
- **Unified OpenPBR Nits Emission, `useSpecularWorkflow` & Representative IOR Sampling:**
  - Normalizes all `UsdPreviewSurface` and MaterialX `standard_surface` emissions to OpenPBR linear nits (`* 100.0f` at extraction); `isEmissive()` requires `emissionLuminance > 0`.
  - Properly evaluates `UsdPreviewSurface` `useSpecularWorkflow` (`readBoolInput`, `(0,0,0)` default) mapping dielectric $F_0 \to \text{IOR}$ and high-$F_0$ metallic/conductor blends + `specularColorTexture`.
  - Runs cached 2D UV-grid `sampleRepresentativeDielectricIor()` (`src/material/material.cpp`) on bound `iorTexture` maps so textured dielectric surfaces (e.g., ALab workbench `1.35`, chemistry beakers `1.49`, foam hand `1.41`) inherit accurate physical Fresnel reflectance.
- **Closed Solid Refractive Glass vs. Backlit Translucent Skylights vs. Alpha-Cutout & `useVertexColor` Guard:**
  - `opacityThreshold > 0` (or OpenPBR `geometry_opacity < 1` with `transmission_weight == 0`) sets `isAlphaCutout = true` (binary foliage/cutout masking).
  - `refineTranslucentClassificationFromTextures()` (paired with zero-dep 2D UV-grid BC4 DDS inspection in `material_extractor.cpp`) classifies partially transparent dielectric materials into two physically distinct paths:
    1. **Closed Solid Refractive Glass (`isDielectricGlass = true`, `geometryThinWalled = false`):** Used for glassware, flasks, beakers, goggles, TV/oscilloscope screens, and window panes — routed into the 8-bounce Snell refractive glass loop (`lumen_gather.comp`) with unblurred À-Trous bypass.
    2. **Backlit Translucent Skylights (`isBacklitTranslucent = true`, `geometryThinWalled = true`, `kOpenPBRFlagBacklitTranslucent = 1u << 6`):** Used for translucent corrugated/frosted panels (verified on re-tailored ALab: of 57 opacity-textured entities, **only `structure_roof`** classifies as backlit translucent while all 56 glassware/prop entities remain closed solid refractive glass) — enabling controlled warm amber sun transmittance and `-geoN` thin-walled backlit scattering.
  - `UsdMaterialData::useVertexColor` defaults to `false` and is enabled only for `Default` fallback materials, explicit `UsdPrimvarReader("displayColor")`, untextured OpenPBR (preserving `06_curves_points_volumes.usda`), or unauthored-diffuse `UsdPreviewSurface`, preventing Houdini groom-debug `primvars:displayColor` from tinting textured assets. Auto-synthesized fur/knit sheen sets **`kGiMatFlagFuzzTintAlbedo` (`1u << 7`)** so fuzz tints from sampled `albMet.rgb` rather than flat scalar white.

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
3. **Aligned Live MaterialX G-Buffer MRT Specialization (`compileGBufferShader`, `compileGBufferFromXml`):**
   - Subclasses `MaterialX::VkShaderGenerator` (`UsdVkGBufferShaderGenerator`) to inject real procedural MaterialX nodegraph GLSL 460 evaluation (supporting both `open_pbr_surface` and `standard_surface` with `* 100.0f` nits conversion) directly into our **exact 1:1 `LumenGIPipeline` Set 0 & 5-MRT G-Buffer contract**: `InstanceBuffer` binding 3 (`160 B` `GpuInstanceData` w/ `prevVertMeta` and real `inst.model`), `SubMeshRefBuffer` binding 4, unbounded `bindlessTextures[]` (`ePartiallyBound | eUpdateAfterBind` + `nonuniformEXT`) binding 5, `UdimTableBuffer` binding 6, `GI_MAT_FLAG_USE_VERTEX_COLOR`, glass/cutout flags & negative-alpha `-effTrans` packing, near-plane `prevClip.w <= 0` motion guard, and `locations 0..4` MRT outputs compiled to SPIR-V 1.6 via in-process `shaderc`.
   - Tags `.exr`/`.hdr` inputs as `"lin_rec709"`, resets textured `.mtlx` scalar multipliers to `1.0`, perturbs `objPos` in `heighttonormal` for 3D noise, guards `initialized`/`stdLib` under `compileMutex`, avoids redundant `.mtlx` file reads, and caches live `vk::Pipeline` objects via `usd_vk::MaterialPipelineCache::getOrCreateGBufferPipeline(...)` (`--mtlx-live-shaders`, verified live on all 4 procedural materials in Scene 03).
4. **Decoupled Procedural Baking Fallback (`bakeProceduralMaps`):**
   - Evaluates procedural MaterialX NodeGraph DAGs (`open_pbr_surface` & `standard_surface`) inside `usd_vk_material` into 256×256 `BakedProceduralMaps` (albedo, metalness, roughness, normal, fuzz weight) with deterministic cache keys so `SceneGpuBridge` never includes any `<MaterialX*>` headers.
5. **Two-Level RAII SPIR-V & Pipeline Cache (`usd_vk::MaterialPipelineCache`):**
   - [`src/render/material_pipeline_cache.hpp`](../src/render/material_pipeline_cache.hpp) uses RAII `vk::ShaderModule` wrappers, computes file content hashes (`computeFileContentHash()`), caches compiled SPIR-V, `.meta` reflection sidecars, and specialized G-Buffer `vk::Pipeline` objects keyed by deterministic 64-bit FNV-1a hashes, and clears `m_gbufferPipelines` cleanly on swapchain recreate and scene unload.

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
| `192` | `texIndices0` | `ivec4(baseColor, metallic, roughness, normal)` (`-1` = unbound; `0..8191` = direct bindless slot; bit 30 `0x40000000` = `GpuUdimTableEntry` index) |
| `208` | `texIndices1` | `ivec4(emission, coatRoughness, transmission, opacity)` (`-1` = unbound; direct slot or `0x40000000` UDIM table index) |
| `224` | `flags` | `uvec4(bitFlags, sourceKind, shaderPipelineId, materialId)` |

Bit flags in `flags.x`: `bit 0 = thinWalled`, `bit 1 = procedural`, `bit 2 = emissive`, `bit 3 = transmissive`, `bit 4 = alphaCutout`, `bit 5 = kGiMatFlagUseVertexColor` (`1u << 5`), `bit 6 = kOpenPBRFlagBacklitTranslucent` (`1u << 6`), `bit 7 = kGiMatFlagFuzzTintAlbedo` (`1u << 7`), `bits 8..17` = 2-bit per-slot `UsdUVTexture` channel swizzles (`0=R, 1=G, 2=B, 3=A` for metallic `8..9`, roughness `10..11`, opacity `12..13`, coatRoughness `14..15`, transmission `16..17`), and `bit 18 = kGiMatFlagBasisCurves` (`1u << 18`, derived strictly from OpenUSD `Mesh::isBasisCurves()` provenance — paired with `kGpuInstFlagBasisCurves = 1u << 1` in `GpuInstanceData::meta.w` and `CURVE_MATID_BIT = 0x00800000u` in `gEmissiveMatId.a` to drive camera-facing ribbon billboarding, Kajiya-Kay cylindrical normals, deterministic secondary curve RT shading, tuft `tMinShadow`, and curve-aware denoising/TAAU).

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
| `specularColor` (`useSpecularWorkflow == true`) | `specularIOR`, `specularColor`, `baseMetalness` | Maps dielectric $F_0$ to IOR via $n = (1 + \sqrt{F_0}) / (1 - \sqrt{F_0})$, handles high-$F_0$ conductor blends, and preserves `specularColorTexture` (defaults `(0,0,0)` via `readBoolInput`). |
| `roughness` | `specularRoughness` | Clamped `[0, 1]`. |
| `ior` | `specularIOR`, `coatIOR` | Clamped `>= 1.0`; representative 2D UV-grid sampling when `iorTexture` is bound. |
| `clearcoat`, `clearcoatRoughness` | `coatWeight`, `coatRoughness`, `coatDarkening = 1.0` | Direct clearcoat layer mapping. |
| `emissiveColor` | `emissionColor`, `emissionLuminance` | Unified OpenPBR nits scaling (`* 100.0f` at extraction), decomposed as `luminance = max(r,g,b)`, `color = emissive / luminance` (`isEmissive()` requires `emissionLuminance > 0`). |
| `opacity` | `geometryOpacity` / `transmissionWeight` / `isBacklitTranslucent` | Binary `isAlphaCutout` when `opacityThreshold > 0`; closed solid refractive glass (`geometryThinWalled = false`, 8-bounce Snell) vs. `isBacklitTranslucent` (`geometryThinWalled = true`, `kOpenPBRFlagBacklitTranslucent`) refined via texture inspection. |
| `UsdUVTexture` channels | `baseColorTex`, `metallicTex`, `roughnessTex`, `normalTex`, `emissionTex`, `coatRoughnessTex`, `transmissionTex`, `transmissionColorTex`, `specularColorTex`, `iorTex`, `opacityTex` | Preserves filesystem & USDZ embedded paths, `scale`/`bias` modifiers, and per-slot channel swizzles (`flags.x` bits `8..17`). |

---

## 7. Bindless `usd_vk::TextureManager` (8192 Slots, BC7/BC4/BC6H, Tiled EXR + ACEScg, GPU Multi-UDIM & Fair VRAM Cap)

[`src/render/texture_manager.hpp`](../src/render/texture_manager.hpp) manages VMA-allocated GPU images, image views, and deduplicated anisotropic samplers (`kMaxBindlessTextures = 8192`, clamped to `VulkanContext::getMaxBindlessTextures()`):

- **`VkSampler` Deduplication & Zero-Leak VMA Slot Lifecycle (`m_samplerCache`, `evictUnreferenced`, `resetToDefaults`):** Shares immutable samplers keyed by filter/addressing/anisotropy parameters (`maxLod = VK_LOD_CLAMP_NONE`), keeping total Vulkan sampler allocations to **~3** even with 4,675+ production textures (avoiding RTX 3080's `maxSamplerAllocationCount = 4000` hardware limit). Enforces `m_maxBindlessSlots` before `vmaCreateImage`, recycles unused slots via `evictUnreferenced(usedSlots)` / `resetToDefaults()` with bindless overwrite-on-shrink, and defers `loadTexturesBatch()` until after `.mtlx` overrides — yielding exact `0` leaked VMA allocations on scene reloads and live variant switches.
- **Low-Level Tiled/Mipmapped OpenEXR, ACEScg & Normal Gutter Repair:**
  - **LDR (PNG, JPG, TGA, BMP) & Radiance HDR (`.hdr`):** Decoded via `stb_image v2.34` (`src/material/image_io_impl.cpp`) with unit-vector renormalization on LDR normal-map downsampling.
  - **OpenEXR (`.exr` fp16/fp32):** Uses low-level `tinyexr v1.0.13` (`ParseEXRVersion` / `ParseEXRHeader` / `LoadEXRImage` + multipart) to decode scanline, `64×64` tiled, and pre-mipmapped (`EXRImage::next_level` direct level selection) studio EXRs across layered channel layouts (`rgb.R`, `rgb.R,G,B`, `R,G,B,A`, `Y`). Single-channel EXRs upload directly as **`R16_SFLOAT`** with `{R, R, R, 1}` view swizzle (**4× VRAM savings**).
  - **Academy ACEScg → Linear Rec.709/sRGB (`--acescg-exr` & `UsdTextureColorSpace::ACEScg`):** Applies the exact 3×3 AP1 (D60) → Linear Rec.709 (D65 via Bradford CAT) transform (`TextureManager::convertAcesCgToLinearSrgb`) strictly to color maps (`!isNormalMap`, never scalar/normal or explicitly `"raw"`/`"linear"` EXR data maps), plus negative mip-ringing clamps.
  - **Normal-Map UV-Gutter Repair (`TextureCreateParams::isNormalMap`):** Remaps `(0, 0, 0)` UV gutters to flat tangent normal `(0.5, 0.5, 1.0)` prior to unit-renormalized 2×2 pre-upload downsampling, preventing black seam bleed along UV borders.
  - **USDZ In-Memory Decoding (`loadTextureFromMemory`):** Decodes raw image bytes extracted via `Scene::findEmbeddedAsset()` with cache-key deduplication and `TextureCreateParams::flipVertically` (honoring `UsdUVTexture`'s bottom-left UV origin).
- **Direct Hardware BC7 / BC4 / BC6H Compressed Streaming (0 CPU Decompression):**
  - `loadCompressedFromMemory()` and `loadCompressedFile()` (also auto-detected by `loadTexture()` / `loadTextureFromMemory()`) parse **DDS DX10** (`DXGI_FORMAT_BC7_UNORM`/`SRGB`, `DXGI_FORMAT_BC6H_UF16`/`SF16`, **`DXGI_FORMAT_BC4_UNORM` (80) → `eBc4UnormBlock` (8 B/block) with `{R, R, R, 1}` view swizzle**, plus BC1/BC3/BC5) and **KTX2** with checked mipchain/overflow bounds.
  - Verifies hardware `eSampledImage` support via `getFormatProperties` and uploads all resident mip levels through 16-byte-aligned VMA staging buffers directly into compressed GPU formats.
- **True GPU Multi-UDIM Table (`1001..1120`):**
  - `TextureManager::resolveUdimTiles(pathPattern)` discovers `<UDIM>` and numbered **`1001..1120`** tiles (10×12 UDIM grid covering ALab up to `1111`), and `loadUdimTextureSet()` uploads every tile with `eClampToEdge` addressing to eliminate cross-tile seam bleeding.
  - `SceneGpuBridge` packs each set into a 496-byte `GpuUdimTableEntry` (`tileSlots[120]` + `fallbackSlot`) on Set 0 binding 6, indexed via bit 30 (`0x40000000`) in `GpuOpenPBRMaterial::texIndices0/1`. `gbuffer.frag` samples tiles with uniform-control-flow `dFdx`/`dFdy` + `textureGrad`.
- **Smart Default VRAM Budget, Parallel EXR Batch Pre-Scan & Virtual Mip Cap:**
  - `computeSafeDefaultVramBudget()` defaults to `clamp(35% of device VRAM, 256 MiB, 3.5 GiB)` (`3584 MiB` on RTX 3080; overridable via `--vram-budget-mb` / `setVramBudgetBytes()`).
  - `loadTexturesBatch()` runs a parallel EXR header pre-scan to compute a fair uniform `fairBatchMaxDim` across the entire batch (preventing late-loaded textures from starving down to `1×1` clay) and decodes EXRs in parallel memory-bounded chunks (~4× faster raw EXR ingestion) before sequential GPU upload.
  - `setMaxTextureDimension()` (`--max-tex-dim`) and `getResidencyStats()` (`TextureResidencyStats`) track `vramUsageBytes`, `vramBudgetBytes`, `residentTextureCount`, and `droppedMipLevels` cleanly.
- **Strict Color-Space Handling & Default Reserved Slots:**
  - Color/albedo/emissive LDR → `eR8G8B8A8Srgb` (or `eBc7SrgbBlock`); data maps → `eR8G8B8A8Unorm` (or `eBc7UnormBlock` / `eBc4UnormBlock`); HDR/EXR → `eR16_SFLOAT` / `eR16G16B16A16Sfloat` / `eR32G32B32A32Sfloat` (or `eBc6HUfloatBlock`).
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
- `UsdLuxDistantLight` prims explicitly author `bool inputs:normalize = true` for consistent physical solid-angle illuminance, and `UsdGeomCamera` prims explicitly author `float verticalAperture = 24` alongside `focalLength` for deterministic `fovY` framing.
- `UsdShadeMaterialBindingAPI` explicitly applied in `apiSchemas` on any prim with `rel material:binding`.
- `UsdGeomSubset` partitions use `uniform token familyName = "materialBind"` and non-overlapping face indices.
- `UsdSkel` hierarchies root under `def SkelRoot`, use slash-delimited `uniform token[] joints`, `quatf[] rotations`, and valid normalized `primvars:skel:jointWeights`.
- `UsdGeomBasisCurves`, `UsdGeomPoints`, and `UsdVolVolume` / `UsdVolOpenVDBAsset` fields use canonical typed schemas (`field:density`, `field:emission`).
- MaterialX `v1.39` graphs use `MaterialXConfigAPI` (`string config:mtlx:version = "1.39"`) and valid MaterialX `v1.39.6` nodedefs (`ND_open_pbr_surface_surfaceshader`, `ND_normalmap_float` without deprecated `space` input).
