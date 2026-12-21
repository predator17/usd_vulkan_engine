# USD, OpenPBR, MaterialX & Hybrid-RT Lumen GI Test Datasets

**Target Stack:** OpenUSD `v26.11.1` (`usdMtlx` & `usdVol` enabled), ASWF MaterialX `v1.39.6` (`MaterialXGenGlsl` / `VkShaderGenerator`), OpenPBR Surface `v1.1.2`, Vulkan `1.3/1.4` (`VK_KHR_ray_query`, `VK_KHR_acceleration_structure`), NVIDIA GeForce RTX 3080 (10 GB VRAM).

---

## 1. Two-Tier Storage & Verification Strategy

To keep the Git repository lightweight while supporting comprehensive unit, radiometric, lookdev, and production-scale stress testing, test assets are split into two strict tiers:

1. **Tier-1 (Git-Committed Synthetic Verification Suite — `461.0 KiB` total, `< 500 KiB` budget):**
   - **10 pure-ASCII `.usda` files + 1 MaterialX `v1.39` `.mtlx` file** committed under [`data/`](../data/) (`data/spinning_cube.usda`, `data/walk_cycle.usda`, `data/scenes/01..06`, `data/scenes/lib/*`, `data/materials/procedural_showcase.mtlx`).
   - Zero large binary blobs, zero third-party license restrictions, deterministic `UsdGeomCamera` rigs, `metersPerUnit = 1.0`, `upAxis = "Y"`, and dual `MaterialXConfigAPI` (`ND_open_pbr_surface_surfaceshader`) + `UsdPreviewSurface` shader bindings.
   - **Mandatory CI Gate:** Every committed `.usda` file MUST pass `usdchecker --strict` with **0 errors / 0 warnings**, `data/materials/procedural_showcase.mtlx` MUST validate and compile cleanly via `MaterialX::VkShaderGenerator` -> `shaderc`, and total size MUST stay `<= 500 KiB` (checked automatically in [`.github/workflows/ci.yml`](../.github/workflows/ci.yml) Job 4).
2. **Tier-2 (Gitignored Industry Datasets under `data/external/`):**
   - Managed exclusively via [`scripts/download_usd_test_assets.sh`](../scripts/download_usd_test_assets.sh) and checksummed against [`data/external/manifest.sha256`](../data/external/manifest.sha256).
   - Organized into three reproducible packs: **`minimal`** (~200 MB, 100% permissive CI pack), **`standard`** (~13.5 GB, RTX 3080 lookdev + GI pack), and **`full`** (30–50+ GB, studio composition + massive TLAS stress pack).
   - Non-permissive / EULA-gated datasets are NEVER committed or mirrored; they require explicit CLI acknowledgment flags (`--accept-aswf-license`, `--accept-pixar-eula`, `--accept-noncommercial`) or manual drop-in into `data/downloads/` (gitignored).

---

## 2. Tier-1 Git-Committed Synthetic Verification Suite (`461.0 KiB`)

