# Testing & Verification Guide

`usd_vulkan_engine` uses **Catch2 `v3.16.1`** registered across **7 CTest suites** (`CMakePresets.json`), Pixar's **`usdchecker --strict`** schema validator, headless Vulkan radiometric & GPU scalability verification, a **5-file 100%-widget human-operation GUI test suite (`usd_vk_gui_tests`)** powered by Dear ImGui's native test-engine hooks, hidden live ASWF ALab benchmarks (`[.alab_live]`, `[.alab_live_fur]`), and GitHub Actions CI ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml)).

---

## 1. Running All Test Suites (CTest)

From the repository root (no `LD_LIBRARY_PATH` required — `CMAKE_BUILD_RPATH` and `$ORIGIN` RPATHs resolve cleanly):

```bash
# Build and run all 7 registered CTest suites
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure

# Run CPU-only suites (fast, no GPU required)
/usr/bin/ctest --preset gcc15-release -L cpu --output-on-failure

# Run with Vulkan validation layers enabled (Debug preset or -DUSD_VULKAN_ENGINE_VALIDATION=ON)
/usr/bin/ctest --preset gcc15-debug --output-on-failure
```

Run an individual suite or filter by Catch2 tag directly from the repository root:

```bash
./build/gcc15-release/tests/usd_vk_core_tests -s
./build/gcc15-release/tests/usd_vk_usd_tests -s
./build/gcc15-release/tests/usd_vk_command_tests -s
./build/gcc15-release/tests/usd_vk_material_tests -s
./build/gcc15-release/tests/usd_vk_render_tests -s
./build/gcc15-release/tests/usd_vk_lumen_gi_tests -s
./build/gcc15-release/tests/usd_vk_gui_tests -s

# Example Catch2 tag filters
./build/gcc15-release/tests/usd_vk_core_tests "[camera][maya]"
./build/gcc15-release/tests/usd_vk_usd_tests "[alab]"
./build/gcc15-release/tests/usd_vk_command_tests "[selection]"
./build/gcc15-release/tests/usd_vk_render_tests "[scalable]"
./build/gcc15-release/tests/usd_vk_lumen_gi_tests "[selection]"
./build/gcc15-release/tests/usd_vk_gui_tests "[selection]"
./build/gcc15-release/tests/usd_vk_gui_tests "[cli]"

# Hidden live ASWF ALab benchmarks (require local data/external/alab symlink or USD_VK_ALAB_DIR)
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live]"
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live_fur]"
```

---

## 2. Test Suite Inventory & Verification Contracts (7 CTest Suites)

