# USD Vulkan Engine

A modern **C++23 / Vulkan 1.3–1.4** real-time rendering engine featuring **real Pixar OpenUSD `v26.11.1`** scene ingestion, official **ASWF MaterialX `v1.39.6`** Vulkan shader generation, the full **8-lobe OpenPBR Surface `v1.1.2`** BSDF, and a **Hybrid Hardware-RT Lumen-style Global Illumination** & GPU-driven scalability architecture.

---

## Verified Platform & Capabilities

- **Primary Live-GPU Verified Environment:** Native **Rocky Linux 9.9 (`x86_64`)**, **GCC 15.2.1 (`-std=c++23`)**, `/usr/bin/cmake` (`3.31.8`), Ninja, NVIDIA GeForce RTX 3080 (10 GB VRAM, Driver `595.99.02`, Vulkan `1.4.329`, `VK_LAYER_KHRONOS_validation` active).
- **Cross-Platform Presets & CI (`main` branch, [`.github/workflows/ci.yml`](.github/workflows/ci.yml)):**
  - **Linux (`gcc15-release`, `gcc15-debug`, `linux-gcc-release`):** X11/XCB default with optional native Wayland WSI (`-DUSD_VK_ENABLE_WAYLAND=ON`); CI builds full OpenUSD + shaders + unit/render/CLI/headless `llvmpipe` smoke checks.
  - **Windows 11 (`msvc-release`, `msvc-debug`):** MSVC 2022+ / Ninja / C++23 CI build + `usd_vk_core_tests`.
  - **macOS 15 (`macos-release`):** AppleClang / Ninja / C++23 / MoltenVK (`VK_KHR_portability_enumeration`) CI build + `usd_vk_core_tests` (non-RT fallback path).
  - **WSL2 Rocky Linux 9/10:** Secondary environment (X11/WSLg + non-RT fallback supported).

### What Is Implemented & Verified

