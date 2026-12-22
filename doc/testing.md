# Testing & Verification Guide

`usd_vulkan_engine` uses **Catch2 `v3.16.1`** registered across **6 CTest suites** (`CMakePresets.json`), Pixar's **`usdchecker --strict`** validator, headless Vulkan RTX 3080 radiometric & scalability tests, a **10-scenario human-mimicking interactive GUI suite (`usd_vk_gui_tests`)**, hidden live ASWF ALab verification benchmarks (`[.alab_live]`, `[.alab_live_fur]`), and GitHub Actions CI ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml)) on **`main`** — all with LunarG **Vulkan SDK `1.4.370.0`** and **`VK_LAYER_KHRONOS_validation` active**.

---

## 1. Running All Test Suites (CTest)

From the repository root (no `LD_LIBRARY_PATH` required — `CMAKE_BUILD_RPATH` is embedded cleanly):

```bash
# Build and run all 6 registered CTest suites
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure
```

Run an individual suite or filter by Catch2 tag/name directly from the repository root:

```bash
./build/gcc15-release/tests/usd_vk_core_tests -s
./build/gcc15-release/tests/usd_vk_usd_tests -s
./build/gcc15-release/tests/usd_vk_material_tests -s
./build/gcc15-release/tests/usd_vk_render_tests -s
./build/gcc15-release/tests/usd_vk_lumen_gi_tests -s
./build/gcc15-release/tests/usd_vk_gui_tests -s

# Example Catch2 tag or test-case filters
./build/gcc15-release/tests/usd_vk_core_tests "[camera][maya]"
./build/gcc15-release/tests/usd_vk_usd_tests "[alab]"
./build/gcc15-release/tests/usd_vk_render_tests "[scalable]"
./build/gcc15-release/tests/usd_vk_gui_tests "[cli]"

# Hidden live ASWF ALab benchmarks (require local data/external/alab symlink)
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live]"
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live_fur]"
```

---

## 2. Test Suite Inventory & Verified Coverage (6/6 CTest Suites — 164/164 Test Cases)

