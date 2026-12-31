# USD, OpenPBR, MaterialX & Hybrid-RT Lumen GI Test Datasets

**Target Stack:** OpenUSD `v26.11.1` (`usdMtlx` & `usdVol` enabled), ASWF MaterialX `v1.39.6` (`MaterialXGenGlsl` / `VkShaderGenerator`), OpenPBR Surface `v1.1.2`, LunarG Vulkan SDK `1.4.370.0` (`VK_KHR_ray_query`, `VK_KHR_acceleration_structure`), 10 GB VRAM real-time GPU target.

---

## 1. Two-Tier Storage & Verification Strategy

To keep the Git repository lightweight while supporting unit, radiometric, look-dev, and production-scale stress testing, test assets are split into two strict tiers:

1. **Tier-1 (Git-Committed Synthetic Verification Suite — `461.58 KiB` total, `< 500 KiB` budget):**
   - **10 pure-ASCII `.usda` files + 1 MaterialX `v1.39` `.mtlx` file** committed under [`data/`](../data/) (`data/scenes/{spinning_cube,walk_cycle,01..06}.usda`, `data/scenes/lib/*`, `data/materials/procedural_showcase.mtlx`).
   - Zero large binary blobs, zero third-party license restrictions, deterministic `UsdGeomCamera` rigs (`verticalAperture = 24` on Scenes `01..06`), strict `UsdLuxDistantLight` `bool inputs:normalize = true`, `metersPerUnit = 1.0`, `upAxis = "Y"`, and dual `MaterialXConfigAPI` (`ND_open_pbr_surface_surfaceshader`) + `UsdPreviewSurface` bindings.
   - **Mandatory CI Gate:** Every committed `.usda` file MUST pass `usdchecker --strict` with **0 errors / 0 warnings**, `data/materials/procedural_showcase.mtlx` MUST compile cleanly via `MaterialX::VkShaderGenerator` → `shaderc`, and total size MUST stay `<= 500 KiB` (enforced in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) Job 4).
2. **Tier-2 (Gitignored Industry Datasets under `data/external/`):**
   - Managed via [`scripts/download_usd_test_assets.sh`](../scripts/download_usd_test_assets.sh) and checksummed against [`data/external/manifest.sha256`](../data/external/manifest.sha256).
   - Organized into three reproducible packs: **`minimal`** (~200 MB, 100% permissive CI pack), **`standard`** (~13.5 GB, look-dev + GI pack), and **`full`** (30–50+ GB, studio composition + massive TLAS stress pack).
   - Non-permissive / EULA-gated datasets are NEVER committed or mirrored; they require explicit CLI acknowledgment flags (`--accept-aswf-license`, `--accept-pixar-eula`, `--accept-noncommercial`) or manual drop-in into `data/downloads/` (gitignored).

---

## 2. Tier-1 Git-Committed Synthetic Verification Suite (`461.58 KiB`)

