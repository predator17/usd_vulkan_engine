# USD Vulkan Engine

A modern **C++23 / Vulkan 1.3–1.4** real-time rendering engine featuring **real Pixar OpenUSD `v26.11.1`** scene ingestion, official **ASWF MaterialX `v1.39.6`** Vulkan shader generation, the full **8-lobe OpenPBR Surface `v1.1.2`** BSDF, and a **Hybrid Hardware-RT Lumen-style Global Illumination** & GPU-driven scalability architecture.

---

## Verified Platform & Capabilities

- **Primary Live-GPU Verified Environment:** Native **Rocky Linux 9.9 (`x86_64`)**, **GCC 15.2.1 (`-std=c++23`)**, `/usr/bin/cmake` (`3.31.8`), Ninja, LunarG **Vulkan SDK `1.4.370.0`** (`shaderc_shared`, `glslc`, `VK_LAYER_KHRONOS_validation` active), NVIDIA GeForce RTX 3080 (10 GB VRAM, Driver `595.99.02`, Vulkan Device `1.4.329`).
- **Cross-Platform Presets & CI (`main` branch, [`.github/workflows/ci.yml`](.github/workflows/ci.yml)):**
  - **Linux (`gcc15-release`, `gcc15-debug`, `linux-gcc-release`, `linux-gcc-debug`):** X11/XCB default with optional native Wayland WSI (`-DUSD_VK_ENABLE_WAYLAND=ON`); CI builds full OpenUSD + shaders + unit/render/CLI/headless `llvmpipe` smoke checks.
  - **Windows 11 (`msvc-release`, `msvc-debug`):** MSVC 2022+ / Ninja / C++23 CI build + `usd_vk_core_tests`.
  - **macOS 15 (`macos-release`, `macos-debug`):** AppleClang / Ninja / C++23 / MoltenVK (`VK_KHR_portability_enumeration`) CI build + `usd_vk_core_tests` (non-RT fallback path).
  - **WSL2 Rocky Linux 9/10:** Secondary environment (X11/WSLg + non-RT fallback supported).

### What Is Implemented & Verified