| CTest Target | Test Files (`tests/`) | Verified Counts (RTX 3080, Vulkan SDK `1.4.370.0`, Validation ON) | What It Validates |
| --- | --- | --- | --- |
| **`usd_vk_core_tests`** | `tests/core/test_{assert,bounds,camera,color,logger,timer,transform}.cpp` | **51/51 cases** (`1.25 s`, PASS) | `Logger::init`/`info`/`shutdown` (C++23 `fmt::v12`), HDR unclamped `Color`, `Bounds`, `Transform` hierarchies, `Timer`, `USD_TRUE`/`USD_FALSE`, and **7 `usd_vk::Camera` Maya math cases** (tumble sign conventions & `±89.5°` pole clamp, 1:1 track across distance/FOV, exponential dolly bounds, `frameBounds()` from `1 mm` to `1 km`, Vulkan `[0,1]` depth + Y-flip projection, `setFromPose()`, `setViewportSize()`). |
| **`usd_vk_usd_tests`** | `tests/usd/test_{stage_load,mesh_extraction,transform_extraction,material_extraction,curves_points_volumes,alab_compat}.cpp` | **38/38 cases / 383,317 assertions** (`0.59 s`, PASS; +2 hidden `[.alab_live*]` benchmarks) | Real OpenUSD `v26.11.1` stage loading, payloads, `lodVariant` (`512` vs `48` tris), 3-level `OrbitRig` (`<= 1e-5`), `PointInstancer` (`98/100`), scenegraph instancing, `UsdGeomSubset`, Z-up/cm conversion, all `UsdLux` lights (incl. legacy pre-21.02, blackbody, and two-sided `CylinderLight`), `UsdGeomCamera`, `UsdSkel` 19-joint zero-drift scrubbing, 8×6 OpenPBR matrix, Scene 03 MaterialX, `UsdPreviewSurface`, Scene 06 `UsdGeomBasisCurves`, `UsdGeomPoints`, `UsdVolVolume` + OpenVDB validation, `SceneHierarchyNode` + `SkeletonInspectorData` + `GpuSkinnedMeshData`, `AnimationPlayer`, plus **8 `test_alab_compat.cpp` suites**: `RenderPurposeMode` filtering, `MaterialPurposeMode` + `MaterialBindingCaches` + `perfuv`/`st`/`surfaceU+surfaceV` UV matching, sublayer & bare-relative `<UDIM>` anchoring, `Ribbon` curve tessellation + `width*sqrt(stride)` + budget cap, non-zero `1004..1057` constant-topology geocache + `findCameraByPathOrName` + paused `timeCode` no-op guard, dielectric glass vs. alpha-cutout classification, and `useVertexColor` guard. |
| **`usd_vk_material_tests`** | `tests/material/test_materialx_openpbr.cpp` | **11/11 cases** (`27.18 s`, PASS, 0 validation errors) | Official MaterialX `v1.39.6` `VkShaderGenerator` → `shaderc` SPIR-V 1.6 on all 4 `procedural_showcase.mtlx` & 8 ASWF `Examples/OpenPbr/*.mtlx`, 8-lobe OpenPBR, `UsdPreviewSurface`, `openpbr_bsdf.glsl`, memory+disk SPIR-V cache, PNG/HDR/EXR `TextureManager`, **direct hardware BC7 / BC4 / BC6H DDS DX10 + KTX2 streaming with GPU compute sampling readback**, **UDIM `<UDIM>`/`1001..1120` + VRAM budget & virtual mip cap**, **MaterialX live G-Buffer MRT specialization into `vkCreateGraphicsPipelines` + `bakeProceduralMaps`**, and **`TemporalUpscaler` Halton jitter + live `640×360→1280×720` & `960×540→1920×1080` TAAU+RCAS dispatches**. |
| **`usd_vk_render_tests`** | `tests/render/test_{shader,vulkan_buffer,vulkan_context,vulkan_descriptor,vulkan_pipeline,vulkan_swapchain,scalable_tex_geo}.cpp` + `glfw_test_fixture.hpp` | **40/40 cases** (`23.28 s`, PASS, 0 validation errors) | Shared `GLFWTestFixture`, Vulkan 1.3/1.4 context (`shaderDemoteToHelperInvocation`, 8192 bindless limits) & validation messenger, RT/BDA/dynamic-rendering/async-compute probing, swapchain & resize recreation, VMA buffers, descriptors, pipelines, `ShaderCompiler`, 6 GPU scalability suites (`AsyncComputeSync`, `GpuProfiler`, `GpuFrustumCuller`, `GpuSkinner` + `refitPrototypeBLAS`, `VolumetricPass`, `ThreadedCommandRecorder`), plus **2 `test_scalable_tex_geo.cpp` suites**: `>256` (320+) bindless slots + `VkSampler` deduplication, low-level tiled/layered OpenEXR (`rgb.R` `R16_SFLOAT`, `rgb.R,G,B`), Academy ACEScg matrix, UDIM `1001..1111`, pre-upload downsampling, fair batch VRAM cap, normal `(0,0,0)` UV-gutter remapping, and DDS DX10 `BC4_UNORM` `{R,R,R,1}` swizzle. |
| **`usd_vk_lumen_gi_tests`** | `tests/render/test_lumen_gi.cpp` | **14/14 cases** (`119.23 s`, PASS, 0 validation errors) | Headless 1280×720 RTX 3080 radiometric, visual regression & scalability suite covering Scenes `01`–`06`, `--no-rt` fallback, normals/`BrainStem.usdz`/`CesiumMan.usdz`, Maya controls visual pixel verification, multi-res + `0×0` dynamic resize with ImGui, Wave 2 feature matrix (TAAU/GPU skinning/async compute/MT recording/RGBA8+EXR), **Case 13** (4-tile multi-UDIM GPU lookup `1001/1002/1011/1111` + 266-material `>256` bindless render + unified single-VB BDA BLAS), and **Case 14** (Part A: transparent glass RT shadows; Part B: 16-light weighted RIS + 2-sided `CylinderLight` + 4-pass denoised direct; Part C: dynamic geocache in-place VB + BLAS refit; Part D: `useVertexColor=false` guard against neon-cyan `displayColor`). |
| **`usd_vk_gui_tests`** | `tests/gui/test_gui_interactions.cpp` | **10/10 cases** (`70.79 s`, PASS, 0 validation errors) | **Human-mimicking end-to-end interactive GUI suite** driving real `usd_vk::Application` instances across all 10 interactive viewport, ImGui, resize, file-dialog, render-mode, animation, outliner, hot-reload, and CLI scenarios (0 stray `imgui.ini`). |

**Verified Full-Suite Aggregate (6/6 CTest suites):** **164/164 test cases PASS (`242.31 s`), 0 compiler warnings, 0 Vulkan `1.4.370.0` validation errors, 0 stray `imgui.ini`** on NVIDIA GeForce RTX 3080 (Vulkan SDK `1.4.370.0`, Driver `595.99.02`, `USD_VULKAN_ENGINE_VALIDATION=ON`).

