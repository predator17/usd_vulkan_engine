# USD Vulkan Engine

A modern **C++23 / Vulkan 1.3–1.4** real-time rendering engine featuring **real Pixar OpenUSD `v26.11.1`** scene ingestion, official **ASWF MaterialX `v1.39.6`** Vulkan shader generation, the full **8-lobe OpenPBR Surface `v1.1.2`** BSDF, and a **Hybrid Hardware-RT Lumen-style Global Illumination** architecture.

---

## Verified Platform & Capabilities

- **Primary Verified Environment:** Native **Rocky Linux 9.9 (x86_64)**, **GCC 15.2.1 (`-std=c++23`)**, `/usr/bin/cmake` (`3.31.8`), Ninja, NVIDIA GeForce RTX 3080 (10 GB VRAM, Driver `595.99.02`, Vulkan `1.4.329`, `VK_LAYER_KHRONOS_validation` active).
- **Secondary Environment:** WSL2 Rocky Linux 9/10 on Windows 11 (best-effort; non-RT fallback path supported).

### What Is Implemented & Verified

- **Real OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`):**
  - `USDStage` (`pxr::UsdStage::Open`) with `LoadAll`/`LoadNone` payload switching, runtime `VariantSet` selection, and canonical `metersPerUnit`/`upAxis` (Z-up → Y-up meters) normalization.
  - Arbitrary n-gon `UsdGeomMesh` triangulation, all 5 USD primvar interpolation modes (`constant`, `uniform`, `varying`, `vertex`, `faceVarying`), auto smooth normals, Gram-Schmidt `vec4` tangents, and `UsdGeomSubset` (`materialBind`) per-face submeshes.
  - Native USD Scenegraph Instancing (`instanceable=true`) and `UsdGeomPointInstancer` (`ComputeMaskAtTime`, `invisibleIds`) mapped cleanly to deduplicated prototypes + instance transforms (`prevTransform` motion vectors).
  - All 5 `UsdLux` light schemas (`Distant`, `Rect`, `Sphere`, `Disk`, `Dome`), `UsdGeomCamera`, `UsdSkel` deterministic rest-pose skinning, and `AnimationPlayer`.
- **Official ASWF MaterialX `v1.39.6` & 8-Lobe OpenPBR Surface `v1.1.2` (`src/material/`, `src/shaders/openpbr_bsdf.glsl`):**
  - Single shared `MaterialX v1.39.6` build linked by both OpenUSD (`libusd_usdMtlx.so`) and `MaterialX::VkShaderGenerator` → in-process `shaderc` (Vulkan 1.3 / SPIR-V 1.6).
  - Shared 240-byte `GpuOpenPBRMaterial` std430/std140 layout and GLSL 460 BSDF implementing all 8 OpenPBR `v1.1.2` lobes (EON diffuse, anisotropic GGX + multi-scattering conductor/dielectric specular, thin-walled/solid transmission, subsurface, clearcoat + `coat_darkening`, Zeltner LTC fuzz/sheen, Belcour/Airy thin-film iridescence, linear HDR emission in nits).
  - Physically calibrated `UsdPreviewSurface` + `UsdUVTexture` fallback translator.
  - VMA-backed bindless `TextureManager` (PNG/JPG/TGA/BMP/HDR via `stb_image v2.34`, OpenEXR fp16/fp32 via `tinyexr v1.0.13`, strict sRGB vs linear formats, GPU blit mipmaps + CPU fallback) and FNV-1a memory+disk `MaterialPipelineCache`.
- **Hybrid Hardware-RT Lumen-Style Global Illumination (`src/render/gi/`, 10 GLSL 460 shaders):**
  - `SceneGpuBridge` (`src/render/gi/scene_gpu_bridge.{hpp,cpp}`): packs `GpuOpenPBRMaterial[]` SSBO (240 B), manages 256-slot bindless textures, bakes procedural MaterialX NodeGraph DAGs (256×256 albedo/metal/roughness/normal), uploads all 5 `UsdLux` light types, and tracks `Scene::getGeometryRevision()` / `getTransformRevision()` (`prevTransform` motion vectors).
  - `AccelStructure` (`src/render/gi/accel_structure.{hpp,cpp}`): per-prototype multi-submesh BLAS (`ePreferFastTrace`), dynamic per-frame TLAS (`instanceCustomIndex = instanceId`), and BDA `GpuSubMeshRef[]` tables via `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`.
  - **6-Pass Pipeline (`LumenGIPipeline`):** (1) Deferred G-Buffer + Motion Vectors (`gbuffer.{vert,frag}`), (2) Hi-Z Min/Max Depth Pyramid (`gi/hiz_build.comp`), (3) Persistent 256K 6-face voxel World-Space Surface/Radiance Cache (`gi/surface_cache_update.comp`, `cellSize <= 0.075 m`, multi-bounce + off-screen discovery), (4) Hybrid OpenPBR direct (4-sample stratified Rect area shadows) + Hi-Z SSGI + `VK_KHR_ray_query` 4-spp diffuse/GGX/coat/thin-film/fuzz/transmission gather (`gi/lumen_gather.comp`) with clean non-RT fallback (`gi/lumen_gather_fallback.comp` / `--no-rt`), (5) Spatiotemporal denoiser (`gi/lumen_denoise.comp`) + 3-pass geometric edge-stopping À-Trous filter (`gi/lumen_atrous.comp`), (6) Linear HDR `R16G16B16A16_SFLOAT` → **ACES / AgX / None** tonemap (`tonemap.{vert,frag}`) → sRGB swapchain + Dear ImGui overlay, plus pre-ImGui PNG (`--screenshot`) and linear HDR EXR (`--exr-out`) capture.
- **Vulkan `1.3/1.4` + VMA `v3.5.0` + `shaderc` + Dear ImGui `v1.93.1` (`src/render/`, `src/ui/`, `src/app/`):**
  - Vulkan 1.3/1.4 negotiation, active `VK_LAYER_KHRONOS_validation` + `VkDebugUtilsMessengerEXT`, clean resize recreation, and leak-free reverse-order shutdown.
  - Build-time `glslc` depfile-tracked SPIR-V compilation (no `.spv` checked into Git) + in-process `shaderc` compilation.
  - Auto-selected authored `UsdGeomCamera` (`--camera <index>` + UI selector + `frameBounds()` orbit fallback), Dear ImGui `v1.93.1` (`PipelineInfoMain`), `ImGuiFileDialog v0.6.8`, USD `VariantSet` switcher, GI controls panel, coherent timeline playback, and headless mode (`--headless --frames N`).
- **Tier-1 Synthetic Verification Suite & Automated Tests:**
  - 9 `usdchecker --strict`-clean `.usda` scenes (`data/`) + `data/materials/procedural_showcase.mtlx` (`~400 KB` total) and reproducible Tier-2 industry benchmark downloader (`scripts/download_usd_test_assets.sh`).
  - **5/5 CTest suites passing** (`111` test cases, `2,268` assertions, `0` compiler warnings, `0` Vulkan validation errors on RTX 3080 in both RT and `--no-rt` modes).

### Current Boundaries

- Native Windows (MSVC) and macOS (MoltenVK) builds are not yet CI-verified; native Rocky Linux 9.9 (`gcc-toolset-15`) is the primary verified platform.
- `UsdGeomBasisCurves`, `UsdVol`/OpenVDB, GPU-compute skinning, and BCn/UDIM out-of-core texture streaming are tracked as post-Phase 3 work in [`doc/TODO.md`](doc/TODO.md).

---

## Technology Stack (Verified December 2026)

| Area | Dependency & Verified Pin | License |
| --- | --- | --- |
| **Language & Toolchain** | C++23 (`GCC 15.2.1` / `gcc-toolset-15`), `/usr/bin/cmake` (`3.31.8`, min `3.27`), Ninja `1.10.2` | — |
| **Scene Format** | Pixar **OpenUSD `v26.11.1`** (`PXR_ENABLE_MATERIALX_SUPPORT=ON`, `usdMtlx`) | Tomorrow Open Source Technology License 1.0 |
| **Material Standard** | ASWF **MaterialX `v1.39.6`** (`VkShaderGenerator`, **OpenPBR Surface `v1.1.2`**) | Apache-2.0 |
| **Threading (USD)** | **oneTBB `v2023.2.0`** | Apache-2.0 |
| **Vulkan Stack** | **Vulkan-Headers / Vulkan-Hpp / Vulkan-Loader `v1.4.370`** (CPM) | Apache-2.0 / MIT |
| **GPU Memory** | **VulkanMemoryAllocator (VMA) `v3.5.0`** (CPM) | MIT |
| **Shader Compilation** | **shaderc** (local `$VULKAN_SDK` `libshaderc_shared.so` / `glslc`, or CPM `shaderc v2026.5` fallback) | Apache-2.0 |
| **Math** | **GLM `1.0.3`** (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, `GLM_FORCE_RADIANS`) | MIT |
| **Windowing & UI** | **GLFW `3.5.1`**, **Dear ImGui `v1.93.1`**, **ImGuiFileDialog `v0.6.8`** | zlib / MIT |
| **Image / HDRI I/O** | **`stb` @ `21866938dc82`** (`stb_image v2.34`), **`tinyexr v1.0.13`** | Public Domain / MIT & BSD-3-Clause |
| **Logging & Testing** | **spdlog `v1.17.0`** (`{fmt}` `12.1.0`), **Catch2 `v3.16.1`**, **CPM.cmake `v0.43.2`** | MIT / BSL-1.0 |

See [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) for full license attributions and Tier-2 dataset terms.

---

## Quick Start (Rocky Linux 9.9 + GCC 15)

### Prerequisites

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

> Pass `--no-proxy` (or set `HTTP_PROXY="" HTTPS_PROXY=""`) to force direct connections. See [`doc/building.md`](doc/building.md) for custom toolchain paths, from-source `shaderc`, and troubleshooting.

### 2. Configure, Build & Test via `CMakePresets.json`

```bash
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure
```

### 3. Run Directly from Repository Root

`CMAKE_BUILD_RPATH` resolves OpenUSD, MaterialX, oneTBB, and `shaderc` cleanly without needing `LD_LIBRARY_PATH`, and shaders/assets resolve cleanly from the repository root:

```bash
# Interactive viewer (defaults to data/scenes/01_cornell_box_gi.usda)
./build/gcc15-release/src/app/usd_vulkan_engine

