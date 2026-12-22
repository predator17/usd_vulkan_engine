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

## 2. Test Suite Inventory & Verified Coverage (6/6 CTest Suites — 170 Default + 2 Hidden = 172 Test Cases)

| CTest Target | Test Files (`tests/`) | Verified Counts (RTX 3080, Vulkan SDK `1.4.370.0`, Validation ON) | What It Validates |
| --- | --- | --- | --- |
| **`usd_vk_core_tests`** (`TIMEOUT 60`, `core;unit;cpu`) | `tests/core/test_{animation_player,assert,bounds,camera,color,logger,timer,transform}.cpp` | **52/52 cases \| 759 assertions** (`0.25 s`, PASS) | `Logger::init`/`info`/`shutdown` (C++23 `fmt::v12` + mutex), HDR unclamped `Color` (incl. `toHex(NaN)` safety), `Bounds` (NaN/overflow), `Transform` hierarchies (thread-safe cache + finite guards), hardened `Timer` (double-`stop()` + non-copyable `ScopedTimer`), `USD_TRUE`/`USD_FALSE`, **`test_animation_player.cpp`** (playback/seeking/looping/reverse/NaN-Inf resilience), and **7 `usd_vk::Camera` Maya math cases** (tumble sign conventions & `±89.5°` pole clamp, 1:1 track, exponential dolly, `frameBounds()` `1 mm`–`1 km`, Vulkan `[0,1]` depth + Y-flip, `setFromPose()` roll preservation). |
| **`usd_vk_usd_tests`** (`TIMEOUT 180`, `usd;unit;cpu`) | `tests/usd/test_{stage_load,mesh_extraction,transform_extraction,material_extraction,curves_points_volumes,alab_compat}.cpp` | **38/38 default (+ 2 hidden `[.alab_live*]`) cases \| 383,356 assertions** (`0.94 s`, PASS) | Real OpenUSD `v26.11.1` stage loading, payloads, `lodVariant` (`512` vs `48` tris), 3-level `OrbitRig` (`<= 1e-5`), `PointInstancer` (`98/100`), scenegraph instancing, `UsdGeomSubset`, Z-up/cm conversion, all 6 `UsdLux` schemas (incl. `shadowLink:excludes`, `normalize=true` `mpu²`, continuous `DistantLight`, `DomeLight` rotation, radial two-sided `CylinderLight`), exact `UsdGeomCamera` `fovY` & roll (`36×24 mm f=24.14 mm → 52.87°`, portrait `20×36 mm f=35 mm → 54.43°`), `UsdSkel` 19-joint zero-drift scrubbing, 8×6 OpenPBR matrix, unified nits emission (`400` / `2000` nits), Scene 03 MaterialX, `UsdPreviewSurface` (`useSpecularWorkflow`), Scene 06 `UsdGeomBasisCurves`/`Points`/`UsdVolVolume`, `SceneHierarchyNode` + `SkeletonInspectorData` + `GpuSkinnedMeshData`, plus **8 default (+2 hidden) `test_alab_compat.cpp` suites**: `RenderPurposeMode`, `MaterialPurposeMode` + `MaterialBindingCaches`, `<UDIM>` anchoring, `Ribbon` curve tessellation, non-zero `1004..1057` geocache + `findCameraByPathOrName` + paused `timeCode` no-op guard, solid refractive glass (`geometryThinWalled == false`) vs `Mat_BacklitSkylight` (`isBacklitTranslucent == true, geometryThinWalled == true`), and `useVertexColor` guard. |
| **`usd_vk_material_tests`** (`TIMEOUT 240`, `material;gpu;vulkan`) | `tests/material/test_materialx_openpbr.cpp` | **11/11 cases \| 5,546,972 assertions** (`19.24 s`, PASS, 0 validation errors) | Official MaterialX `v1.39.6` `VkShaderGenerator` → `shaderc` SPIR-V 1.6 on all 4 `procedural_showcase.mtlx` & 8 ASWF `Examples/OpenPbr/*.mtlx`, 8-lobe OpenPBR, `UsdPreviewSurface` (`* 100` nits), `openpbr_bsdf.glsl`, memory+disk SPIR-V cache, PNG/HDR/EXR `TextureManager`, **direct hardware BC7 / BC4 / BC6H DDS DX10 + KTX2 streaming with GPU compute sampling readback**, **UDIM `<UDIM>`/`1001..1120` + VRAM budget & virtual mip cap**, **aligned Set 0 MaterialX live G-Buffer MRT specialization (`bindings 3..6`) + baked procedural texel variance**, and **`TemporalUpscaler` Halton jitter + identical-phase FidelityFX RCAS verification + live `640×360→1280×720` & `960×540→1920×1080` TAAU+RCAS dispatches**. |
| **`usd_vk_render_tests`** (`TIMEOUT 240`, `render;gpu;vulkan`) | `tests/render/test_{shader,vulkan_buffer,vulkan_context,vulkan_descriptor,vulkan_pipeline,vulkan_swapchain,scalable_tex_geo}.cpp` + `glfw_test_fixture.hpp` | **41/41 cases \| 26,724 assertions** (`22.80 s`, PASS, 0 validation errors) | Shared `GLFWTestFixture`, Vulkan 1.3/1.4 context (`shaderDemoteToHelperInvocation`, 8192 bindless limits, zero tautological checks) & validation messenger, RT/BDA/dynamic-rendering/async-compute probing, **15-cycle `VulkanSwapchain` resize + `0×0` minimize/restore + WSI Acquire/Render/Present VMA leak test (`1→1` alloc, `0` leaked)**, VMA buffers, descriptors, pipelines, `ShaderCompiler`, 6 GPU scalability suites (`AsyncComputeSync`, `GpuProfiler > 0.0 ms`, `GpuFrustumCuller`, `GpuSkinner` + `refitPrototypeBLAS`, `VolumetricPass`, `ThreadedCommandRecorder` pixel readback), plus **3 `test_scalable_tex_geo.cpp` suites**: `>256` (320+) bindless slots + `VkSampler` deduplication, low-level tiled/layered OpenEXR (`rgb.R` `R16_SFLOAT`, `rgb.R,G,B`), Academy ACEScg matrix, UDIM `1001..1111`, fair batch VRAM cap, normal `(0,0,0)` UV-gutter remapping, DDS DX10 `BC4_UNORM` `{R,R,R,1}` swizzle, and portable `USD_VK_ALAB_DIR` / `TEST_DATA_DIR/external/alab` lookup (`SKIP` when absent). |
| **`usd_vk_lumen_gi_tests`** (`TIMEOUT 600`, `lumen_gi;integration;gpu;vulkan`) | `tests/render/test_lumen_gi.cpp` | **18/18 cases \| 10,322 assertions** (`95.38 s`, PASS, 0 validation errors) | Headless 1280×720 RTX 3080 radiometric, visual regression, temporal-stability, glass/skylight, BasisCurves fur ribbon/motion, and VMA-leak suite covering Scenes `01`–`06`, `--no-rt` fallback, normals + separate external `BrainStem.usdz`/`CesiumMan.usdz`, Maya controls visual pixel verification, **15-cycle multi-res resize + `0×0` minimize + live variant switch zero VMA leak (`69→69` allocs / `+0.00 MiB`)**, live MaterialX G-Buffer pipeline count (`4/7`), GPU `tonemap.frag` (ACES vs AgX vs None) + TAAU/GPU skinning/async compute/MT recording/RGBA8+EXR, Multi-UDIM (`1001..1111`) + `>256` bindless + single-VB BDA, Wave 2 Parts A–D, **P0 Zero-Flicker Temporal Stability (18 lights, Native & TAAU `0.67×`)**, **P0 2-Wall Refractive Glass + Emissive-Behind-Glass & Backlit Translucent Skylight**, and **P0 BasisCurves Fur Tuft Ribbon Handedness, Temporal Stability & Dynamic Per-Vertex Motion Vectors**. |
| **`usd_vk_gui_tests`** (`TIMEOUT 300`, `gui;integration;gpu;vulkan`) | `tests/gui/test_gui_interactions.cpp` | **10/10 cases \| 1,793 assertions** (`44.84 s`, PASS, 0 validation errors) | **Human-mimicking end-to-end interactive GUI suite** driving real `usd_vk::Application` instances across all 10 interactive viewport, ImGui, **15-cycle resize VMA leak (`68→68` allocs)**, **real ID-verified ImGui widget interactions (Scenarios 5–9)**, deferred UAF-free `USD Variants` & `Scene Outliner` `##vis` callbacks, exact `UsdGeomCamera` `fovY` & `0.8°` roll preservation, hot-reload, and CLI scenarios (0 stray `imgui.ini`). |

