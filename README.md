# USD Vulkan Engine

[![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C?logo=cplusplus&logoColor=white)](CMakeLists.txt)
[![Vulkan 1.3–1.4](https://img.shields.io/badge/Vulkan-1.3%E2%80%931.4-AC162C?logo=vulkan&logoColor=white)](docs/architecture.md)
[![OpenUSD v26.11.1](https://img.shields.io/badge/OpenUSD-v26.11.1-2B5B84)](docs/usd_and_materials.md)
[![MaterialX v1.39.6](https://img.shields.io/badge/MaterialX-v1.39.6-4B8BBE)](docs/usd_and_materials.md)
[![OpenPBR v1.1.2](https://img.shields.io/badge/OpenPBR-v1.1.2-6B4C9A)](docs/usd_and_materials.md)
[![CI](https://img.shields.io/badge/CI-Linux%20%7C%20Windows%20%7C%20macOS-2EA44F?logo=githubactions&logoColor=white)](.github/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

A **C++23 / Vulkan 1.3–1.4** real-time rendering engine pairing native **Pixar OpenUSD `v26.11.1`**, **ASWF MaterialX `v1.39.6`**, and the **8-lobe OpenPBR Surface `v1.1.2`** BSDF with a **Hybrid Hardware-RT Lumen-Style Global Illumination** pipeline and a `usdview`-class Dear ImGui viewport. Actively evolving from a high-fidelity real-time viewer into a **USD-Native 3D Authoring Agent** — see the **`[TO-DO]`** [Architecture Blueprint & Roadmap](docs/roadmap.md) for the planned authoring, AI agent, OpenVDB, and creation milestones.

![USD Vulkan Engine rendering ASWF ALab with Hybrid Hardware-RT Lumen GI and floating Dear ImGui viewport controls](docs/images/alab_hero_viewport.png)

*1920×1080 real-time composite capture (`--screenshot-ui`) of the external ASWF DPEL ALab production stage (`renderCam`, `frame 1004`, BuiltinTAAU `0.67×` + RCAS, ACES) with floating **Stats**, **Lumen GI Controls**, and **PlaybackControls**. ALab asset © Animal Logic / Netflix Animation Studios, used under the ASWF Digital Assets License v1.1 (not vendored).*

---

## Visual Showcase

| | |
| :---: | :---: |
| ![ALab workbench glassware with GPU Profiler](docs/images/alab_workbench_glassware.png)<br>**Refractive Glassware & Live GPU Profiler (`mk020_0080`):** Glossy red oak workbench, 8-bounce Snell refractive green flask & test-tube rack (unblurred À-Trous bypass), UDIM props, and live 11-pass Vulkan hardware timestamp bars. | ![ALab sunlit louvered windows in AgX with Scene Outliner](docs/images/alab_skylight_gi.png)<br>**Sunlit Louvers, AgX & Scene Outliner (`mk020_0030`):** Warm sunbeams through `shadowLink`-excluded louvered windows, silky AgX highlight roll-off across hydroponic plants & copper sink, and auto-expanded 38K-prim **Scene Outliner**. |
| ![ALab oscilloscope, CRT TV and beaker with Outliner selection](docs/images/alab_oscilloscope_crt.png)<br>**Emissive Glass Displays & Prim Selection (`mk020_0250`):** Glowing green phosphor oscilloscope, `"ANIMAL LOGIC COLOUR"` CRT behind glossy glass, foreground `50 mL` refractive beaker, **Stats**, and `--select-prim` **Scene Outliner** focus. | ![ALab indirect GI debug view with GPU Telemetry](docs/images/alab_gi_indirect_debug.png)<br>**Indirect GI Diagnostic Pass (`--debug-view indirect`):** Pure multi-bounce indirect radiance with direct lighting stripped, revealing warm amber/crimson workbench color bleed alongside live VRAM and culling telemetry. |

---

## Core Capabilities (Implemented Today)

### 1. OpenUSD `v26.11.1` Scene Ingestion (`src/usd/`, `src/scene/`, `src/animation/`)
- **Composition & Filtering:** Sublayers, references, live `LoadAll`/`LoadNone` payloads, runtime `VariantSet` switching, `RenderPurposeMode` (`render`/`proxy`/`both`), `MaterialPurposeMode` (`full`/`preview`/`all`), and canonical Y-up meter normalization (`metersPerUnit` / `upAxis`).
- **Geometry, Curves, Points & Volumes:** Arbitrary n-gon `UsdGeomMesh` ear-clipping triangulation (`holeIndices`, all 5 primvar interpolation modes, `UsdGeomSubset`), `UsdGeomBasisCurves` (camera-billboarded ribbons & Bishop tubes with `WorkParallelForN` dynamic playback), `UsdGeomPoints`, and `UsdVolVolume` (OpenVDB header validation + deterministic procedural 3D FBM preview voxel grids).
- **Lighting, Cameras, Instancing & Rigging:** Native scenegraph instancing & `PointInstancer`, all 6 `UsdLux` schemas with 8-bit hardware TLAS `shadowLink:excludes`, exact `UsdGeomCamera` `fovY` & roll preservation, CPU & GPU `UsdSkel` skinning, and USDZ embedded `ArAsset` texture loading.

### 2. MaterialX `v1.39.6` & 8-Lobe OpenPBR `v1.1.2` (`src/material/`, `src/shaders/openpbr_bsdf.glsl`)
- **Live ShaderGen & Translation:** Shared `MaterialX v1.39.6` stack driving `VkShaderGenerator`, live procedural G-Buffer specialization (`--mtlx-live-shaders`), decoupled procedural baking fallback, and a physically calibrated `UsdPreviewSurface` translator.
- **Full 8-Lobe OpenPBR BSDF:** EON diffuse, anisotropic GGX + multi-scattering specular/metal, solid/thin-walled transmission, subsurface, clearcoat + `coat_darkening`, Zeltner LTC fuzz/sheen, Belcour/Airy thin-film iridescence, and linear HDR nits emission.
- **8192-Slot Bindless `TextureManager`:** Sampler deduplication, hardware BC7/BC4/BC6H DDS DX10 & KTX2 streaming, tiled/mipmapped OpenEXR (`R16_SFLOAT` 1-channel, `--acescg-exr` AP1 → Rec.709), true GPU multi-UDIM (`1001..1120`), and fair VRAM budget management.

### 3. Hybrid Hardware-RT Lumen-Style GI & GPU Scalability (`src/render/gi/`)
- **GPU-Driven Geometry & Acceleration Structures:** GPU frustum culling (`vkCmdDrawIndexedIndirectCount`), unified merged VB/IB with direct BDA BLAS offsets, dense `m_gpuToSceneInstanceIdx` reverse instance mapping, and in-place `UPDATE_KHR` BLAS refit for GPU skinning (`--gpu-skinning`) and animated geocaches/fur.
- **Multi-Pass Lighting, Picking, Denoising & Upscaling:** 6-MRT G-Buffer (adding shared `m_gObjectId` `eR32G32Uint` for `.r = gpuInstId + 1` and `.g = prototype-global triIdx`), Hi-Z pyramid, adaptive voxel Surface Cache, full-sweep local RIS + 8-bounce Snell refractive glass + backlit translucent skylights (`VK_KHR_ray_query` with automatic `--no-rt` fallback), jitter-compensated spatiotemporal + 4-pass À-Trous denoiser, 3D volumetric raymarching, `BuiltinTAAU` + FidelityFX RCAS (`DLSS`/`FSR`/`XeSS` hooks), ACES/AgX/None tonemapping, async GPU picking / lock-free bitset marquee (`selection_marquee.comp`) / RT+CPU ray pick (`selection_ray_pick.comp`), post-tonemap jitter-compensated selection outline (`selection_highlight.frag`, zero HDR/`--exr-out` leak), and Wireframe selection highlighting.
- **Concurrency & Diagnostics:** Dedicated async compute (`--async-compute`), multi-threaded secondary command recording (`--mt-recording`), live GLSL shader hot-reload (`--shader-hot-reload`), and Vulkan hardware timestamp profiling (11 baseline passes + 4 on-demand selection/picking scopes).

### 4. `usdview`-Class Interactive Viewport & Command Bus (`src/camera/`, `src/command/`, `src/ui/`, `src/app/`)
- **Strict Maya/Houdini Viewport, 3D Picking & Undo/Redo:** Strict `Alt`-chorded Maya/Houdini navigation with Dear ImGui input isolation, plain/`Shift`/`Ctrl` `LMB` click picking & rubber-band marquee selection, repeated-click (`<= 2 px`) glass/depth-layer cycling, union-bounds `F` focus, non-quitting layered `Esc` (`Ctrl+Q`/`Alt+F4` exit), pure-C++23 transactional `src/command/` (`CommandRegistry`, `CommandHistory` `Ctrl+Z`/`Ctrl+Shift+Z`/`Ctrl+Y`), real-time border-drag redraw (`0×0` minimize/restore, zero VMA leaks), and pre-UI PNG/EXR (`--screenshot`, `--exr-out`) or full composite UI PNG (`--screenshot-ui`) capture.
- **Floating Dear ImGui `v1.93.1` Workspace:** Non-overlapping **Stats**, bidirectional multi-select **Scene Outliner** (auto-expand/scroll reveal & `[#idx]` `PointInstancer` badges), **Lumen GI Controls**, **GPU Profiler & Telemetry**, **Skeleton Inspector**, **PlaybackControls**, **Edit** menu, and **File Loader** panels persisting layout in OS user-config directories (zero stray `./imgui.ini`).

---

## Quick Start

### Recommended: Hermetic Project-Local Bootstrap (`scripts/bootstrap.py`)

[`deps.manifest.json`](deps.manifest.json) + [`scripts/bootstrap.py`](scripts/bootstrap.py) (stdlib-only Python 3.9+) provision every build tool, SHA-256 verified C/C++ source package, and `$ORIGIN`-relocatable OpenUSD stack strictly inside gitignored project-local directories (`.toolchain/`, `third_party/src/`, `third_party/openusd/`) and generate gitignored `cmake/LocalDeps.cmake` + `CMakeUserPresets.json`:

```bash
# 1. Provision .toolchain/ (CMake 3.31.8, Ninja 1.12.1, slim Vulkan SDK 1.4.370.0),
#    third_party/src/, relocatable third_party/openusd/, and CMakeUserPresets.json
python3 scripts/bootstrap.py all

# 2. Configure, build, test, and audit zero external third-party header leaks
.toolchain/cmake/3.31.8/bin/cmake --preset local-release
.toolchain/cmake/3.31.8/bin/cmake --build --preset local-release --parallel
.toolchain/cmake/3.31.8/bin/ctest --preset local-release --output-on-failure
python3 scripts/bootstrap.py audit-headers --build-dir build/local-release
```

### Legacy / System-CMake Presets (`CMakePresets.json`)

Install platform prerequisites (see [`docs/building.md`](docs/building.md) for Rocky Linux, Ubuntu, Windows, macOS, and the VFX Reference Platform CY2026 matrix), invoke the compatibility shim `./scripts/setup_usd.sh` (forwards to `bootstrap.py native-stack`), then configure, build, and test via [`CMakePresets.json`](CMakePresets.json):

```bash
# 1. Build the local relocatable OpenUSD + MaterialX + oneTBB stack (compatibility shim)
./scripts/setup_usd.sh

# 2. Configure, build, and test via CMakePresets.json
#    (use linux-gcc-release on Ubuntu, msvc-release on Windows, macos-release on macOS,
#     or linux-gcc-asan for Debug + ASan/UBSan)
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure
```

### Launch Recipes

`CMAKE_BUILD_RPATH` and `$ORIGIN` RPATHs resolve all native libraries cleanly from the repository root without setting `LD_LIBRARY_PATH` (substitute `build/gcc15-release` if using the Rocky system preset):

```bash
# Interactive viewer (defaults to data/scenes/01_cornell_box_gi.usda)
./build/local-release/src/app/usd_vulkan_engine

# Live MaterialX G-Buffer specialization on Tier-1 procedural nodegraphs
./build/local-release/src/app/usd_vulkan_engine \
  --mtlx-live-shaders data/scenes/03_materialx_nodegraph_showcase.usda

# Headless BuiltinTAAU 0.67x + AgX capture (pre-UI PNG/EXR + composite UI PNG)
./build/local-release/src/app/usd_vulkan_engine --headless --frames 24 \
  --upscaler taau --upscale-scale 0.67 --tonemap agx \
  --ui-panels stats,gi --screenshot /tmp/cornell.png \
  --screenshot-ui /tmp/cornell_ui.png --exr-out /tmp/cornell.exr \
  data/scenes/01_cornell_box_gi.usda

# Non-RT screen-space + analytical OpenPBR fallback mode
./build/local-release/src/app/usd_vulkan_engine --headless --frames 8 --no-rt \
  data/scenes/01_cornell_box_gi.usda

# Tailored external ASWF ALab Stage-B (1080p TAAU 0.67x, ACES e0.85, frame 1004 paused)
./build/local-release/src/app/usd_vulkan_engine \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --pause --max-tex-dim 2048 \
  --tonemap aces --exposure 0.85 --upscaler taau --upscale-scale 0.67 --no-validation
```

See [`docs/cli.md`](docs/cli.md) for all CLI flags, aliases, defaults, and floating UI panel tokens.

---

## Viewport Controls

| Input | Action |
| --- | --- |
| `Alt + LMB` drag | **Tumble / Orbit** around target (strict Maya/Houdini; level `+Y` horizon, `±89.5°` pole clamp) |
| `Alt + MMB` drag | **Track / Pan** camera (1:1 Maya screen-space pixel tracking) |
| `Alt + RMB` drag / Mouse Wheel | **Dolly / Zoom** exponentially (right/down/scroll-up = in; Wheel works without `Alt`) |
| `LMB` click (`<= 4 px`) / drag (`> 4 px`) | **Pick Replace** (empty sky clears; repeated click `<= 2 px` cycles depth layers through glass/occluders) / **Marquee Replace** |
| `Shift + LMB` click / drag | **Add** to Selection (Pick / Marquee) |
| `Ctrl + LMB` click / drag | **Toggle** in Selection (Pick / Marquee) |
| `Q` | **Select Tool** (active viewport tool hook) |
| `F` | **Frame Selection Union** (fits union bounds of selected prims / `PointInstancer` items; falls back to **Frame All**) |
| `A` | **Frame All** scene geometry |
| `Home` | **Reset Camera** to active authored `UsdGeomCamera` (`fovY` & roll preserved) |
| `Ctrl + Z` / `Ctrl + Shift + Z` *(or `Ctrl + Y`)* | **Undo / Redo** (`CommandHistory`) |
| `Space` / `Left` / `Right` | **Play / Pause** and **Step Previous / Next Frame** |
| `Ctrl + O` | **Open USD / MaterialX** file loader (`.usd`, `.usda`, `.usdc`, `.usdz`, `.mtlx`) |
| `Esc` | **Layered Dismiss** (dismiss popup/menu/dialog → cancel active marquee → clear selection; **never quits**) |
| `Ctrl + Q` / `Alt + F4` | **Exit** application immediately (also `File → Exit`) |

---

## Supported Platforms & Core Stack

| Platform | CMake Presets (`CMakePresets.json`) | Toolchain & WSI Notes |
| --- | --- | --- |
| **Linux (Rocky 9.9 / Ubuntu 24.04)** | `gcc15-{release,debug}`, `linux-gcc-{release,debug,asan}` | GCC 15 / system GCC, Ninja, X11/XCB default (`-DUSD_VK_ENABLE_WAYLAND=ON` optional), CI full build + `llvmpipe` GPU suites |
| **Windows 11 (`x64`)** | `msvc-release`, `msvc-debug` | MSVC 2022+, Ninja, Win32 WSI, CI verified (`-DUSD_VK_REQUIRE_USD=OFF` core build) |
| **macOS 15 (`Darwin`)** | `macos-release`, `macos-debug` | AppleClang, Ninja, Cocoa + MoltenVK (`VK_KHR_portability_enumeration` / `subset`, non-RT fallback), CI verified |
| **WSL2 Linux** | `gcc15-release` / `linux-gcc-release` | Secondary support via X11/WSLg (`--no-rt` on software/translation Vulkan ICDs) |

**Core Dependencies:** OpenUSD `v26.11.1`, MaterialX `v1.39.6` (OpenPBR `v1.1.2`), oneTBB `v2023.2.0`, Vulkan-Headers/Hpp/Loader `v1.4.370`, VMA `v3.5.0`, `shaderc`, GLM `1.0.3`, GLFW `3.5.1`, Dear ImGui `v1.93.1`, ImGuiFileDialog `v0.6.8`, `stb`, `tinyexr v1.0.13`, `spdlog v1.17.0`, Catch2 `v3.16.1`, CPM `v0.43.2`. See [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md).

---

## Verification & Included Sample Scenes

- **7 Automated CTest Suites (`Catch2 v3.16.1`):** `usd_vk_core_tests`, `usd_vk_usd_tests`, `usd_vk_command_tests`, `usd_vk_material_tests`, `usd_vk_render_tests`, `usd_vk_lumen_gi_tests`, and the 5-file 100%-widget human-operation **`usd_vk_gui_tests`** (`IMGUI_ENABLE_TEST_ENGINE` + `WidgetRectTracker` + `GuiHumanDriver`).
- **Tier-1 Committed USD/MaterialX Suite (`461.58 KiB`, 100% `usdchecker --strict` clean):**
  - [`01_cornell_box_gi.usda`](data/scenes/01_cornell_box_gi.usda) — Cornell Box color bleed, chrome reflection & 2nd-bounce GI.
  - [`02_openpbr_calibration_matrix.usda`](data/scenes/02_openpbr_calibration_matrix.usda) — 8×6 OpenPBR `v1.1.2` calibration matrix across all 8 lobes.
  - [`03_materialx_nodegraph_showcase.usda`](data/scenes/03_materialx_nodegraph_showcase.usda) + [`procedural_showcase.mtlx`](data/materials/procedural_showcase.mtlx) — 4 procedural MaterialX `v1.39` graphs.
  - [`04_usd_composition_instancing.usda`](data/scenes/04_usd_composition_instancing.usda) — Sublayers, payloads, `VariantSet`s, `PointInstancer` & GPU culling.
  - [`05_lumen_gi_alcove_corridor.usda`](data/scenes/05_lumen_gi_alcove_corridor.usda) — Dynamic off-screen bounce, moving beacon, shutter & thin-wall test.
  - [`06_curves_points_volumes.usda`](data/scenes/06_curves_points_volumes.usda), [`spinning_cube.usda`](data/scenes/spinning_cube.usda) & [`walk_cycle.usda`](data/scenes/walk_cycle.usda) — Curves, points, volumetric plume & 19-joint `UsdSkel`.
- **Tier-2 Industry Benchmarks (Gitignored):** Managed on demand via [`scripts/download_usd_test_assets.sh`](scripts/download_usd_test_assets.sh), plus optional ASWF ALab GPU tailoring via [`tools/alab_tailor/tailor_alab.py`](tools/alab_tailor/tailor_alab.py).

---

## Roadmap: USD-Native 3D Authoring Agent

> [!NOTE]
> **Phase 1A ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9))**, the core **`src/command/`** transactional bus (Rail 2 core), and the shared 6th G-Buffer ID MRT **`m_gObjectId`** (Rail 3 ID half) are **implemented on `main`**. All rows and items tagged **`[TO-DO]`** below are planned RFC capabilities tracked on GitHub and are **not yet implemented in code**. See [`docs/roadmap.md`](docs/roadmap.md) for the full dependency DAG, target module graph, verified engineering constraints, and open architectural design questions.

Three shared architectural rails underpin all authoring milestones without breaking the engine's Hydra-clean module boundaries:
1. **Non-Destructive USD Edit-Layer Manager & Validation Gate (`[TO-DO]`):** Session/override `SdfLayer` authoring in `USDStage`, `UsdNotice::ObjectsChanged` incremental sync, and linking OpenUSD `v26.11.1`'s already-built `libusd_usdValidation.so` (`usdchecker --strict` parity).
2. **Unified Transactional Command Bus (Core Implemented in `src/command/`; Authoring Commands `[TO-DO]`):** Pure-C++23 `ICommand`, `CommandRegistry` (typed schema + `RiskTier`), `CommandHistory` (Undo/Redo + coalescing), and `CompoundCommand` are live for selection & framing (`#9`), with USD authoring, gizmo, AI agent, and optional MCP commands planned in Phases 2–3.
3. **Shared 6th G-Buffer ID MRT & Async Vision Readback (`m_gObjectId` Implemented; Vision Snapshot `[TO-DO]`):** `m_gObjectId` (`eR32G32Uint`) + `m_gpuToSceneInstanceIdx` in `src/render/gi/scene_gpu_bridge.{hpp,cpp}` now drive `#9` picking/highlighting (ready to share with `#10` Cryptomatte and `#12` face picking), while non-blocking `Renderer::requestAsyncVisionSnapshot()` remains `[TO-DO]` for `#10`/`#15`.

| Phase | Status | GitHub Issues | Milestone Summary |
| :--- | :---: | :--- | :--- |
| **Phase 0A** | `[TO-DO]` | [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4), [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5), [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) | **Stabilization & Look-Dev Polish:** Fix animated ALab TLAS/BDA lockup (`#2`) & pause/scrub temporal boiling (`#3`), plus Stoat look-dev & compact-viewport polish (`#4`–`#6`). |
| **Phase 0B–0C** | Rail 2 Core Implemented / Rail 1 `[TO-DO]` | Shared Rails ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)) | **Foundational Authoring Rails:** Pure-C++23 `src/command/` core (`CommandRegistry`, `CommandHistory`, `CompoundCommand`) **implemented**; USD Edit-Layer Manager, `UsdNotice` sync, and `libusd_usdValidation.so` gate `[TO-DO]`. |
| **Phase 1A** | **Implemented** | [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) | **3D Picking, Highlighting, Outliner Sync & `F` Focus:** Shared 6th G-Buffer ID MRT (`m_gObjectId`), `m_gpuToSceneInstanceIdx`, async click/bitset marquee/RT+CPU ray pick, post-tonemap jitter-compensated outline (zero EXR leak), Wireframe highlight, Strict Maya/Houdini controls, non-quitting `Esc`, bidirectional multi-select Outliner sync & `CommandHistory` Undo/Redo. |
| **Phase 1B** | `[TO-DO]` | [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10) | **Rich AOVs, Multi-Pass EXR & Vision Capture:** Rich AOVs (reusing `m_gObjectId` for ObjectID/Cryptomatte), split-compare, multi-pass EXR & async vision snapshot (`#10`). |
| **Phase 2** | `[TO-DO]` | [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13) | **Interactive Authoring & Keyframe Animation:** `W`/`E`/`R` TRS gizmos, zero-stall GPU transform sync & USD `xformOp` authoring (`#11`); hybrid `timeSamples` + scalar `TsSpline` (`libusd_ts.so`) keyframing & Curve Editor (`#13`). |
| **Phase 3** | `[TO-DO]` | [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16) *(A)* | **Native 3D AI Authoring Agent & Procedural Creation:** `src/agent/` BYOK LLMs, OS keychain, SSE, vision self-verification, guardrails & optional MCP (`#15`); `src/creation/` procedural USD kits, MaterialX library, procedural anim & `UsdGeomPoints` VFX (`#16` Part A). |
| **Phase 4** | `[TO-DO]` | [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16) *(B)* | **Native OpenVDB/NanoVDB & Sim/Gen Creation:** Sparse GPU HDDA `VolumetricRenderer`, `Scene::m_volumeRevision` & async `VdbSequenceCache` (`#14`); OpenVDB fluid VFX, BYOK/local Text/Image-to-3D `AssetNormalizer` & `UsdSkel` retargeting (`#16` Part B). |
| **Phase 5** | `[TO-DO]` | [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12) *(5A → 5B)* | **Sub-Object Mesh Manipulation:** Phase 5A topology-preserving Vertex/Edge/Face picking + TRS + soft selection (`BLAS` refit); Phase 5B (optional) half-edge Extrude / Bevel / Delete / Weld. |

> See [`docs/roadmap.md`](docs/roadmap.md) for the complete Phase 0–5 Mermaid execution DAG, target module graph (`src/command/` implemented; `src/agent/` & `src/creation/` `[TO-DO]`), verified engineering constraints (`TsSpline` scalar-only authoring, `tinyexr v1.0.13` `DWAA`/`DWAB` gap, `AssetNormalizer`), and the **Open Architectural Design Questions** open for community feedback.

---

## Documentation Map

| Guide | Contents |
| --- | --- |
| [`docs/roadmap.md`](docs/roadmap.md) | **`[TO-DO]`** 3D Authoring Agent blueprint, 3 shared architectural rails, Phase 0–5 DAG, RFC tracker (`#2`–`#16`) & open design questions |
| [`docs/architecture.md`](docs/architecture.md) | Hydra-clean module graph, Vulkan 1.3–1.4 extensions, RAII & composite capture, Hybrid Hardware-RT Lumen GI pipeline & `[TO-DO]` evolution |
| [`docs/building.md`](docs/building.md) | Hermetic `scripts/bootstrap.py` + `deps.manifest.json`, VFX Reference Platform CY2026 matrix, relocatable `third_party/openusd/`, all 9 `CMakePresets.json` presets, compiler warnings, proxy handling, CI |
| [`docs/cli.md`](docs/cli.md) | Exhaustive CLI flag reference (`--screenshot-ui`, `--ui-panels`, `--select-prim`, GI/USD budgets), Maya controls & panels |
| [`docs/usd_and_materials.md`](docs/usd_and_materials.md) | OpenUSD extraction, procedural `VolumeExtractor` scope, MaterialX ShaderGen, 8-lobe OpenPBR BSDF, bindless `TextureManager` |
| [`docs/testing.md`](docs/testing.md) | All 7 CTest suites (incl. `usd_vk_command_tests` and 5-file 100%-widget `usd_vk_gui_tests`), `usdchecker --strict`, radiometric & ALab verification |
| [`docs/usd_test_datasets.md`](docs/usd_test_datasets.md) | Tier-1 (`data/scenes/`) & Tier-2 (`scripts/download_usd_test_assets.sh`) catalog + `tools/alab_tailor/` GPU tailoring guide |
| [`CHANGELOG.md`](CHANGELOG.md) | Release history and architecture / tooling milestones |
| [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) | Software pins (commit SHAs vs. release tags), licenses, and external dataset attributions |
| [API Reference (Doxygen)](https://predator17.github.io/usd_vulkan_engine/) | Live C++23 Doxygen API reference built from [`Doxyfile`](Doxyfile) via [`.github/workflows/docs.yml`](.github/workflows/docs.yml) (`mkdir -p build/doxygen && doxygen Doxyfile` locally) |

---

## Contributing, Governance & License

Contributions are welcome (please sign commits with `git commit -s` per our DCO policy) — see [`CONTRIBUTING.md`](CONTRIBUTING.md), [`GOVERNANCE.md`](GOVERNANCE.md), [`MAINTAINERS.md`](MAINTAINERS.md), [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md), and [`SECURITY.md`](SECURITY.md). Released under the **MIT License** ([`LICENSE`](LICENSE)). External ASWF DPEL ALab screenshots are used strictly for visual demonstration with attribution under the **ASWF Digital Assets License v1.1**.
