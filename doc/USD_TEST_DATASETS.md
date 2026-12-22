# USD, OpenPBR, MaterialX & Hybrid-RT Lumen GI Test Datasets

**Target Stack:** OpenUSD `v26.11.1` (`usdMtlx` & `usdVol` enabled), ASWF MaterialX `v1.39.6` (`MaterialXGenGlsl` / `VkShaderGenerator`), OpenPBR Surface `v1.1.2`, LunarG Vulkan SDK `1.4.370.0` (`VK_KHR_ray_query`, `VK_KHR_acceleration_structure`), NVIDIA GeForce RTX 3080 (10 GB VRAM).

---

## 1. Two-Tier Storage & Verification Strategy

To keep the Git repository lightweight while supporting comprehensive unit, radiometric, lookdev, and production-scale stress testing, test assets are split into two strict tiers:

1. **Tier-1 (Git-Committed Synthetic Verification Suite — `461.58 KiB` total, `< 500 KiB` budget):**
   - **10 pure-ASCII `.usda` files + 1 MaterialX `v1.39` `.mtlx` file** committed under [`data/`](../data/) (`data/spinning_cube.usda`, `data/walk_cycle.usda`, `data/scenes/01..06`, `data/scenes/lib/*`, `data/materials/procedural_showcase.mtlx`).
   - Zero large binary blobs, zero third-party license restrictions, deterministic `UsdGeomCamera` rigs (explicit `float verticalAperture = 24` on Scenes `01..06`), strict `UsdLuxDistantLight` `bool inputs:normalize = true`, `metersPerUnit = 1.0`, `upAxis = "Y"`, and dual `MaterialXConfigAPI` (`ND_open_pbr_surface_surfaceshader`) + `UsdPreviewSurface` shader bindings.
   - **Mandatory CI Gate:** Every committed `.usda` file MUST pass `usdchecker --strict` with **0 errors / 0 warnings**, `data/materials/procedural_showcase.mtlx` MUST validate and compile cleanly via `MaterialX::VkShaderGenerator` -> `shaderc`, and total size MUST stay `<= 500 KiB` (checked automatically in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) Job 4).
2. **Tier-2 (Gitignored Industry Datasets under `data/external/`):**
   - Managed exclusively via [`scripts/download_usd_test_assets.sh`](../scripts/download_usd_test_assets.sh) and checksummed against [`data/external/manifest.sha256`](../data/external/manifest.sha256).
   - Organized into three reproducible packs: **`minimal`** (~200 MB, 100% permissive CI pack), **`standard`** (~13.5 GB, RTX 3080 lookdev + GI pack), and **`full`** (30–50+ GB, studio composition + massive TLAS stress pack).
   - Non-permissive / EULA-gated datasets are NEVER committed or mirrored; they require explicit CLI acknowledgment flags (`--accept-aswf-license`, `--accept-pixar-eula`, `--accept-noncommercial`) or manual drop-in into `data/downloads/` (gitignored).

---

## 2. Tier-1 Git-Committed Synthetic Verification Suite (`461.58 KiB`)