**Verified Full-Suite Aggregate (6/6 CTest suites):** **`170` default (+ `2` hidden = `172`) `TEST_CASE`s | `5,969,926` assertions | `183.46 s` | `0` failures | `0` compiler warnings | `0` Vulkan `1.4.370.0` validation errors | `0` stray `imgui.ini`** on NVIDIA GeForce RTX 3080 (Vulkan SDK `1.4.370.0`, Driver `595.99.02`, `USD_VULKAN_ENGINE_VALIDATION=ON`).

**Test Hygiene & Portability Guarantees (`tests/CMakeLists.txt`):**
- **Zero empty, fake, tautological, or silent-pass tests:** All external-asset checks use explicit Catch2 `SKIP` (or dedicated test cases like `test_lumen_gi.cpp` Case 7), and all former tautological assertions have been replaced with real behavioral checks.
- **Zero hardcoded developer paths:** External ALab discovery uses `USD_VK_ALAB_DIR` with fallback to `TEST_DATA_DIR/external/alab` (and clean `SKIP` when unlinked); temporary files use `std::filesystem::temp_directory_path()`.
- **Explicit CTest `TIMEOUT` & `LABELS`:** Every suite declares deterministic `TIMEOUT` (`60s`–`600s`) and `LABELS` (`core;unit;cpu`, `usd;unit;cpu`, `material;gpu;vulkan`, `render;gpu;vulkan`, `lumen_gi;integration;gpu;vulkan`, `gui;integration;gpu;vulkan`) for filtered CI/local runs (e.g., `ctest --preset gcc15-release -L cpu`). All obsolete unused test helper headers have been removed (only `tests/render/glfw_test_fixture.hpp` remains).