| CTest Target | CTest Labels / Timeout | Source Files (`tests/`) | Verification Contract |
| --- | --- | --- | --- |
| **`usd_vk_core_tests`** | `core;unit;cpu` / `60 s` | `tests/core/test_{animation_player,assert,bounds,camera,color,logger,timer,transform}.cpp` | Thread-safe `Logger`, unclamped HDR `Color`, `Bounds` NaN/overflow safety, `Transform` hierarchies & zero-alloc `noexcept` moves, `Timer`/`ScopedTimer` + `core/path_utils`, `AnimationPlayer` playback/looping/NaN resilience, and Maya `Camera` math (tumble, `±89.5°` pole clamp, 1:1 track, exponential dolly, `frameBounds()`, Vulkan `[0,1]` depth + Y-flip, `setFromPose()` roll preservation). |
| **`usd_vk_usd_tests`** | `usd;unit;cpu` / `180 s` | `tests/usd/test_{stage_load,mesh_extraction,transform_extraction,material_extraction,curves_points_volumes,alab_compat}.cpp` | OpenUSD `v26.11.1` stage loading, payloads, `lodVariant`, `OrbitRig` transforms, `PointInstancer`, scenegraph instancing + zero-copy prototype `MeshData`, `UsdGeomSubset`, Z-up/cm conversion, all 6 `UsdLux` schemas (`shadowLink:excludes`, `normalize=true` `mpu²`, `DomeLight` rotation, two-sided `CylinderLight`), exact `UsdGeomCamera` `fovY`/roll, `UsdSkel` 19-joint scrubbing, OpenPBR/MaterialX/`UsdPreviewSurface` extraction, `UsdGeomBasisCurves`/`Points`/`UsdVolVolume`, hierarchy/skeleton data, and `test_alab_compat.cpp` (`RenderPurposeMode`, `MaterialPurposeMode`, `<UDIM>` anchoring, `Ribbon` curves, non-zero `1004..1057` geocache + paused `timeCode` no-op guard, solid glass vs. backlit skylight, `useVertexColor` guard; plus hidden `[.alab_live*]` suites). |
| **`usd_vk_command_tests`** | `command;unit;cpu` / `180 s` | `tests/command/test_command_and_selection.cpp` | Pure-C++23 command bus & selection suite (10 test cases): `SelectionSet` normalization, monotonic revisions, set algebra (`Replace`/`Add`/`Toggle`/`Remove`), O(1) `PrimSelectionSummary`, `PointInstancer` badges & primary ancestors (incl. 38K-prim O(1) lookup), `Scene::canonicalPrimPath()`, `computeSelectionBounds()` on Scene 04 (`PointInstancer` + volume/hierarchy fallback), `Scene::raycastPickCPU()` (front-most, glass skip, depth-cycling exclusions, hidden prims), `CommandValue` type fidelity, `CompoundCommand` atomic execute/rollback, `CommandHistory` undo/redo/coalescing/bounded depth, and `CommandRegistry` schema validation & defaults. |
| **`usd_vk_material_tests`** | `material;gpu;vulkan` / `240 s` | `tests/material/test_materialx_openpbr.cpp` | MaterialX `v1.39.6` `VkShaderGenerator` → `shaderc` SPIR-V 1.6 on `procedural_showcase.mtlx` & ASWF `Examples/OpenPbr/*.mtlx`, 8-lobe OpenPBR, `UsdPreviewSurface` translation, `openpbr_bsdf.glsl`, `MaterialPipelineCache`, PNG/HDR/EXR `TextureManager`, direct hardware BC7/BC4/BC6H DDS DX10 + KTX2 GPU readback, UDIM `1001..1120` + VRAM budget/mip cap, aligned Set 0 6-MRT live MaterialX G-Buffer specialization (`outObjectId`) + baked procedural variance, and `TemporalUpscaler` Halton jitter + RCAS + live TAAU dispatches (11 test cases). |
| **`usd_vk_render_tests`** | `render;gpu;vulkan` / `240 s` | `tests/render/test_{shader,vulkan_buffer,vulkan_context,vulkan_descriptor,vulkan_pipeline,vulkan_swapchain,scalable_tex_geo}.cpp` + `glfw_test_fixture.hpp` | Vulkan 1.3/1.4 context, extensions, validation messenger, 4-thread concurrent `SingleTimeCommandScope` stress test, 15-cycle `VulkanSwapchain` resize + `0×0` minimize/restore zero VMA leak, VMA buffers/descriptors/pipelines (incl. 80 B wireframe highlight push-constant range), `ShaderCompiler`/`shader_loader`, GPU scalability passes (`AsyncComputeSync`, `GpuProfiler`, `GpuFrustumCuller`, `GpuSkinner` + BLAS refit, `VolumetricPass`, `ThreadedCommandRecorder`), and `test_scalable_tex_geo.cpp` (`>256` bindless slots, sampler dedup, tiled/layered EXR `R16_SFLOAT`, ACEScg transform, UDIM `1001..1111`, fair VRAM cap, normal UV-gutter repair, BC4 `{R,R,R,1}` swizzle). |
| **`usd_vk_lumen_gi_tests`** | `lumen_gi;integration;gpu;vulkan` / `600 s` | `tests/render/test_lumen_gi.cpp` | End-to-end headless 1280×720 radiometric, visual regression, temporal-stability, glass/skylight, BasisCurves fur ribbon/motion, VMA-leak, RAII destructor cleanup, Vulkan §8.2 composite overlay capture, and Issue `#9` GPU picking / marquee / glass depth-layer cycling / outline-vs-clean-HDR verification suite across Scenes `01`–`06` and synthetic stress rigs (22 test cases). |
| **`usd_vk_gui_tests`** | `gui;integration;gpu;vulkan` / `2400 s` | `tests/gui/gui_test_harness.hpp` + `tests/gui/test_gui_{maya_and_resize,usdview_workflows,render_and_gi_controls,menus_dialogs_and_isolation,viewport_selection}.cpp` | **100%-widget human-operation interactive GUI suite** (16 test cases across 5 modular files) driving real `usd_vk::Application` instances through `IMGUI_ENABLE_TEST_ENGINE` + `WidgetRectTracker` + `GuiHumanDriver` with real mouse/wheel/key/text/scroll/drag/combo/menu/dialog/marquee/picking input, composite `--screenshot-ui` verification, and zero stray `./imgui.ini`. |

**Test Hygiene & Portability Guarantees:**
- **Zero fake or silent-pass tests:** Optional external-dataset checks use explicit Catch2 `SKIP` (never silent early returns), and all temporary outputs use `std::filesystem::temp_directory_path()`.
- **Zero hardcoded developer paths:** External ALab tests read `USD_VK_ALAB_DIR` with fallback to `TEST_DATA_DIR/external/alab`.
- **Zero stray workspace files:** Test runs disable `imgui.ini` persistence (`setIniPersistenceEnabled(false)`), and interactive runs write strictly to the OS user config directory.

---

## 3. 100%-Widget Human-Operation GUI Test Suite (`usd_vk_gui_tests`)

When `USD_VULKAN_ENGINE_BUILD_TESTS=ON`, `imgui` builds with `IMGUI_ENABLE_TEST_ENGINE` wired to [`src/ui/imgui_test_hooks.{hpp,cpp}`](../src/ui/imgui_test_hooks.hpp). [`tests/gui/gui_test_harness.hpp`](../tests/gui/gui_test_harness.hpp) attaches **`WidgetRectTracker`** (recording exact live screen-space rectangles of every ImGui item via `IMGUI_TEST_ENGINE_ITEM_ADD` / `ITEM_INFO`) and drives every control through **`GuiHumanDriver`** using real simulated GLFW/ImGui mouse moves, drags, clicks, double-clicks, mouse-wheel scrolls, key presses/repeats, and text input — covering **100% of interactive ImGui widgets**, all Main Menu items/submenus/checkboxes (including `Edit`), all 7 floating windows + `ImGuiFileDialog`, Strict Maya/Houdini navigation, viewport picking/marquee, and all keyboard shortcuts:

