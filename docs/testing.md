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
| **`usd_vk_core_tests`** | `core;unit;cpu` / `60 s` | `tests/core/test_{animation_player,assert,bounds,camera,color,logger,path_utils,timer,transform}.cpp` | Pure-CPU core unit suite (**55 test cases** across 9 files): thread-safe `Logger`, unclamped HDR `Color`, `Bounds` NaN/overflow safety, `Transform` hierarchies & zero-alloc `noexcept` moves, `Timer`/`ScopedTimer`, `core/path_utils` (`getEnvVar()`, `getExecutablePath()`, `getExecutableDirectory()`, `toLowerAscii()`), `AnimationPlayer` playback/looping/NaN resilience, and Maya `Camera` math (tumble, `±89.5°` pole clamp, 1:1 track, exponential dolly, `frameBounds()`, Vulkan `[0,1]` depth + Y-flip, `setFromPose()` roll preservation). |
| **`usd_vk_usd_tests`** | `usd;unit;cpu` / `180 s` | `tests/usd/test_{stage_load,mesh_extraction,transform_extraction,material_extraction,curves_points_volumes,alab_compat}.cpp` | OpenUSD `v26.11.1` extraction & ALab compatibility suite (**43 default + 2 hidden `[.alab_live*]` = 45 test cases**): stage loading, payloads, `lodVariant`, `OrbitRig` transforms, `PointInstancer`, scenegraph instancing + zero-copy prototype `MeshData`, `UsdGeomSubset`, Z-up/cm conversion, all 6 `UsdLux` schemas (`shadowLink:excludes`, `normalize=true` `mpu²`, `DomeLight` rotation, two-sided `CylinderLight`, `#2` `Scene::m_lightRevision` invariance, extended light animation diffing & `SceneLight::visible` in `test_curves_points_volumes.cpp` [8 cases]), exact `UsdGeomCamera` `fovY`/roll, `UsdSkel` 19-joint scrubbing, OpenPBR/MaterialX/`UsdPreviewSurface` extraction, `UsdGeomBasisCurves`/`Points`/`UsdVolVolume`, hierarchy/skeleton data, and `test_alab_compat.cpp` (`RenderPurposeMode`, `MaterialPurposeMode`, `<UDIM>` anchoring, `Ribbon` curves, non-zero `1004..1057` geocache + paused `timeCode` no-op guard, solid glass vs. backlit skylight, `useVertexColor` guard, `#3C` `Scene::clearTransformMotionHistory()` regular + `PointInstancer` flush & paused `setPrimVisible()` guard, `#4A` unit-scaled topology-locked micro-vellus culling & `lockedStrandMask` in `Ribbon`/`Tubular` modes, `#5A-2` unified 3-way BC4 opacity classification for knit vs. glass vs. skylight vs. explicit opaque OpenPBR, and `#6` smooth subdiv UV-seam normal welding, `primvar_policy` hidden proxy visibility blocking/inheritance & transparent eye-shell cloning; plus hidden `[.alab_live*]` benchmarks). |
| **`usd_vk_command_tests`** | `command;unit;cpu` / `180 s` | `tests/command/test_command_and_selection.cpp` | Pure-C++23 command bus & selection suite (**10 test cases**): `SelectionSet` normalization, monotonic revisions, set algebra (`Replace`/`Add`/`Toggle`/`Remove`), O(1) `PrimSelectionSummary`, `PointInstancer` badges & primary ancestors (incl. 38K-prim O(1) lookup), `Scene::canonicalPrimPath()`, `computeSelectionBounds()` on Scene 04 (`PointInstancer` + volume/hierarchy fallback), `Scene::raycastPickCPU()` (front-most, glass skip, depth-cycling exclusions, hidden prims), `CommandValue` type fidelity, `CompoundCommand` atomic execute/rollback, `CommandHistory` undo/redo/coalescing/bounded depth, and `CommandRegistry` schema validation & defaults. |
| **`usd_vk_material_tests`** | `material;gpu;vulkan` / `240 s` | `tests/material/test_materialx_openpbr.cpp` | MaterialX & GPU material suite (**14 test cases**): MaterialX `v1.39.6` `VkShaderGenerator` → `shaderc` SPIR-V 1.6 on `procedural_showcase.mtlx` & ASWF `Examples/OpenPbr/*.mtlx`, 8-lobe OpenPBR, `UsdPreviewSurface` translation, `openpbr_bsdf.glsl`, `MaterialPipelineCache`, PNG/HDR/EXR `TextureManager`, direct hardware BC7/BC4/BC6H DDS DX10 + KTX2 GPU readback, UDIM `1001..1120` + VRAM budget/mip cap, aligned Set 0 6-MRT live MaterialX G-Buffer specialization (`outObjectId`) + baked procedural variance, `TemporalUpscaler` Halton jitter + RCAS + live TAAU dispatches, `#5A-2` `OpacityClassifier` (`classifyOpacityRoughnessFromTextures` / `classifyOpacityRoughnessDetailed`) parity across DDS (BC4), EXR, PNG, and `<UDIM>` plus `OpaqueFabric` knit-pore `solidRoughnessFloor` (`[0.50, 0.85]`, `0.0f` for non-fabric), and `#6` `TemporalUpscaler` adaptive compact-viewport render-resolution floor & boundary invariants. |
| **`usd_vk_render_tests`** | `render;gpu;vulkan` / `240 s` | `tests/render/test_{shader,vulkan_buffer,vulkan_context,vulkan_descriptor,vulkan_pipeline,vulkan_swapchain,scalable_tex_geo,texture_pixel_ops,bsdf_and_cdf_oracles}.cpp` + `glfw_test_fixture.hpp` | Vulkan 1.3/1.4, scalability & pure-compute physics oracle suite (**56 test cases**): context, extensions (incl. Vulkan 1.4.370 RT/SER/OMM/CoopVec/DescHeap probes), validation messenger, 4-thread concurrent `SingleTimeCommandScope` stress test, 15-cycle `VulkanSwapchain` resize + `0×0` minimize/restore + `--present-mode fifo\|mailbox` zero VMA leak, VMA buffers/descriptors/pipelines, `ShaderCompiler`/`shader_loader`, GPU scalability passes (`AsyncComputeSync`, `GpuProfiler`, `GpuFrustumCuller`, `GpuSkinner`, `VolumetricPass`, `ThreadedCommandRecorder`), `test_scalable_tex_geo.cpp`, `test_texture_pixel_ops.cpp`, and `test_bsdf_and_cdf_oracles.cpp` (CI pure-compute OpenPBR v1.1.2 20-material white-furnace / PDF / adjoint-reciprocity / solid-glass flux oracle, 4-case Chiang Hair BCSDF oracle, and 262,144-sample GPU 2D HDRI CDF & Vose Emissive Alias Table oracle). |
| **`usd_vk_lumen_gi_tests`** | `lumen_gi;integration;gpu;vulkan` / `600 s` | `tests/render/test_lumen_gi.cpp`, `tests/render/test_rt_and_pathtracer.cpp` | End-to-end headless GPU radiometric, visual regression, temporal-stability, glass/skylight, BasisCurves fur, VMA-leak, RAII cleanup, picking, `#2`/`#3`/`#4`/`#5`/`#6`/`#9`/`#33`/`#34`/`#35` regressions (**39 cases** in `test_lumen_gi.cpp`) PLUS **7 Issue `#36` Hardware-RT & Unbiased PathTracer oracles** in `test_rt_and_pathtracer.cpp` (empirical $O(N^{-0.5})$ Cornell Box RMSE convergence vs 4096-SPP reference, Veach MIS `>4×` variance reduction & unbiased mean parity, mirror-in-mirror / 4-wall green Beer-Lambert glass / nested amber liquid flask `MediumStack[4]` / Chiang hair transport, Static BLAS compaction / HW SER gating / thermal idle-sleep / mode-scoped `>20 MiB` VRAM release / lazy `AiDenoiserGuideBuffers` / 10× mode-switch + resize + `0×0` minimize stress, `#9`/`#35` picking + `activeDepthView` / Sample-0 G-Buffer lock / `#6` `< 720p` TAAU floor / `#17`/`#18` Tier-A FP32 AOVs / `#10`/`#15` `VisionSnapshotRequest` contracts, live HW SER `.rgen` bit-parity & hot-reload / `--spp 32` multi-batch / idle DebugView freeze / RT `SurfaceCache` fallback / non-RT depth parity / thin-walled backlit + `CylinderLight` MIS parity, and curved-mesh smooth SVGF/À-Trous filtering + zero normal-map black holes on `03_materialx_nodegraph_showcase.usda` + zero alpha-cutout normal-map light leak + thin-walled/opaque backface interface parity) (**46 test cases total**). |
| **`usd_vk_gui_tests`** | `gui;integration;gpu;vulkan` / `3600 s` | `tests/gui/gui_test_harness.hpp` + `tests/gui/test_gui_{maya_and_resize,usdview_workflows,render_and_gi_controls,menus_dialogs_and_isolation,viewport_selection}.cpp` | **100%-widget human-operation interactive GUI suite** (**19 test cases** across 5 modular files) driving real `usd_vk::Application` instances through `IMGUI_ENABLE_TEST_ENGINE` + `WidgetRectTracker` + `GuiHumanDriver` with real mouse/wheel/key/text/scroll/drag/combo/menu/dialog/marquee/picking input, `#6` compact `798×448` HUD verification, `#3C` resting motion-vector flush, `#36` `RayTracer`/`PathTracer` View menu switching + 4 `RiskTier::ViewportOnly` Command Bus `render.*` commands + Section 4 controls (`GUI Render 3`) & RT/PT CLI flag parsing, composite `--screenshot-ui` verification, and zero stray `./imgui.ini`. |