- **Real OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`):**
  - `usd_vk::USDStage` (`pxr::UsdStage::Open`) with `LoadAll`/`LoadNone` payload switching, runtime `VariantSet` selection (`Scene::getVariantSets()`), canonical `metersPerUnit`/`upAxis` (Z-up → Y-up meters) normalization, **`RenderPurposeMode`** (`render`/`proxy`/`both` across regular meshes, scenegraph instances, and `PointInstancer` prototypes), and **`MaterialPurposeMode`** (`full`/`preview`/`all` with separate `MaterialBindingCaches` preventing OpenUSD `SdfPath` cache aliasing).
  - Arbitrary n-gon `UsdGeomMesh` triangulation (incl. concave 2D ear-clipping & `holeIndices`), all 5 USD primvar interpolation modes (`constant`, `uniform`, `varying`, `vertex`, `faceVarying`), bound-material UV primvar matching (`primvars:st` / `perfuv` / `UVMap` + `primvars:surfaceU`+`surfaceV` synthesis fallback), bare-relative `<UDIM>` authoring-layer path anchoring, `UsdMaterialData::useVertexColor` guard (preventing groom-debug `displayColor` tinting on textured assets), closed solid refractive glass (`geometryThinWalled=false`) vs. backlit translucent skylight (`kOpenPBRFlagBacklitTranslucent`) vs. alpha-cutout classification, auto smooth normals, Gram-Schmidt `vec4` tangents, mirrored-scale winding (`gl_FrontFacing`), and `UsdGeomSubset` (`materialBind`) per-face submeshes.
  - **`UsdGeomBasisCurves` & `UsdGeomPoints` (`MeshExtractor`):** Linear & cubic (`bezier`, `bspline`, `catmullRom`) curves with `nonperiodic`/`periodic`/`pinned` wraps supporting both parallel-transport Bishop tubular meshes and production **`CurveTessellationMode::Ribbon`** (`Auto`/`Ribbon`/`Tubular`) with `width * sqrt(strandStride)` volume compensation, analytic along-strand tangents, and a global `maxCurveVerticesBudget` (default `3,000,000`), plus per-point icosahedron splats (`widths`, `displayColor`, bound materials) for native G-Buffer + RT BLAS/TLAS rendering.
  - **`UsdVolVolume` & `UsdVolOpenVDBAsset` (`VolumeExtractor`, `SceneVolume`):** OpenVDB asset field extraction (`field:density`, `field:emission`), magic-header validation, and 3D density/emission voxel grids feeding the volumetric raymarch pass.
  - Native USD Scenegraph Instancing (`instanceable=true`) and `UsdGeomPointInstancer` (`ComputeMaskAtTime`, `invisibleIds`) mapped to deduplicated prototypes + instance transforms (`prevTransform` motion vectors), **`pxr::WorkParallelForN`** parallel dynamic geocache & fur playback (constant-topology O(V) in-place vertex updates with `timeCode` no-op guard for paused frames), and `Scene::findCameraByPathOrName()`.
  - All 6 `UsdLux` light schemas (`Distant`, `Rect`, `Sphere`, `Disk`, `Dome`, plus radial two-sided `UsdLuxCylinderLight` with `2πrL` area, `normalize=true` `mpu²` physical scaling, continuous `DistantLight` solid-angle integration, `DomeLight` world rotation, **per-light `UsdLux` `shadowLink:excludes` 8-bit hardware TLAS masks**, legacy pre-21.02 attributes, and `enableColorTemperature` blackbody tinting), exact `UsdGeomCamera` (`fovY` & authored roll preservation), **`UsdSkel`** (deterministic rest-pose CPU skinning with `primvars:normals` & `Skeleton` prim transforms, plus ring-buffered GPU compute skinning `GpuSkinnedMeshData` & `SkeletonInspectorData`), **USDZ embedded `ArAsset` texture loading** (`Scene::findEmbeddedAsset()`), `SceneHierarchyNode` outliner with cascading visibility, and unified NaN/Inf-safe `usd_vk::AnimationPlayer`.
- **Official ASWF MaterialX `v1.39.6` & 8-Lobe OpenPBR Surface `v1.1.2` (`src/material/`, `src/shaders/openpbr_bsdf.glsl`):**
  - Single shared `MaterialX v1.39.6` build linked by both OpenUSD (`libusd_usdMtlx.so`) and `MaterialX::VkShaderGenerator` → in-process `shaderc` (Vulkan 1.3 / SPIR-V 1.6), strictly encapsulated inside `src/material/`.
  - **Aligned Live MaterialX G-Buffer Specialization (`--mtlx-live-shaders`):** Subclasses `MaterialX::VkShaderGenerator` (`UsdVkGBufferShaderGenerator`) to emit live procedural `open_pbr_surface` / `standard_surface` nodegraph GLSL 460 directly into the 1:1 `LumenGIPipeline` Set 0 & 5-MRT G-Buffer interface (`MaterialPipelineCache::getOrCreateGBufferPipeline`), alongside decoupled 256×256 procedural baking fallback (`MaterialXCompiler::bakeProceduralMaps`).
  - Shared 240-byte `GpuOpenPBRMaterial` std430/std140 layout (flags `0..7` incl. `kOpenPBRFlagBacklitTranslucent` & `kGiMatFlagFuzzTintAlbedo`, per-slot `UsdUVTexture` channel swizzles in bits `8..17`, and OpenUSD `BasisCurves` provenance `kGiMatFlagBasisCurves` in bit `18`) and GLSL 460 BSDF implementing all 8 OpenPBR `v1.1.2` lobes (EON diffuse, anisotropic GGX + multi-scattering conductor/dielectric specular, thin-walled/solid transmission, subsurface, clearcoat + `coat_darkening`, Zeltner LTC albedo-tinted fuzz/sheen, Belcour/Airy thin-film iridescence, unified linear HDR emission in nits `* 100.0f` at extraction) plus `UsdPreviewSurface` (`useSpecularWorkflow` dielectric/conductor mapping, `scale`/`bias`, representative `iorTexture` sampling) fallback translation.
  - VMA-backed bindless **`TextureManager`** (`kMaxBindlessTextures = 8192` with `VkSampler` deduplication & **zero-leak `evictUnreferenced()`/`resetToDefaults()` slot recycling**): PNG/JPG/TGA/BMP/HDR (`stb_image v2.34`), low-level tiled/mipmapped/multipart OpenEXR (`tinyexr v1.0.13`, supporting `rgb.R` `R16_SFLOAT` 1-channel, `rgb.R,G,B`, `R,G,B,A`, `Y`, Academy ACEScg → Linear Rec.709 `--acescg-exr`, and normal-map `(0,0,0)` UV-gutter remapping), USDZ in-memory texture decoding (`loadTextureFromMemory` with `flipVertically`), **direct hardware BC7 / BC4 / BC6H DDS DX10 & KTX2 streaming** (0 CPU decompression), **true GPU multi-UDIM table (`1001..1120` with `textureGrad`)**, fair batch VRAM budget (`clamp(35% VRAM, 256 MiB, 3.5 GiB)`) & virtual mip residency cap, strict sRGB vs linear formats, and RAII FNV-1a memory+disk `MaterialPipelineCache`.
- **Zero-Flicker Hybrid Hardware-RT Lumen-Style GI & GPU Scalability (`src/render/gi/`, 20 GLSL 460 files — 17 compiled SPIR-V stages + 3 shared BSDF/RT libraries):**
  - **Ring-Buffered GPU Frustum Culling & Indirect Multi-Draw (`GpuFrustumCuller`, `gi/frustum_cull.comp`):** Gribb-Hartmann Vulkan `[0,1]` frustum culling emitting compacted `vkCmdDrawIndexedIndirectCount` batches with zero-stall readback telemetry (`--no-gpu-culling` override).
  - **50% Static Geometry VRAM Reduction & Dynamic Geocache/Skel BLAS Refit (`SceneGpuBridge`, `GpuSkinner`, `AccelStructureManager`):** Static prototypes share ONE unified merged VB/IB with direct BDA offsets for BLAS & RT lookups (zero duplicate per-prototype VBs/IBs). Ring-buffered GPU `UsdSkel` (`--gpu-skinning`, `gi/skel_skin.comp`, same-frame `recordTLASUpdate()`) and constant-topology animated geocaches/fur stream only dirty vertex slices via persistent staging and refit prototype BLASes in-place (`UPDATE_KHR`) with zero per-frame allocations or static rebuilds.
  - **Multi-Pass Zero-Flicker Lumen GI Pipeline (`LumenGIPipeline`):** (1) Deferred 5-MRT G-Buffer + Motion Vectors (`gbuffer.{vert,frag}` with `shaderDemoteToHelperInvocation`, uniform-control-flow UDIM `textureGrad`, **`log2(renderScale)` TAAU mip-LOD bias**, camera-facing `BasisCurves` ribbon billboarding + Kajiya-Kay cylindrical normals + compact per-vertex `prevDynamicPos` BDA motion vectors, Kaplanyan/Toksvig geometric specular AA, mixed opaque/glass `effTrans` encoding, and live MaterialX specialized pipelines), (2) Hi-Z Min/Max Depth Pyramid (`gi/hiz_build.comp`), (3) **Persistent 256K 5 cm Core-Bounds 6-Face Voxel Surface Cache** (`gi/surface_cache_update.comp`, `0.05` steady EMA, `0xFFFFFFFEu` tombstone eviction, Pass-3a-only seeding), (4) Hybrid OpenPBR direct (**deterministic sun + top-2 key local lights + `K=2` full-sweep local RIS `N <= 128` (`0.0%` miss rate)**, **8-bit hardware TLAS `shadowLink` masks**, **deterministic secondary curve RT shading + tuft `tMinShadow`**, **8-bounce Snell refractive glass loop**, **warm backlit translucent skylights**) + current-frame Hi-Z SSGI + `VK_KHR_ray_query` 4-spp QMC gather (`gi/lumen_gather.comp`) with non-RT fallback (`gi/lumen_gather_fallback.comp` / `--no-rt`), (5) **Halton jitter-compensated curve-aware spatiotemporal denoiser** (`gi/lumen_denoise.comp`) + **4-pass edge-stopping À-Trous filter** (`gi/lumen_atrous.comp`, `stepSizes = {1,2,4,8}`, **unblurred smooth clear-glass bypass** & silky opaque glossy specular denoising), (6) Depth-aware 3D **Volumetric Raymarching** (`VolumetricPass`, `gi/volumetric_raymarch.comp`), (7) **Curve-Aware Temporal Super-Resolution Upscaler** (`TemporalUpscaler`: Halton `(2,3)` jitter, `BuiltinTAAU` + explicit `CURVE_MATID_BIT` mask + impulse-clamped FidelityFX RCAS `gi/temporal_{upscale,rcas}.comp`, plus `DLSS`/`FSR`/`XeSS` backend hook interface), (8) Linear HDR `R16G16B16A16_SFLOAT` → **ACES / AgX / None** tonemap (`tonemap.{vert,frag}`) → sRGB swapchain + Dear ImGui overlay, plus pre-ImGui PNG (`--screenshot`) and linear HDR EXR (`--exr-out`) capture.
  - **Concurrency, Profiling & Hot-Reload:** Multi-threaded secondary command-buffer recording (`ThreadedCommandRecorder`, `--mt-recording`), dedicated async compute queue timeline semaphore sync (`AsyncComputeSync`, `--async-compute`), Vulkan hardware timestamp profiler (`GpuProfiler`) with `[Diagnostics]` CLI/log per-pass breakdown, and live GLSL shader hot-reload watcher (`--shader-hot-reload`).
- **Autodesk Maya Viewport Controls, Real-Time Resize & Hardened Dear ImGui `v1.93.1` (`src/camera/`, `src/ui/`, `src/app/`):**
  - 100% `namespace usd_vk` across all engine modules (zero global-namespace engine types).
  - Exact **Autodesk Maya navigation** (`Alt+LMB`/`LMB` Tumble, `Alt+MMB`/`MMB` 1:1 Track, `Alt+RMB`/`RMB` & Scroll Exponential Dolly, `F`/`A` Frame All, `Home` Reset restoring exact authored `UsdGeomCamera` `fovY` & roll) with strict ImGui mouse capture isolation.
  - **Zero-Leak Dynamic Real-Time Viewport Resize:** Live border-drag redraw (`glfwSetWindowRefreshCallback` with re-entrancy guard), clean `0×0` minimize/restore, and full `VulkanSwapchain` + `LumenGIPipeline::resize` + `TemporalUpscaler::resize` + `ImGuiRenderer::onSwapchainRecreated` recreation verified at **`0` leaked VMA allocations** and **0 Vulkan validation errors**.
  - Dear ImGui `v1.93.1` (`PipelineInfoMain`, sRGB style color linearization, HiDPI scaling, deferred UAF-free `USD Variants`/`Scene Cameras`/`Outliner` callbacks, clamped sliders), `ImGuiFileDialog v0.6.8`, **Scene Outliner**, **Skeleton Joint Inspector**, **GPU Timestamp Profiler & Telemetry Overlay**, **Upscaling / Hot-Reload / GI Controls**, USD `VariantSet` switcher, authored `UsdGeomCamera` selector, and unified timeline controls.
- **Tier-1 Synthetic Verification Suite, Zero-Flicker Production ASWF ALab Ground-Truth Match & Automated Tests:**
  - **10 `usdchecker --strict`-clean `.usda` scenes + 1 `.mtlx`** (`461.58 KiB` total, `< 500 KiB` budget; strict `inputs:normalize = true` & explicit `verticalAperture = 24`) under `data/` (including `06_curves_points_volumes.usda`), reproducible Tier-2 industry benchmark downloader (`scripts/download_usd_test_assets.sh`), and reproducible **ASWF ALab non-3DGS RTX 3080 tailoring pipeline** (`scripts/tailor_alab.py` + `scripts/bc_encode.cpp`, `2.57 GiB` active tex VRAM, `843.4K` segs/f plush fur & `stride=1` knit, `0/1,083` NaN IORs, `5,775/5,775` validated DDS, optional `--lookdev-screens` overrides).
  - **6/6 CTest suites passing** (**`170` default + `2` hidden = `172` `TEST_CASE`s**, **`5,969,926` assertions**, **`183.46 s`**, **0 compiler warnings**, **0 Vulkan `1.4.370.0` validation errors** on RTX 3080), including `test_animation_player.cpp`, `test_alab_compat.cpp`, `test_scalable_tex_geo.cpp`, `test_lumen_gi.cpp` (18 cases incl. Zero-Flicker Temporal Stability, 2-Wall Glass + Skylight, BasisCurves Fur Ribbon Stability & Dynamic Per-Vertex Motion Vectors, & 15-Cycle Resize/Variant Zero-VMA-Leak), and the 10-scenario real-widget interactive GUI suite **`usd_vk_gui_tests`**.
  - **Verified Final Round-4 ASWF ALab Ground-Truth Telemetry (`entry_tailored_realtime.usda`, `28.81M` instanced tris, `2048px` promoted foreground props + `843.4K` segs/f plush fur/knit, RTX 3080 10 GB, `0` validation errors):** Temporal flicker crushed **`MAD 6.61 → 0.685`** (Native) / **`0.551`** (TAAU `0.67×`), whole-room GI pumping crushed **`21% → 0.022%`** (**950×↓**), flat walls & `1080p TAAU` workbench cleaner than offline GT; **`38.0 FPS`** (720p TAAU `0.67×`), **`19.9 FPS`** (720p Native), **`19.04 FPS`** (1080p TAAU `0.67×` post-RCAS, `2.04×` speedup), **`9.3 FPS`** (1080p Native), **`4.55–4.99 GiB`** VMA VRAM (`droppedMips = 0`).

### Current Platform & SDK Notes

- Live Hardware-RT RTX 3080 GPU tests run on native Rocky Linux 9.9 (`gcc15-release`); GitHub Actions CI on `main` verifies Linux (`linux-gcc-release`, full build + Mesa `llvmpipe` headless render/smoke checks), Windows 11 (`msvc-release`), macOS 15 MoltenVK (`macos-release`), and docs/presets/scripts/Tier-1 asset linting.
- Built-in temporal super-resolution (`BuiltinTAAU` + RCAS) works out of the box on all Vulkan devices; proprietary vendor SDKs (`DLSS`, `FSR`, `XeSS`) are opt-in behind the `UpscalerBackend` hook interface with clean automatic fallback.

---

## Technology Stack (Verified December 2026)

| Area | Dependency & Verified Pin | License |
| --- | --- | --- |
| **Language & Toolchain** | C++23 (`GCC 15.2.1`, MSVC 2022+, AppleClang), CMake `>= 3.27` (`3.31.8`), Ninja `1.10.2` | — |
| **Scene Format** | Pixar **OpenUSD `v26.11.1`** (`PXR_ENABLE_MATERIALX_SUPPORT=ON`, `usdMtlx`, `usdVol`) | Tomorrow Open Source Technology License 1.0 |
| **Material Standard** | ASWF **MaterialX `v1.39.6`** (`VkShaderGenerator`, **OpenPBR Surface `v1.1.2`**) | Apache-2.0 |
| **Threading (USD)** | **oneTBB `v2023.2.0`** | Apache-2.0 |
| **Vulkan Stack** | **Vulkan-Headers / Vulkan-Hpp / Vulkan-Loader `v1.4.370`** (CPM) | Apache-2.0 / MIT |
| **GPU Memory** | **VulkanMemoryAllocator (VMA) `v3.5.0`** (CPM) | MIT |
| **Shader Compilation** | **shaderc** (local `$VULKAN_SDK` `1.4.370.0` `shaderc_shared` / `glslc`, or CPM `shaderc v2026.5` fallback) | Apache-2.0 |
| **Math** | **GLM `1.0.3`** (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, `GLM_FORCE_RADIANS`) | MIT |
| **Windowing & UI** | **GLFW `3.5.1`**, **Dear ImGui `v1.93.1`**, **ImGuiFileDialog `v0.6.8`** | zlib / MIT |
| **Image / HDRI I/O** | **`stb` @ `21866938dc82`** (`stb_image v2.34`), **`tinyexr v1.0.13`** | Public Domain / MIT & BSD-3-Clause |
| **Logging & Testing** | **spdlog `v1.17.0`** (`{fmt}` `12.1.0`), **Catch2 `v3.16.1`**, **CPM.cmake `v0.43.2`** | MIT / BSL-1.0 |

See [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) for full license attributions and Tier-2 dataset terms.

---

## Quick Start (Rocky Linux 9.9 + GCC 15 & Cross-Platform Presets)

### Prerequisites (Rocky Linux 9.9)

```bash
sudo dnf install -y \
  gcc-toolset-15 \
  cmake ninja-build git curl tar unzip python3 \
  libX11-devel libXext-devel libXcursor-devel libXrandr-devel \
  libXinerama-devel libXi-devel libXrender-devel libxkbcommon-devel