| File | Size | Role & Schemas Exercised | Automated CPU / GPU Ground-Truth Assertions |
| --- | ---: | --- | --- |
| [`data/scenes/spinning_cube.usda`](../data/scenes/spinning_cube.usda) | `4.6 KiB` | Fallback demo cube: valid `UsdGeomMesh`, CCW quads/tris, face-varying UVs, `MaterialBindingAPI`, `xformOp:rotateY.timeSamples` (`0..100` frames, `0°..360°`), dual OpenPBR + `UsdPreviewSurface`, `UsdLux` (`normalize=true`) + `MainCamera`. | `usdchecker --strict` clean; valid animated Y-rotation over `0..100` @ 24 fps; single watertight 6-face mesh. |
| [`data/scenes/walk_cycle.usda`](../data/scenes/walk_cycle.usda) | `29.2 KiB` | Valid `UsdSkelRoot`, 19-joint `Skeleton` (hierarchical slash-delimited `uniform token[] joints`, `bindTransforms`, `restTransforms`), `SkelAnimation` (`quatf[] rotations`, `float3[] translations`, `half3[] scales` over frames `0..24`), and skinned humanoid `Mesh` with `primvars:skel:jointIndices`/`jointWeights`. | `usdchecker --strict` clean; `UsdSkelCache` resolves 19 joints + 4-bone/vertex skinning weights summing to `1.0`; CPU vs GPU compute skinning (`--gpu-skinning`) parity `<= 1e-4` + in-place BLAS refit. |
| [`data/scenes/01_cornell_box_gi.usda`](../data/scenes/01_cornell_box_gi.usda) | `40.4 KiB` | Canonical 2 m Cornell Box (`Floor`, `Ceiling`, `BackWall`, red `LeftWall`, green `RightWall`, rotated `TallBox` & `ShortBox`, `DiffuseSphere`, conductor `ChromeSphere`, pure-emissive blue `EmissiveSideStrip` @ `2500` nits, downward `CeilingRectLight`, `verticalAperture=24`). | 2nd-bounce ceiling ROI (`R/G > 1.15`, `lum > 0.02 * backwall`), red/green box color bleeding (`R/G >= 1.35`, `G/R >= 1.25`), emissive-only corner blue bounce (`B/R >= 1.60`), crisp chrome sphere RT reflections. |
| [`data/scenes/02_openpbr_calibration_matrix.usda`](../data/scenes/02_openpbr_calibration_matrix.usda) | `131.7 KiB` | 8×6 OpenPBR Surface `v1.1.2` matrix (**48 UV spheres** + **6 grazing `45°` tiles** + high-contrast refraction checkerboard backdrop): sweeps `base_metalness`, `specular_roughness`, `specular_ior`, `transmission_weight`, `coat_weight` (`coat_darkening=1`), `fuzz_weight`, `thin_film_weight`/`thin_film_thickness` (μm), and `emission_luminance` (0–10,000 nits). | Monotonic lobe progression across all 8 rows; Row 2 normal-incidence Fresnel matches $F_0=((n-1)/(n+1))^2$ within ±10%; Row 5 rim-to-center ratio increases monotonically; Row 7 linear HDR `Col 5 / Col 1 ≈ 1000 ± 1%`. |
| [`data/scenes/03_materialx_nodegraph_showcase.usda`](../data/scenes/03_materialx_nodegraph_showcase.usda) + [`data/materials/procedural_showcase.mtlx`](../data/materials/procedural_showcase.mtlx) | `54.7 KiB` + `10.6 KiB` | 4 pedestals with chamfered cube + sphere pairs exercising 4 procedural MaterialX `v1.39` graphs: `Mtlx_ProceduralChecker`, `Mtlx_FractalNoiseMarble`, `Mtlx_NormalPerturbedBrushed` (bumped `geometry_normal` under smooth `geometry_coat_normal`), and `Mtlx_LayeredPatinaCopper` (metal-to-dielectric patina transition). | `procedural_showcase.mtlx` compiles via `MaterialX::VkShaderGenerator` → `shaderc` AND live G-Buffer specialization (`--mtlx-live-shaders`) with 0 errors; inline `UsdShadeNodeGraph` + external `.mtlx` metadata verified. |
| [`data/scenes/04_usd_composition_instancing.usda`](../data/scenes/04_usd_composition_instancing.usda) + [`data/scenes/lib/prop_unit.usda`](../data/scenes/lib/prop_unit.usda) + [`data/scenes/lib/material_variants.usda`](../data/scenes/lib/material_variants.usda) | `58.5 KiB` + `39.9 KiB` + `4.1 KiB` | Sublayer (`material_variants.usda`), Reference & Payload (`prop_unit.usda` with `UsdGeomSubset` `materialBind` partition), `shadingVariant` & `lodVariant` (`high`=512 tris, `low`=48 tris), 3-level animated `OrbitRig` (`0..120` frames), 4 scenegraph instances (`instanceable=true`), `UsdGeomPointInstancer` (100 instances with `invisibleIds=[0,99]` → **98 visible**, 2 prototypes; 113 total GPU instances), and pure `UsdPreviewSurface`-only `PreviewFallbackHero`. | `LoadNone` vs `Load()` payload delta; `lodVariant` triangle count `512` vs `48`; analytical world-transform match `<= 1e-5` at `t=0,30,60,90,120`; 98 visible PointInstancer instances / 2 BLASes; GPU frustum culling (`vkCmdDrawIndexedIndirectCount`) ON vs OFF parity. |
| [`data/scenes/05_lumen_gi_alcove_corridor.usda`](../data/scenes/05_lumen_gi_alcove_corridor.usda) | `65.8 KiB` | Dynamic Lumen-GI stress architecture: Sunlit Entry Hall (`Z=4` window aperture + terracotta bounce floor), 90° baffle wall (`X=5.0, Z∈[1.8,4.0]`), zero-direct Rear Alcove with calibration spheres, sealed Thin-Wall Chamber (`0.10 m` wall against `8000` nits magenta panel), `MovingBeacon` (`5000` nits cyan, `t=0..120`), animated `WindowShutter` (closes `t=72..96`), and 3 cameras (`Cam_AlcoveIndirect`, `Cam_CorridorOverview`, `Cam_SealedChamber`). | Off-screen terracotta indirect bounce at `t=0`; moving cyan beacon shifts alcove at `t=60` and decays cleanly; shutter drop `>= 95%` at `t=115`; sealed chamber `< 0.005` light leak. |
| [`data/scenes/06_curves_points_volumes.usda`](../data/scenes/06_curves_points_volumes.usda) | `22.0 KiB` | `GroundPlane`, `SunLight` (`DistantLight`, `normalize=true`), `WarmFillRectLight` (`RectLight`), `MainCamera` (`verticalAperture=24`), **`FurTuftBundle`** (`UsdGeomBasisCurves`: 28 cubic BSpline strands), **`LuminousParticles`** (`UsdGeomPoints`: 48 multi-colored varying-width points), and **`CloudPlume`** (`UsdVolVolume` + `UsdVolOpenVDBAsset` `DensityField` & `EmissionField`). | `usdchecker --strict` clean; Bishop-frame tubular curve tessellation + icosahedron point splats + procedural 3D FBM `VolumetricPass` raymarch ON vs OFF scattering delta verified. |