Total registered Catch2 coverage: **243 default + 2 hidden (`[.alab_live]`, `[.alab_live_fur]`) = 245 `TEST_CASE`s** across all 7 CTest suites.

**Test Hygiene & Portability Guarantees:**
- **Zero fake or silent-pass tests:** Optional external-dataset checks use explicit Catch2 `SKIP` (never silent early returns), and all temporary outputs use `std::filesystem::temp_directory_path()`.
- **Zero hardcoded developer paths:** External ALab tests read `USD_VK_ALAB_DIR` with fallback to `TEST_DATA_DIR/external/alab`.
- **Zero stray workspace files:** Test runs disable `imgui.ini` persistence (`setIniPersistenceEnabled(false)`), and interactive runs write strictly to the OS user config directory.

---

## 3. 100%-Widget Human-Operation GUI Test Suite (`usd_vk_gui_tests`)

When `USD_VULKAN_ENGINE_BUILD_TESTS=ON`, `imgui` builds with `IMGUI_ENABLE_TEST_ENGINE` wired to [`src/ui/imgui_test_hooks.{hpp,cpp}`](../src/ui/imgui_test_hooks.hpp). [`tests/gui/gui_test_harness.hpp`](../tests/gui/gui_test_harness.hpp) attaches **`WidgetRectTracker`** (recording exact live screen-space rectangles of every ImGui item via `IMGUI_TEST_ENGINE_ITEM_ADD` / `ITEM_INFO`) and drives every control through **`GuiHumanDriver`** using real simulated GLFW/ImGui mouse moves, drags, clicks, double-clicks, mouse-wheel scrolls, key presses/repeats, and text input — covering **100% of interactive ImGui widgets**, all Main Menu items/submenus/checkboxes (including `Edit`), all 7 floating windows + `ImGuiFileDialog`, Strict Maya/Houdini navigation, viewport picking/marquee, and all keyboard shortcuts:

| Test File (`tests/gui/`) | Scenarios Covered |
| --- | --- |
| **`test_gui_maya_and_resize.cpp`** | **4 cases:** Strict Maya `Alt+LMB` tumble (360° orbit + `±89.5°` pole clamp + live pixel delta) while plain `LMB` drag activates `ViewportDragMode::Marquee` without tumbling; `Alt+MMB` track, `Alt+RMB`/scroll dolly, plain `MMB`/`RMB` camera no-op, chorded `Alt` buttons, focus-loss drag cancel, cursor-enter reset, **`F` (Frame Selection Union)** vs **`A` (Frame All)** vs **`Home` (Reset to USD Camera)**; multi-resolution live resize + `0×0` minimize/restore with UI-combo-toggled TAAU (incl. compact `< 720p` floor readout), responsive `PlaybackControls` re-anchoring, and exact zero VMA leak; and `GUI Maya 4 (Issue #6)` (`[gui][resize][hud][issue6]`) verifying Frame-1 `imgui.ini` Stats `Pos` preservation / `Size` enforcement, immediate shrunk-viewport drag clamping, `1.5×` DPI compact logical HUD activation, compact `798×448` 2-line Stats HUD (`[+]`/`[-]`) & slimmed `PlaybackControls` non-overlap, and `1280×720` restore. |
| **`test_gui_usdview_workflows.cpp`** | **4 cases:** `Scene Outliner` expand/collapse, prim selection, `Frame (F)` button, `F` hotkey, double-click framing, and cascading `##vis` visibility toggle with HDR pixel diff; deferred UAF-free `View -> USD Variants` (`lodVariant`) and `View -> Scene Cameras` with exact `UsdGeomCamera` `fovY` & roll preservation; `PlaybackControls` (`>`/`\|\|`/`<<`/`>>`/`##FrameSlider`/`##Speed` drag & Ctrl+Click/`Loop` ON vs OFF/`Space`/`Left`/`Right` + `GLFW_REPEAT`) and `Skeleton Inspector` joint tree + GPU skinning checkbox; and `GUI usdview 4 (Issue #3C)` (`[gui][usdview][playback][motion][issue3]`) verifying `Play -> Pause` (first paused frame), discontinuous `seekFrame(+65)`, `stepFrames(+5)`, and end-to-start `Loop` wrap-around zero resting `DebugView::MotionVectors` (`< 1e-3`) and reset all instance `prevTransform == transform` while resuming normal motion on subsequent playback. |
| **`test_gui_render_and_gi_controls.cpp`** | **3 cases:** All 6 `Render Mode`s (`Lumen GI`, `Ray Tracer`, `Path Tracer`, `OpenPBR`, `Solid`, `Wireframe`), `Wireframe Mode` checkbox ON/OFF, all 9 `GI / Material Debug` views, and all 3 `Tonemapper`s via real menu clicks; all 24 interactive controls in **`Lumen GI Controls`** (including real mouse-wheel scrolling down to `GPU Scalability & Hot-Reload` + `"Reload Shaders Now"` button + `Exposure` pixel brightness delta), plus `captureCompositeRGBA8` vs pre-UI pixel diff and `saveCompositeScreenshotPNG` PNG verification; and `GUI Render 3` verifying `RayTracer`/`PathTracer` menu switching, all 4 `RiskTier::ViewportOnly` Command Bus `render.*` commands + Undo/Redo, and Section 4 controls. |
| **`test_gui_menus_dialogs_and_isolation.cpp`** | **4 cases:** `File -> Open...` & `Ctrl+O`, `##FilePath` text input, `RecentFiles` selectable, `Load` valid/invalid/empty & `Cancel`, real `ImGuiFileDialog` Cancel/search/select/OK/parent-close cleanup; `View -> Show Stats`, `Help -> About`, `View -> Reset / Frame Camera`, `GPU Profiler & Telemetry`, window title-bar drag & `#CLOSE` `X` close, `WantCaptureMouse`/`WantTextInput`/`IsAnyItemActive` isolation, non-quitting layered `Esc` popup/dialog dismissal; `File -> Exit` menu, `Ctrl+Q` & `Alt+F4` clean shutdown; exhaustive CLI flag parser tests (including `--screenshot-ui`, `--ui-panels`, `--select-prim`, and Issue `#2` `--present-mode fifo\|mailbox` parser & invalid-value checks), end-to-end composite CLI run, OS user-config `imgui.ini` verification, and Issue `#2` `Application` `VK_ERROR_DEVICE_LOST` clean shutdown + `--present-mode fifo` test section. |
| **`test_gui_viewport_selection.cpp`** | **4 cases:** Plain `LMB` click pick (`TallBox`), outline pixel delta in `captureCompositeRGBA8()` vs exact `0.0` diff in `captureLinearHDR()`, `Shift+LMB` union `F` framing (`TallBox ∪ ShortBox`), `Ctrl+LMB` toggle, empty-sky clear; `LMB` marquee box-select, mid-drag `Esc` cancel, layered `Esc` clear + non-quitting empty `Esc`, and collapsed-branch Outliner auto-expand + scroll; `PointInstancer` sub-instance picking on `04_usd_composition_instancing.usda`, inline `[#idx]` Outliner badge & single-instance `F` framing; Outliner `Shift`/`Ctrl` multi-select, `Ctrl+Z`/`Ctrl+Shift+Z`/`Ctrl+Y`/`Edit` menu Undo/Redo, Wireframe pick/highlight, and repeated-click glass depth-layer cycling (`02_openpbr_calibration_matrix.usda`). |