| Test File (`tests/gui/`) | Scenarios Covered |
| --- | --- |
| **`test_gui_maya_and_resize.cpp`** | **3 cases:** Strict Maya `Alt+LMB` tumble (360° orbit + `±89.5°` pole clamp + live pixel delta) while plain `LMB` drag activates `ViewportDragMode::Marquee` without tumbling; `Alt+MMB` track, `Alt+RMB`/scroll dolly, plain `MMB`/`RMB` camera no-op, chorded `Alt` buttons, focus-loss drag cancel, cursor-enter reset, **`F` (Frame Selection Union)** vs **`A` (Frame All)** vs **`Home` (Reset to USD Camera)**; multi-resolution live resize + `0×0` minimize/restore with UI-combo-toggled TAAU, responsive `PlaybackControls` re-anchoring, and exact zero VMA leak. |
| **`test_gui_usdview_workflows.cpp`** | **3 cases:** `Scene Outliner` expand/collapse, prim selection, `Frame (F)` button, `F` hotkey, double-click framing, and cascading `##vis` visibility toggle with HDR pixel diff; deferred UAF-free `View -> USD Variants` (`lodVariant`) and `View -> Scene Cameras` with exact `UsdGeomCamera` `fovY` & roll preservation; `PlaybackControls` (`>`/`\|\|`/`<<`/`>>`/`##FrameSlider`/`##Speed` drag & Ctrl+Click/`Loop` ON vs OFF/`Space`/`Left`/`Right` + `GLFW_REPEAT`) and `Skeleton Inspector` joint tree + GPU skinning checkbox. |
| **`test_gui_render_and_gi_controls.cpp`** | **2 cases:** All 4 `Render Mode`s, `Wireframe Mode` checkbox ON/OFF, all 9 `GI / Material Debug` views, and all 3 `Tonemapper`s via real menu clicks; all 24 interactive controls in **`Lumen GI Controls`** (including real mouse-wheel scrolling down to `GPU Scalability & Hot-Reload` + `"Reload Shaders Now"` button + `Exposure` pixel brightness delta), plus `captureCompositeRGBA8` vs pre-UI pixel diff and `saveCompositeScreenshotPNG` PNG verification. |
| **`test_gui_menus_dialogs_and_isolation.cpp`** | **4 cases:** `File -> Open...` & `Ctrl+O`, `##FilePath` text input, `RecentFiles` selectable, `Load` valid/invalid/empty & `Cancel`, real `ImGuiFileDialog` Cancel/search/select/OK/parent-close cleanup; `View -> Show Stats`, `Help -> About`, `View -> Reset / Frame Camera`, `GPU Profiler & Telemetry`, window title-bar drag & `#CLOSE` `X` close, `WantCaptureMouse`/`WantTextInput`/`IsAnyItemActive` isolation, non-quitting layered `Esc` popup/dialog dismissal; `File -> Exit` menu, `Ctrl+Q` & `Alt+F4` clean shutdown; exhaustive CLI flag parser tests (including `--screenshot-ui`, `--ui-panels`, `--select-prim`), end-to-end composite CLI run, and OS user-config `imgui.ini` verification. |
| **`test_gui_viewport_selection.cpp`** | **4 cases:** Plain `LMB` click pick (`TallBox`), outline pixel delta in `captureCompositeRGBA8()` vs exact `0.0` diff in `captureLinearHDR()`, `Shift+LMB` union `F` framing (`TallBox ∪ ShortBox`), `Ctrl+LMB` toggle, empty-sky clear; `LMB` marquee box-select, mid-drag `Esc` cancel, layered `Esc` clear + non-quitting empty `Esc`, and collapsed-branch Outliner auto-expand + scroll; `PointInstancer` sub-instance picking on `04_usd_composition_instancing.usda`, inline `[#idx]` Outliner badge & single-instance `F` framing; Outliner `Shift`/`Ctrl` multi-select, `Ctrl+Z`/`Ctrl+Shift+Z`/`Ctrl+Y`/`Edit` menu Undo/Redo, Wireframe pick/highlight, and repeated-click glass depth-layer cycling (`02_openpbr_calibration_matrix.usda`). |

---

## 4. Radiometric, Stability, RAII, Picking & Composite-Capture Coverage (`usd_vk_lumen_gi_tests`)

[`tests/render/test_lumen_gi.cpp`](../tests/render/test_lumen_gi.cpp) validates 22 end-to-end headless GPU scenarios:

1. **Scene 01 (`01_cornell_box_gi.usda`):** Red/green color bleeding ratios, emissive blue bounce, chrome sphere reflections, and 2nd-bounce ceiling energy.
2. **Scene 02 (`02_openpbr_calibration_matrix.usda`):** All 8 OpenPBR `v1.1.2` lobes finite & non-black; monotonic linear HDR emission.
3. **Scene 03 (`03_materialx_nodegraph_showcase.usda`):** Spatial luminance variance across all 4 procedural MaterialX graphs.
4. **Scene 05 (`05_lumen_gi_alcove_corridor.usda`):** Indirect alcove warm bounce, sealed `0.10 m` thin-wall zero-leak check against 8000-nit magenta emitter, and dynamic cyan beacon shift (`>20×`).
5. **Non-RT Fallback (`--no-rt`):** Clean SSGI + analytical OpenPBR render with zero NaN/Inf and zero validation errors.
6. **Normals, Mirrored Scale & `UsdSkel`:** Outward front normal alignment on mirrored negative-scale meshes and `data/scenes/walk_cycle.usda`.
7. **External USDZ (`BrainStem.usdz` & `CesiumMan.usdz`):** Explicit `SKIP` if `usd-wg-assets` is absent; verifies `UsdSkel` `primvars:normals` alignment and USDZ embedded `ArAsset` textures.
8. **Maya Controls Visual Verification:** Pixel centroid deltas across Tumble, Track, and Dolly operations.
9. **15-Cycle Dynamic Resize, `0×0` Minimize & Live Variant VMA Leak:** Exact `0` leaked VMA allocations (`+0.00 MiB`) across resizes, minimize/restore, and live variant switching.
10. **Scene 06 (`06_curves_points_volumes.usda`):** `UsdGeomBasisCurves`, `UsdGeomPoints`, and `VolumetricPass` ON vs OFF scattering delta.
11. **Scene 04 (`04_usd_composition_instancing.usda`):** 113 instanced meshes with GPU frustum culling (`vkCmdDrawIndexedIndirectCount`) ON vs OFF parity.
12. **Scene 03 Live MaterialX G-Buffer Shaders:** Live `UsdVkGBufferShaderGenerator` specialization (`--mtlx-live-shaders`) procedural variance.
13. **Feature Matrix & Capture Round-Trip:** `BuiltinTAAU 0.67×` + RCAS, GPU `tonemap.frag` (`ACES`/`AgX`/`None`), GPU skinning + BLAS refit on `data/scenes/walk_cycle.usda`, `AsyncComputeSync`, `ThreadedCommandRecorder`, `captureTonemappedRGBA8`, and `saveScreenshotEXR` round-trip.
14. **Multi-UDIM (`1001..1111`), `>256` Bindless & Single-VB BDA:** 4-tile UDIM lookup on unified single-VB BDA geometry plus 266-material bindless rendering.
15. **Wave 2/3 Regression (Parts A–D):** Dielectric glass RT shadows, 16-light RIS + two-sided `CylinderLight`, dynamic constant-topology geocache in-place VB + `UPDATE_KHR` BLAS refit, and `useVertexColor` guard.
16. **Zero-Flicker Temporal Stability (18-Light Scene):** Consecutive-frame RGB MAD and luma pumping bounds in both Native and `TAAU 0.67×`.
17. **2-Wall Refractive Glass & Backlit Skylight:** 8-bounce Snell refraction through closed solid glass onto emissives/backdrops, Fresnel grazing rim, and `kOpenPBRFlagBacklitTranslucent` skylight transmittance.
18. **BasisCurves Fur Ribbon Handedness, Stability & Dynamic Per-Vertex Motion:** `Mesh::isBasisCurves()`, signed `±radius` half-widths, exact `cross(faceNormal, tangent) == +sideAxis` handedness, temporal stability, `m_prevDynamicPosBuffer` BDA motion vectors, and pause catch-up guard.
19. **Wave 3 Hardening (RAII Cleanup & Vulkan §8.2 Composite Capture):** Verifies deterministic `~Renderer()` / `~LumenGIPipeline()` destruction without manual `cleanup()` and verifies `Renderer::captureCompositeRGBA8()` / `saveCompositeScreenshotPNG()` overlay compositing with zero validation errors.
20. **Issue `#9` GPU Picking Matrix:** Verifies exact 6-MRT `m_gObjectId` pick accuracy across Native `1.0×`, `BuiltinTAAU 0.5×`/`0.67×`, `--mtlx-live-shaders` (Scene 03), hidden-prim reverse-index remapping (`m_gpuToSceneInstanceIdx`), and `PointInstancer` sub-instances (Scene 04).
21. **Issue `#9` Bitset Marquee, Glass Depth-Layer Cycling & Wireframe Pick/Highlight:** Verifies `selection_marquee.comp` lock-free bitset multi-object selection, `selection_ray_pick.comp` + `Scene::raycastPickCPU()` glass depth-layer cycling, and Wireframe picking & 80-byte push-constant highlight.
22. **Issue `#9` Outline Visibility, Zero HDR Contamination & VMA Safety:** Verifies orange/cyan `selection_highlight.frag` pixels in `captureCompositeRGBA8()` vs. exact `0.0` diff in `captureLinearHDR()`, GPU timestamp budgets (`PickCopy < 0.1 ms`, `SelectionHighlight < 0.25 ms`), and `0` VMA leaks across resizes, TAAU switches, and shader hot-reloads.