```

### 1. Build the Native Stack (`oneTBB` → `MaterialX` → `OpenUSD`)

```bash
./scripts/setup_usd.sh
```

Optionally pre-fetch CPM dependencies into `.cpm-cache/` (CMake also fetches automatically on configure):

```bash
./scripts/download_dependencies.sh
```

> Pass `--no-proxy` (or set `HTTP_PROXY="" HTTPS_PROXY=""`) to force direct connections. See [`doc/building.md`](doc/building.md) for all 8 user-facing cross-platform `CMakePresets.json` presets (`gcc15-release`, `gcc15-debug`, `linux-gcc-release`, `linux-gcc-debug`, `msvc-release`, `msvc-debug`, `macos-release`, `macos-debug`), optional Wayland (`-DUSD_VK_ENABLE_WAYLAND=ON`), core-only CI builds (`-DUSD_VK_REQUIRE_USD=OFF`), and from-source `shaderc`.

### 2. Configure, Build & Test via `CMakePresets.json`

```bash
# Rocky Linux 9.9 (GCC 15.2.1); use linux-gcc-release / msvc-release / macos-release on other hosts
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure
```

### 3. Run Directly from Repository Root

`CMAKE_BUILD_RPATH` resolves OpenUSD, MaterialX, oneTBB, and `shaderc` cleanly without needing `LD_LIBRARY_PATH`, and shaders/assets resolve cleanly from the repository root:

```bash
# Interactive viewer (defaults to data/scenes/01_cornell_box_gi.usda)
./build/gcc15-release/src/app/usd_vulkan_engine