- **Real OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`):**
  - `usd_vk::USDStage` (`pxr::UsdStage::Open`) with `LoadAll`/`LoadNone` payload switching, runtime `VariantSet` selection (`Scene::getVariantSets()`), and canonical `metersPerUnit`/`upAxis` (Z-up → Y-up meters) normalization.
  - Arbitrary n-gon `UsdGeomMesh` triangulation, all 5 USD primvar interpolation modes (`constant`, `uniform`, `varying`, `vertex`, `faceVarying`), auto smooth normals, Gram-Schmidt `vec4` tangents, mirrored-scale winding (`gl_FrontFacing`), and `UsdGeomSubset` (`materialBind`) per-face submeshes.
  - **`UsdGeomBasisCurves` & `UsdGeomPoints` (`MeshExtractor`):** Linear & cubic (`bezier`, `bspline`, `catmullRom`) curves with `nonperiodic`/`periodic`/`pinned` wraps tessellated via parallel-transport Bishop frames into closed tubular meshes, plus per-point icosahedron splats (`widths`, `displayColor`, bound materials) for native G-Buffer + RT BLAS/TLAS rendering.
  - **`UsdVolVolume` & `UsdVolOpenVDBAsset` (`VolumeExtractor`, `SceneVolume`):** OpenVDB asset field extraction (`field:density`, `field:emission`), magic-header validation, and 3D density/emission voxel grids feeding the volumetric raymarch pass.
  - Native USD Scenegraph Instancing (`instanceable=true`) and `UsdGeomPointInstancer` (`ComputeMaskAtTime`, `invisibleIds`) mapped to deduplicated prototypes + instance transforms (`prevTransform` motion vectors).
  - All 5 `UsdLux` light schemas (`Distant`, `Rect`, `Sphere`, `Disk`, `Dome`), `UsdGeomCamera`, **`UsdSkel`** (deterministic rest-pose CPU skinning with `primvars:normals` & `Skeleton` prim transforms, plus GPU compute skinning `GpuSkinnedMeshData` & `SkeletonInspectorData`), **USDZ embedded `ArAsset` texture loading** (`Scene::findEmbeddedAsset()`), `SceneHierarchyNode` outliner with cascading visibility, and unified `usd_vk::AnimationPlayer`.
- **Official ASWF MaterialX `v1.39.6` & 8-Lobe OpenPBR Surface `v1.1.2` (`src/material/`, `src/shaders/openpbr_bsdf.glsl`):**
  - Single shared `MaterialX v1.39.6` build linked by both OpenUSD (`libusd_usdMtlx.so`) and `MaterialX::VkShaderGenerator` → in-process `shaderc` (Vulkan 1.3 / SPIR-V 1.6), strictly encapsulated inside `src/material/`.
  - **Live MaterialX G-Buffer Specialization (`--mtlx-live-shaders`):** Subclasses `MaterialX::VkShaderGenerator` (`UsdVkGBufferShaderGenerator`) to emit live procedural nodegraph GLSL 460 into the 5-MRT G-Buffer interface (`MaterialPipelineCache::getOrCreateGBufferPipeline`), alongside decoupled 256×256 procedural baking fallback (`MaterialXCompiler::bakeProceduralMaps`).
  - Shared 240-byte `GpuOpenPBRMaterial` std430/std140 layout and GLSL 460 BSDF implementing all 8 OpenPBR `v1.1.2` lobes (EON diffuse, anisotropic GGX + multi-scattering conductor/dielectric specular, thin-walled/solid transmission, subsurface, clearcoat + `coat_darkening`, Zeltner LTC fuzz/sheen, Belcour/Airy thin-film iridescence, linear HDR emission in nits) plus `UsdPreviewSurface` + `UsdUVTexture` fallback translation.
  - VMA-backed bindless **`TextureManager`**: PNG/JPG/TGA/BMP/HDR (`stb_image v2.34`), OpenEXR fp16/fp32 (`tinyexr v1.0.13`), USDZ in-memory texture decoding (`loadTextureFromMemory` with `flipVertically`), **direct hardware BC7/BC6H DDS DX10 & KTX2 streaming** (0 CPU decompression), **UDIM tile resolver** (`<UDIM>` / `1001..1099`), **VRAM budget & virtual mip residency cap**, strict sRGB vs linear formats, and FNV-1a memory+disk `MaterialPipelineCache`.
- **Hybrid Hardware-RT Lumen-Style GI & GPU Scalability (`src/render/gi/`, 20 GLSL 460 files — 17 compiled SPIR-V stages + 3 shared BSDF/RT libraries):**
  - **GPU Frustum Culling & Indirect Multi-Draw (`GpuFrustumCuller`, `gi/frustum_cull.comp`):** Gribb-Hartmann Vulkan `[0,1]` frustum culling emitting compacted `vkCmdDrawIndexedIndirectCount` batches with zero-stall readback telemetry (`--no-gpu-culling` override).
  - **GPU Compute Skinning & In-Place BLAS Refit (`GpuSkinner`, `gi/skel_skin.comp`, `AccelStructureManager::refitPrototypeBLAS`):** Moves `UsdSkel` deformation to GPU compute (`--gpu-skinning`) and refits dynamic prototype BLAS in-place (`eUpdate`) with zero per-frame allocations.
  - **Multi-Pass Lumen GI Pipeline (`LumenGIPipeline`):** (1) Deferred 5-MRT G-Buffer + Motion Vectors (`gbuffer.{vert,frag}` + live MaterialX specialized pipelines), (2) Hi-Z Min/Max Depth Pyramid (`gi/hiz_build.comp`), (3) Persistent 256K 6-face voxel World-Space Surface/Radiance Cache (`gi/surface_cache_update.comp`, `cellSize <= 0.075 m`), (4) Hybrid OpenPBR direct (4-sample stratified Rect area shadows) + Hi-Z SSGI + `VK_KHR_ray_query` 4-spp diffuse/GGX/coat/thin-film/fuzz/transmission gather (`gi/lumen_gather.comp`) with non-RT fallback (`gi/lumen_gather_fallback.comp` / `--no-rt`), (5) Spatiotemporal denoiser (`gi/lumen_denoise.comp`) + 3-pass edge-stopping À-Trous filter (`gi/lumen_atrous.comp`), (6) Depth-aware 3D **Volumetric Raymarching** (`VolumetricPass`, `gi/volumetric_raymarch.comp`), (7) **Temporal Super-Resolution Upscaler** (`TemporalUpscaler`: Halton `(2,3)` jitter, `BuiltinTAAU` + FidelityFX-style RCAS `gi/temporal_{upscale,rcas}.comp`, plus `DLSS`/`FSR`/`XeSS` backend hook interface), (8) Linear HDR `R16G16B16A16_SFLOAT` → **ACES / AgX / None** tonemap (`tonemap.{vert,frag}`) → sRGB swapchain + Dear ImGui overlay, plus pre-ImGui PNG (`--screenshot`) and linear HDR EXR (`--exr-out`) capture.
  - **Concurrency, Profiling & Hot-Reload:** Multi-threaded secondary command-buffer recording (`ThreadedCommandRecorder`, `--mt-recording`), dedicated async compute queue timeline semaphore sync (`AsyncComputeSync`, `--async-compute`), Vulkan hardware timestamp profiler (`GpuProfiler`), and live GLSL shader hot-reload watcher (`--shader-hot-reload`).
- **Autodesk Maya Viewport Controls, Real-Time Resize & Dear ImGui `v1.93.1` (`src/camera/`, `src/ui/`, `src/app/`):**
  - 100% `namespace usd_vk` across all engine modules (zero global-namespace engine types).
  - Exact **Autodesk Maya navigation** (`Alt+LMB`/`LMB` Tumble, `Alt+MMB`/`MMB` 1:1 Track, `Alt+RMB`/`RMB` & Scroll Exponential Dolly, `F`/`A` Frame All, `Home` Reset) with strict ImGui mouse capture isolation.
  - **Dynamic real-time viewport resize:** Live border-drag redraw (`glfwSetWindowRefreshCallback` with re-entrancy guard), clean `0×0` minimize/restore, and full `VulkanSwapchain` + `LumenGIPipeline::resize` + `TemporalUpscaler::resize` + `ImGuiRenderer::onSwapchainRecreated` recreation with **0 Vulkan validation errors**.
  - Dear ImGui `v1.93.1` (`PipelineInfoMain`), `ImGuiFileDialog v0.6.8`, **Scene Outliner** (hierarchy + visibility + frame), **Skeleton Joint Inspector**, **GPU Timestamp Profiler & Telemetry Overlay**, **Upscaling / Hot-Reload / GI Controls**, USD `VariantSet` switcher, authored `UsdGeomCamera` selector, and unified timeline controls.
- **Tier-1 Synthetic Verification Suite & Automated Tests:**
  - **10 `usdchecker --strict`-clean `.usda` scenes + 1 `.mtlx`** (`461.0 KiB` total, `< 500 KiB` budget) under `data/` (including `06_curves_points_volumes.usda`) and reproducible Tier-2 industry benchmark downloader (`scripts/download_usd_test_assets.sh`).
  - **6/6 CTest suites passing** (**152 test cases**, **5,771,280 assertions**, **0 compiler warnings**, **0 Vulkan validation errors** on RTX 3080), including the 10-scenario human-mimicking interactive GUI suite **`usd_vk_gui_tests`**.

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
| **Shader Compilation** | **shaderc** (local `$VULKAN_SDK` `shaderc_shared` / `glslc`, or CPM `shaderc v2026.5` fallback) | Apache-2.0 |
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

> Pass `--no-proxy` (or set `HTTP_PROXY="" HTTPS_PROXY=""`) to force direct connections. See [`doc/building.md`](doc/building.md) for all 6 cross-platform `CMakePresets.json` presets (`gcc15-release`, `gcc15-debug`, `linux-gcc-release`, `msvc-release`, `msvc-debug`, `macos-release`), optional Wayland (`-DUSD_VK_ENABLE_WAYLAND=ON`), core-only CI builds (`-DUSD_VK_REQUIRE_USD=OFF`), and from-source `shaderc`.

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

# Select camera index & debug visualization pass
./build/gcc15-release/src/app/usd_vulkan_engine --camera 2 --debug-view indirect \
  data/scenes/05_lumen_gi_alcove_corridor.usda

# Print all supported CLI options
./build/gcc15-release/src/app/usd_vulkan_engine --help
```