---

## 5. OpenUSD Schema Gate (`usdchecker --strict`)

Every committed `.usda` file under `data/scenes/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
for f in data/scenes/*.usda data/scenes/lib/*.usda; do
  ./third_party/openusd/install/26.11.1/bin/usdchecker --strict "$f"
done
```

---

## 6. Headless Smoke, Composite Capture & ALab Verification Commands

### Tier-1 Headless Smoke & Composite UI Capture

```bash
# Headless smoke checks across Tier-1 scenes
for scene in data/scenes/01_cornell_box_gi.usda \
             data/scenes/02_openpbr_calibration_matrix.usda \
             data/scenes/04_usd_composition_instancing.usda \
             data/scenes/05_lumen_gi_alcove_corridor.usda \
             data/scenes/06_curves_points_volumes.usda; do
  ./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 "$scene"
done

# MaterialX live G-Buffer specialization smoke check
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 \
  --mtlx-live-shaders data/scenes/03_materialx_nodegraph_showcase.usda

# BuiltinTAAU 0.67x + Non-RT fallback + AgX + pre-UI PNG/EXR + composite UI PNG capture
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 24 --no-rt \
  --upscaler taau --upscale-scale 0.67 --tonemap agx \
  --ui-panels stats,gi --screenshot /tmp/smoke.png \
  --screenshot-ui /tmp/smoke_ui.png --exr-out /tmp/smoke.exr \
  data/scenes/01_cornell_box_gi.usda
```

### Production ASWF ALab Verification CLI

When the external gitignored ASWF ALab dataset is linked at `data/external/alab` (or pointed to via `USD_VK_ALAB_DIR`), always launch static look-dev captures with **`--frame 1004 --pause`** from startup and `>= 32` convergence frames:

```bash
# Hidden OpenUSD live ALab benchmarks
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live]"
./build/gcc15-release/tests/usd_vk_usd_tests "[.alab_live_fur]"

# Headless 1080p TAAU 0.67x ACES hero render (pre-UI + composite UI capture)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 40 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap aces --exposure 0.85 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera renderCam --frame 1004 --pause --max-tex-dim 2048 \
  --ui-panels stats,gi --no-validation \
  --screenshot /tmp/alab_1080p_taau_aces.png \
  --screenshot-ui /tmp/alab_1080p_taau_aces_ui.png

# Headless 1080p workbench glassware (mk020_0080) & skylight GI (mk020_0030) verification
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 40 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap aces --exposure 0.85 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera mk020_0080 --frame 1004 --pause --max-tex-dim 2048 \
  --ui-panels profiler --no-validation \
  --screenshot-ui /tmp/alab_workbench_glassware.png

./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 40 \
  --width 1920 --height 1080 --upscaler taau --upscale-scale 0.67 \
  --tonemap agx --exposure 1.0 \
  --scene data/external/alab/alab_tailored/ALab/entry_tailored_realtime.usda \
  --camera mk020_0030 --frame 1004 --pause --max-tex-dim 2048 \
  --ui-panels outliner --no-validation \
  --screenshot-ui /tmp/alab_skylight_gi.png
```

---

## 7. Pre-Compile `clangd` Check & Dual Visual Oracle UAT (`.agents/scripts/`)

Local agent and developer verification helpers live under `.agents/scripts/` and integrate with `.agents/harness.json`:

1. **Pre-compile `clangd` static diagnostics (`.agents/scripts/check_clangd.sh`):**
   - Auto-selects `compile_commands.json` (`--build-dir <dir>` / `--build-dir=<dir>` → `build/local-release` → `build/gcc15-release` → `build/local-debug` → `build/gcc15-debug`), resolves caller-relative paths from subdirectories, uses portable monotonic timing, and runs `clangd --compile-commands-dir=<dir> --check=<file> --check-lines=1 --enable-config=false` on explicit file paths, `--staged`, or `--changed` C/C++ files under `src/`, `tests/`, and `tools/`.
   - Fails closed (`rc=1`) on any diagnostic error or missing toolchain/CDB.
2. **Pure-NumPy + Pillow Visual Oracle (`.agents/scripts/visual_diff.py`):**
   - Strictly Python 3.9+ stdlib + `numpy` + `PIL` (zero `scipy`, `skimage`, or `cv2` imports); properly normalizes 16-bit integer PNGs (`I;16`/`I` via `/ 65535.0`), compares RGBA alpha channels when present, and validates both candidate and baseline sanity (`mean_rgb >= 0.01`, `std_rgb >= 0.005`, non-zero size, finite pixels).
   - When `--baseline <png>` is supplied, computes exact dimension check, MSE, MAE, PSNR, 2D 11×11 integral-image SSIM (strictly 3-channel RGB plus an independent alpha SSIM/MAE gate when present, preventing opaque-alpha dilution), an optional 5× amplified diff-heatmap PNG (`--heatmap-out`), and a structured JSON report (`--json-out`) including a 5-criterion VLM rubric (`geometry_integrity`, `lighting_gi_plausibility`, `material_response`, `ui_layout_legibility`, `artifact_absence`).
   - **3-band verdict defaults (CLI-overridable via finite `--min-ssim`, `--fail-ssim`, `--max-mae`, `--strict-warn`; invalid/non-finite CLI args exit `3`):**
     - `PASS` (`rc=0`): `SSIM >= 0.985` and `MAE <= 0.015`.
     - `WARN` (`rc=2`, or `rc=1` with `--strict-warn`): `0.95 <= SSIM < 0.985` (or `SSIM >= 0.95` and `MAE > 0.015`) — emits diff heatmap and flags VLM rubric / founder inspection.
     - `FAIL` (`rc=1`): `SSIM < 0.95`, dimension mismatch, unreadable/unwritable path, or black/flat candidate or baseline frame.