---

## 3. Human-Mimicking Interactive GUI Test Scenarios (`usd_vk_gui_tests`)

[`tests/gui/test_gui_interactions.cpp`](../tests/gui/test_gui_interactions.cpp) exercises the live `usd_vk::Application` + GLFW + Dear ImGui + Vulkan + Lumen GI stack with deterministic simulated human mouse, keyboard, real ID-verified ImGui widget interactions, and window-resize events (with `setIniPersistenceEnabled(false)` so zero stray `imgui.ini` files are created):

| Scenario | Test Case | What It Verifies End-to-End |
| :-: | --- | --- |
| **1** | **Maya Tumble** | `Alt+LMB` & plain `LMB` drags, 360° azimuth wrap, `±89.5°` pole clamping, and live rendered pixel centroid delta. |
| **2** | **Maya Track, Dolly & Framing** | `Alt+MMB`/`MMB` 1:1 screen-space tracking, `Alt+RMB`/`RMB` & scroll wheel exponential dolly, `F`/`A` Frame All, and `Home` reset to USD camera. |
| **3** | **Live Dynamic Viewport Resize & Zero VMA Leak** | Multi-resolution sequence `1280×720 → 800×600 → 1600×500 → 500×800 → 0×0 (minimize) → 1280×720` in both Native and `BuiltinTAAU 0.67×` modes (**`68→68` VMA allocs / `188.94 MiB` / `+0.00 MiB` leak**, 0 non-finite pixels, 0 validation errors). |
| **4** | **ImGui Mouse Capture Isolation** | Clicks/drags starting inside ImGui panels never rotate the camera; viewport drags crossing over ImGui panels continue uninterrupted and terminate cleanly on button release. |
| **5** | **File Dialog, Hot-Loading & Real `File -> Exit` Menu** | `Ctrl+O` opens `ImGuiFileDialog`, real ImGui widget click triggers Browse, hot-loading Scenes `01 → 04 → 06` cleanly resets GPU state, and clicking the real `File -> Exit` menu item exits cleanly. |
| **6** | **Real ImGui Menus for Modes, DebugViews, Tonemaps & RT Toggle** | Real ID-verified ImGui menu clicks across all 4 `RenderMode`s, all 9 `DebugView`s, all 3 `TonemapMode`s (`ACES`/`AgX`/`None`), and the `Lumen GI Controls` Hardware RT checkbox (`ON → OFF → ON`). |
| **7** | **Real `PlaybackControls` Widgets & Skeleton GPU Skinning Checkbox** | Real ImGui clicks on `PlaybackControls` Play/Pause buttons, `##FrameSlider` scrubbing, `Space`/arrow hotkeys on Scene 04, and clicking the Skeleton Inspector GPU skinning checkbox + in-place BLAS refit on `walk_cycle.usda`. |
| **8** | **Deferred UAF-Free `USD Variants`, `Scene Cameras` & Exact `fovY`/Roll** | Real ImGui `USD Variants` menu clicks switching `lodVariant` (`high ↔ low`, `512 ↔ 48` tris) via deferred UAF-free callbacks, real `Scene Cameras` menu clicks across Scene 05 cameras, and **P0 exact `UsdGeomCamera` `fovY` (`52.87°`, never `fovX=73.40°`) & `0.8°` roll** preserved until Maya `Tumble` orbit and restored on `Home`. |
| **9** | **Real Outliner `##vis` Checkbox, View Checkboxes, Profiler & Hot-Reload** | Clicking the real `Scene Outliner` `##vis` checkbox toggles visibility with verified live pixel delta, clicking `View` menu panel checkboxes toggles panels, `GpuProfiler` reports `getTotalGpuMs() > 0`, and live Shader Hot-Reload handles both valid shader updates and invalid-GLSL error recovery in an isolated temp directory. |
| **10** | **CLI Parser & Clean Headless Teardown** | Exhaustive `parseCommandLineArgs(...)` validation across all supported CLI flags + invalid/overflow/flag-swallow/NaN rejection + headless teardown with zero stray files. |