### CLI Options

| Flag | Values / Default | Description |
| --- | --- | --- |
| `--render-mode <mode>` | `lumen` *(default)*, `openpbr`, `solid`, `wireframe` | Select active rendering path (aliases: `lumen_gi`, `hybrid`, `pbr`, `wire`). |
| `--debug-view <view>` | `final` *(default)*, `albedo`, `normals`, `roughness_metallic`, `direct`, `indirect`, `reflections`, `surface_cache`, `motion` | Visualize intermediate G-Buffer, GI, radiance cache, or motion-vector passes. |
| `--tonemap <mode>` | `aces` *(default)*, `agx`, `none` | Linear HDR → display tonemapping curve (hardware sRGB swapchain; zero double gamma). |
| `--upscaler <backend>` | `none` *(default)*, `taau` (`dlss`/`fsr`/`xess` hook fallback) | Select temporal super-resolution backend (`taau` enables BuiltinTAAU + RCAS). |
| `--upscale-scale <float>` | float in `[0.5, 1.0]` (default `1.0`) | Internal render scale ratio prior to temporal upscaling (e.g., `0.67`). |
| `--gpu-skinning` | flag | Enable GPU compute `UsdSkel` skinning (`skel_skin.comp`) + in-place BLAS refit. |
| `--no-gpu-culling` | flag | Disable GPU frustum culling & `vkCmdDrawIndexedIndirectCount` indirect draw. |
| `--mtlx-live-shaders` | flag | Enable live compiled MaterialX procedural G-Buffer MRT pipelines (with baked fallback). |
| `--async-compute` | flag | Enable dedicated async compute queue timeline-semaphore synchronization. |
| `--mt-recording` | flag | Enable multi-threaded secondary command-buffer recording (`ThreadedCommandRecorder`). |
| `--shader-hot-reload` | flag | Enable live GLSL shader hot-reload file watcher (`src/shaders/`). |
| `--no-rt` | flag | Force-disable hardware ray tracing and run screen-space + analytical OpenPBR GI fallback. |
| `--camera <index>` | `0`-based integer | Select authored `UsdGeomCamera` by index (falls back to `frameBounds()` orbit framing). |
| `--exposure <value>` | positive float (default `1.0`) | Linear exposure multiplier applied prior to tonemapping. |
| `--start-frame <frame>` | finite float | Seek animation to the specified frame on startup. |
| `--pause` | flag | Start with animation playback paused. |
| `--headless` / `--frames <N>` | flag / integer (`0` = unlimited) | Hidden window for automated runs; exits cleanly after `N` rendered frames. |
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