---

## 3. Human-Mimicking Interactive GUI Test Scenarios (`usd_vk_gui_tests`)

[`tests/gui/test_gui_interactions.cpp`](../tests/gui/test_gui_interactions.cpp) exercises the live `usd_vk::Application` + GLFW + Dear ImGui + Vulkan + Lumen GI stack with deterministic simulated human mouse, keyboard, menu, and window-resize interactions (with `setIniPersistenceEnabled(false)` so zero stray `imgui.ini` files are created):

| Scenario | Test Case | What It Verifies End-to-End |
| :-: | --- | --- |
| **1** | **Maya Tumble** | `Alt+LMB` & plain `LMB` drags, 360° azimuth wrap, `±89.5°` pole clamping, and live rendered pixel centroid delta. |
| **2** | **Maya Track, Dolly & Framing** | `Alt+MMB`/`MMB` 1:1 screen-space tracking, `Alt+RMB`/`RMB` & scroll wheel exponential dolly, `F`/`A` Frame All, and `Home` reset to USD camera. |
| **3** | **Live Dynamic Viewport Resize** | Multi-resolution sequence `1280×720 → 800×600 → 1600×500 → 500×800 → 0×0 (minimize) → 1280×720` in both Native and `BuiltinTAAU 0.67×` modes (0 non-finite pixels, 0 validation errors). |
| **4** | **ImGui Mouse Capture Isolation** | Clicks/drags starting inside ImGui panels never rotate the camera; viewport drags crossing over ImGui panels continue uninterrupted and terminate cleanly on button release. |
| **5** | **File Dialog, Hot-Loading & Exit** | `Ctrl+O` opens `ImGuiFileDialog`, clicking Browse works, hot-loading Scenes `01 → 04 → 06` cleanly resets GPU state, and clicking `File -> Exit` exits cleanly. |
| **6** | **Render/Debug/Tonemap & RT Toggle** | Live transitions across all 4 `RenderMode`s, all 9 `DebugView`s, all 3 `TonemapMode`s (`ACES`/`AgX`/`None`), and live Hardware RT `ON → OFF → ON`. |
| **7** | **Animation Playback & GPU Skinning** | `Space` play/pause, playback speed, timeline scrubbing on Scene 04, and `--gpu-skinning` + in-place BLAS refit on `walk_cycle.usda`. |
| **8** | **Live USD Variants & Cameras** | Switching `lodVariant` (`high ↔ low`) updates live triangle counts (`512 ↔ 48`), and switching across all 3 authored USD cameras on Scene 05 updates rendered viewports. |
| **9** | **Outliner, Skeleton, Profiler & Hot-Reload** | Scene Outliner `setPrimVisible` produces verified live pixel delta, Skeleton Joint Inspector populates live joint data, `GpuProfiler` reports `getTotalGpuMs() > 0`, and live Shader Hot-Reload handles both valid shader updates and invalid-GLSL error recovery in an isolated temp directory. |
| **10** | **CLI Parser & Clean Headless Teardown** | Exhaustive `parseCommandLineArgs(...)` validation across all supported CLI flags + invalid/NaN rejection + headless teardown with zero stray files. |

---

## 4. Verified Radiometric & Visual Regression Benchmarks (`usd_vk_lumen_gi_tests`)