# Load any Tier-1 verification scene (Scenes 01..06)
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/02_openpbr_calibration_matrix.usda
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/03_materialx_nodegraph_showcase.usda --mtlx-live-shaders
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/04_usd_composition_instancing.usda
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/05_lumen_gi_alcove_corridor.usda
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/06_curves_points_volumes.usda

# Built-in TAAU super-resolution (0.67x internal + RCAS) & headless PNG/EXR capture
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 16 \
  --upscaler taau --upscale-scale 0.67 --tonemap agx \
  --screenshot /tmp/cornell.png --exr-out /tmp/cornell.exr \
  data/scenes/01_cornell_box_gi.usda

# GPU compute skinning + BLAS refit + async compute + multi-threaded command recording
./build/gcc15-release/src/app/usd_vulkan_engine --gpu-skinning --async-compute --mt-recording \
  data/walk_cycle.usda

# Non-RT software/screen-space fallback mode (0 Vulkan validation errors)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 8 --no-rt \
  data/scenes/01_cornell_box_gi.usda

# Select authored camera by index, name, or prim path & debug visualization pass
./build/gcc15-release/src/app/usd_vulkan_engine --camera 2 --debug-view indirect \
  data/scenes/05_lumen_gi_alcove_corridor.usda

# Launch tailored ASWF ALab Stage-B (28.81M tris, 2K hero+prop BC7 + plush fur/cloth, zero-flicker GT match)
# ACES e0.85 (closest warmth & crimson saturation) or AgX e1.0 (closest shadow floor & highlight roll-off):
./build/gcc15-release/src/app/usd_vulkan_engine \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 \
  --tonemap aces --exposure 0.85 --upscaler taau --upscale-scale 0.67 --no-validation