3. **End-to-End Headless & Detached Live UAT Driver (`.agents/scripts/preflight_uat.sh`):**
   - Captures 24-frame headless `clean.png`, `ui.png`, and `hdr.exr` on `DISPLAY=${DISPLAY:-:1}` (default scene `data/scenes/01_cornell_box_gi.usda`, `--ui-panels stats,gi,outliner`, `--select-prim /World/Geometry/TallBox`), fails closed on any `validationErrors>=1` or Khronos `[Vulkan Validation]` error (including post-`[Diagnostics]` teardown VUIDs) and zero stray `./imgui.ini`, warns visibly if the chosen Release build has `validation=OFF`, and runs `visual_diff.py` on both `clean.png` and `ui.png`.
   - Pass **`--require-validation`** to prefer Debug presets (`build/local-debug` → `build/gcc15-debug`) and fail closed if Vulkan validation layers are inactive (`validation=OFF`).
   - Golden baselines live in **local gitignored `.agents/baselines/<slug>/{clean,ui}.png`** (collision-free slug incorporating relative scene path, RT mode, camera, `--ui-panels`, and `--select-prim`; blocked from accidental commit by `.gitignore` and `.agents/harness.json` `forbidden_paths`) and are recorded on demand via `--update-baseline`.
   - Supports `--no-rt`, `--camera <spec>`, `--dry-run`, and explicit opt-in `--launch-ui` (spawns the interactive viewer detached via `setsid -f` ONLY after headless capture and visual diff pass, performs a post-launch liveness check failing with log tail if the process exits immediately, and stores PID/log in a private per-user runtime dir `${XDG_RUNTIME_DIR:-/tmp/usd_vk_uat_$UID}/uat_<slug>.{pid,log}`).
4. **Architecture Ground-Truth Oracle (`.agents/scripts/usd_vulkan_ground_truth.py`):**
   - Pure-stdlib static verifier enforcing `<pxr/...>` / `<MaterialX*>` isolation, `src/render/` ↔ `ui/` decoupling, `src/command/` isolation, zero `std::jthread` in macOS core targets, VMA-only GPU memory allocation, `namespace usd_vk`, zero unconditional `/tmp/` literals, exact Tier-1 `.usda` (`10`) / GLSL (`21`) / `CMakePresets.json` (`9`) counts, `AGENTS.md < 6,144 B`, and VFX CY2026 version pins (`C++23`, OpenUSD `26.11.1`, MaterialX `1.39.6`, oneTBB `2023.2.0`, Vulkan SDK `1.4.370.0`).
5. **SPIR-V ↔ C++ ABI Contract Oracle (`.agents/scripts/check_spirv_contracts.py`):**
   - Pairs file-first `spirv-cross <file.spv> --reflect` JSON with `spirv-reflect <file.spv>` across all 21 compiled `.spv` shaders, cross-checking entrypoint/stage/workgroup metadata, descriptor bindings, push-constant byte sizes (`<= 128 B`), live-parsed C++ `static_assert(sizeof(...))` & `PushConstantRange` sizes in `src/`, and cross-shader Lumen GI global Set 0 descriptor consistency.
6. **Vulkan Sync-Val & Opt-In GPU-AV / GDB Runner (`.agents/scripts/run_sync_val.sh`):**
   - Defaults to fast **Synchronization Validation** (`VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true`, `~1 s` on RTX 3080) against Debug builds (`build/local-debug` → `build/gcc15-debug`), failing closed if `validation=OFF` or any hazard/VUID error appears, with zero stray `./imgui.ini`.
   - Supports opt-in `--sync-heuristic` (`VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=true`), opt-in `--gpu-av` using Vulkan SDK `1.4.370.0`'s native `VK_KHRONOS_VALIDATION_GPUAV_ENABLE=true` (`~135 s` full shader instrumentation), and `--gdb` (`/usr/bin/gdb -batch` crash backtraces).
7. **GCC 15 `gcov` Coverage Preset & Aggregator (`local-coverage` + `.agents/scripts/coverage_report.py`):**
   - `deps.manifest.json` generates the hermetic `local-coverage` user preset (`--coverage -O0 -g`, `USD_VULKAN_ENGINE_VALIDATION=OFF`, `build/local-coverage`) into gitignored `CMakeUserPresets.json` without modifying the 9 cross-platform presets in `CMakePresets.json`.
   - `coverage_report.py` drives GCC 15.2.1 `gcov -b -j -t` (`--json-format --stdout`) across `.gcno`/`.gcda` build artifacts (excluding `third_party/` and system headers), outputting a per-module Markdown table, optional `--json-out`, and optional `--min-line-pct` gate.