| Test Case / Scene | Verified Radiometric & Quantitative Ground Truth (1280×720, Validation ON) |
| --- | --- |
| **Case 1 — Scene 01 (`01_cornell_box_gi.usda`)** | Red floor bleed `RGB=(0.2253, 0.1598, 0.1654)` (`R > 1.36×B`); green floor bleed `RGB=(0.2900, 0.4820, 0.5112)` (`G > 1.66×R`); emissive blue bounce `RGB=(1.0284, 2.2726, 3.6188)`; chrome reflection contrast `Flank=(0.2310, 0.0200, 0.0223)` vs diffuse `Lum=0.2269`; 2nd-bounce ceiling `GI Lum=0.3758` vs `DirectOnly=0.0000`. |
| **Case 2 — Scene 02 (`02_openpbr_calibration_matrix.usda`)** | All 8 OpenPBR `v1.1.2` lobes finite & non-black (`0` NaN/Inf); Row 7 linear HDR emission rises monotonically `C0=0.090 → C2=0.898 → C5=80.34` (`max=100.25`). |
| **Case 3 — Scene 03 (`03_materialx_nodegraph_showcase.usda`)** | All 4 procedural MaterialX graphs baked & rendered with verified spatial luminance stddev: checker `0.60–0.63`, marble `0.32–0.38`, brushed normal `0.24–0.57`, patina copper `0.19–0.45`. |
| **Case 4 — Scene 05 (`05_lumen_gi_alcove_corridor.usda`)** | Indirect alcove `t=0` `fullLum=0.0460`, `sphereRGB=(0.0691, 0.0763, 0.0817)` (zero magenta wash); sealed `0.10 m` thin-wall chamber against 8000-nit magenta panel `meanLum=0.000044` (`< 0.01`, zero thin-wall leak); dynamic cyan beacon at `t=60f` raises alcove **25.5×** (`0.0460 → 1.1719`). |
| **Case 5 — Non-RT Fallback (`--no-rt`)** | `rtActive=false`, `meanLum=0.1682`, `0` NaN/Inf, `0` Vulkan validation errors. |
| **Case 6 — Normals, Mirrored Scale, `UsdSkel` & USDZ** | Mirrored negative-scale cube front normal alignment `> 0.95`; `BrainStem.usdz` `UsdSkel` `primvars:normals` alignment `> 97%`; `CesiumMan.usdz` embedded `ArAsset` texture chromatic pixels `> 1500`. |
| **Case 7 — Maya Controls Visual Verification** | Live GPU pixel centroids confirm `TumbleRight` (`639.5 → 700.5`), `TumbleDown` (`359.5 → 420.5`), `TumbleUp` (`359.5 → 298.5`), `Track(+100,+75)` (`(639.5,359.5) → (749.6,442.9)`), `DollyIn` (`37,636 → 112,896 px`), `DollyOut` (`37,636 → 12,996 px`). |
| **Case 8 — Multi-Res & `0×0` Dynamic Resize** | Live swapchain + GI + ImGui renders across `1280×720 → 640×360 → 1600×500 → 500×800 → 0×0 → 1280×720` (`nonFinite=0`, `meanLum=0.1379..0.4729`, `0` validation errors). |
| **Case 9 — Scene 06 (`06_curves_points_volumes.usda`)** | Renders `UsdGeomBasisCurves` fur bundle, `UsdGeomPoints` luminous particles, and verifies measurable 3D volumetric cloud plume scattering delta (`VolumetricPass` ON vs OFF). |
| **Case 10 — Scene 04 GPU Culling (`04_usd_composition_instancing.usda`)** | Verifies all 113 instanced meshes render with GPU frustum culling (`vkCmdDrawIndexedIndirectCount`) ON vs OFF parity. |
| **Case 11 — Scene 03 Live MaterialX G-Buffer Shaders** | Verifies `setMaterialXLiveShadersEnabled(true)` compiles and renders all 4 live procedural MaterialX G-Buffer shaders with crisp spatial luminance variance. |
| **Case 12 — Wave 2 Feature Matrix & Capture Round-Trip** | Verifies `BuiltinTAAU 0.67×` + RCAS, GPU skinning + BLAS refit on `walk_cycle.usda` (`t=6` vs `t=18`), `AsyncComputeSync` + `ThreadedCommandRecorder`, `captureTonemappedRGBA8` (ACES vs AgX), and `saveScreenshotEXR` round-trip via `tinyexr` in `std::filesystem::temp_directory_path()`. |
| **Case 13 — Multi-UDIM (`1001..1111`), `>256` Bindless & Single-VB BDA** | Renders a 4-tile UDIM set (`1001`, `1002`, `1011`, `1111`) on unified single-VB BDA BLAS geometry plus a 266-material (`>256` bindless slot) scene verifying exact per-tile color lookup and zero validation errors. |
| **Case 14 — Transparent Glass RT, Multi-Light RIS, Geocache Refit & `displayColor` Guard** | **Part A:** Sunlight through dielectric glass (`underGlass=1.184` vs `underOpaque=0.000`). **Part B:** 16-light weighted RIS + 2-sided `CylinderLight` + 4-pass denoised direct (`stdDev=0.0344`). **Part C:** Constant-topology dynamic geocache in-place VB + `UPDATE_KHR` BLAS refit. **Part D:** Textured material ignores neon-cyan `primvars:displayColor` (`useVertexColor=false`). |

---

## 5. OpenUSD Schema Gate (`usdchecker --strict`)

Every committed `.usda` file under `data/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
for f in data/spinning_cube.usda data/walk_cycle.usda data/scenes/*.usda data/scenes/lib/*.usda; do
  ./OpenUSD/install/26.11.1/bin/usdchecker --strict "$f"
done
```