./build/gcc15-release/src/app/usd_vulkan_engine \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 \
  --tonemap agx --exposure 1.0 --upscaler taau --upscale-scale 0.67 --no-validation

# Print all supported CLI options
./build/gcc15-release/src/app/usd_vulkan_engine --help
```

### CLI Options

| Flag | Values / Default | Description |
| --- | --- | --- |
| `-h`, `--help` | flag | Print CLI usage summary and exit cleanly. |
| `--scene <path>` | USD / MaterialX file path | Path to USD/MaterialX scene (equivalent to positional scene argument). |
| `--render-mode <mode>` | `lumen` *(default)*, `openpbr`, `solid`, `wireframe` | Select active rendering path (aliases: `lumen_gi`, `hybrid`, `pbr`, `wire`). |
| `--debug-view <view>` | `final` *(default)*, `albedo`, `normals`, `roughness_metallic`, `direct`, `indirect`, `reflections`, `surface_cache`, `motion` | Visualize intermediate G-Buffer, GI, radiance cache, or motion-vector passes. |
| `--tonemap <mode>` | `aces` *(default)*, `agx`, `none` | Linear HDR → display tonemapping curve (hardware sRGB swapchain; zero double gamma). |
| `--upscaler <backend>` | `none` *(default)*, `taau` (`dlss`/`fsr`/`xess` hook fallback) | Select temporal super-resolution backend (`taau` enables BuiltinTAAU + fixed RCAS). |
| `--upscale-scale <float>` | float in `[0.5, 1.0]` (default `1.0`) | Internal render scale ratio prior to temporal upscaling (e.g., `0.67`). |
| `--camera <idx\|name\|path>` | integer index, camera name, or USD prim path (default `0`) | Select authored `UsdGeomCamera` (e.g., `0`, `renderCam`, `/root/cameras/renderCam`). |
| `--frame <timeCode>` | finite double (alias: `--start-frame`) | Evaluate and seek USD stage to the specified timeCode on startup (e.g., `1004`). |
| `--purpose <mode>` | `render` *(default)*, `proxy`, `both` | Filter `UsdGeomImageable` geometry purpose across meshes, instances, and `PointInstancer`. |
| `--mat-purpose <mode>` | `full` *(default)*, `preview`, `all` | Select `UsdShadeMaterialBindingAPI` material purpose with automatic fallback. |
| `--curves <mode>` | `auto` *(default)*, `ribbon`, `tube` | Select `UsdGeomBasisCurves` tessellation strategy (`auto` uses lean ribbons for dense fur). |
| `--max-curve-verts <N>` | uint64 (default `3000000`, `0` = unlimited) | Global `UsdGeomBasisCurves` vertex budget with adaptive stride + width compensation. |
| `--max-tex-dim <N>` | integer in `[1, 16384]` (default: `16384` / uncapped) | Maximum resident texture dimension cap (e.g., `1024`, `2048`). |
| `--vram-budget-mb <MB>` | integer in `[1, 65536]` (default: `clamp(35% VRAM, 256 MiB, 3.5 GiB)`) | Texture VRAM budget in MiB driving fair batch downsampling & virtual mip clamping. |
| `--acescg-exr` | flag | Convert color-channel OpenEXR maps from Academy ACEScg (AP1) to Linear Rec.709/sRGB. |
| `--exposure <value>` | positive float (default `1.0`, clamped `[1e-5, 1000.0]`) | Linear exposure multiplier applied prior to tonemapping. |
| `--gpu-skinning` | flag | Enable GPU compute `UsdSkel` skinning (`skel_skin.comp`) + in-place BLAS refit. |
| `--no-gpu-culling` | flag | Disable GPU frustum culling & `vkCmdDrawIndexedIndirectCount` indirect draw. |
| `--mtlx-live-shaders` | flag | Enable live compiled MaterialX procedural G-Buffer MRT pipelines (with baked fallback). |
| `--async-compute` | flag | Enable dedicated async compute queue timeline-semaphore synchronization. |
| `--mt-recording` | flag | Enable multi-threaded secondary command-buffer recording (`ThreadedCommandRecorder`). |
| `--shader-hot-reload` | flag | Enable live GLSL shader hot-reload file watcher (`src/shaders/`). |
| `--no-rt` | flag | Force-disable hardware ray tracing and run screen-space + analytical OpenPBR GI fallback. |
| `--pause` | flag | Start with animation playback paused. |
| `--headless` / `--frames <N>` | flag / integer (`0` = unlimited; alias `--max-frames`) | Hidden window for automated runs; exits cleanly after `N` rendered frames. |
| `--width <px>` / `--height <px>` | integers (default `1280` × `720`) | Initial framebuffer/window resolution. |
| `--screenshot <out.png>` / `--exr-out <out.exr>` | file paths | Capture pre-ImGui tonemapped PNG and/or linear HDR EXR after the final frame. |
| `--no-validation` / `--wireframe` | flags | Disable Vulkan validation layers / shortcut for `--render-mode wireframe`. |

---

## Controls (Autodesk Maya Viewport Navigation & Hotkeys)

Viewport navigation follows exact **Autodesk Maya** conventions with strict Dear ImGui mouse capture isolation (dragging inside ImGui panels never moves the camera; drags begun in the viewport continue smoothly across panels and terminate cleanly on release). Window border resizing dynamically re-renders in real time via `glfwSetWindowRefreshCallback` and handles `0×0` minimize/restore cleanly.

| Input | Action |
| --- | --- |
| `Alt + LMB` drag (or plain `LMB` drag) | **Tumble / Orbit** camera around target (level `+Y` horizon, pole-clamped `±89.5°`) |
| `Alt + MMB` drag (or plain `MMB` drag) | **Track / Pan** camera (exact Maya 1:1 screen-space pixel tracking) |
| `Alt + RMB` drag (or plain `RMB` drag) | **Dolly / Zoom** exponentially (drag right/down = in, left/up = out) |
| Mouse wheel | **Dolly / Zoom** exponentially (scroll up = in, scroll down = out) |
| `F` or `A` | **Frame All** (fit scene bounding sphere cleanly in viewport) |
| `Home` | **Reset Camera** to active authored `UsdGeomCamera` (or default framing) |
| `Space` | Play / pause animation (`usd_vk::AnimationPlayer`) |
| `Left` / `Right` | Step previous / next animation frame |
| `Ctrl + O` | Open USD / MaterialX file dialog (`.usd`, `.usda`, `.usdc`, `.usdz`, `.mtlx`) |
| `Esc` | Exit cleanly |

---

## Sample & Verification Scenes

### Tier-1 Committed Synthetic Suite (`data/`, `461.58 KiB` < `500 KiB` Budget, 100% `usdchecker --strict` Clean)

- [`data/scenes/01_cornell_box_gi.usda`](data/scenes/01_cornell_box_gi.usda) — Canonical 2 m Cornell Box with diffuse/chrome spheres, 2500-nit emissive blue strip, and ceiling `RectLight` (color bleeding & reflections).
- [`data/scenes/02_openpbr_calibration_matrix.usda`](data/scenes/02_openpbr_calibration_matrix.usda) — 8×6 OpenPBR Surface `v1.1.2` calibration matrix (48 spheres + 6 grazing tiles + refraction backdrop) sweeping all 8 lobes.
- [`data/scenes/03_materialx_nodegraph_showcase.usda`](data/scenes/03_materialx_nodegraph_showcase.usda) + [`data/materials/procedural_showcase.mtlx`](data/materials/procedural_showcase.mtlx) — 4 procedural MaterialX `v1.39` nodegraphs (`external_mtlx` & `inline_usdshade` variants, verified in both baked and `--mtlx-live-shaders` modes).
- [`data/scenes/04_usd_composition_instancing.usda`](data/scenes/04_usd_composition_instancing.usda) — Sublayers, references, payloads, `lodVariant`/`shadingVariant`, 3-level animated `OrbitRig`, scenegraph instancing, 100-instance `UsdGeomPointInstancer` (`98` visible, 113 total GPU instances), and `UsdPreviewSurface` fallback.
- [`data/scenes/05_lumen_gi_alcove_corridor.usda`](data/scenes/05_lumen_gi_alcove_corridor.usda) — Dynamic Lumen-GI stress test (off-screen terracotta bounce, moving 5000-nit cyan beacon, animated shutter, and 0.10 m thin-wall light-leak chamber).
- [`data/scenes/06_curves_points_volumes.usda`](data/scenes/06_curves_points_volumes.usda) — `UsdGeomBasisCurves` (28 cubic BSpline fur strands), `UsdGeomPoints` (48 multi-colored varying-width luminous particles), and `UsdVolVolume` + `UsdVolOpenVDBAsset` volumetric cloud plume (`DensityField` & `EmissionField`).
- [`data/spinning_cube.usda`](data/spinning_cube.usda) & [`data/walk_cycle.usda`](data/walk_cycle.usda) — Repaired animated cube and 19-joint `UsdSkel` skinned humanoid loop (CPU & `--gpu-skinning`).

### Tier-2 Industry Benchmarks & Production ASWF ALab Tailoring (Gitignored)

```bash
./scripts/download_usd_test_assets.sh --list
./scripts/download_usd_test_assets.sh --tier minimal          # ~200 MB CI-safe permissive pack
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license  # ~13.5 GB RTX 3080 pack