---

## 3. Tier-2 Industry Dataset Catalog

### 3.1 Category A — ASWF OpenUSD Working Group & MaterialX / OpenPBR Reference Suites

| Dataset ID | Name & Official Source | Ref / Pin Type | License | Approx. Size | Schemas & Subsystems Validated | 10 GB GPU Fit | Tier |
| --- | --- | --- | --- | ---: | --- | --- | :---: |
| `usd-wg-assets` | **ASWF `usd-wg/assets`** ([github.com/usd-wg/assets](https://github.com/usd-wg/assets)) — `StandardShaderBall`, `Teapot`, `OpenChessSet`, `schemaTests`, `BrainStem.usdz`, `CesiumMan.usdz` | SHA `091bb5c6f8eb` | Apache-2.0 / CC BY 4.0 | ~150 MB | `UsdGeom`, `GeomSubset`, Payloads, Variants, `UsdMtlx`, `UsdSkel` `primvars:normals` (`BrainStem.usdz`), USDZ embedded `ArAsset` textures (`CesiumMan.usdz`), ACEScg EXR | Trivial (< 0.5 GB VRAM) | `minimal` |
| `materialx-resources` | **ASWF MaterialX `v1.39.6` Resources** ([github.com/AcademySoftwareFoundation/MaterialX](https://github.com/AcademySoftwareFoundation/MaterialX)) | Tag `v1.39.6` | Apache-2.0 | ~35 MB (sparse) | `libraries/`, `Examples/OpenPbr/*.mtlx` (8 reference OpenPBR materials), `Geometry/`, `Lights/` HDRIs, `VkShaderGenerator` parity | Trivial (< 0.2 GB VRAM) | `minimal` |
| `openpbr-spec` | **ASWF OpenPBR Reference Spec** ([github.com/AcademySoftwareFoundation/OpenPBR](https://github.com/AcademySoftwareFoundation/OpenPBR)) | Tag `v1.1.2` | Apache-2.0 | ~20 MB | Reference `open_pbr_surface.mtlx` nodedef, layering spec, parameter bounds & energy-conservation baselines | N/A (spec + defs) | `minimal` |
| `openpbr-playground` | **ASWF DPEL OpenPBR Shader Playground** ([dpel.aswf.io/openpbr-shader-playground/](https://dpel.aswf.io/openpbr-shader-playground/), [GitHub](https://github.com/DigitalProductionExampleLibrary/OpenPBRShaderPlayground)) | Tag `v1.1` | ASWF Digital Assets License v1.1 | **1.94 GB** | `ND_open_pbr_surface_surfaceshader` (fuzz, thin-walled, metals, glass, emissives), `UsdMtlx`, interior bounce | Excellent (~1.5–2.5 GB VRAM) | `standard` |

### 3.2 Category B — Architectural GI, Look-Dev & Production USD Scenes

| Dataset ID | Name & Official Source | Ref / Version | License | Approx. Size | Schemas & Subsystems Validated | 10 GB GPU Fit | Tier |
| --- | --- | --- | --- | ---: | --- | --- | :---: |
| `moore-lane` | **Intel "4004 Moore Lane"** ([dpel.aswf.io/4004-moore-lane/](https://dpel.aswf.io/4004-moore-lane/)) | Release `v1.2.0` | ASWF Digital Assets License v1.1 | **7.7 GB** | Multi-room interior + exterior, thin walls, recessed lights, deep indirect bounce, `PointInstancer` foliage, `UsdPreviewSurface` | Fits well (~4–6 GB VRAM w/ BCn/mips) | `standard` |
| `intel-sponza` | **Intel Sponza Atrium 2.0 (USD)** ([intel.com/graphics-research/samples](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html)) | `2022+` Base (+ optional Curtains, Ivy, Trees, Candles) | Intel Open Research Samples License | **3.71 GB** (+6.9 GB add-ons) | Native USD courtyard GI, colored curtain bleed, emissive candle GI, alpha-tested foliage any-hit RT | Fits well (~2–3 GB base; ~6–7 GB full) | `standard` |
| `alab` | **ASWF DPEL Netflix Animation Studios / Animal Logic ALab** ([dpel.aswf.io/alab/](https://dpel.aswf.io/alab/), [GitHub](https://github.com/DigitalProductionExampleLibrary/ALab)) | `v2.3.0` + `v2.2.0` packages (non-3DGS) | ASWF Digital Assets License v1.1 | **`101 GiB` archives → `99 GiB` pristine `alab_full/`** (`11 GiB` Stage A `alab_techvars/`); **tailored: `2.69 GiB` tex disk (`5.9 GiB` dir)** | 300+ studio assets, 3,244 layers, `28.81M` instanced tris, `6,854` tiled EXR UDIMs (`1001..1111`), 53 lights, 28 cameras, 338 animated geocaches, 12 animated fur/cloth `BasisCurves` (`843.4K` segs/f) | **Verified** (`2.57 GiB` active tex VRAM, `4.55–4.99 GiB` VMA, `38.0 FPS` 720p TAAU / `19.04 FPS` 1080p TAAU on RTX 3080, `0` val errors) | `full` / external symlink |
| `pixar-samples` | **Pixar OpenUSD Samples** (`Kitchen_set`, `PointInstancedMedCity`, `UsdSkelExamples`) ([openusd.org/release/downloads.html](https://openusd.org/release/downloads.html)) | Official Pixar packages | **Pixar USD Asset EULA** (non-commercial eval only; no redistribution) | ~100–170 MB | Canonical composition arcs, `PointInstancer` city BLAS/TLAS reuse, `UsdSkel` + `BlendShape` | Excellent (< 1 GB VRAM) | Optional (`--accept-pixar-eula`) |
| `caldera` | **Activision Call of Duty: Caldera USD** ([github.com/Activision/caldera](https://github.com/Activision/caldera)) | Tag `v1.0.1` | Activision Non-Commercial Use License | **~4.0 GB** | Geometry-only 5M+ meshes / 28M+ prims, heavy instancing — extreme BLAS/TLAS & GPU culling scaling | Tile/chunk streaming required | `full` (`--accept-noncommercial`) |
| `gltf-pbr-samples` | **Khronos `glTF-Sample-Assets` PBR Calibration Subset** ([github.com/KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets), convertible via [`pablode/guc`](https://github.com/pablode/guc)) | SHA `6927e3f72051` | CC0 / CC BY 4.0 / MIT | ~150 MB (sparse) | `DamagedHelmet`, `TransmissionTest`, `IridescenceLamp`, `SheenChair`, `ClearCoatTest`, `DragonAttenuation` | Trivial (< 0.5 GB VRAM) | `full` |
| *Manual Reference* | **Amazon Lumberyard Bistro (ORCA)** ([developer.nvidia.com/orca/amazon-lumberyard-bistro](https://developer.nvidia.com/orca/amazon-lumberyard-bistro)) | ORCA FBX → USD via Blender/`guc` | **CC BY 4.0** | ~3.0 GB | ~2.8M exterior + ~1.0M interior tris, emissive streetlamps, alpha-masked foliage | Excellent (~2.5–4 GB VRAM) | Drop-in manual |
| *Manual Reference* | **Disney Moana Island Scene (USD)** ([disneyanimation.com/resources/moana-island-scene/](https://www.disneyanimation.com/resources/moana-island-scene/)) | Official USD package | Disney Research License | **15 GB** | Tens of millions of `PointInstancer` foliage instances (requires fallback OpenPBR override) | Out-of-core streaming / LOD required | Drop-in manual |
| *Manual Reference* | **NVIDIA Omniverse USD Sample Scenes** (*Old Attic* 26 GB, *da Vinci's Workshop* 67 GB) ([docs.omniverse.nvidia.com/usd/latest/usd_datasets/](https://docs.omniverse.nvidia.com/usd/latest/usd_datasets/index.html)) | Official Pack | NVIDIA Omniverse EULA | 26–67 GB | Multi-shot studio composition, skylight bounce GI (uses MDL; needs `UsdPreviewSurface`/OpenPBR fallback) | Single-shot + texture streaming | Drop-in manual |

---

## 4. Engine Subsystem Test Matrix (Tier-1 vs. Tier-2)

| Engine Subsystem | Tier-1 Committed Gate (CI / Fast) | Tier-2 Primary Benchmark | Tier-2 Scale / Stress Test |
| --- | --- | --- | --- |
| **OpenUSD Composition, Payloads & Variants** | `data/scenes/04_usd_composition_instancing.usda` | `usd-wg-assets` (`Teapot`, `schemaTests`) + Pixar `Kitchen_set` | ASWF `ALab` (`v2.3.0`) |
| **OpenPBR Surface BSDF (All 8 Lobes)** | `data/scenes/02_openpbr_calibration_matrix.usda` | `materialx-resources` (`Examples/OpenPbr/`) + `openpbr-playground` | `usd-wg-assets` (`StandardShaderBall`, `OpenChessSet`) |
| **MaterialX Procedural `NodeGraph` + Live G-Buffer ShaderGen** | `data/scenes/03_materialx_nodegraph_showcase.usda` + `procedural_showcase.mtlx` | `materialx-resources` (`v1.39.6`) | `gltf-pbr-samples` via `guc` |
| **Hybrid RT Lumen-GI (Multi-Bounce, Color Bleed, Emissives)** | `data/scenes/01_cornell_box_gi.usda` | `intel-sponza` (Base + Curtains + Candles) | `moore-lane` (`v1.2.0`), Bistro (CC BY 4.0) |
| **Dynamic Lumen-GI (Off-Screen Cache, Motion, Light Leaks)** | `data/scenes/05_lumen_gi_alcove_corridor.usda` | `moore-lane` (`v1.2.0` thin walls & recessed fixtures) | NVIDIA *Old Attic* |
| **Hardware RT BLAS/TLAS, `PointInstancer` & GPU Culling** | `data/scenes/04_usd_composition_instancing.usda` (98/100 instances, 113 GPU draws) | Pixar `PointInstancedMedCity` | Activision `caldera`, Disney *Moana* |
| **`UsdSkel` Skinning (CPU/GPU + `primvars:normals`) & USDZ `ArAsset`** | `data/scenes/walk_cycle.usda` (19 joints, CPU & `--gpu-skinning` + BLAS refit) | `usd-wg-assets` (`BrainStem.usdz`, `CesiumMan.usdz`), Pixar `UsdSkelExamples` | ASWF `ALab` characters |
| **`UsdGeomBasisCurves`, `UsdGeomPoints` & `UsdVolVolume`** | `data/scenes/06_curves_points_volumes.usda` (28 cubic strands, 48 points, 3D cloud plume) | ASWF `ALab` hair/fur & curves | Studio OpenVDB volumes |

> [!NOTE]
> **`[TO-DO]` — Planned Authoring & Volumetric Test Fixtures (not yet added to Tier-1 or `scripts/download_usd_test_assets.sh`; see [`docs/roadmap.md`](roadmap.md)):**
> - **Multi-Pass OpenEXR Reference Fixtures (Phase 1 — [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)):** Golden multi-channel/multi-part EXR inspection fixtures (`Beauty`, split Direct/Indirect Diffuse & Specular, and FP32 `DepthZ`/`MotionVectors`/`Cryptomatte`).
> - **Sparse `.vdb` Sequences (Phase 5 — [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Tier-2 sparse OpenVDB cloud/smoke/fire sequences (`density`, `temperature`, `flame`, `velocity`) validating NanoVDB HDDA raymarching, `Scene::m_volumeRevision` hot-swaps, and `VdbSequenceCache` streaming.
> - **Unnormalized `.glb` / `.obj` Ingestion Fixtures (Phase 5 — [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Deliberately uncalibrated Z-up, off-origin, non-manifold, and KHR-PBR test meshes validating `AssetNormalizer` canonicalization and in-process `libusd_usdValidation.so` gating (keeping all Tier-1 Git-committed assets strictly within the `500 KiB` budget).

---

## 5. Quick Usage: `scripts/download_usd_test_assets.sh`

```bash
# Inspect catalog, tiers, licenses, and local install status
./scripts/download_usd_test_assets.sh --list

# Preview actions & disk-space preflight without downloading
./scripts/download_usd_test_assets.sh --tier minimal --dry-run

# Download CI-safe permissive minimal tier (~200 MB) into data/external/
./scripts/download_usd_test_assets.sh --tier minimal

# Download standard look-dev + GI tier (~13.5 GB)
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license

# Verify installed datasets against pinned SHAs and data/external/manifest.sha256
./scripts/download_usd_test_assets.sh --verify

# Force direct connection (bypass proxy auto-detection)
./scripts/download_usd_test_assets.sh --tier minimal --no-proxy
```

For portal-gated packages (e.g., Pixar EULA downloads, Intel Sponza web links, Disney Moana, Amazon Bistro), download the official archive via browser into `data/downloads/` (gitignored) and re-run `./scripts/download_usd_test_assets.sh --dataset <name>` to verify checksums, guard against HTML error pages, and extract cleanly into `data/external/<name>/`.

---

## 6. Production Stress-Test: ASWF ALab Tailoring Pipeline

`usd_vulkan_engine` is end-to-end verified on the complete non-3DGS **ASWF DPEL Netflix Animation Studios / Animal Logic ALab** production scene (`v2.3.0` + `v2.2.0` packages, licensed under the **ASWF Digital Assets License v1.1**). ALab is **never committed or vendored** — store it externally at `/path/to/alab` (`$ALAB_STORAGE_DIR`) and link it into the workspace via the explicitly gitignored symlink `data/external/alab` (or set `USD_VK_ALAB_DIR`).

### 6.1 Pristine Non-3DGS Package Breakdown (`101 GiB` Archives → `99 GiB` `alab_full/`)

| Archive / Tree | Verified Size | Contents & Notes |
| --- | ---: | --- |
| `v2.3.0.zip` | `2,016,093,878 B` | Core ALab structure, 300+ assets, shots, shaders, `3,244` composed USD layers (`metersPerUnit = 0.01`, `Y`-up, `24 fps`, frames `1004..1057`). |
| `alab-cameras.v2.2.0.zip` | `529,804 B` | 28 authored production & trailer `UsdGeomCamera` rigs (`renderCam`, `mk020_0030`, `mk020_0080`, etc.). |
| `alab-techvars.v2.2.0.zip` | `9,609,335,555 B` | Stage A 1K tiled/mipmapped EXR texture set (`6,831 × 1024×1024` + 3 HDRIs = `6,834` EXRs, `7.486 GiB`). |
| `alab-procedurals.v2.2.0.zip` | `19,458,037,437 B` | Stage B `baked_procedurals/` (`23 GiB` unpacked): 12 animated cubic BSpline `UsdGeomBasisCurves` prims (`4,192,097` curves / `17,802,482` segs at frame `1004`) + 22 EXR textures (`135.24 MiB`). |
| `alab-textures.v2.2.0.zip` | `76,693,521,526 B` | Stage B 4K Texture Pack (`73.494 GiB` EXR data: `6,775 × 4096×4096` + `56 × 1024×1024` + 3 HDRIs, 100% `64×64` tiled half-float mipmapped EXRs). |
| **3DGS Exclusion** | *Excluded* | `alab-splatdata.v2.3.0.zip` is excluded, and all 6 bundled 3DGS files from `v2.3.0.zip` (`1.885 GB`) are omitted from both extracted trees (`0` splat/ply files). |
| **Stage A (`alab_techvars/`)** | `11 GiB` | Pristine Stage A baseline (`entry.usda`: 1K EXRs, placeholder `baked_procedurals`, 28 cameras, 53 visible lights). |
| **Stage B (`alab_full/`)** | `99 GiB` | Pristine full non-3DGS dataset (`entry.usda`: 4K Texture Pack + full `23 GiB` `baked_procedurals`). |

### 6.2 Reproducible GPU Tailoring Pipeline (`tools/alab_tailor/`)

To run the full `99 GiB` Stage-B ALab (4K hero assets + 23 GiB animated fur/cloth) inside **10 GB VRAM** without modifying the pristine source tree, run [`tools/alab_tailor/tailor_alab.py`](../tools/alab_tailor/tailor_alab.py), which compiles and loads the zero-dependency C++20 block compressor [`tools/alab_tailor/bc_encode.cpp`](../tools/alab_tailor/bc_encode.cpp):

```bash
# Link external ALab storage into the workspace (gitignored)
export ALAB_STORAGE_DIR=/path/to/alab
ln -sfn "$ALAB_STORAGE_DIR" data/external/alab

# Tailor Stage B (alab_full/ -> alab_tailored/): 99 GiB -> 2.69 GiB tex disk / 2.57 GiB active tex VRAM
# (--tier hero defaults to --curve-budget 850000 and --lookdev-screens; pass --no-lookdev-screens to disable)
python3 tools/alab_tailor/tailor_alab.py \
  --source data/external/alab/alab_full \
  --output data/external/alab/alab_tailored \
  --tier hero --curve-budget 850000 --threads 16
```

**What `tools/alab_tailor/tailor_alab.py` + `tools/alab_tailor/bc_encode.cpp` produce:**
- **Non-destructive hardlinked mirroring & USD asset rewriting:** Hardlinks `6,684` untouched USD/geometry/animation files (zero extra geometry bytes on the same filesystem) and rewrites EXR → DDS paths across surfacing layers, `baked_procedurals/materials.usda`, `variantSets`, and `timeSamples`.
- **Hardware BC7 / BC4 / BC6H DDS DX10 (`6,854 + 4` look-dev textures → `2.57 GiB` active GPU texture VRAM, `2.69 GiB` texture disk, `5.9 GiB` total dir):**
  - Promotes foreground story props (`decor_foam_hand`, `decor_helmet_head01`, `toy_box02/03`, `toy_curly_surgery`, `furniture_blackboard01`, `furniture_workbench01`, `electronics_oscilloscope01`) to `2048px` BC7, and `electronics_portable_tv01`, `structure_roof`, and `chemistry_beaker01..03` to `1024px` BC7.
  - Encodes `surfaceColor` (ACEScg → Linear Rec.709 → sRGB, linear mipchain) as **`BC7_UNORM_SRGB`**, `ntu` normals (UV-gutter repaired, unit-renormalized mipchain) as **`BC7_UNORM`**, scalar maps (`roughness`/`metallic`/`opacity`/`ao`) as **`BC4_UNORM`**, and `DomeLight` HDRIs (`2048×1024`) as **`BC6H_UF16`**.
  - Validates every DDS DX10 header + mipchain (`5,775/5,775`) and cleans UV-gutter NaNs in IOR EXRs (`0/1,083` NaNs, recording `representative_ior_by_entity` in `tailor_manifest.json`).
- **Tailored Animated `baked_procedurals` (`23 GiB → 590.9 MiB`, 39.8× disk reduction):** Adaptively decimates all 12 animated `UsdGeomBasisCurves` prims across frames `1004..1057` to `129,382` curves / `843,444` segments/frame (`weave_Sweater/WeaveOrKnit` and `alfro_tail_main` at `stride=1`), synthesizes `primvars:st` from `surfaceU`/`surfaceV`, and strips groom-debug `primvars:displayColor`.
- **Optional Non-Destructive Look-Dev Screen Overrides (`--lookdev-screens`, default ON):** Because public ALab omits private RenderMan Glimpse `lightMap` / emissive shaders, `--lookdev-screens` authors non-destructive overrides inside `alab_tailored/` for `electronics_oscilloscope01` (glowing green phosphor wireframe behind clear glossy glass) and `electronics_portable_tv01` (`"ANIMAL LOGIC COLOUR"` test card behind glossy glass), leaving pristine `alab_full/` untouched.
- **Generated Entry Points (`alab_tailored/ALab/`):**
  - `entry_tailored_realtime.usda` — Complete production assembly (300+ assets, BC7/BC4/BC6H textures, 28 cameras, 53 lights, + all 12 animated fur/cloth curve prims).
  - `entry_tailored_no_fur.usda` — Clean A/B baseline without `baked_procedurals`.

### 6.3 Reference GPU Benchmark Summary (`renderCam`, frame `1004`)

Measured on an RTX 3080 (10 GB VRAM, Linux, Vulkan `1.4.370.0`) rendering full Stage-B `entry_tailored_realtime.usda` (`28.81M` instanced tris, `--max-tex-dim 2048`, `droppedMips = 0`, `texVRAM = 2,652.59 MB`, `geo+BLAS = 1,726.00 MB`, `0` Vulkan validation errors):

| Mode | Resolution | Avg Frame Time | FPS | Total VMA VRAM | Temporal Flicker (`f22..f24` RGB MAD) | Whole-Room GI Luma Pumping |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Native 720p | `1280×720` | `50.2 ms` | `19.9` | `4,672 MB` | `0.685 / 255` (`5.33%` px `> 3`) | `0.046%` |
| **TAAU `0.67×` 720p** | `1280×720` | **`26.3 ms`** | **`38.0`** | `4,549 MB` | **`0.551 / 255`** (`4.00%` px `> 3`) | **`0.022%`** |
| Native 1080p | `1920×1080` | `107.19 ms` | `9.3` | `4,986 MB` | — | — |
| **TAAU `0.67×` 1080p** | `1920×1080` | **`52.53 ms`** | **`19.04`** | `4,707 MB` | — *(2.04× speedup over Native 1080p)* | — |

**Look-Dev Calibration (`renderCam`, `frame 1004`):**
- **ACES (`--tonemap aces --exposure 0.85`):** Closest match to offline reference warmth and crimson/terracotta saturation (`mean = 101.95`, `p50 = 96.72` vs. offline GT `mean = 96.73`, `p50 = 98.26`).
- **AgX (`--tonemap agx --exposure 1.0`):** Closest shadow floor and highlight roll-off (`p10 = 37.55`, `p95 = 196.0` vs. offline GT `p10 = 34.88`, `p95 = 192.3`).

**Verified ASWF ALab Production Stability & Look-Dev Fixes (`main @ 4fc9960`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41) & PR [`#44`](https://github.com/predator17/usd_vulkan_engine/pull/44)):**
- **Compact-Viewport (`798×448`) TAAU Floor, Glossy Eye Catchlights & Responsive HUD ([`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6), `bad4396`, PR [`#44`](https://github.com/predator17/usd_vulkan_engine/pull/44)):** Adaptive `< 1280×720` TAAU resolution floor (`TemporalUpscaler::computeEffectiveRenderScale()`, lifting `798×448 @ 0.67× → 798×448` Native TAA to eliminate sub-pixel fur fringe stippling and diagonal strap resampling beats); smooth `catmullClark`/`loop` subdivision UV-seam normal welding + OpenUSD `v26.11.1`-compliant `src/usd/primvar_policy.{hpp,cpp}` (hidden proxy visibility primvars + transparent eye-shell `#transparentShell_<bucket>` cloning + textured-metal guard) + smoothed `gbuffer.frag` specular AA (`nVar * smoothstep(0.002, 0.020, nVar)`) & `evalAutoFuzzWeight()` restoring crisp button eye catchlights; and `< 960×540` logical DPI-scaled 2-line compact **Stats** HUD (`[+]`/`[-]`) & slimmed **PlaybackControls**.
- **Long-Duration Animated ALab GPU Stability ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), `6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41)):** Persistent 2-slot zero-BAR1 `AUTO_PREFER_HOST` staging rings, single-submission batched `SceneSync` animated sync (`0` steady-state `vkDeviceWaitIdle` / single-time submits), in-place TLAS `MODE_BUILD_KHR`, starvation-free staggered periodic clean dynamic BLAS rebuilds (`<= 2/frame`), `Scene::m_lightRevision`, lazy per-slot `GpuFrustumCuller`, `--present-mode fifo|mailbox`, and bounded fence/timeline waits with clean `VK_ERROR_DEVICE_LOST` shutdown (exit code `2`) — verified across both a **31m02s headless ALab RT soak** (`3,372` frames, `graphicsSubmits=8055`, `dVmaMB=+0.00`, `dVmaAllocs=+0`, `dWaitIdle=+0`, `dSingleTime=+0`, `tlasInPlace=3371`, `blasCleanRebuilds=4566`, `max_BAR1=26 MiB/256 MiB`, `deviceLost=0`) and a **39m04s live interactive ALab RT soak** (`6,724` frames / ~`1,041` loops, `graphicsSubmits=11407`, `dVmaMB=+0.00`, `dVmaAllocs=+0`, `BAR1=26/256 MiB` flat across `1,144` samples, `tlasAllocs=1`, `tlasInPlace=6128`, `blasRefits=2,093,569`, `blasCleanRebuilds=8,335`, `lightUploads=1`, `deviceLost=0`, `0` engine/X.Org/dmesg alerts).
- **Paused & Scrubbed Motion Vectors ([`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3)):** `Scene::clearTransformMotionHistory(bool)` zero-TLAS fast path, immediate ImGui Pause click-frame flush + same-frame history reset, and `DebugView::MotionVectors` TAAU bypass zero resting motion vectors on paused frame 1 across Native `1.0×` and `TAAU 0.67×` (and eliminate velocity spikes on discontinuous `seekFrame`, `stepFrames`, and loop wrap-arounds).
- **Micro-Vellus Mouth/Tongue Fur Culling ([`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4)):** Unit-scaled world-space `BasisCurves` micro-stubble culling (`< 2.8 mm` length and `< 0.16 mm` max raw width) plus prim-level pure micro-vellus groom suppression (`>= 85%`) with animation-locked `lockedStrandMask` (`src/usd/mesh_extractor.{hpp,cpp}`, `src/scene/scene.cpp`) eliminates white fur stippling inside Stoat's open mouth and across his tongue while preserving macro Stoat fur and sweater weave prims.
- **`stoat_outfit01` Knitwear & Contact Acne ([`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5)):** Shared 3-way `OpacityClassifier` ([`src/material/opacity_classifier.{hpp,cpp}`](../src/material/opacity_classifier.hpp)) classifies `stoat_outfit01` knitwear as `OpaqueFabric` and applies a derived matte yarn `solidRoughnessFloor` repairing baked `0.00`-roughness mip-0 knit pores (eliminating white mirror pinpricks while preserving refractive glassware and backlit skylights), paired with a `< 1.5 cm` non-opaque `BasisCurves` self-shadow acne skip in `gi_rt_helpers.glsl`.
- **Viewport-Wide Zero-Boiling Stability across Native `1.0×`, `TAAU 0.67×`, and `TAAU 0.50×` ([`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33), [`#34`](https://github.com/predator17/usd_vulkan_engine/issues/34), [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35)):** Eliminates glossy metallic/non-metallic & 53-light boiling (FP32 `rgba32f` denoiser with 3D-RGB `5×5` shift detector, 4-det + 2-stratum QMC CDF + Veach VNDF-MIS + refractive glass exit shading, deterministic 4-phase `stride=2` `SurfaceCache`, deterministic 3-pass prefix-sum `GpuFrustumCuller`, static volumetric IGN suppression), eliminates sub-pixel `BasisCurves` fur & knitwear TAAU sparkle (render-scale-aware ribbon floor in `gbuffer.vert`, neutral curve mip bias in `gbuffer.frag`, `temporal_upscale.comp` stationary convergence & 4-tap `±2` static-curve bracket), and eliminates post-TAAU selection outline crawl via display-resolution `rgba16f` `selection_mask_taau.comp` (`0.00 ms` idle/Native).

### 6.4 Verified ALab Launch Commands

Always pass `--frame 1004 --pause` from startup for deterministic static-frame captures (`>= 32` frames for headless convergence):

```bash
# Interactive 1080p TAAU 0.67x — ACES e0.85 hero establishing view
./build/gcc15-release/src/app/usd_vulkan_engine \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --pause --max-tex-dim 2048 \
  --tonemap aces --exposure 0.85 --upscaler taau --upscale-scale 0.67 --no-validation

# Headless 1080p TAAU 0.67x AgX e1.0 skylight GI view (mk020_0030)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 40 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap agx --exposure 1.0 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera mk020_0030 --frame 1004 --pause --max-tex-dim 2048 --no-validation \
  --screenshot /tmp/alab_skylight_gi.png

# Headless 1080p TAAU 0.67x workbench refractive glassware view (mk020_0080)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 40 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap aces --exposure 0.85 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera mk020_0080 --frame 1004 --pause --max-tex-dim 2048 --no-validation \
  --screenshot /tmp/alab_workbench_glassware.png

# Raw untailored Stage-A EXR load (ACEScg -> Linear Rec.709 on the fly)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 8 \
  --width 960 --height 540 --scene data/external/alab/alab_techvars/ALab/entry.usda \
  --camera renderCam --frame 1004 --pause --max-tex-dim 256 --acescg-exr --exposure 0.85 \
  --screenshot /tmp/alab_raw_exr.png
```