---

## 4. Verified Radiometric, Stability & VMA-Leak Benchmarks (`usd_vk_lumen_gi_tests`)

| Test Case / Scene | Verified Radiometric & Quantitative Ground Truth (1280×720, Validation ON) |
| --- | --- |
| **Case 1 — Scene 01 (`01_cornell_box_gi.usda`)** | Red floor bleed (`R > 1.36×B`); green floor bleed (`G > 1.66×R`); emissive blue bounce; chrome reflection contrast vs diffuse; 2nd-bounce ceiling `GI Lum > 0` vs `DirectOnly = 0`. |
| **Case 2 — Scene 02 (`02_openpbr_calibration_matrix.usda`)** | All 8 OpenPBR `v1.1.2` lobes finite & non-black (`0` NaN/Inf); Row 7 linear HDR emission rises monotonically `C0 → C2 → C5`. |
| **Case 3 — Scene 03 (`03_materialx_nodegraph_showcase.usda`)** | All 4 procedural MaterialX graphs baked & rendered with verified spatial luminance stddev (checker, marble, brushed normal, patina copper). |
| **Case 4 — Scene 05 (`05_lumen_gi_alcove_corridor.usda`)** | Indirect alcove `t=0` warm bounce (zero magenta wash); sealed `0.10 m` thin-wall chamber against 8000-nit magenta panel `< 0.01` (zero thin-wall leak); dynamic cyan beacon at `t=60f` raises alcove **>20×**. |
| **Case 5 — Non-RT Fallback (`--no-rt`)** | `rtActive=false`, finite non-black render, `0` NaN/Inf, `0` Vulkan validation errors. |
| **Case 6 — Outward Front Normals, Mirrored Scale & `UsdSkel`** | Mirrored negative-scale cube front normal alignment `> 0.95`; `walk_cycle.usda` `UsdSkel` normals alignment verified cleanly. |
| **Case 7 — External USDZ (`BrainStem.usdz` & `CesiumMan.usdz`)** | Dedicated test case (explicit `SKIP` if `usd-wg-assets` absent): `BrainStem.usdz` `UsdSkel` `primvars:normals` alignment `> 97%`; `CesiumMan.usdz` embedded `ArAsset` texture chromatic pixels `> 1500`. |
| **Case 8 — Maya Controls Visual Verification** | Live GPU pixel centroids confirm `TumbleRight`, `TumbleDown`, `TumbleUp`, `Track(+100,+75)`, `DollyIn`, and `DollyOut` pixel deltas. |
| **Case 9 — 15-Cycle Dynamic Resize, `0×0` Minimize & Live Variant VMA Leak (P0)** | Live swapchain + GI + ImGui renders across 15 resize cycles + `0×0` minimize/restore + live USD variant switching: exact **`69→69` VMA allocs / `189.16 MiB` (`0` leaked allocs, `+0.00 MiB`)**, `nonFinite=0`, `0` validation errors. |
| **Case 10 — Scene 06 (`06_curves_points_volumes.usda`)** | Renders `UsdGeomBasisCurves` fur bundle, `UsdGeomPoints` luminous particles, and verifies measurable 3D volumetric cloud plume scattering delta (`VolumetricPass` ON vs OFF). |
| **Case 11 — Scene 04 GPU Culling (`04_usd_composition_instancing.usda`)** | Verifies all 113 instanced meshes render with GPU frustum culling (`vkCmdDrawIndexedIndirectCount`) ON vs OFF parity. |
| **Case 12 — Scene 03 Live MaterialX G-Buffer Shaders** | Verifies `setMaterialXLiveShadersEnabled(true)` compiles all `4/7` procedural Scene 03 live MaterialX G-Buffer pipelines and renders crisp spatial luminance variance. |
| **Case 13 — Feature Matrix, GPU `tonemap.frag` & Capture Round-Trip** | Verifies `BuiltinTAAU 0.67×` + RCAS, **GPU `tonemap.frag` (`ACES` vs `AgX` vs `None`)**, GPU skinning + BLAS refit on `walk_cycle.usda` (`t=6` vs `t=18`), `AsyncComputeSync` + `ThreadedCommandRecorder`, `captureTonemappedRGBA8`, and `saveScreenshotEXR` round-trip via `tinyexr` in `std::filesystem::temp_directory_path()`. |
| **Case 14 — Multi-UDIM (`1001..1111`), `>256` Bindless & Single-VB BDA** | Renders a 4-tile UDIM set (`1001`, `1002`, `1011`, `1111`) on unified single-VB BDA BLAS geometry plus a 266-material (`>256` bindless slot) scene verifying exact per-tile color lookup and zero validation errors. |
| **Case 15 — Wave 2/3 Regression (Parts A–D): Glass RT, RIS, Geocache & `displayColor`** | **Part A:** Sunlight through dielectric glass (`underGlass > 0` vs `underOpaque = 0`). **Part B:** 16-light RIS + 2-sided `CylinderLight` + 4-pass denoised direct. **Part C:** Constant-topology dynamic geocache in-place VB + `UPDATE_KHR` BLAS refit. **Part D:** Textured material ignores neon-cyan `primvars:displayColor` (`useVertexColor=false`). |
| **Case 16 — Zero-Flicker Temporal Stability (18-Light Scene, P0)** | Evaluates consecutive frames `f24..f28` on an 18-light scene in both Native (`worstMAD=0.00004, p99=0.0039, lumaPump=0.002%`) and `TAAU 0.67×` (`worstMAD=0.00013, p99=0.0039, lumaPump=0.004%`) with `0` NaNs and `0` validation errors. |
| **Case 17 — 2-Wall Refractive Glass, Emissive-Behind-Glass & Backlit Skylight (P0)** | Verifies 8-bounce Snell refraction through 2-wall closed solid glass onto green emissive (`emissiveGlass=(0.29, 2.99, 0.31)`) and warm backdrop (`backdropGlass=(1.04, 0.46, 0.20)`), Fresnel rim (`grazingLum=0.698`), and `kOpenPBRFlagBacklitTranslucent` skylight ceiling (`3.015 vs 0.0942`) & floor (`2.574 vs 0.2751`). |
| **Case 18 — BasisCurves Fur Tuft Ribbon Handedness, Temporal Stability & Dynamic Per-Vertex Motion Vectors (P0)** | Verifies `Mesh::isBasisCurves() == true`, signed `±radius` `m_curveHalfWidths` (`2,016` verts), exact `cross(faceNormal, tangent) == +sideAxis` handedness (`dot = 1.0`) & centerline convergence (`< 1e-4`), converged stability on curve tuft + glossy floor in Native (`tuftMAD=0.00051 [0.13/255]`, `floorMAD=0.00016`) and `TAAU 0.67×` (`tuftMAD=0.00096 [0.24/255]`, `floorMAD=0.00012`), live `m_prevDynamicPosBuffer` BDA per-vertex motion at `t=1→2` (`mean=(0.55, 0.14)`, backdrop `0.0`), and immediate pause catch-up guard (`prevVertMeta.xy → 0`, paused frames `0.00000`) with `0` validation errors. |