# Tailor external ASWF ALab v2.3.0/v2.2.0 non-3DGS (99 GiB -> 2.69 GiB tex disk, 2.57 GiB active tex VRAM)
python3 scripts/tailor_alab.py \
  --source data/external/alab/alab_full \
  --output data/external/alab/alab_tailored \
  --tier hero --curve-budget 850000
```

See [`doc/USD_TEST_DATASETS.md`](doc/USD_TEST_DATASETS.md#6-production-stress-test-aswf-alab-v230--v220-non-3dgs--rtx-3080-tailoring-pipeline) for the full ALab non-3DGS package breakdown, `scripts/tailor_alab.py` + `scripts/bc_encode.cpp` pipeline (including optional `--lookdev-screens` TV/oscilloscope overrides), and verified Final Round-4 RTX 3080 telemetry.

---

## Documentation

### Authoritative Project Guides
- [`doc/building.md`](doc/building.md) — Rocky Linux 9.9 + cross-platform `CMakePresets.json` (Linux/Windows/macOS) + Wayland + GitHub Actions CI + OpenUSD/MaterialX/oneTBB build guide.
- [`doc/architecture.md`](doc/architecture.md) — Module graph, 100% `usd_vk` namespace isolation, Maya controls, real-time resize, Vulkan 1.3/1.4 + VMA resource model, and Hybrid Hardware-RT Lumen GI + GPU scalability architecture.
- [`doc/usd_and_materials.md`](doc/usd_and_materials.md) — OpenUSD `v26.11.1` extraction (meshes, curves, points, volumes, `UsdSkel`, USDZ `ArAsset`), MaterialX `v1.39.6` live G-Buffer ShaderGen, 8-lobe OpenPBR `v1.1.2` BSDF, and BC7/BC6H/UDIM `TextureManager`.
- [`doc/testing.md`](doc/testing.md) — 6/6 CTest suites (including 10-scenario human-mimicking `usd_vk_gui_tests`), `usdchecker --strict`, radiometric verification, and Tier-1/Tier-2 datasets.
- [`doc/USD_TEST_DATASETS.md`](doc/USD_TEST_DATASETS.md) — Complete Tier-1 (Scenes 01–06) and Tier-2 dataset catalog & VRAM matrix.
- [`doc/FORENSIC_AUDIT.md`](doc/FORENSIC_AUDIT.md) — Historical baseline `a9a126d` forensic audit & Sections 7–9 complete remediation summary.
- [`doc/TODO.md`](doc/TODO.md) — Completed milestone & post-Phase 3 roadmap tracker on `main`.
- [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) — Verified 2026 dependency versions and licenses.

### General Study Reference Notes
- [`doc/reference/beginners_guide.md`](doc/reference/beginners_guide.md) — General graphics programming introduction (companion study material).
- [`doc/reference/cpp_techniques.md`](doc/reference/cpp_techniques.md) — General C++ and real-time graphics patterns textbook (companion study material).
- [`doc/reference/research.md`](doc/reference/research.md) — General OpenUSD, Vulkan, ray tracing, and UE5 study notes (companion study material).

---

## Contributing & License

Please read [`CONTRIBUTING.md`](CONTRIBUTING.md) before opening a pull request. Released under the **MIT License** — see [`LICENSE`](LICENSE).