---

## 4. Radiometric, Stability, RAII, Picking & Composite-Capture Coverage (`usd_vk_lumen_gi_tests`)

[`tests/render/test_lumen_gi.cpp`](../tests/render/test_lumen_gi.cpp) validates **39 end-to-end headless GPU scenarios** (19 baseline + 3 Issue `#9` + 13 PR `#32` `Test 20`–`Test 32` + 3 Issue `#2` / PR `#41` `Test 33`–`Test 35` + 1 Issue `#6` / PR `#44` `Test 36` stability, determinism, and look-dev regressions):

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
23. **`Test 20` (Issue `#3C` — Zero-TLAS Motion Flush):** Direct `SceneGpuBridge` zero-TLAS resting motion-vector flush contract and end-to-end headless `DebugView::MotionVectors` play→pause zero-motion proof.
24. **`Test 21` (Issues `#5A-2` & `#5B-1` — Knit Sweater vs. Glass & `BasisCurves` `< 1.5 cm` Acne Skip):** Knit BC4 `OpaqueFabric` sweater stays matte (non-refractive) vs. clear glass refracting a bright backer, `--no-rt` backlit translucent parity, and non-opaque `BasisCurves` `< 1.5 cm` shadow-acne skip preserving `>= 1.5 cm` macro curves and `7 mm` solid-mesh contact shadows.
25. **`Test 22` (Issue `#33A` — Multi-Light `> 6` Glossy Stability & Non-Darkening):** 10-light (`1 DistantLight + 9 RectLights`) glossy metal, satin non-metal, and clearcoat 16-frame stability and non-darkening calibration under `BuiltinTAAU 0.67×`.
26. **`Test 23` (Issue `#33B` — Zero-Reset Dynamic Light Responsiveness):** Dynamic light responsiveness on a static `motionPx == 0` receiver with zero `resetTemporalHistory()` under both Native `1.0×` and `BuiltinTAAU 0.67×`.
27. **`Test 24` (Issue `#34` — Sub-Pixel `BasisCurves` Fur Stability & Stripe Sharpness under `TAAU 0.67×`):** Sub-pixel `BasisCurves` fur 16-frame stability, Native `1.0×` luminance/coverage parity, flat high-contrast stripe Michelson sharpness preservation, and moving-occluder zero-ghosting recovery without temporal resets.
28. **`Test 25` (Issue `#35` — `TAAU 0.67×` Zero-Crawl Selection Outline & Thin-Rod Survival):** Display-resolution `rgba16f` `selection_mask_taau.comp` stability across 16 Halton phases, `1 px` thin-rod survival, primary orange over secondary cyan border priority, instant 0-frame ghost reset on selection switch, exact `0.0` linear HDR diff, active GPU timing budget & `0.00 ms` idle skip, and zero VMA leaks across resize/TAAU toggles.
29. **`Test 26` (Issue `#3` + `RC-NEW-1`/`RC-NEW-2` — Play→Pause Motion Flush [`Test 26A`] & Deterministic `GpuCull` Coplanar Albedo [`Test 26B`]):** `Test 26A` (`#3` / `RC-NEW-2`) proves instantaneous zero `DebugView::MotionVectors` on paused frame 1 under both Native `1.0×` and `BuiltinTAAU 0.67×` (immediate `clearTransformMotionHistory(true)` flush + `DebugView::MotionVectors` TAAU bypass); `Test 26B` (`#33` / `RC-NEW-1`) proves deterministic 3-pass prefix-sum `GpuFrustumCuller` guarantees bit-exact 0-pixel-change Native `Albedo` stability across 32 coplanar quads.
30. **`Test 27` (Issue `#5A-2` — GPU Mip-0 `OpaqueFabric` Knit-Pore Roughness Floor):** Verifies `kGiMatFlagOpaqueFabric` + `solidRoughnessFloor` eliminates `0.00`-roughness knit-pore mirror pinpricks at mip-0 while preserving authored weave albedo contrast and neighboring metallic trim roughness.
31. **`Test 28` (Issue `#33` — 48-Light Occluded Room, Curved Thin Metal, Clear Glass, `SurfaceCache` & `--no-rt` Fallback):** Comprehensive 48-light occluded stress room validating curved thin metal, clear refractive glass exit shading, in-process `SurfaceCache` stability, and `--no-rt` screen-space fallback stability.
32. **`Test 29` (Issues `#34` & `#35` at `TAAU 0.50×`/`0.67×` — Curves & Micro-Wires [`29A`], Dark-After-Bright Static-Curve Zero-Ghosting [`29B`] & Selection AA Band [`29C`]):** `Test 29A` (`#34`) verifies `TAAU 0.50×` `Albedo` and `Final` stability on sub-pixel `BasisCurves` and non-curve micro-wires; `Test 29B` (`#34`) verifies dark-after-bright static-curve zero-ghosting with zero `resetTemporalHistory()`; `Test 29C` (`#35`) verifies zero core flips and bounded 2-px dilated selection AA band range at both `0.67×` and `0.50×`.
33. **`Test 30` (`RC-NEW-3` / Issue `#33` — Volumetric Cloud Plume Static Stability):** Verifies 16-frame static zero-boil stability on Scene 06 (`06_curves_points_volumes.usda`), confirming static IGN jitter suppression in `volumetric_raymarch.comp`.
34. **`Test 31` (Issue `#33` Dynamic Anti-Freeze — 30% Dim, Slow Continuous Fade & Isoluminant Green→Magenta):** Verifies the 3D-RGB `5×5` shift detector and 3-axis `(Y, Co, Cg)` TAAU unlock track 30% dimming, slow continuous fades, and isoluminant green→magenta swaps cleanly on both flat and high-contrast textured walls under Native `1.0×` and `TAAU 0.50×` with zero history reset.
35. **`Test 32` (`RC-33.2b` & Issue `#35` — Cross-Run Deterministic `SurfaceCache` [`32A`] & Deforming Selection Unlock [`32B`]):** `Test 32A` (`#33` / `RC-33.2b`) verifies deterministic 4-phase `stride=2` `SurfaceCache` reproducibility across two independent cold `Renderer` runs; `Test 32B` (`#35`) verifies a deforming geocache selected mesh moving behind a static foreground bar unlocks cleanly with zero stuck TAAU outline.
36. **`Test 33` (Issue `#2A` — Steady-State Animated GPU Stability across RT, `--no-rt`, `--async-compute`, `--gpu-skinning` & Wireframe):** Verifies single-submission zero-`waitIdle`, zero-single-time-submit, and zero-VMA-growth animated playback with in-place TLAS `MODE_BUILD_KHR` and real animated pixel deltas across Hardware-RT, `--no-rt`, `--async-compute`, `--gpu-skinning`, and Wireframe modes.
37. **`Test 34` (Issue `#2B` — Staggered Periodic BLAS Rebuilds, Async Picking During Animation, `#3` Resting Motion + Light Change & `markDeviceLost()` Clean Shutdown):** Verifies staggered periodic clean dynamic BLAS `MODE_BUILD_KHR` rebuilds (preserving `ALLOW_UPDATE_BIT_KHR`), live async GPU picking during animation, `#3` resting motion flush combined with simultaneous light animation, and clean `markDeviceLost()` shutdown with `0` validation errors.
38. **`Test 35` (Issue `#2C` — Free-Slot Light Texture Refresh, Discard Rollback, Starvation-Free Multi-Prototype BLAS Rebuilds, Resize/Minimize & `>64` Capacity Growth):** Verifies `TextureManager::getMutationRevision()` free-slot bindless light texture refresh, `discardPendingFrameUpdates()` rollback safety (`m_subMeshRefBuffer` + GPU skinning), starvation-free max-overdue staggered periodic BLAS clean rebuilds (`<= 2/frame`), animated resize/`0×0` minimize, and `> 64` dynamic/instance capacity growth.
39. **`Test 36` (Issue `#6` — Compact `798×448` Native TAA Floor, Dual-Layer Glossy Button Eye Catchlights, Silhouette Auto-Fuzz Gating & Split-Metal Glass Sync):** Verifies `798×448 @ 0.67×` lifts to `798×448` Native TAA, dual-layer glossy button eyes render bright crisp specular catchlights in both Hardware-RT and `--no-rt` fallback, `evalAutoFuzzWeight()` prevents grazing auto-fuzz lift on smooth curved silhouettes while preserving matte fur sheen, and split-metal transparent-shell materials stay opaque on metallic texels in both primary shading and RT shadows.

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
   - Pure-stdlib 14-check static verifier enforcing `<pxr/...>` / `<MaterialX*>` isolation (`stage_internal.hpp`, `mesh_extractor.hpp`, `material_extractor.hpp`, `primvar_policy.hpp`, `volume_extractor.hpp` + `src/usd/*.cpp` + `src/scene/scene.cpp`), `src/render/` ↔ `ui/` decoupling, `src/command/` isolation, canonical `SceneVolume` ownership (`src/usd/volume_data.hpp`), zero `std::jthread` in macOS core targets, VMA-only GPU memory allocation, `namespace usd_vk`, zero unconditional `/tmp/` literals, exact Tier-1 `.usda` (`10`) / GLSL (`25`) / `CMakePresets.json` (`9`) counts, `AGENTS.md < 6,144 B`, and VFX CY2026 version pins (`C++23`, OpenUSD `26.11.1`, MaterialX `1.39.6`, oneTBB `2023.2.0`, Vulkan SDK `1.4.370.0`).