### Tier-1 Committed Synthetic Suite (`data/`, `461.0 KiB` < `500 KiB` Budget, 100% `usdchecker --strict` Clean)

- [`data/scenes/01_cornell_box_gi.usda`](data/scenes/01_cornell_box_gi.usda) — Canonical 2 m Cornell Box with diffuse/chrome spheres, 2500-nit emissive blue strip, and ceiling `RectLight` (color bleeding & reflections).
- [`data/scenes/02_openpbr_calibration_matrix.usda`](data/scenes/02_openpbr_calibration_matrix.usda) — 8×6 OpenPBR Surface `v1.1.2` calibration matrix (48 spheres + 6 grazing tiles + refraction backdrop) sweeping all 8 lobes.
- [`data/scenes/03_materialx_nodegraph_showcase.usda`](data/scenes/03_materialx_nodegraph_showcase.usda) + [`data/materials/procedural_showcase.mtlx`](data/materials/procedural_showcase.mtlx) — 4 procedural MaterialX `v1.39` nodegraphs (`external_mtlx` & `inline_usdshade` variants, verified in both baked and `--mtlx-live-shaders` modes).
- [`data/scenes/04_usd_composition_instancing.usda`](data/scenes/04_usd_composition_instancing.usda) — Sublayers, references, payloads, `lodVariant`/`shadingVariant`, 3-level animated `OrbitRig`, scenegraph instancing, 100-instance `UsdGeomPointInstancer` (`98` visible, 113 total GPU instances), and `UsdPreviewSurface` fallback.
- [`data/scenes/05_lumen_gi_alcove_corridor.usda`](data/scenes/05_lumen_gi_alcove_corridor.usda) — Dynamic Lumen-GI stress test (off-screen terracotta bounce, moving 5000-nit cyan beacon, animated shutter, and 0.10 m thin-wall light-leak chamber).
- [`data/scenes/06_curves_points_volumes.usda`](data/scenes/06_curves_points_volumes.usda) — `UsdGeomBasisCurves` (28 cubic BSpline fur strands), `UsdGeomPoints` (48 multi-colored varying-width luminous particles), and `UsdVolVolume` + `UsdVolOpenVDBAsset` volumetric cloud plume (`DensityField` & `EmissionField`).
- [`data/spinning_cube.usda`](data/spinning_cube.usda) & [`data/walk_cycle.usda`](data/walk_cycle.usda) — Repaired animated cube and 19-joint `UsdSkel` skinned humanoid loop (CPU & `--gpu-skinning`).