| File | Size | Role & Schemas Exercised | Automated CPU / GPU Ground-Truth Assertions |
| --- | ---: | --- | --- |
| [`data/spinning_cube.usda`](../data/spinning_cube.usda) | `4.6 KiB` | Default demo cube: valid `UsdGeomMesh`, CCW quads/tris, face-varying UVs, `MaterialBindingAPI`, `xformOp:rotateY.timeSamples` (`0..100` frames, `0°..360°`), dual OpenPBR + `UsdPreviewSurface`, `UsdLux` (`normalize=true`) + `MainCamera`. | `usdchecker --strict` clean; valid animated Y-rotation over `0..100` @ 24 fps; single watertight 6-face mesh. |
| [`data/walk_cycle.usda`](../data/walk_cycle.usda) | `29.2 KiB` | Valid `UsdSkelRoot`, 19-joint `Skeleton` (hierarchical slash-delimited `uniform token[] joints`, `bindTransforms`, `restTransforms`), `SkelAnimation` (`quatf[] rotations`, `float3[] translations`, `half3[] scales` over frames `0..24`), and skinned humanoid `Mesh` with `primvars:skel:jointIndices`/`jointWeights`. | `usdchecker --strict` clean; `UsdSkelCache` resolves 19 joints + 4-bone/vertex skinning weights summing to `1.0`; CPU vs GPU compute skinning (`--gpu-skinning`) parity `<= 1e-4` + in-place BLAS refit. |
| [`data/scenes/01_cornell_box_gi.usda`](../data/scenes/01_cornell_box_gi.usda) | `40.4 KiB` | Canonical 2m Cornell Box (`Floor`, `Ceiling`, `BackWall`, red `LeftWall`, green `RightWall`, rotated `TallBox` & `ShortBox`, `DiffuseSphere`, conductor `ChromeSphere`, pure-emissive blue `EmissiveSideStrip` @ `2500` nits, downward `CeilingRectLight`, `verticalAperture=24`). | 2nd-bounce ceiling ROI (`R/G > 1.15`, `lum > 0.02 * backwall`), red/green box color bleeding (`R/G >= 1.35`, `G/R >= 1.25`), emissive-only corner blue bounce (`B/R >= 1.60`), crisp chrome sphere RT reflections. |
| [`data/scenes/02_openpbr_calibration_matrix.usda`](../data/scenes/02_openpbr_calibration_matrix.usda) | `131.7 KiB` | 8×6 OpenPBR Surface `v1.1.2` matrix (**48 UV spheres** + **6 grazing `45°` tiles** + high-contrast refraction checkerboard backdrop): sweeps `base_metalness`, `specular_roughness`, `specular_ior`, `transmission_weight`, `coat_weight` (`coat_darkening=1`), `fuzz_weight`, `thin_film_weight`/`thin_film_thickness` (μm), and `emission_luminance` (0–10,000 nits). | Monotonic lobe progression across all 8 rows; Row 2 normal-incidence Fresnel matches $F_0=((n-1)/(n+1))^2$ within ±10%; Row 5 rim-to-center ratio increases monotonically; Row 7 linear HDR `Col 5 / Col 1 ≈ 1000 ± 1%`. |
| [`data/scenes/03_materialx_nodegraph_showcase.usda`](../data/scenes/03_materialx_nodegraph_showcase.usda) + [`data/materials/procedural_showcase.mtlx`](../data/materials/procedural_showcase.mtlx) | `54.7 KiB` + `10.6 KiB` | 4 pedestals with chamfered cube + sphere pairs exercising 4 procedural MaterialX `v1.39` graphs: `Mtlx_ProceduralChecker`, `Mtlx_FractalNoiseMarble`, `Mtlx_NormalPerturbedBrushed` (bumped `geometry_normal` under smooth `geometry_coat_normal`, `ND_normalmap_float` without `space` input), and `Mtlx_LayeredPatinaCopper` (metal-to-dielectric patina transition). | `procedural_showcase.mtlx` compiles via `MaterialX::VkShaderGenerator` -> `shaderc` AND live G-Buffer specialization (`--mtlx-live-shaders`) with 0 errors; inline `UsdShadeNodeGraph` + external `.mtlx` metadata verified; dual normal separation visible on Pedestal 3. |
| [`data/scenes/04_usd_composition_instancing.usda`](../data/scenes/04_usd_composition_instancing.usda) + [`data/scenes/lib/prop_unit.usda`](../data/scenes/lib/prop_unit.usda) + [`data/scenes/lib/material_variants.usda`](../data/scenes/lib/material_variants.usda) | `58.5 KiB` + `39.9 KiB` + `4.1 KiB` | Sublayer (`material_variants.usda`), Reference & Payload (`prop_unit.usda` with `UsdGeomSubset` `materialBind` partition), `shadingVariant` & `lodVariant` (`high`=512 tris, `low`=48 tris), 3-level animated `OrbitRig` (`0..120` frames), 4 scenegraph instances (`instanceable=true`), `UsdGeomPointInstancer` (100 instances with `float3[] scales`, `quath[] orientations`, `invisibleIds=[0,99]` -> **98 visible**, 2 prototypes; 113 total GPU instances), and pure `UsdPreviewSurface`-only `PreviewFallbackHero`. | `LoadNone` vs `Load()` payload delta; `lodVariant` triangle count `512` vs `48`; analytical world-transform match `<= 1e-5` at `t=0,30,60,90,120`; 98 visible PointInstancer instances / 2 BLASes; 4 scenegraph instances / 1 BLAS; GPU frustum culling (`vkCmdDrawIndexedIndirectCount`) ON vs OFF parity. |
| [`data/scenes/05_lumen_gi_alcove_corridor.usda`](../data/scenes/05_lumen_gi_alcove_corridor.usda) | `65.8 KiB` | Dynamic Lumen-GI stress architecture: Sunlit Entry Hall (`Z=4` window aperture + terracotta bounce floor), 90° baffle wall (`X=5.0, Z∈[1.8,4.0]`), zero-direct Rear Alcove with calibration spheres, sealed Thin-Wall Chamber (`0.10 m` wall against `8000` nits magenta panel), `MovingBeacon` (`5000` nits cyan, `t=0..120`), animated `WindowShutter` (closes `t=72..96`), and 3 cameras (`Cam_AlcoveIndirect`, `Cam_CorridorOverview`, `Cam_SealedChamber`). | Off-screen terracotta indirect bounce (`lum > 0.015`, `R/B >= 1.20`) at `t=0`; moving cyan beacon shifts alcove (`B/R >= 1.50`, `>= 4x`) at `t=60` and decays `< 5%` within `<= 32` frames; shutter drop `>= 95%` at `t=115`; sealed chamber `< 0.005` light leak. |
| [`data/scenes/06_curves_points_volumes.usda`](../data/scenes/06_curves_points_volumes.usda) | `22.0 KiB` | `GroundPlane`, `SunLight` (`DistantLight`, `normalize=true`), `WarmFillRectLight` (`RectLight`), `MainCamera` (`verticalAperture=24`), **`FurTuftBundle`** (`UsdGeomBasisCurves`: 28 cubic BSpline strands), **`LuminousParticles`** (`UsdGeomPoints`: 48 multi-colored varying-width points), and **`CloudPlume`** (`UsdVolVolume` + `UsdVolOpenVDBAsset` `DensityField` & `EmissionField`). | `usdchecker --strict` clean; Bishop-frame tubular curve tessellation + icosahedron point splats + OpenVDB field extraction & `VolumetricPass` 3D raymarch ON vs OFF scattering delta verified on RTX 3080. |