8. **Zero-Production-Overhead GUI Interaction Coverage Ledger (`USD_VK_GUI_COVERAGE_JSON`):**
   - `GuiCoverageLedger` in `tests/gui/gui_test_harness.hpp` records every unique menu, menu item, window, button, checkbox, slider, combo, selectable, tree node, and text input exercised by `usd_vk_gui_tests`, writing a structured JSON report on exit **only** when `USD_VK_GUI_COVERAGE_JSON=<path>` is explicitly set (zero production overhead and zero workspace/`/tmp` litter on normal runs).
9. **Scratch-Worktree C++ Mutation Harness (`.agents/scripts/mutate_cpp.py`):**
   - Evaluates operator/boundary/boolean mutations inside an ephemeral detached `git worktree` (private `0700` temp directory with guaranteed `try/finally` `git worktree remove --force` + `prune` cleanup, never touching the live working tree), reusing local `.toolchain/` and `third_party/` read-only, classifying `KILLED` / `SURVIVED` / `BUILD_ERROR` / `TIMEOUT`, and reporting the mutation score.
10. **Opt-In Test Integrity Gate (`qa.test_integrity_gate: true` in `.agents/harness.json`):**
   - Activates `predator-harness`'s `test_integrity_gate.py` hook on `usd_vulkan_engine` test edits and commands, blocking tautologies (`REQUIRE(true)`), unapproved `SKIP(`s, removal of `--warn NoAssertions` / `--warn UnmatchedTestSpec`, and CTest bypass flags.

```bash
# Pre-compile static diagnostics on modified C/C++ files
.agents/scripts/check_clangd.sh --changed

# Architecture ground-truth, SPIR-V <-> C++ ABI contracts, and fast Sync-Val
python3 .agents/scripts/usd_vulkan_ground_truth.py
python3 .agents/scripts/check_spirv_contracts.py --build-dir build/local-release
.agents/scripts/run_sync_val.sh                         # fast Sync-Val (~1s, Debug build)
.agents/scripts/run_sync_val.sh --sync-heuristic        # opt-in static-branch heuristic
.agents/scripts/run_sync_val.sh --gpu-av                # opt-in SDK 1.4.370.0 native GPU-AV (~135s)

# Coverage report (via hermetic local-coverage preset) & scratch-worktree C++ mutation check
.toolchain/cmake/3.31.8/bin/cmake --preset local-coverage && .toolchain/cmake/3.31.8/bin/cmake --build --preset local-coverage --target usd_vk_core_tests --parallel
.toolchain/cmake/3.31.8/bin/ctest --preset local-coverage -R "^usd_vk_core_tests$" --output-on-failure
python3 .agents/scripts/coverage_report.py --build-dir build/local-coverage
python3 .agents/scripts/mutate_cpp.py --targets src/core/transform.cpp --max-mutants 5 --dry-run

# Optional GUI interaction coverage ledger JSON export (zero files written unless env var is set)
DISPLAY=:1 USD_VK_GUI_COVERAGE_JSON=/tmp/gui_ledger.json .toolchain/cmake/3.31.8/bin/ctest --preset local-release -R "^usd_vk_gui_tests$" --output-on-failure

# Record local golden baselines on primary GPU host, then run regression UAT
.agents/scripts/preflight_uat.sh --update-baseline
.agents/scripts/preflight_uat.sh
.agents/scripts/preflight_uat.sh --require-validation   # live Vulkan validation layers (Debug build)

# Dry-run or opt-in detached interactive GUI launch after passing UAT
.agents/scripts/preflight_uat.sh --dry-run
.agents/scripts/preflight_uat.sh --launch-ui
```

---

## 8. Tier-1 vs. Tier-2 Test Datasets

| Tier | Location | Tracked in Git? | How to Obtain / Verify |
| --- | --- | :---: | --- |
| **Tier-1 Synthetic Verification Suite** | `data/scenes/{spinning_cube,walk_cycle,01..06}.usda`, `data/scenes/lib/*`, `data/materials/procedural_showcase.mtlx` (`461.58 KiB`) | **Yes** | Ready on clone; verified via `usdchecker --strict`, CTest, and CI Job 4. |
| **Tier-2 Industry Benchmarks** | `data/external/` (`minimal` ~200 MB, `standard` ~13.5 GB, `full` 30–50+ GB) | **No** (gitignored) | Managed via `./scripts/download_usd_test_assets.sh` (`--list`, `--tier minimal`, `--tier standard --accept-aswf-license`, `--verify`). |

See [`docs/usd_test_datasets.md`](usd_test_datasets.md) for the complete dataset catalog and ALab tailoring pipeline, and [`THIRD_PARTY_LICENSES.md`](../THIRD_PARTY_LICENSES.md) for license attributions.

---

## 9. `[TO-DO]` Open Stability Gates & Planned Authoring Verification