# Load a specific Tier-1 verification scene
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/02_openpbr_calibration_matrix.usda
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/03_materialx_nodegraph_showcase.usda
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/04_usd_composition_instancing.usda
./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/05_lumen_gi_alcove_corridor.usda

# Headless smoke test & screenshot / linear HDR EXR capture (Vulkan validation active)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 16 \
  --tonemap agx --screenshot /tmp/cornell.png --exr-out /tmp/cornell.exr \
  data/scenes/01_cornell_box_gi.usda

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
| `--no-rt` | flag | Force-disable hardware ray tracing and run screen-space + analytical OpenPBR GI fallback. |
| `--camera <index>` | `0`-based integer | Select authored `UsdGeomCamera` by index (falls back to `frameBounds()` orbit framing). |
| `--exposure <value>` | float (default `1.0`) | Linear exposure multiplier applied prior to tonemapping. |
| `--start-frame <frame>` | float | Seek animation to the specified frame on startup. |
| `--pause` | flag | Start with animation playback paused. |
| `--headless` / `--frames <N>` | flag / integer (`0` = unlimited) | Hidden window for automated runs; exits cleanly after `N` rendered frames. |
| `--width <px>` / `--height <px>` | integers (default `1280` × `720`) | Initial framebuffer/window resolution. |
| `--screenshot <out.png>` / `--exr-out <out.exr>` | file paths | Capture pre-ImGui tonemapped PNG and/or linear HDR EXR after the final frame. |
| `--no-validation` / `--wireframe` | flags | Disable Vulkan validation layers / shortcut for `--render-mode wireframe`. |