---

## 3. Tier-2 Industry Dataset Catalog (December 2026)

### 3.1 Category A — ASWF OpenUSD Working Group & MaterialX / OpenPBR Reference Suites

| Dataset ID | Name & Official Source | Pinned Ref / Tag | License | Approx. Size | Schemas & Subsystems Validated | RTX 3080 (10 GB) | Tier |
| --- | --- | --- | --- | ---: | --- | --- | :---: |
| `usd-wg-assets` | **ASWF `usd-wg/assets`** ([github.com/usd-wg/assets](https://github.com/usd-wg/assets)) — `StandardShaderBall`, `Teapot`, `OpenChessSet`, `schemaTests`, `BrainStem.usdz`, `CesiumMan.usdz` | `091bb5c6f8eb` | Apache-2.0 / CC BY 4.0 | ~150 MB | `UsdGeom` primitives/subdivs/transforms, `GeomSubset`, Payloads, Variants, DrawModes, `UsdMtlx`, `UsdSkel` `primvars:normals` (`BrainStem.usdz`), USDZ embedded `ArAsset` textures (`CesiumMan.usdz`), ACEScg EXR | Trivial (< 0.5 GB VRAM) | `minimal` |
| `materialx-resources` | **ASWF MaterialX `v1.39.6` Resources** ([github.com/AcademySoftwareFoundation/MaterialX](https://github.com/AcademySoftwareFoundation/MaterialX)) | `v1.39.6` | Apache-2.0 | ~35 MB (sparse) | `libraries/`, `Examples/OpenPbr/*.mtlx` (8 reference OpenPBR materials), `Geometry/`, `Lights/` HDRIs, `VkShaderGenerator` parity | Trivial (< 0.2 GB VRAM) | `minimal` |
| `openpbr-spec` | **ASWF OpenPBR Reference Spec** ([github.com/AcademySoftwareFoundation/OpenPBR](https://github.com/AcademySoftwareFoundation/OpenPBR)) | `v1.1.2` | Apache-2.0 | ~20 MB | Reference `open_pbr_surface.mtlx` nodedef, layering spec, parameter bounds & energy-conservation baselines | N/A (spec + defs) | `minimal` |
| `openpbr-playground` | **ASWF DPEL OpenPBR Shader Playground** ([dpel.aswf.io/openpbr-shader-playground/](https://dpel.aswf.io/openpbr-shader-playground/), [GitHub](https://github.com/DigitalProductionExampleLibrary/OpenPBRShaderPlayground)) | `v1.1` (`50afea120244`) | ASWF Digital Assets License v1.1 | **1.94 GB** | `ND_open_pbr_surface_surfaceshader` (fuzz, thin-walled, metals, glass, emissives), `UsdMtlx`, interior bounce | Excellent (~1.5–2.5 GB VRAM) | `standard` |

### 3.2 Category B — Architectural GI, Lookdev & Production USD Scenes

| Dataset ID | Name & Official Source | Pinned Ref / Version | License | Approx. Size | Schemas & Subsystems Validated | RTX 3080 (10 GB) | Tier |
| --- | --- | --- | --- | ---: | --- | --- | :---: |
| `moore-lane` | **Intel "4004 Moore Lane"** ([dpel.aswf.io/4004-moore-lane/](https://dpel.aswf.io/4004-moore-lane/)) | `v1.2.0` | ASWF Digital Assets License v1.1 | **7.7 GB** | Multi-room interior + exterior, thin walls, recessed lights, deep indirect bounce, `PointInstancer` foliage, `UsdPreviewSurface` | Fits well (~4–6 GB VRAM w/ BCn/mips) | `standard` |
| `intel-sponza` | **Intel Sponza Atrium 2.0 (USD)** ([intel.com/graphics-research/samples](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html)) | `2022+` Base (+ optional Curtains, Ivy, Trees, Candles) | Intel Open Research Samples License | **3.71 GB** (+6.9 GB add-ons) | Native USD courtyard GI, colored curtain bleed, emissive candle GI, alpha-tested foliage any-hit RT | Fits well (~2–3 GB base; ~6–7 GB full) | `standard` |
| `alab` | **ASWF DPEL Netflix Animation Studios / Animal Logic ALab** ([dpel.aswf.io/alab/](https://dpel.aswf.io/alab/), [GitHub](https://github.com/DigitalProductionExampleLibrary/ALab)) | `v2.3.0` + `v2.2.0` packages (non-3DGS) | ASWF Digital Assets License v1.1 | **`101 GiB` archives → `99 GiB` pristine `alab_full/`** (`11 GiB` Stage A `alab_techvars/`); **tailored: `2.69 GiB` tex disk (`5.9 GiB` dir)** | 300+ studio assets, 3,244 layers, `28.81M` instanced tris, `6,854` tiled EXR UDIMs (`1001..1111`), 53 lights, 28 cameras, 338 animated geocaches, 12 animated fur/cloth `BasisCurves` (`843.4K` segs/f plush hero) | **Verified Zero-Flicker GT Match** (`2.57 GiB` active tex VRAM, `4.55–4.99 GiB` VMA, **`38.0 FPS`** 720p TAAU / **`19.04 FPS`** 1080p TAAU post-RCAS, `MAD 0.551/255`, `0.022%` GI pumping, `0` val errors) | `full` / external symlink |
| `pixar-samples` | **Pixar OpenUSD Samples** (`Kitchen_set`, `PointInstancedMedCity`, `UsdSkelExamples`) ([openusd.org/release/downloads.html](https://openusd.org/release/downloads.html)) | Official Pixar packages | **Pixar USD Asset EULA** (non-commercial eval only; no redistribution) | ~100–170 MB | Canonical composition arcs, `PointInstancer` city BLAS/TLAS reuse, `UsdSkel` + `BlendShape` | Excellent (< 1 GB VRAM) | Optional (`--accept-pixar-eula`) |
| `caldera` | **Activision Call of Duty: Caldera USD** ([github.com/Activision/caldera](https://github.com/Activision/caldera)) | `v1.0.1` (`03feaa1886c0`) | Activision Non-Commercial Use License | **~4.0 GB** | Geometry-only 5M+ meshes / 28M+ prims, heavy instancing — extreme BLAS/TLAS & GPU culling scaling | Tile/chunk streaming required | `full` (`--accept-noncommercial`) |
| `gltf-pbr-samples` | **Khronos `glTF-Sample-Assets` PBR Calibration Subset** ([github.com/KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets), convertible via [`pablode/guc`](https://github.com/pablode/guc)) | `6927e3f72051` | CC0 / CC BY 4.0 / MIT | ~150 MB (sparse) | `DamagedHelmet`, `TransmissionTest`, `IridescenceLamp`, `SheenChair`, `ClearCoatTest`, `DragonAttenuation` | Trivial (< 0.5 GB VRAM) | `full` |
| *Manual Reference* | **Amazon Lumberyard Bistro (ORCA)** ([developer.nvidia.com/orca/amazon-lumberyard-bistro](https://developer.nvidia.com/orca/amazon-lumberyard-bistro)) | ORCA FBX -> USD via Blender/`guc` | **CC BY 4.0** | ~3.0 GB | ~2.8M exterior + ~1.0M interior tris, emissive streetlamps, alpha-masked foliage | Excellent (~2.5–4 GB VRAM) | Drop-in manual |
| *Manual Reference* | **Disney Moana Island Scene (USD)** ([disneyanimation.com/resources/moana-island-scene/](https://www.disneyanimation.com/resources/moana-island-scene/)) | Official USD package | Disney Research License | **15 GB** | Tens of millions of `PointInstancer` foliage instances (requires fallback OpenPBR override) | Out-of-core streaming / LOD required | Drop-in manual |
| *Manual Reference* | **NVIDIA Omniverse USD Sample Scenes** (*Old Attic* 26 GB, *da Vinci's Workshop* 67 GB) ([docs.omniverse.nvidia.com/usd/latest/usd_datasets/](https://docs.omniverse.nvidia.com/usd/latest/usd_datasets/index.html)) | Official Pack | NVIDIA Omniverse EULA | 26–67 GB | Multi-shot studio composition, skylight bounce GI (uses MDL; needs `UsdPreviewSurface`/OpenPBR fallback) | Single-shot + texture streaming | Drop-in manual |

---

## 4. Engine Subsystem Test Matrix (Tier-1 vs. Tier-2)

| Engine Subsystem | Tier-1 Committed Gate (CI / Fast) | Tier-2 Primary Benchmark | Tier-2 Scale / Stress Test |
| --- | --- | --- | --- |
| **OpenUSD Composition, Payloads & Variants** | `04_usd_composition_instancing.usda` | `usd-wg-assets` (`Teapot`, `schemaTests`) + Pixar `Kitchen_set` | ASWF `ALab` (`v2.3.0`) |
| **OpenPBR Surface BSDF (All 8 Lobes)** | `02_openpbr_calibration_matrix.usda` | `materialx-resources` (`Examples/OpenPbr/`) + `openpbr-playground` | `usd-wg-assets` (`StandardShaderBall`, `OpenChessSet`) |
| **MaterialX Procedural `NodeGraph` + Live G-Buffer ShaderGen** | `03_materialx_nodegraph_showcase.usda` + `procedural_showcase.mtlx` | `materialx-resources` (`v1.39.6`) | `gltf-pbr-samples` via `guc` |
| **Hybrid RT Lumen-GI (Multi-Bounce, Color Bleed, Emissives)** | `01_cornell_box_gi.usda` | `intel-sponza` (Base + Curtains + Candles) | `moore-lane` (`v1.2.0`), Bistro (CC BY 4.0) |
| **Dynamic Lumen-GI (Off-Screen Cache, Motion, Light Leaks)** | `05_lumen_gi_alcove_corridor.usda` | `moore-lane` (`v1.2.0` thin walls & recessed fixtures) | NVIDIA *Old Attic* |
| **Hardware RT BLAS/TLAS, `PointInstancer` & GPU Culling** | `04_usd_composition_instancing.usda` (98/100 instances, 113 GPU draws) | Pixar `PointInstancedMedCity` | Activision `caldera`, Disney *Moana* |
| **`UsdSkel` Skinning (CPU/GPU + `primvars:normals`) & USDZ `ArAsset`** | `data/walk_cycle.usda` (19 joints, CPU & `--gpu-skinning` + BLAS refit) | `usd-wg-assets` (`BrainStem.usdz`, `CesiumMan.usdz`), Pixar `UsdSkelExamples` | ASWF `ALab` characters |
| **`UsdGeomBasisCurves`, `UsdGeomPoints` & `UsdVolVolume`** | `06_curves_points_volumes.usda` (28 cubic strands, 48 points, 3D cloud plume) | ASWF `ALab` hair/fur & curves | Studio OpenVDB volumes |

---

## 5. Quick Usage: `scripts/download_usd_test_assets.sh`

```bash
# Inspect catalog, tiers, licenses, and local install status
./scripts/download_usd_test_assets.sh --list

# Preview actions & disk-space preflight without downloading
./scripts/download_usd_test_assets.sh --tier minimal --dry-run

# Download CI-safe permissive minimal tier (~200 MB) into data/external/
./scripts/download_usd_test_assets.sh --tier minimal

# Download RTX 3080 lookdev + GI standard tier (~13.5 GB)
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license

# Verify installed datasets against pinned SHAs and data/external/manifest.sha256
./scripts/download_usd_test_assets.sh --verify

# Force direct connection (bypass local proxy auto-detection)
./scripts/download_usd_test_assets.sh --tier minimal --no-proxy
```

For portal-gated packages (e.g., Pixar EULA downloads, Intel Sponza web links, Disney Moana, Amazon Bistro), download the official archive via browser into `data/downloads/` (gitignored) and re-run `./scripts/download_usd_test_assets.sh --dataset <name>` to verify checksums, guard against HTML error pages, and extract cleanly into `data/external/<name>/`.

---

## 6. Production Stress-Test: ASWF ALab (v2.3.0 / v2.2.0 Non-3DGS) & RTX 3080 Tailoring Pipeline

`usd_vulkan_engine` is end-to-end verified on the complete non-3DGS **ASWF DPEL Netflix Animation Studios / Animal Logic ALab** production scene (`v2.3.0` + `v2.2.0` packages, licensed under the **ASWF Digital Assets License v1.1**). ALab is **never committed or vendored** — it resides externally at `/mnt/wd_hdd_18t/rd/assets/alab` and is linked via the explicitly gitignored symlink `data/external/alab`.

### 6.1 Pristine Non-3DGS Package Breakdown (`101 GiB` Archives → `99 GiB` `alab_full/`)

| Archive / Tree | Verified Size | Contents & Notes |
| --- | ---: | --- |
| `v2.3.0.zip` | `2,016,093,878 B` | Core ALab structure, 300+ assets, shots, shaders, `3,244` composed USD layers (`metersPerUnit = 0.01`, `Y`-up, `24 fps`, frames `1004..1057`). |
| `alab-cameras.v2.2.0.zip` | `529,804 B` | 28 authored production & trailer `UsdGeomCamera` rigs (`renderCam`, `mk020_0030`, `mk020_0080`, `mk020_0280`, etc.). |
| `alab-techvars.v2.2.0.zip` | `9,609,335,555 B` | Stage A 1K tiled/mipmapped EXR texture set (`6,831 × 1024×1024` + 3 HDRIs = `6,834` EXRs, `7.486 GiB`). |
| `alab-procedurals.v2.2.0.zip` | `19,458,037,437 B` | Stage B `baked_procedurals/` (`23 GiB` unpacked): 12 animated cubic BSpline `UsdGeomBasisCurves` prims (`4,192,097` curves / `17,802,482` segs at frame `1004`) + 22 EXR textures (`135.24 MiB`). |
| `alab-textures.v2.2.0.zip` | `76,693,521,526 B` | Stage B 4K Texture Pack (`73.494 GiB` EXR data: `6,775 × 4096×4096` + `56 × 1024×1024` + 3 HDRIs, 100% `64×64` tiled half-float zip-compressed mipmapped EXRs across `rgb.R`, `rgb.R,G,B`, `R,G,B,A`). |
| **3DGS Exclusion** | *Excluded* | `alab-splatdata.v2.3.0.zip` is NOT downloaded, and all 6 bundled 3DGS files from `v2.3.0.zip` (`alab_{hdr,sdr}_splat.{ply,usdc}`, `alab_splat*.usda`, `1.885 GB`) are excluded from both extracted trees (`0` splat/ply files). |
| **Stage A (`alab_techvars/`)** | `11 GiB` | Pristine untouched Stage A baseline (`entry.usda`: 1K EXRs, placeholder `baked_procedurals`, 28 cameras, 53 visible lights). |
| **Stage B (`alab_full/`)** | `99 GiB` | Pristine untouched full non-3DGS dataset (`entry.usda`: 4K Texture Pack + full 23 GiB `baked_procedurals`). |

### 6.2 Reproducible RTX 3080 Tailoring Pipeline (`scripts/tailor_alab.py` + `scripts/bc_encode.cpp`)

To run the full `99 GiB` Stage-B ALab (4K hero assets + 23 GiB animated fur/cloth) at ground-truth look-dev fidelity inside **10 GB VRAM** without modifying the pristine source tree, run [`scripts/tailor_alab.py`](../scripts/tailor_alab.py), which automatically compiles and loads the zero-dependency C++20 block compressor [`scripts/bc_encode.cpp`](../scripts/bc_encode.cpp):

```bash
# Link external ALab directory (gitignored)
ln -sfn /mnt/wd_hdd_18t/rd/assets/alab data/external/alab

# Tailor Stage B (alab_full/ -> alab_tailored/): 99 GiB -> 2.69 GiB tex disk / 2.57 GiB active tex VRAM
# (--tier hero defaults to --curve-budget 850000 and --lookdev-screens; pass --no-lookdev-screens to disable)
python3 scripts/tailor_alab.py \
  --source data/external/alab/alab_full \
  --output data/external/alab/alab_tailored \
  --tier hero --curve-budget 850000 --threads 16
```

**What `scripts/tailor_alab.py` + `scripts/bc_encode.cpp` produce (`317.5 s` clean re-encode; `--skip-existing` validates every DDS header & mipchain via `validate_dds_file()`):**
- **Non-destructive hardlinked mirroring & full USD rewrite:** Hardlinks `6,684` untouched USD/geometry/animation files (zero extra geometry bytes on the same filesystem) with real directory inodes inside `--output`, and rewrites EXR → DDS asset paths across surfacing layers, `baked_procedurals/materials.usda`, `prim_spec.variantSets`, and `timeSamples` (failing non-zero if any required tailored texture is missing).
- **Hardware BC7 / BC4 / BC6H DDS DX10 (`6,854 + 4` look-dev textures → `2.57 GiB` active GPU texture VRAM `<= 2.75 GiB` budget / `2.68 GiB` incl. AO, `2.69 GiB` texture disk, `5.9 GiB` total dir incl. hardlinks & 54-frame curves):**
  - `bc_encode.cpp` uses fixed `floatToUnsignedHalf()` carry (`+`, eliminating odd-exponent HDR halving) and max-energy bbox/covariance PCA endpoint seeding (zero red-green/opposing-normal block collapse), compiling cleanly under `-O3 -march=native -std=c++20 -Wall -Wextra -shared -fPIC` into `/tmp/usd_vk_bc_encode_<hash>.so`.
  - **Foreground story props promoted to `2048px` BC7 `surfaceColor` (`1024px` `ntu`):** `decor_foam_hand`, `decor_helmet_head01`, `toy_box02`, `toy_box03`, `toy_curly_surgery`, `furniture_blackboard01`, `furniture_workbench01` (+`1024px` roughness), and `electronics_oscilloscope01`; **`1024px` BC7:** `electronics_portable_tv01`, `structure_roof` (+`1024px` opacity), and `chemistry_beaker01..03`.
  - `surfaceColor` → ACEScg (AP1) → Linear Rec.709 → sRGB, V-flip, linear-space mipchain, **`BC7_UNORM_SRGB`** (DXGI 99); `ntu` (normals) → UV-gutter repair (`(0.5, 0.5, 1.0)`), unit-renormalized mipchain, V-flip, **`BC7_UNORM`** (DXGI 98); `roughness`/`metallic`/`opacity`/`ao` → **`BC4_UNORM`** (DXGI 80); `DomeLight` HDRI (`8000×4000 → 2048×1024`) → **`BC6H_UF16`** (DXGI 95).
  - **Strict Validation (`5,775/5,775` DDS, `0/1,083` NaN IORs):** Every encoded DDS file passes 148-byte DX10 header + mipchain byte-size validation (`0` truncated), and `write_clean_ior_exr()` fills UV gutters with per-tile surface median IOR (`0/1,083` NaN/Inf IOR files, recording `representative_ior_by_entity` in `tailor_manifest.json`, e.g., `furniture_workbench01 = 1.3496`, `chemistry_beaker01/02 = 1.4893`, `decor_foam_hand = 1.4102`).
- **Plush Fur & Seamless Knit `baked_procedurals` (`23 GiB → 590.9 MiB`, 39.8× disk reduction):**
  - Adaptively decimates all `12/12` animated `UsdGeomBasisCurves` prims across frames `1004..1057` from `4,192,097` curves / `17,802,482` segs down to **`129,382` curves / `843,444` segs/frame** (`--curve-budget 850000`): **`weave_Sweater/WeaveOrKnit` `stride=1`** (`181,713` segs, native `0.085 cm` yarn), **`alfro_tail_main` `stride=1`** (`24,780` segs, min width floored `0.025 cm`), `alfro_body_main` (`346,821` segs, `3.5×` denser), `weave_Sweater/Fuzz` (`63,432` segs, `2.05×`), and `alfro_body_short` (`44,872` segs, `1.85×`).
  - Synthesizes vertex-interpolated `primvars:st` directly from `surfaceU`/`surfaceV`, strips Houdini groom-debug `primvars:displayColor`, binds all procedural `.dds` materials (`./textures/...<UDIM>.dds`), and fixes upstream Remi material binding.
- **Optional Non-Destructive Look-Dev Screen Overrides (`--lookdev-screens`, default ON; pass `--no-lookdev-screens` to disable):**
  - Public ASWF ALab omits the private RenderMan Glimpse `lightMap` / emissive shaders that drove the illuminated oscilloscope and portable TV screens in Animal Logic's reference still. When `--lookdev-screens` is enabled, `tailor_alab.py` authors strictly non-destructive external overrides inside `alab_tailored/` (leaving pristine `alab_full/` 100% untouched and recording `lookdev_screen_overrides: true` in `tailor_manifest.json`):
    - `electronics_oscilloscope01`: glowing green phosphor `(0.45, 1.0, 0.42)` wireframe hypercube derived from ALab's own `surfaceColor.1001` on `screen_M_geo` + clear glossy `screenGlass_M_geo` (`opacity=0.06, roughness=0.04`).
    - `electronics_portable_tv01`: `1024×1024` BC7 `"ANIMAL LOGIC COLOUR"` Test Card F (aligned to `screen01_M_geo` visible UVs `v <= 0.916`) wired to `diffuseColor` + `emissiveColor` + clear glossy `screenGlass01_M_geo` (`opacity=0.06, roughness=0.04`).
- **Generated Entry Points (`alab_tailored/ALab/`):**
  - `entry_tailored_realtime.usda` — Complete production scene (all 300+ assets, 2K hero + foreground prop BC7, 28+ cameras, 53 lights, **+ all 12 plush tailored animated fur/cloth curves**).
  - `entry_tailored_no_fur.usda` — Clean A/B baseline without `baked_procedurals`.

### 6.3 Verified Final Round-4 RTX 3080 Telemetry & Ground-Truth Comparison

Measured on native Rocky Linux 9.9, NVIDIA GeForce RTX 3080 (10 GB VRAM, Driver `595.99.02`), LunarG Vulkan SDK `1.4.370.0`, full Stage-B `entry_tailored_realtime.usda` (`--max-tex-dim 2048`, `droppedMips = 0`, `texVRAM = 2,652.59 MB`, `geo+BLAS = 1,726.00 MB`, **`validationErrors = 0`** with Vulkan `1.4.370.0` validation ON):

#### Performance, VRAM & Zero-Flicker Temporal Stability (`renderCam`, frame `1004`)

| Mode | Resolution | `avgFrame` | **FPS** | `gpuTotal` | `totalVMA` | `peakRSS` | Temporal Flicker (`f22..f24` RGB MAD / `%px>3`) | Whole-Room GI Luma Pumping |
| --- | --- | ---: | ---: | ---: | ---: | ---: | --- | --- |
| Native 720p (Zero-Flicker) | `1280×720` | `50.2 ms` | **`19.9`** | — | `4,672 MB` | — | **`0.685/255`** *(baseline `6.61`, **9.6×↓**)* / **`5.33%`** *(baseline `60.1%`, **11.3×↓**)*, `p99=13.0` | **`0.046%`** *(baseline `20.0%`, **435×↓**)* |
| **TAAU `0.67×` 720p** | `1280×720` | **`26.3 ms`** | **`38.0`** | — | `4,549 MB` | — | **`0.551/255`** *(baseline `6.78`, **12.3×↓**)* / **`4.00%`** *(baseline `58.4%`, **14.6×↓**)*, `p99=9.0` | **`0.022%`** *(baseline `21.0%`, **950×↓**)* |
| Native 1080p | `1920×1080` | `107.19 ms` | **`9.3`** | `113.55 ms` | `4,985.67 MB` | `4,395.34 MB` | `wb_top` spatial HF `lap4 = 6.71` (`2.3×` smoother) | — |
| **TAAU `0.67×` 1080p (Post-RCAS)** | `1920×1080` | **`52.53 ms`** | **`19.04`** *(`2.04×`)* | `56.05 ms` *(`Upscale=0.22 ms`)* | `4,706.55 MB` | `4,396.50 MB` | Flat walls `0.86 / 1.09` (**2× cleaner than GT `1.81 / 2.22`**); `wb_top` **`2.31`** (**cleaner than GT `3.24`**) | `+10.5%` fine text sharpness post-RCAS fix |

#### Whole-Frame & Look-Dev Ground-Truth Alignment (`renderCam` 3:2 `1500×1000`, frame `1004`, `f32`)

- **Whole-Frame Luminance & Color vs. Offline GT:**
  - **Offline GT (`2000×1333`):** `mean = 96.73`, `p50 = 98.26`, `p10 = 34.88`, `p95 = 192.3`, `<15 = 2.57%`, `RGB = [120.8, 93.1, 61.6]`.
  - **Engine ACES (`--tonemap aces --exposure 0.85`):** `mean = 101.95`, `p50 = 96.72`, `p10 = 23.56`, `p95 = 219.2`, `<15 = 5.74%`, `RGB = [133.1, 96.9, 59.6]` *(closest warmth & crimson/terracotta saturation)*.
  - **Engine AgX (`--tonemap agx --exposure 1.0`):** `mean = 107.04`, `p50 = 107.61`, `p10 = 37.55`, `p95 = 196.0`, `<15 = 3.68%`, `RGB = [131.7, 102.9, 74.8]` *(closest shadow floor & highlight roll-off)*.
- **Key Material & Framing Verification:** Exact USD `renderCam` `fovY = 52.87°` & `0.80°` roll; Stoat crimson sweater `RGB [156.9, 51.4, 42.7]` (`R/G = 3.05`) vs GT `[144.0, 40.4, 37.7]`; sunlit back wall amber `[161.9, 141.9, 86.9]` (blue `86.9` vs GT `87.2`); crystal-clear 8-bounce Snell refractive flasks/beakers & sharp oscilloscope/TV screens behind glass; **`validationErrors = 0`** under Vulkan `1.4.370.0`.

### 6.4 Verified ALab Launch Commands

```bash
# Interactive 1080p TAAU 0.67x (~19.04 FPS, post-RCAS, zero-flicker) — ACES e0.85 ground-truth match
./build/gcc15-release/src/app/usd_vulkan_engine \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 \
  --tonemap aces --exposure 0.85 --upscaler taau --upscale-scale 0.67 --no-validation

# Headless 1080p TAAU 0.67x AgX e1.0 hero render (best shadow floor & highlight roll-off)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 32 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap agx --exposure 1.0 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 --pause --no-validation \
  --screenshot /tmp/alab_1080p_taau_agx.png

# Close-up Stoat crimson knit & sunlit skylights (mk020_0280), wide windows (mk020_0030), workbench glassware (mk020_0080)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 24 \
  --width 1920 --height 1080 --tonemap aces --exposure 0.85 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera mk020_0280 --frame 1004 --max-tex-dim 2048 --pause \
  --screenshot /tmp/alab_stoat_closeup.png

# Raw untailored Stage-A EXR load (ACEScg -> Linear Rec.709 on the fly, 0 validation errors)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 8 \
  --width 960 --height 540 --scene data/external/alab/alab_techvars/ALab/entry.usda \
  --camera renderCam --frame 1004 --max-tex-dim 256 --acescg-exr --exposure 0.85 --pause \
  --screenshot /tmp/alab_raw_exr.png
```
