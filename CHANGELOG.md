# Changelog

All notable changes to `usd_vulkan_engine` are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- **3D Authoring Agent Roadmap & `[TO-DO]` Documentation Alignment:** Added [`docs/roadmap.md`](docs/roadmap.md) defining the phased USD-Native 3D Authoring Agent blueprint (Phase 0 stability [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2)–[`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6), 3 shared architectural rails, and Phases 1–5 RFCs [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9)–[`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)), aligned `[TO-DO]`-tagged roadmap documentation across repository guides (`README.md`, `docs/*.md`, `CONTRIBUTING.md`, `SECURITY.md`, `.github/PULL_REQUEST_TEMPLATE.md`), and incorporated Dependabot GitHub Actions upgrades (`actions/cache@v6` in [`#7`](https://github.com/predator17/usd_vulkan_engine/pull/7), `actions/checkout@v7` in [`#8`](https://github.com/predator17/usd_vulkan_engine/pull/8)).
- **Composite UI Screenshot & Initial Panel CLI:** Added `--screenshot-ui <out.png>` (Vulkan §8.2-compatible offscreen composite pass via `Renderer::captureCompositeRGBA8` / `saveCompositeScreenshotPNG`), `--ui-panels <csv>`, and `--select-prim <path>` for deterministic viewport + Dear ImGui capture.
- **100%-Widget Human-Operation GUI Test Suite (`usd_vk_gui_tests`):** Replaced legacy GUI tests with 4 modular suites (`test_gui_maya_and_resize.cpp`, `test_gui_usdview_workflows.cpp`, `test_gui_render_and_gi_controls.cpp`, `test_gui_menus_dialogs_and_isolation.cpp`) powered by `IMGUI_ENABLE_TEST_ENGINE` (`src/ui/imgui_test_hooks.{hpp,cpp}`), `WidgetRectTracker`, and `GuiHumanDriver`.
- **Visual-First README & Dedicated CLI Reference:** Added [`docs/cli.md`](docs/cli.md), curated 1920×1080 ASWF ALab + Dear ImGui showcase screenshots in `docs/images/`, and refreshed all guides under `docs/`.
- **ASWF Governance & Code-Quality Infrastructure:** Added `.clang-format`, `.clang-tidy`, `.editorconfig`, `.gitattributes`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, `CHANGELOG.md`, `cmake/CompilerWarnings.cmake` (`USD_VK_WARNINGS_AS_ERRORS`), `linux-gcc-asan` preset, and `.github/` issue/PR/Dependabot templates.

### Changed
- **100% Relocatable Native OpenUSD Stack:** Relocated `OpenUSD/` → `third_party/openusd/` with `$ORIGIN`-relative ELF `RUNPATH`s and relative convenience symlinks (retaining a deprecated CMake fallback).
- **Standardized Repository Layout:** Renamed `doc/` → `docs/` (removing retired internal logs and non-project textbook references), moved offline ALab tailoring tools to `tools/alab_tailor/`, consolidated `spinning_cube.usda` and `walk_cycle.usda` under `data/scenes/`, and removed redundant `data/external/.gitkeep`.
- **Hydra-Clean Module Decoupling & C++23/Vulkan Hardening:**
  - Decoupled `Renderer` from `ImGuiRenderer` via `OverlayRenderCallback` and `SwapchainRecreatedCallback`; isolated `<pxr/usd/usd/stage.h>` in `src/usd/stage_internal.hpp`; broke the `usd → scene` cycle via `src/usd/volume_data.hpp`; consolidated `src/core/path_utils` and preset-agnostic `src/render/shader_loader`.
  - Added thread-safe `VulkanContext::SingleTimeCommandScope` + dedicated single-time command pool + graphics-queue mutex, deterministic RAII cleanup in `~Renderer()` and `~LumenGIPipeline()`, zero-copy prototype `MeshData`, `std::jthread` + RAII `tinyexr`/`shaderc` guards, GLSL UDIM bounds / `safeNormalize` / uniform-control-flow `dFdx`/`dFdy` / `hitT` Beer-Lambert fixes, and zero actionable `clang-tidy` / `-Wsign-conversion` diagnostics.
- **UI & Input Polish:** Redirected interactive `imgui.ini` persistence to the OS user configuration directory (zero stray `./imgui.ini`), resolved default floating-panel overlaps at `1920×1080`, improved `Esc` popup/dialog dismissal, added `Alt+F4` exit, and eliminated per-frame UI heap allocations.
- **Build & CI Hygiene:** Marked CPM third-party targets `SYSTEM`, enabled `GIT_SHALLOW TRUE`, disabled Vulkan validation by default in Release presets (`ON` in Debug/`linux-gcc-asan`), aligned direct-first proxy detection across all `scripts/*.sh`, and expanded `.github/workflows/ci.yml` to validate all 9 presets and run `usd_vk_material_tests` + `usd_vk_gui_tests` under headless Mesa `llvmpipe`.

## [0.2.0] - 2026-12-23

### Added
- Native **OpenUSD `v26.11.1`** integration (`UsdGeomMesh`, `UsdGeomSubset`, `UsdGeomBasisCurves` ribbon billboarding, `UsdGeomPoints`, `UsdVolVolume` procedural FBM preview grids, `UsdSkel` CPU/GPU skinning, all 6 `UsdLux` schemas + `shadowLink`, `UsdGeomCamera` `fovY`/roll, payloads, `VariantSet`s, instancing/`PointInstancer`, USDZ `ArAsset`).
- **MaterialX `v1.39.6`** (`VkShaderGenerator` + live G-Buffer specialization) and **8-lobe OpenPBR `v1.1.2`** BSDF + `UsdPreviewSurface` translator + 8192-slot bindless `TextureManager` (BC7/BC4/BC6H DDS/KTX2, tiled EXR/ACEScg, GPU UDIM `1001..1120`).
- **Hybrid Hardware-RT Lumen-style GI** (`VK_KHR_ray_query` + `VK_KHR_acceleration_structure` with `--no-rt` fallback), GPU frustum culling (`vkCmdDrawIndexedIndirectCount`), persistent voxel Surface Cache, 8-bounce Snell refractive glass, backlit skylights, 4-pass À-Trous denoiser, BuiltinTAAU + RCAS, ACES/AgX tonemapping, volumetric raymarching, async compute, multi-threaded command recording, and live GLSL hot-reload.
- **`usdview`-class interactive Dear ImGui `v1.93.1` viewport** with Maya navigation, live resize, Scene Outliner, Skeleton Inspector, Lumen GI Controls, GPU Profiler & Telemetry, Playback Controls, and File Loader.
- Reproducible **ASWF ALab** non-3DGS GPU tailoring pipeline (`tools/alab_tailor/`) and 6 automated Catch2 v3 / CTest suites (`core`, `usd`, `material`, `render`, `lumen_gi`, `gui`).