---

## Controls

| Input | Action |
| --- | --- |
| `Esc` | Exit cleanly |
| `Ctrl+O` | Open USD / MaterialX file dialog (`.usd`, `.usda`, `.usdc`, `.usdz`, `.mtlx`) |
| `Space` | Play / pause animation |
| `Left` / `Right` | Step previous / next frame |
| Left mouse drag | Orbit camera |
| Right mouse drag | Pan camera |
| Mouse wheel | Exponential zoom |

---

## Sample & Verification Scenes

### Tier-1 Committed Synthetic Suite (`data/`, `< 500 KB`, 100% `usdchecker --strict` Clean)

- [`data/scenes/01_cornell_box_gi.usda`](data/scenes/01_cornell_box_gi.usda) — Canonical 2 m Cornell Box with diffuse/chrome spheres, 2500-nit emissive blue strip, and ceiling `RectLight` (color bleeding & reflections).
- [`data/scenes/02_openpbr_calibration_matrix.usda`](data/scenes/02_openpbr_calibration_matrix.usda) — 8×6 OpenPBR Surface `v1.1.2` calibration matrix (48 spheres + 6 grazing tiles + refraction backdrop) sweeping all 8 lobes.
- [`data/scenes/03_materialx_nodegraph_showcase.usda`](data/scenes/03_materialx_nodegraph_showcase.usda) + [`data/materials/procedural_showcase.mtlx`](data/materials/procedural_showcase.mtlx) — 4 procedural MaterialX `v1.39` nodegraphs (`external_mtlx` & `inline_usdshade` variants).
- [`data/scenes/04_usd_composition_instancing.usda`](data/scenes/04_usd_composition_instancing.usda) — Sublayers, references, payloads, `lodVariant`/`shadingVariant`, 3-level animated `OrbitRig`, scenegraph instancing, 100-instance `UsdGeomPointInstancer` (`98` visible), and `UsdPreviewSurface` fallback.
- [`data/scenes/05_lumen_gi_alcove_corridor.usda`](data/scenes/05_lumen_gi_alcove_corridor.usda) — Dynamic Lumen-GI stress test (off-screen terracotta bounce, moving 5000-nit cyan beacon, animated shutter, and 0.10 m thin-wall light-leak chamber).
- [`data/spinning_cube.usda`](data/spinning_cube.usda) & [`data/walk_cycle.usda`](data/walk_cycle.usda) — Repaired animated cube and 19-joint `UsdSkel` skinned humanoid loop.