> [!NOTE]
> **Not yet implemented in code:** The stability gates and verification extensions below track open Phase 0 bugs ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2)–[`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6)) and planned 3D Authoring Agent RFCs ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) detailed in [`docs/roadmap.md`](roadmap.md). Today's repository registers the **7 CTest suites** documented in Sections 1–6 (including `usd_vk_command_tests` and the 5-file `usd_vk_gui_tests`).

### 9.1 `[TO-DO]` Phase 0 Open Stability & Visual-Quality Gates

| Issue | Phase 0 Tracking Focus | Planned Verification Gate |
| --- | --- | --- |
| [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) | Long-duration animated ALab GPU channel lockup (~23–30 min TLAS/BDA/staging churn + NVIDIA 595 GSP) | Sustained 30+ min animated ALab soak test with bounded per-frame TLAS/BDA/staging reuse, zero VMA growth, and zero `VK_ERROR_DEVICE_LOST`. |
| [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3) | Salt-and-pepper temporal boiling across animated characters after pausing or scrubbing (`inst.prevTransform` frozen in GPU `prevModel`) | Automated pause/scrub regression in `usd_vk_lumen_gi_tests` asserting `prevModel` catches up to current transform cleanly and consecutive paused frames stay below MAD stability bounds. |
| [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4) | White `BasisCurves` fur strands clipping/stippling inside Stoat's open mouth & across his tongue | Close-up Stoat mouth look-dev regression verifying clean ribbon clipping/depth occlusion with zero stray stippling. |
| [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5) | Metallic-like white specular sequins & self-shadow blotches on sunlit side of Stoat's matte red sweater | Grazing/sunlit fur-knit sheen & self-shadow radiometric check preventing firefly specular spikes. |
| [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) | Compact-viewport (`798×448`) close-up polish (low-res TAAU fur fringe stippling, strap aliasing, eye catchlights, HUD overlap) | Compact-resolution composite capture & GUI non-overlap verification at `798×448` / low internal render scale. |

### 9.2 `[TO-DO]` Planned Authoring, Agent & Creation Test Suites

- **`[TO-DO]` `usd_vk_command_tests` USD Layer & Spline Extensions (Phase 0B / Phase 2 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Extend the implemented `usd_vk_command_tests` suite with JSON Schema export checks, byte-identical `SdfLayer` rollback, non-destructive override-layer round-trips across both Y-up meter and Z-up centimeter (`ALab`-style) stages, and hybrid `timeSamples` + scalar-only `TsSpline` (`libusd_ts.so`) animation round-trips.
- **`[TO-DO]` `usd_vk_agent_tests` — Mocked CI-Safe Replay (Phase 3 — [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Offline deterministic tests using a scripted mock `ILLMProvider` and `--agent-replay <session.jsonl>` (zero live API keys or external network access in CI), asserting `Logger` secret redaction, `RiskTier` guardrail enforcement, workspace path-traversal rejection, untrusted USD metadata prompt-injection delimiters, and single-click turn rollback.
- **`[TO-DO]` `AssetNormalizer` & In-Process `libusd_usdValidation.so` Gate (Phase 0B / Phase 4 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Automated `UsdValidationContext` checks verifying every authored USD layer, procedural kit, and normalized `.glb`/`.obj`/`.usdz` component passes `usdchecker --strict` parity with canonical Y-up meter transforms, bottom-center pivot, outward CCW winding, and provenance metadata.
- **`[TO-DO]` Multi-Pass OpenEXR & AOV Radiometric Checks (Phase 1B — [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)):** Validates multi-channel and multi-part `.exr` output (`ZIP`/`PIZ`/`ZIPS`/`PXR24` via `tinyexr v1.0.13`, plus `DWAA`/`DWAB` if optional `ASWF/OpenEXR v3.x` is added), exact `FLOAT32` precision on data passes (`DepthZ`, `MotionVectors`, `Cryptomatte`), Cryptomatte JSON manifest decoding, and opaque radiometric sum parity (`DirectDiff + DirectSpec + IndirectDiff + IndirectSpec + Emission == Beauty`).
- **`[TO-DO]` Native NanoVDB & Sequence Streaming Checks (Phase 4 — [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Validates sparse HDDA silhouette/depth occlusion, rotated volume transforms, Planckian blackbody emission, Lumen GI volumetric shadows, `Scene::m_volumeRevision` zero-BLAS-rebuild hot-swaps in [`src/render/gi/scene_gpu_bridge.hpp`](../src/render/gi/scene_gpu_bridge.hpp) / [`src/render/gi/scene_gpu_bridge.cpp`](../src/render/gi/scene_gpu_bridge.cpp), and bounded `VdbSequenceCache` VRAM LRU budgets across multi-frame sequences.
- **`[TO-DO]` `usd_vk_gui_tests` Gizmo & Sub-Object Authoring Extensions (Phase 2 / Phase 5 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)):** Extends the 5-file `usd_vk_gui_tests` suite (which already covers `#9` picking, marquee, multi-select, union `F`, Outliner sync, and Strict Maya / non-quitting `Esc`) with interactive `W`/`E`/`R` gizmo drags and sub-object Vertex/Edge/Face manipulation.