| File | Size | Role & Schemas Exercised | Automated CPU / GPU Ground-Truth Assertions |
| --- | ---: | --- | --- |
| [`data/spinning_cube.usda`](../data/spinning_cube.usda) | `4.6 KiB` | Default demo cube: valid `UsdGeomMesh`, CCW quads/tris, face-varying UVs, `MaterialBindingAPI`, `xformOp:rotateY.timeSamples` (`0..100` frames, `0°..360°`), dual OpenPBR + `UsdPreviewSurface`, `UsdLux` + `MainCamera`. | `usdchecker --strict` clean; valid animated Y-rotation over `0..100` @ 24 fps; single watertight 6-face mesh. |
| [`data/walk_cycle.usda`](../data/walk_cycle.usda) | `29.2 KiB` | Valid `UsdSkelRoot`, 19-joint `Skeleton` (hierarchical slash-delimited `uniform token[] joints`, `bindTransforms`, `restTransforms`), `SkelAnimation` (`quatf[] rotations`, `float3[] translations`, `half3[] scales` over frames `0..24`), and skinned humanoid `Mesh` with `primvars:skel:jointIndices`/`jointWeights`. | `usdchecker --strict` clean; `UsdSkelCache` resolves 19 joints + 4-bone/vertex skinning weights summing to `1.0`; CPU vs GPU compute skinning (`--gpu-skinning`) parity `<= 1e-4` + in-place BLAS refit. |
| [`data/scenes/01_cornell_box_gi.usda`](../data/scenes/01_cornell_box_gi.usda) | `40.4 KiB` | Canonical 2m Cornell Box (`Floor`, `Ceiling`, `BackWall`, red `LeftWall`, green `RightWall`, rotated `TallBox` & `ShortBox`, `DiffuseSphere`, conductor `ChromeSphere`, pure-emissive blue `EmissiveSideStrip` @ `2500` nits, downward `CeilingRectLight`). | 2nd-bounce ceiling ROI (`R/G > 1.15`, `lum > 0.02 * backwall`), red/green box color bleeding (`R/G >= 1.35`, `G/R >= 1.25`), emissive-only corner blue bounce (`B/R >= 1.60`), crisp chrome sphere RT reflections. |
| [`data/scenes/02_openpbr_calibration_matrix.usda`](../data/scenes/02_openpbr_calibration_matrix.usda) | `131.6 KiB` | 8×6 OpenPBR Surface `v1.1.2` matrix (**48 UV spheres** + **6 grazing `45°` tiles** + high-contrast refraction checkerboard backdrop): sweeps `base_metalness`, `specular_roughness`, `specular_ior`, `transmission_weight`, `coat_weight` (`coat_darkening=1`), `fuzz_weight`, `thin_film_weight`/`thin_film_thickness` (μm), and `emission_luminance` (0–10,000 nits). | Monotonic lobe progression across all 8 rows; Row 2 normal-incidence Fresnel matches $F_0=((n-1)/(n+1))^2$ within ±10%; Row 5 rim-to-center ratio increases monotonically; Row 7 linear HDR `Col 5 / Col 1 ≈ 1000 ± 1%`. |
| [`data/scenes/03_materialx_nodegraph_showcase.usda`](../data/scenes/03_materialx_nodegraph_showcase.usda) + [`data/materials/procedural_showcase.mtlx`](../data/materials/procedural_showcase.mtlx) | `54.6 KiB` + `10.6 KiB` | 4 pedestals with chamfered cube + sphere pairs exercising 4 procedural MaterialX `v1.39` graphs: `Mtlx_ProceduralChecker`, `Mtlx_FractalNoiseMarble`, `Mtlx_NormalPerturbedBrushed` (bumped `geometry_normal` under smooth `geometry_coat_normal`, `ND_normalmap_float` without `space` input), and `Mtlx_LayeredPatinaCopper` (metal-to-dielectric patina transition). | `procedural_showcase.mtlx` compiles via `MaterialX::VkShaderGenerator` -> `shaderc` AND live G-Buffer specialization (`--mtlx-live-shaders`) with 0 errors; inline `UsdShadeNodeGraph` + external `.mtlx` metadata verified; dual normal separation visible on Pedestal 3. |
| [`data/scenes/04_usd_composition_instancing.usda`](../data/scenes/04_usd_composition_instancing.usda) + [`data/scenes/lib/prop_unit.usda`](../data/scenes/lib/prop_unit.usda) + [`data/scenes/lib/material_variants.usda`](../data/scenes/lib/material_variants.usda) | `58.4 KiB` + `39.9 KiB` + `4.1 KiB` | Sublayer (`material_variants.usda`), Reference & Payload (`prop_unit.usda` with `UsdGeomSubset` `materialBind` partition), `shadingVariant` & `lodVariant` (`high`=512 tris, `low`=48 tris), 3-level animated `OrbitRig` (`0..120` frames), 4 scenegraph instances (`instanceable=true`), `UsdGeomPointInstancer` (100 instances with `float3[] scales`, `quath[] orientations`, `invisibleIds=[0,99]` -> **98 visible**, 2 prototypes; 113 total GPU instances), and pure `UsdPreviewSurface`-only `PreviewFallbackHero`. | `LoadNone` vs `Load()` payload delta; `lodVariant` triangle count `512` vs `48`; analytical world-transform match `<= 1e-5` at `t=0,30,60,90,120`; 98 visible PointInstancer instances / 2 BLASes; 4 scenegraph instances / 1 BLAS; GPU frustum culling (`vkCmdDrawIndexedIndirectCount`) ON vs OFF parity. |
| [`data/scenes/05_lumen_gi_alcove_corridor.usda`](../data/scenes/05_lumen_gi_alcove_corridor.usda) | `65.7 KiB` | Dynamic Lumen-GI stress architecture: Sunlit Entry Hall (`Z=4` window aperture + terracotta bounce floor), 90° baffle wall (`X=5.0, Z∈[1.8,4.0]`), zero-direct Rear Alcove with calibration spheres, sealed Thin-Wall Chamber (`0.10 m` wall against `8000` nits magenta panel), `MovingBeacon` (`5000` nits cyan, `t=0..120`), animated `WindowShutter` (closes `t=72..96`), and 3 cameras (`Cam_AlcoveIndirect`, `Cam_CorridorOverview`, `Cam_SealedChamber`). | Off-screen terracotta indirect bounce (`lum > 0.015`, `R/B >= 1.20`) at `t=0`; moving cyan beacon shifts alcove (`B/R >= 1.50`, `>= 4x`) at `t=60` and decays `< 5%` within `<= 32` frames; shutter drop `>= 95%` at `t=115`; sealed chamber `< 0.005` light leak. |
| [`data/scenes/06_curves_points_volumes.usda`](../data/scenes/06_curves_points_volumes.usda) | `21.9 KiB` | `GroundPlane`, `SunLight` (`DistantLight`), `WarmFillRectLight` (`RectLight`), `MainCamera`, **`FurTuftBundle`** (`UsdGeomBasisCurves`: 28 cubic BSpline strands), **`LuminousParticles`** (`UsdGeomPoints`: 48 multi-colored varying-width points), and **`CloudPlume`** (`UsdVolVolume` + `UsdVolOpenVDBAsset` `DensityField` & `EmissionField`). | `usdchecker --strict` clean; Bishop-frame tubular curve tessellation + icosahedron point splats + OpenVDB field extraction & `VolumetricPass` 3D raymarch ON vs OFF scattering delta verified on RTX 3080. |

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
| `alab` | **ASWF DPEL Netflix / Animal Logic ALab** ([dpel.aswf.io/alab/](https://dpel.aswf.io/alab/), [GitHub](https://github.com/DigitalProductionExampleLibrary/ALab)) | `v2.3.0` (`d191bf4875b1`) | ASWF Digital Assets License v1.1 | **10.8 GB** (Structure `1.87 GB` + Techvar `8.9 GB`; +18 GB optional 4K/UDIM textures) | 300+ studio assets, Sublayers, References, Payloads, Variants, `UsdSkel`, `BasisCurves`, `UsdLux`, UDIM textures | Structure+Techvar fits w/ `TextureManager` VRAM/mip cap | `full` |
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