### Tier-2 Industry Benchmarks (Gitignored via `scripts/download_usd_test_assets.sh`)

```bash
./scripts/download_usd_test_assets.sh --list
./scripts/download_usd_test_assets.sh --tier minimal          # ~200 MB CI-safe permissive pack
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license  # ~13.5 GB RTX 3080 pack
```

---

## Documentation

### Authoritative Project Guides
- [`doc/building.md`](doc/building.md) — Rocky Linux 9.9 + cross-platform `CMakePresets.json` (Linux/Windows/macOS) + Wayland + GitHub Actions CI + OpenUSD/MaterialX/oneTBB build guide.
- [`doc/architecture.md`](doc/architecture.md) — Module graph, 100% `usd_vk` namespace isolation, Maya controls, real-time resize, Vulkan 1.3/1.4 + VMA resource model, and Hybrid Hardware-RT Lumen GI + GPU scalability architecture.
- [`doc/usd_and_materials.md`](doc/usd_and_materials.md) — OpenUSD `v26.11.1` extraction (meshes, curves, points, volumes, `UsdSkel`, USDZ `ArAsset`), MaterialX `v1.39.6` live G-Buffer ShaderGen, 8-lobe OpenPBR `v1.1.2` BSDF, and BC7/BC6H/UDIM `TextureManager`.
- [`doc/testing.md`](doc/testing.md) — 6/6 CTest suites (including 10-scenario human-mimicking `usd_vk_gui_tests`), `usdchecker --strict`, radiometric verification, and Tier-1/Tier-2 datasets.
- [`doc/USD_TEST_DATASETS.md`](doc/USD_TEST_DATASETS.md) — Complete Tier-1 (Scenes 01–06) and Tier-2 dataset catalog & VRAM matrix.
- [`doc/FORENSIC_AUDIT.md`](doc/FORENSIC_AUDIT.md) — Historical baseline `a9a126d` forensic audit & Section 7 complete remediation summary.
- [`doc/TODO.md`](doc/TODO.md) — Completed milestone & post-Phase 3 roadmap tracker on `main`.
- [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) — Verified 2026 dependency versions and licenses.

### General Study Reference Notes
- [`doc/reference/beginners_guide.md`](doc/reference/beginners_guide.md) — General graphics programming introduction (companion study material).
- [`doc/reference/cpp_techniques.md`](doc/reference/cpp_techniques.md) — General C++ and real-time graphics patterns textbook (companion study material).
- [`doc/reference/research.md`](doc/reference/research.md) — General OpenUSD, Vulkan, ray tracing, and UE5 study notes (companion study material).

---

## Contributing & License

Please read [`CONTRIBUTING.md`](CONTRIBUTING.md) before opening a pull request. Released under the **MIT License** — see [`LICENSE`](LICENSE).