---

## 5. OpenUSD Schema Gate (`usdchecker --strict`)

Every committed `.usda` file under `data/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
for f in data/spinning_cube.usda data/walk_cycle.usda data/scenes/*.usda data/scenes/lib/*.usda; do
  ./OpenUSD/install/26.11.1/bin/usdchecker --strict "$f"
done
```

All **10 committed `.usda` files** (`461.58 KiB` incl. `procedural_showcase.mtlx`, `< 500 KiB` budget; all `DistantLight`s author `bool inputs:normalize = true` and all Scene `01..06` cameras author `float verticalAperture = 24`) are verified `usdchecker --strict` clean.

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

When the external gitignored ASWF ALab dataset is linked at `data/external/alab` (or pointed to via `USD_VK_ALAB_DIR`), you can run both the hidden Catch2 OpenUSD live benchmarks and full headless Vulkan RTX 3080 renders with `[Diagnostics]` telemetry:

```bash
# Hidden OpenUSD live ALab benchmarks (Stage A entry.usda & Stage B entry_tailored_realtime.usda + fur)
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live]"
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live_fur]"

# Headless 1080p TAAU 0.67x (~19.04 FPS, post-RCAS, zero-flicker) ACES e0.85 hero render
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 32 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap aces --exposure 0.85 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 --pause \
  --no-validation --screenshot /tmp/alab_1080p_taau_aces.png

# Headless 720p AgX e1.0 render WITH Vulkan 1.4.370.0 validation ON (0 validation errors)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 24 \
  --width 1280 --height 720 --tonemap agx --exposure 1.0 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --max-tex-dim 2048 --pause \
  --screenshot /tmp/alab_720p_agx.png
```

See [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md#6-production-stress-test-aswf-alab-v230--v220-non-3dgs--rtx-3080-tailoring-pipeline) for the complete verified Final Round-4 RTX 3080 telemetry & ground-truth comparison table.

---

## 7. Tier-1 vs. Tier-2 Test Datasets

| Tier | Location | Tracked in Git? | How to Obtain / Verify |
| --- | --- | :---: | --- |
| **Tier-1 Synthetic Verification Suite** | `data/spinning_cube.usda`, `data/walk_cycle.usda`, `data/scenes/01..06`, `data/scenes/lib/*`, `data/materials/procedural_showcase.mtlx` (`461.58 KiB`) | **Yes** | Ready immediately on clone; verified via `usdchecker --strict`, CTest, and CI Job 4. |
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