### Tier-2 Industry Benchmarks (Gitignored via `scripts/download_usd_test_assets.sh`)

```bash
./scripts/download_usd_test_assets.sh --list
./scripts/download_usd_test_assets.sh --tier minimal          # ~200 MB CI-safe permissive pack
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license  # ~13.5 GB RTX 3080 pack
```

---

## Documentation

### Authoritative Project Guides
- [`doc/building.md`](doc/building.md) — Rocky Linux 9.9 + GCC 15 + CMake presets + OpenUSD/MaterialX/oneTBB build guide.
- [`doc/architecture.md`](doc/architecture.md) — Module graph, Vulkan 1.3/1.4 + VMA resource model, and Hybrid Hardware-RT Lumen-style GI architecture.
- [`doc/usd_and_materials.md`](doc/usd_and_materials.md) — OpenUSD `v26.11.1` extraction, MaterialX `v1.39.6` ShaderGen, 8-lobe OpenPBR `v1.1.2` BSDF, and bindless `TextureManager`.
- [`doc/testing.md`](doc/testing.md) — CTest suites, `usdchecker --strict`, headless smoke tests, and Tier-1/Tier-2 datasets.
- [`doc/USD_TEST_DATASETS.md`](doc/USD_TEST_DATASETS.md) — Complete Tier-1 and Tier-2 dataset catalog & VRAM matrix.
- [`doc/FORENSIC_AUDIT.md`](doc/FORENSIC_AUDIT.md) — Baseline `a9a126d` forensic audit & code-vs-docs ground-truth matrix.
- [`doc/TODO.md`](doc/TODO.md) — Active milestones and post-Phase 3 roadmap.
- [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) — Verified 2026 dependency versions and licenses.

### General Study Reference Notes & Archive
- [`doc/reference/beginners_guide.md`](doc/reference/beginners_guide.md) — General graphics programming introduction (companion study material).
- [`doc/reference/cpp_techniques.md`](doc/reference/cpp_techniques.md) — General C++ and real-time graphics patterns textbook (companion study material).
- [`doc/reference/research.md`](doc/reference/research.md) — General OpenUSD, Vulkan, ray tracing, and UE5 study notes (companion study material).
- [`doc/refactor_dependencies.md`](doc/refactor_dependencies.md) — `[COMPLETED / ARCHIVED]` historical Jan 2026 CPM migration plan.

---

## Contributing & License

Please read [`CONTRIBUTING.md`](CONTRIBUTING.md) before opening a pull request. Released under the **MIT License** — see [`LICENSE`](LICENSE).