All **10 committed `.usda` files** (including Scene 06 and all variant combinations in Scenes 02, 03, 04, and `prop_unit.usda`) are verified `usdchecker --strict` clean.

---

## 6. Headless Application Smoke Tests

The engine binary runs directly from the repository root in headless mode (hidden window, zero `imgui.ini` writes, full Vulkan validation active):

```bash
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/01_cornell_box_gi.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/02_openpbr_calibration_matrix.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 --mtlx-live-shaders data/scenes/03_materialx_nodegraph_showcase.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/04_usd_composition_instancing.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/05_lumen_gi_alcove_corridor.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/06_curves_points_volumes.usda

# BuiltinTAAU 0.67x + Non-RT fallback + AgX tonemap + PNG/EXR capture smoke test
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 8 --no-rt \
  --upscaler taau --upscale-scale 0.67 --tonemap agx \
  --screenshot /tmp/smoke.png --exr-out /tmp/smoke.exr \
  data/scenes/01_cornell_box_gi.usda
```

All 6 Tier-1 scenes exit with status `0`, **0 Vulkan validation errors**, and **0 stray files** created in the repository root.

### Headless Production ASWF ALab Verification CLI & Hidden Benchmarks

When the external gitignored ASWF ALab dataset is linked at `data/external/alab`, you can run both the hidden Catch2 OpenUSD live benchmarks and full headless Vulkan RTX 3080 renders with `[Diagnostics]` telemetry:

```bash
# Hidden OpenUSD live ALab benchmarks (Stage A entry.usda & Stage B entry_tailored_realtime.usda + fur)
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live]"      # 128/128 assertions (Stage A: 338 dynProtos, 59.84 ms parallel step)
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live_fur]"  # 10/10 assertions (Stage B: 331.9K fur segs, 347 dynProtos, ~89.7 ms step)

# Headless 720p TAAU 0.67x (~64.0 FPS) & 1080p TAAU 0.67x (~31.1 FPS) on tailored Stage-B ALab
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 30 \
  --width 1280 --height 720 --upscaler taau --upscale-scale 0.67 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 --exposure 1.0 --pause \
  --no-validation --screenshot /tmp/alab_720p_taau.png

# Headless live unpaused animation playback (fur + 338 dynamic geocaches) WITH Vulkan 1.4.370 validation ON
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 16 \
  --width 1280 --height 720 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 --exposure 1.0 \
  --screenshot /tmp/alab_live_fur.png
```

See [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md#6-production-stress-test-aswf-alab-v230--v220-non-3dgs--rtx-3080-tailoring-pipeline) for the complete verified Round-3 RTX 3080 benchmark table.

---

## 7. Tier-1 vs. Tier-2 Test Datasets

| Tier | Location | Tracked in Git? | How to Obtain / Verify |
| --- | --- | :---: | --- |
| **Tier-1 Synthetic Verification Suite** | `data/spinning_cube.usda`, `data/walk_cycle.usda`, `data/scenes/01..06`, `data/scenes/lib/*`, `data/materials/procedural_showcase.mtlx` (`461.0 KiB`) | **Yes** | Ready immediately on clone; verified via `usdchecker --strict`, CTest, and CI Job 4. |
| **Tier-2 Industry Benchmarks** | `data/external/` (`minimal` ~200 MB, `standard` ~13.5 GB, `full` 30–50+ GB) | **No** (gitignored) | Managed via `./scripts/download_usd_test_assets.sh`. |

### Tier-2 Dataset Commands

```bash
# Inspect catalog, sizes, licenses, and install status
./scripts/download_usd_test_assets.sh --list

# Preview disk requirements & actions without downloading
./scripts/download_usd_test_assets.sh --tier minimal --dry-run

# Download CI-safe permissive minimal tier (usd-wg/assets, MaterialX v1.39.6, OpenPBR v1.1.2)
./scripts/download_usd_test_assets.sh --tier minimal

# Download RTX 3080 lookdev & GI standard tier (+ OpenPBR Shader Playground, 4004 Moore Lane, Intel Sponza)
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license

# Verify installed datasets against pinned SHAs and data/external/manifest.sha256
./scripts/download_usd_test_assets.sh --verify
```

See [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md) for the complete dataset catalog, VRAM budgets, drop-in portal workflow, and per-subsystem test matrix, and [`THIRD_PARTY_LICENSES.md`](../THIRD_PARTY_LICENSES.md) for all license attributions.