5. **SPIR-V ↔ C++ ABI Contract Oracle (`.agents/scripts/check_spirv_contracts.py`):**
   - Pairs file-first `spirv-cross <file.spv> --reflect` JSON with `spirv-reflect <file.spv>` across all 25 compiled `.spv` shaders, cross-checking entrypoint/stage/workgroup metadata, descriptor bindings, push-constant byte sizes (`<= 128 B`), live-parsed C++ `static_assert(sizeof(...))` & `PushConstantRange` sizes in `src/`, and cross-shader Lumen GI global Set 0 descriptor consistency.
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

## 9. Phase 0 Completed Gates & `[TO-DO]` Planned RT/PT, Stylized & Authoring Verification

> [!NOTE]
> **Status:** **All 9/9 Phase 0 stability, selection, and visual-quality gates** — [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) (`f611b59`, CLOSED as `completed`), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3)–[`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5) & [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33)–[`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED), [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) (`6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41), CLOSED), and [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) (`bad4396`, PR [`#44`](https://github.com/predator17/usd_vulkan_engine/pull/44), CLOSED) — are **merged & CLOSED on `main @ f08cf92`** with full automated Catch2 regression coverage documented in Sections 2–4 above (satisfying all 4 Phase 1 `#36` gates). Remaining `[TO-DO]` items in Section 9.2 track the **11 open** rendering, stylized NPR, and 3D Authoring Agent RFCs ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) detailed in [`docs/roadmap.md`](roadmap.md). Today's repository registers the **7 CTest suites** (**243 default + 2 hidden = 245 `TEST_CASE`s**) documented in Sections 1–6.

### 9.1 Phase 0 Stability & Visual-Quality Gates (All Merged & CLOSED on `main`)

| Issue | Status | Phase 0 Tracking Focus | Verification Gate (Shipped on `main @ f08cf92`) |
| --- | :---: | --- | --- |
| [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) | **Merged** (`6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41)) | Long-duration animated ALab GPU channel lockup (~23–30 min TLAS/BDA/staging churn + NVIDIA 595 GSP) | **Implemented & Verified:** `usd_vk_usd_tests` (`m_lightRevision` & `SceneLight::visible`), `usd_vk_render_tests` (zero-BAR1 `AUTO_PREFER_HOST` staging, bounded `VK_TIMEOUT` fence/timeline waits, move-safe `VK_ERROR_DEVICE_LOST`, lazy per-slot `GpuFrustumCuller`, `--present-mode`), `usd_vk_lumen_gi_tests` (`Tests 33–35`), `usd_vk_gui_tests` (`--present-mode` & `VK_ERROR_DEVICE_LOST` clean shutdown), Sync-Val `--sync-heuristic`, a **31m02s headless animated ALab RT soak** (`3,372` frames, `graphicsSubmits=8055`, `dVmaMB=+0.00`, `dVmaAllocs=+0`, `dWaitIdle=+0`, `dSingleTime=+0`, `dTlasAlloc=+0`, `dLightUploads=+0`, `tlasInPlace=3371`, `blasCleanRebuilds=4566`, `max_BAR1=26 MiB/256 MiB`, `deviceLost=0`), and a **39m04s live interactive ALab RT soak** (`6,724` frames / ~`1,041` loops, `graphicsSubmits=11407`, `dVmaMB=+0.00`, `dVmaAllocs=+0`, `BAR1=26/256 MiB` flat across `1,144` samples, `tlasAllocs=1`, `tlasInPlace=6128`, `blasRefits=2,093,569`, `blasCleanRebuilds=8,335`, `lightUploads=1`, `deviceLost=0`, `0` engine/X.Org/dmesg alerts). |
| [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3) | **Merged** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32)) | Salt-and-pepper temporal boiling across animated characters after pausing or scrubbing (`inst.prevTransform` frozen in GPU `prevModel`) | **Implemented:** `usd_vk_lumen_gi_tests` (`Test 20`, `Test 26A`), `usd_vk_usd_tests` (`test_alab_compat.cpp` `#3C`), and `usd_vk_gui_tests` (`GUI usdview 4`) verify zero-TLAS `clearTransformMotionHistory()`, immediate paused frame 1 zero `MotionVectors` under Native `1.0×` & `TAAU 0.67×`, and zero scrub/step/loop spikes. |
| [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4) | **Merged** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32)) | White `BasisCurves` fur strands clipping/stippling inside Stoat's open mouth & across his tongue | **Implemented:** `usd_vk_usd_tests` (`test_alab_compat.cpp` `#4A`) verifies unit-scaled world-space micro-vellus culling (`< 2.8 mm` len && `< 0.16 mm` width), prim-level `>= 85%` pure micro-vellus suppression, and animation-locked `lockedStrandMask` (`Ribbon` & `Tubular`). |
| [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5) | **Merged** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32)) | Metallic-like white specular sequins & self-shadow blotches on sunlit side of Stoat's matte red sweater | **Implemented:** `usd_vk_material_tests` (`#5A-2`), `usd_vk_usd_tests` (`test_alab_compat.cpp` `#5A-2`), and `usd_vk_lumen_gi_tests` (`Test 21`, `Test 27`) verify `OpacityClassifier` (`opacity_classifier.hpp`, reused by `#37`) `OpaqueFabric` knit-pore `solidRoughnessFloor` across DDS/EXR/PNG/UDIM and `< 1.5 cm` `BasisCurves` shadow-acne skip. |
| [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33) | **Merged** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32)) | Glossy metallic & non-metallic temporal boiling from multi-light RIS specular mismatch, Surface Cache pumping & À-Trous firefly blooming | **Implemented:** `usd_vk_lumen_gi_tests` (`Tests 22, 23, 26B, 28, 30, 31, 32A`) and `usd_vk_render_tests` (`test_vulkan_context.cpp` 3-pass prefix-sum `GpuFrustumCuller`, `4,300` instances / `68` workgroups) verify FP32 `rgba32f` `m_accum*` convergence, 48-light glossy/glass stability, 3D-RGB anti-freeze responsiveness, deterministic `SurfaceCache`, and static volumetric stability. |
| [`#34`](https://github.com/predator17/usd_vulkan_engine/issues/34) | **Merged** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32)) | Sub-pixel `BasisCurves` fur & knitwear temporal sparkle under `BuiltinTAAU 0.67×` | **Implemented:** `usd_vk_lumen_gi_tests` (`Test 24`, `Test 29A`, `Test 29B`) verifies sub-pixel fur & non-curve micro-wire stability at `TAAU 0.67×`/`0.50×`, Native `1.0×` luminance parity, flat stripe sharpness, and zero-reset dark-after-bright / moving-occluder recovery. |
| [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) | **Merged** (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32)) | Post-TAAU selection outline `±1 px` Halton jitter crawl on sub-resolution `m_gObjectId` (`#9` follow-up) | **Implemented:** `usd_vk_lumen_gi_tests` (`Test 25`, `Test 29C`, `Test 32B`) verifies display-resolution `rgba16f` `selection_mask_taau.comp` zero-crawl stability under `TAAU 0.67×`/`0.50×`, `1 px` thin-rod survival, deforming-mesh unlock behind static occluders, `0.00 ms` idle/Native skip, and zero `--exr-out` leak. |
| [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) | **Merged** (`bad4396`, PR [`#44`](https://github.com/predator17/usd_vulkan_engine/pull/44)) | Compact-viewport (`798×448`) close-up polish (low-res TAAU fur fringe stippling, strap aliasing, eye catchlights, HUD overlap) | **Implemented:** `usd_vk_usd_tests` (`test_alab_compat.cpp` `#6`: smooth subdiv UV-seam normal welding, `primvar_policy` hidden proxy visibility blocking/inheritance & transparent eye-shell cloning), `usd_vk_material_tests` (`#6` `TemporalUpscaler` `< 720p` floor & boundary invariants), `usd_vk_lumen_gi_tests` (`Test 36`: `798×448` Native TAA floor, RT & `--no-rt` dual-layer button eye catchlights, silhouette auto-fuzz gating & split-metal glass primary/shadow sync), and `usd_vk_gui_tests` (`GUI Maya 4`: Frame-1 `imgui.ini` Pos/Size, shrunk-viewport clamp, `1.5×` DPI logical HUD, compact `798×448` 2-line Stats & slimmed `PlaybackControls`, and `1280×720` restore). |

### 9.2 `[TO-DO]` Planned RT/PT, Stylized, Authoring, Agent & Creation Test Suites

- **`[TO-DO]` Unified RT/PT Physics & Convergence Oracles (Phase 1 / Phase 4 — [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)):**
  - **GitHub CI Compute-Only Physics Oracles (`usd_vk_render_tests` on Mesa `llvmpipe`, zero RT required, zero `SKIP`s):** Run production `openpbr_bsdf.glsl` + HDRI/emissive CDF compute shaders to verify Monte Carlo PDF integral `1.000 ± 0.005` across all 8 OpenPBR lobes and entering/exiting dielectrics, white-furnace directional albedo `<= 1%` error with zero energy gain, Helmholtz reciprocity & grazing-angle NaN/Inf safety, 2D HDRI CDF / emissive alias-table L1 error `< 1%`, plus Phase 4 (`#37`) LightBVH PDF normalization, packed `<= 64 B` reservoir ABI contracts, and Tier-B ratio sum preservation (`diffuse + specular == beauty`).
  - **Local Hardware-RT Oracles (`usd_vk_lumen_gi_tests` on RTX 4090 Laptop & RTX 3080):** Empirical `O(N^-0.5)` RMSE convergence slope (`16/64/256/1024` vs. 4096-SPP reference), NEE+MIS variance reduction, nested-dielectric `MediumStack[4]` & Chiang hair tests, cross-vendor HW SER `.rgen` vs. `.comp` parity, mandatory thermal idle-sleep halt at `maxAccumulatedSamples`, Phase 4 (`#37`) `< 2%` biased-vs-unbiased parity + auto-disable-on-pause proof, and `0` EULA binaries in default `deps.manifest.json` / `release.yml`.
- **`[TO-DO]` Multi-Pass OpenEXR, ACES 2.0 & AOV Radiometric Checks (Phase 1 — [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)):** Validates multi-channel and multi-part `.exr` output (`ZIP`/`PIZ`/`ZIPS`/`PXR24` via `tinyexr v1.0.13`, plus `DWAA`/`DWAB` + `HTJ2K` if optional CY2027 `ASWF/OpenEXR 3.5.x` `>= 3.5.5` is added), ACES 2.0 / AgX / Khronos PBR Neutral view transforms, exact `FLOAT32` precision on data passes (`DepthZ`, `MotionVectors`, `Cryptomatte`), Cryptomatte JSON manifest decoding, and opaque radiometric sum parity (`DirectDiff + DirectSpec + IndirectDiff + IndirectSpec + Emission == Beauty`).
- **`[TO-DO]` `usd_vk_command_tests` USD Layer & Spline Extensions (Phase 2 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Extend the implemented `usd_vk_command_tests` suite with `CommandDescriptor::toJsonSchema()` + `ICommand::serializeJson()` checks, byte-identical `SdfLayer` rollback, non-destructive override-layer round-trips across both Y-up meter and Z-up centimeter (`ALab`-style) stages, opt-in `UsdValidationFixer` checks, and hybrid `timeSamples` + scalar-only `TsSpline` (`libusd_ts.so` `AutoEase`/`Sample`/`Breakdown`/non-deprecated `TsExtrapolation`) animation round-trips.
- **`[TO-DO]` `usd_vk_agent_tests` — Mocked CI-Safe Replay (Phase 3 — [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Offline deterministic tests using a scripted mock `ILLMProvider` and `--agent-replay <session.jsonl>` (zero live API keys or external network access in CI), asserting `Logger` secret redaction, `RiskTier` guardrail enforcement, workspace path-traversal rejection, untrusted USD metadata prompt-injection delimiters, MCP `2026-07-28` loopback/Origin validation, and single-click turn rollback.
- **`[TO-DO]` Stylized / NPR Architecture & Preset Gates (Phase 4 — [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)):** Catch2 GPU tests (`[stylized]` in `usd_vk_lumen_gi_tests`) validating inactive `0.00 ms` / `0 B` bypass, 5-cue contour extraction, material-class preservation (glass/metal/emissive/fur) uniformly across all 3 Dial 1 lighting gears (`LumenGI`, `RayTracer`, `PathTracer`), Stage-4 `AgX`/`ACES 2.0` transforms, all 4 cinematic presets (*Arcane* depth-tiered brush LOD, *Spider-Verse* CMYK DoF + 12 FPS stepped pose hold + `kGpuInstFlagSteppedSnap`, *Codehunters* ink/hatch, *Fallen Art* chiaroscuro/micro-boil), `<= 2.5–3.0 ms` @ 1080p pass budget, `style.*` undo/redo (`usd_vk_command_tests`), and `Stylized Look-Dev` GUI tests (`usd_vk_gui_tests`).
- **`[TO-DO]` Native OpenVDB `14.0+` / NanoVDB & Sequence Streaming Checks (Phase 5 — [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Validates Apache-2.0 OpenVDB `14.0+` FP16 `HalfGrid` ingestion, sparse HDDA silhouette/depth occlusion + unbiased null-scattering volumetric PT, rotated volume transforms, Planckian blackbody emission, volumetric shadows across all 3 lighting gears, `Scene::m_volumeRevision` zero-BLAS-rebuild hot-swaps in [`src/render/gi/scene_gpu_bridge.hpp`](../src/render/gi/scene_gpu_bridge.hpp) / [`src/render/gi/scene_gpu_bridge.cpp`](../src/render/gi/scene_gpu_bridge.cpp), and bounded `VdbSequenceCache` VRAM LRU budgets across multi-frame sequences.
- **`[TO-DO]` `AssetNormalizer` & In-Process `libusd_usdValidation.so` Gate (Phase 2 / Phase 5 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Automated `UsdValidationContext` checks (all 7 domain validator libraries) verifying every authored USD layer, procedural kit, and normalized `.glb`/`.obj`/`.usdz` component passes `usdchecker --strict` parity with canonical Y-up meter transforms, bottom-center pivot, outward CCW winding, verified OpenPBR `v1.1.2` inputs, and `UsdMediaAuthorshipAPI` provenance metadata.
- **`[TO-DO]` `usd_vk_gui_tests` Gizmo & Sub-Object Authoring Extensions (Phase 2 / Phase 5 — [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)):** Extends the 5-file `usd_vk_gui_tests` suite (which already covers `#9` picking, marquee, multi-select, union `F`, Outliner sync, and Strict Maya / non-quitting `Esc`) with interactive `W`/`E`/`R` gizmo drags and sub-object Vertex/Edge/Face manipulation.
