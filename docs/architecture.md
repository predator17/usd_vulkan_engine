# `usd_vulkan_engine` Architecture

This document describes the concrete software and GPU rendering architecture of `usd_vulkan_engine` (C++23, Vulkan `1.3/1.4`, OpenUSD `v26.11.1`, ASWF MaterialX `v1.39.6`, OpenPBR Surface `v1.1.2`). **100% of engine types across all `src/` modules reside strictly inside `namespace usd_vk`** (zero global-namespace engine symbols).

---

## 1. Repository & Module Layout

```text
usd_vulkan_engine/
├── CMakeLists.txt                Root C++23 build, platform flags, SYSTEM local/CPM deps & IMGUI_ENABLE_TEST_ENGINE
├── CMakePresets.json             9 cross-platform Ninja/C++23 user presets (+2 hidden bases, incl. linux-gcc-asan)
├── deps.manifest.json            SHA-256 pinned hermetic toolchain, third_party/src, native stack & local-* presets
├── Doxyfile                      Doxygen C++23 + Markdown API docs config (USE_MATHJAX=YES, live GitHub Pages)
├── .clang-format / .clang-tidy   Formatting (pinned clang-format 22.1.8 in CI), static analysis & .git-blame-ignore-revs
├── AGENTS.md                     Repository agent adapter (< 6 KB) paired with .agents/harness.json
├── GOVERNANCE.md / MAINTAINERS.md Studio OSS governance, SECURITY.md, CODE_OF_CONDUCT.md, CONTRIBUTING.md, CHANGELOG.md
├── .github/
│   ├── CODEOWNERS / labeler.yml  Subsystem review routing, PR auto-label rules & ISSUE_TEMPLATE/{bug_report,feature_request,rfc}.yml
│   ├── actions/install-vulkan-sdk/ Vendored SHA-pinned Windows/macOS Vulkan SDK helper
│   └── workflows/                8 SHA-pinned CI/governance workflows: ci.yml, asan-and-tidy.yml, codeql.yml,
│                                 dco.yml, docs.yml, labeler.yml, release.yml, scorecard.yml
├── .agents/
│   ├── harness.json / lsan.supp  Repo harness adapter (qa.test_integrity_gate: true) & LSan suppressions
│   └── scripts/                  check_clangd.sh, preflight_uat.sh, visual_diff.py, usd_vulkan_ground_truth.py,
│                                 check_spirv_contracts.py, run_sync_val.sh, coverage_report.py, mutate_cpp.py
├── cmake/
│   ├── CPM.cmake                 CPM.cmake v0.43.2 (legacy fallback when USD_VK_STRICT_LOCAL_DEPS=OFF)
│   ├── CompilerWarnings.cmake    Centralized usd_vk_compiler_options interface (USD_VK_WARNINGS_AS_ERRORS)
│   ├── LocalDeps.cmake.tmpl      Template for generated gitignored cmake/LocalDeps.cmake strict-local bindings
│   └── UsdConfig.cmake           Relocatable third_party/openusd/ discovery (OpenUSD v26.11.1 + MaterialX + oneTBB)
├── src/
│   ├── core/                     Logger, Color (HDR), Bounds, Transform, Timer, Assert, path_utils
│   ├── usd/                      OpenUSD v26.11.1 boundary: USDStage, stage_internal.hpp (<pxr> isolated),
│   │                             volume_data.hpp (breaks usd->scene cycle), Mesh, MeshExtractor (meshes, Ribbon &
│   │                             Tubular BasisCurves, Points), MaterialExtractor (MaterialBindingCaches,
│   │                             purpose fallback, <UDIM> anchoring, glass/cutout), VolumeExtractor
│   ├── scene/                    <pxr>-free Scene API (RenderPurposeMode, parallel WorkParallelForN geocache/fur,
│   │                             zero-copy prototype MeshData, clearTransformMotionHistory, Scene::m_lightRevision
│   │                             [getLightRevision()], getDirtyDynamicPrototypeIdsSince(), SelectionSet /
│   │                             SelectionItem / PrimSelectionSummary, canonical PointInstancer pathing,
│   │                             computeSelectionBounds, raycastPickCPU), SceneInstance (shadowExcludeGroupMask),
│   │                             SceneLight (6 UsdLux + shadowLink + SceneLight::visible), SceneCamera, SceneVolume
│   │                             forwarding header, SkelInfo, GpuSkinnedMeshData, SceneHierarchyNode,
│   │                             SceneVariantSetInfo, SkeletonInspectorData
│   ├── animation/                Unified timecode-aware usd_vk::AnimationPlayer (NaN/Inf-guarded)
│   ├── command/                  Pure-C++23 transactional command bus (usd_vk_command: RiskTier, CommandValue,
│   │                             CommandArgs, CommandParamSchema, CommandDescriptor, CommandResult, ICommand,
│   │                             CompoundCommand, CallbackCommand, CommandHistory, CommandRegistry)
│   ├── material/                 OpenPBRParams, 240 B GpuOpenPBRMaterial (bits 0..19 + opacityThreshold / fabric
│   │                             roughness floor), OpacityClassifier (opacity_classifier.{hpp,cpp}: 3-way
│   │                             SolidGlass / BacklitTranslucent / OpaqueFabric + yarn roughness floor),
│   │                             MaterialXCompiler (VkShaderGenerator + aligned Set-0 6-MRT
│   │                             UsdVkGBufferShaderGenerator + bakeProceduralMaps), Material (IOR/translucent
│   │                             refinement), stb/tinyexr I/O
│   ├── camera/                   Autodesk Maya spherical orbit usd_vk::Camera (Vulkan [0,1] depth + Y-flip + roll)
│   ├── render/                   VulkanContext (1.3/1.4 + maxColorAttachments>=6 + geometryShader +
│   │   │                         SingleTimeCommandScope + dedicated single-time cmd pool + graphics-queue mutex +
│   │   │                         move-safe RuntimeState + bounded fence/timeline waits + VK_ERROR_DEVICE_LOST exit 2 +
│   │   │                         async compute + 8192 bindless + portability subset), VulkanSwapchain
│   │   │                         (PresentModePreference), VMA buffers, ShaderCompiler, shader_loader (preset-agnostic),
│   │   │                         TextureManager (BC7/BC4/BC6H, tiled EXR, ACEScg, UDIM 1001..1120, sampler dedup,
│   │   │                         std::jthread EXR decode, RAII tinyexr guards, evictUnreferenced/resetToDefaults,
│   │   │                         getMutationRevision()), MaterialPipelineCache (6-MRT), Renderer (decoupled
│   │   │                         OverlayRenderCallback & SwapchainRecreatedCallback + async/sync GPU picking &
│   │   │                         selection mask + Vulkan §8.2 composite capture + RAII ~Renderer)
│   │   └── gi/                   Hybrid Hardware-RT Lumen-style GI & GPU Scalability subsystem:
│   │                             gi_types.hpp, scene_gpu_bridge.{hpp,cpp} (2-slot zero-BAR1 AUTO_PREFER_HOST staging
│   │                             rings, needsColdSync/syncSceneForFrame/recordPendingFrameUpdates/
│   │                             commitPendingFrameUpdates/discardPendingFrameUpdates, Pass 0a SceneSync,
│   │                             m_gpuToSceneInstanceIdx, buildSelectionMaskWords, stageRestingMotionFlush & light
│   │                             diffing), accel_structure.{hpp,cpp} (in-place TLAS MODE_BUILD_KHR & staggered
│   │                             periodic clean dynamic BLAS rebuilds), lumen_gi_pipeline.{hpp,cpp} (6-MRT G-Buffer,
│   │                             FP32 accumulation, Pass 5e SelectionMaskTAAU, picking, post-tonemap outline, RAII),
│   │                             gpu_culling.{hpp,cpp} (deterministic 3-pass prefix-sum + lazy per-slot staging),
│   │                             gpu_skinning.{hpp,cpp}, volumetric_pass.{hpp,cpp}, temporal_upscaler.{hpp,cpp},
│   │                             command_pool_ring.{hpp,cpp}, gpu_profiler.{hpp,cpp}
│   ├── shaders/                  24 GLSL 460 files (21 compiled SPIR-V stages + 3 shared libraries):
│   │   ├── openpbr_bsdf.glsl     Shared 8-lobe OpenPBR Surface v1.1.2 BSDF library
│   │   ├── basic.{vert,frag}     Baseline solid/wireframe stages w/ 80 B selection highlight push constants (2)
│   │   ├── gbuffer.{vert,frag}   Deferred 6-MRT G-Buffer (+ m_gObjectId) + UDIM textureGrad + TAAU mip-LOD + motion (2)
│   │   ├── tonemap.{vert,frag}   ACES / AgX / None linear HDR tonemap + 9 debug views (2)
│   │   ├── selection_highlight.frag Post-tonemap jitter-compensated 21-tap selection outline + fill overlay (1)
│   │   └── gi/                   gi_common.glsl, gi_rt_helpers.glsl + 14 compute stages (skel_skin, frustum_cull,
│   │                             hiz_build, surface_cache_update, lumen_gather, lumen_gather_fallback,
│   │                             lumen_denoise, lumen_atrous, volumetric_raymarch, temporal_upscale, temporal_rcas,
│   │                             selection_mask_taau, selection_marquee, selection_ray_pick)
│   ├── ui/                       Floating Dear ImGui v1.93.1 (ImGuiContext w/ OS user-config imgui.ini + sRGB
│   │                             linearization + HiDPI, ImGuiRenderer, ImGuiUI w/ SelectionSet Outliner sync,
│   │                             Edit menu & marquee overlay, imgui_test_hooks)
│   └── app/                      Application lifecycle (Strict Maya/Houdini input, CommandRegistry/CommandHistory,
│                                 depth-layer pick cycling), [Diagnostics] telemetry, GLFW callbacks, cli_options
├── data/                         Tier-1 git-committed synthetic USD/MaterialX suite (data/scenes/, data/materials/)
├── docs/                         Authoritative documentation (roadmap, architecture, building, cli,
│   └── images/                   usd_and_materials, testing, usd_test_datasets) + 2560×1440 ALab screenshots
├── scripts/                      Unified hermetic bootstrap.py, thin shims (setup_usd.sh, download_dependencies.sh),
│                                 and Tier-2 dataset downloader (download_usd_test_assets.sh)
├── tools/alab_tailor/            Optional offline ASWF ALab tailoring toolchain (tailor_alab.py, bc_encode.cpp)
├── .toolchain/                   Gitignored project-local tools (CMake 3.31.8, Ninja 1.12.1, slim Vulkan SDK 1.4.370.0)
├── third_party/                  Gitignored SHA-256 verified C/C++ sources (src/) & $ORIGIN-relocatable native stack (openusd/)
└── tests/                        7 Catch2 v3.16.1 suites (core, usd, command, material, render, lumen_gi, and 5-file
                                  100%-widget human-operation gui suite w/ opt-in GuiCoverageLedger)
```

---

## 2. Module Dependency Graph

```mermaid
flowchart TD
    app["usd_vk_app (Application + cli_options)"]
    ui["usd_vk_ui (Floating ImGui v1.93.1 + Outliner/Inspector)"]
    command["usd_vk_command (ICommand / CommandRegistry / CommandHistory)"]
    render["usd_vk_render (Vulkan 1.3/1.4 + VMA + shaderc + GI)"]
    scene["usd_vk_scene (Scene / SelectionSet / Lights / Cameras)"]
    anim["usd_vk_animation (AnimationPlayer)"]
    material["usd_vk_material (MaterialX v1.39.6 + OpenPBR + stb/tinyexr)"]
    usd["usd_vk_usd (OpenUSD v26.11.1 + stage_internal + volume_data)"]
    camera["usd_vk_camera (Maya Orbit Camera)"]
    core["usd_vk_core (spdlog / GLM / path_utils)"]

    app --> ui
    app --> command
    app --> render
    app --> scene
    app --> anim
    app --> material
    app --> camera
    app --> core
    command --> scene
    command --> anim
    command --> material
    command --> camera
    command --> core
    ui --> render
    ui --> scene
    ui --> core
    render --> material
    render --> scene
    render --> camera
    render --> core
    scene --> usd
    scene --> anim
    scene --> core
    usd --> material
    usd --> core
    material --> core
    camera --> core
    anim --> core
```

### Verified Hydra-Clean Encapsulation Boundaries

1. **Zero `<pxr/...>` leaks in public headers:** `<pxr/usd/usd/stage.h>` is isolated out of public [`src/usd/stage.hpp`](../src/usd/stage.hpp) into [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp) (`USDStageInternal::getRawStage`), with scoped `-Wcpp` suppression around `<pxr/...>` includes. `<pxr/...>` headers compile exclusively inside `src/usd/` and `src/scene/scene.cpp`; `src/scene/scene.hpp`, `src/scene/selection.hpp`, `src/command/`, `src/usd/volume_data.hpp`, `src/render/`, `src/ui/`, and `src/app/` contain **0 `<pxr/...>` includes**. Today `USDStage` opens stages read-only with live payload/variant toggles and multi-item `SelectionSet` viewport/Outliner sync; although `./scripts/setup_usd.sh` already builds `libusd_ts.so` and `libusd_usdValidation.so` into `third_party/openusd/install/26.11.1/lib/`, [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) does not link them yet.
2. **Acyclic `usd` → `scene` layering & pure-C++23 `command` isolation:** [`src/usd/volume_data.hpp`](../src/usd/volume_data.hpp) defines the pure-STL `VolumeFieldInfo` and `SceneVolume` structs inside `usd_vk_usd` (with [`src/scene/volume.hpp`](../src/scene/volume.hpp) acting as a thin forwarding header), eliminating the inverted `usd → scene` include cycle. [`src/command/`](../src/command/CMakeLists.txt) (`usd_vk_command`) depends solely on `usd_vk_core`, `usd_vk_scene`, `usd_vk_animation`, `usd_vk_material`, and `usd_vk_camera` — with **0** `usd_vk_ui`, `usd_vk_render`, `<pxr/...>`, or `<MaterialX*>` dependencies.
3. **Decoupled `render` ↔ `ui` callback boundary:** [`Renderer`](../src/render/renderer.hpp) has **zero** `#include "ui/..."` dependency. Instead, `Application` connects `ImGuiRenderer` to `Renderer` via `OverlayRenderCallback` (`Renderer::setOverlayRenderCallback`) and `SwapchainRecreatedCallback` (`Renderer::setSwapchainRecreatedCallback`).
4. **Zero `<MaterialX*>` leaks & strict `PRIVATE` CMake visibility:** `<MaterialX*>` headers compile exclusively inside `src/material/materialx_compiler.cpp` (`MaterialXCompiler::Impl`). Third-party targets (`MaterialX*`, `stb`, `tinyexr`, `shaderc_shared`, `glfw`, `usd_vk_usd` in `scene`, `usd_vk_material` in `usd` for `<MaterialX*>`-free `opacity_classifier.hpp`) are linked `PRIVATE` where not part of a module's public ABI, and all CPM dependencies expose `SYSTEM` include directories so third-party warnings never leak into engine translation units.
5. **Single-TU third-party implementations & zero hardcoded build paths:** `VMA_IMPLEMENTATION` compiles once in `src/render/vma_impl.cpp`; `STB_IMAGE_*` and `TINYEXR_IMPLEMENTATION` compile once in `src/material/image_io_impl.cpp`. OS executable path lookup lives in [`src/core/path_utils.{hpp,cpp}`](../src/core/path_utils.hpp) and preset-agnostic shader discovery/SPIR-V loading lives in [`src/render/shader_loader.{hpp,cpp}`](../src/render/shader_loader.hpp) (zero hardcoded `build/<preset>` strings in `src/`).

---

## 3. Core, Camera, Application & UI Infrastructure

### 3.1 Core (`src/core/`)
- **`usd_vk::Logger`:** Thread-safe `spdlog v1.17.0` wrapper with C++23 `fmt::format_string<Args...>` templates, idempotent `init()` / `shutdown()`, and null-safe fallbacks.
- **`usd_vk::Color`, `Bounds`, `Transform`, `Timer`, `Assert`, `path_utils`:** Unclamped linear HDR color math, conservative AABB math, single-threaded scene-graph `Transform` hierarchies (matching Pixar/UE scene-graph ownership with zero-allocation `noexcept` moves via `replaceChildInternal()`), `ScopedTimer` routed through `Logger::info`, and cross-platform executable path & environment utilities (`getExecutablePath()`, `getExecutableDirectory()`, `toLowerAscii()`, MSVC-safe `getEnvVar()`).

### 3.2 Strict Maya/Houdini Camera & Selection Model (`src/camera/`, `src/scene/selection.{hpp,cpp}`)
- Spherical orbit `(radius, azimuth, elevation)` around `target` with pole-safe `setFromPose(...)`, Vulkan clip-space projection (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, inverted clip Y), and **exact authored `UsdGeomCamera` `fovY` & roll preservation** (`2 * atan(verticalAperture / (2 * focalLength))`, clamped `[10°, 150°]`) preserved verbatim on camera select and `Home` reset until interactive Maya `Tumble` levels `+Y` up.
- **Strict Maya/Houdini Navigation & Picking Contract:**
  - **Tumble (`Alt+LMB` ONLY):** Gimbal-safe elevation clamp `[-89.5°, +89.5°]`, level `+Y` orbit.
  - **Track (`Alt+MMB` ONLY):** Exact 1:1 screen-space pixel tracking (`2 * radius * tan(fovY / 2) / max(viewportHeight, 1)`).
  - **Dolly (`Alt+RMB` ONLY + Wheel):** Exponential scaling `radius *= exp(-(dx + dy) * 0.004f)`. Mouse wheel zooms without `Alt`; plain `MMB`/`RMB` without `Alt` never move the camera.
  - **Viewport Picking & Marquee (Plain / `Shift` / `Ctrl` + `LMB`, no `Alt`):** Clicks (`<= 4 px` travel) issue Pick Replace / Add / Toggle; drags (`> 4 px`) activate `ViewportDragMode::Marquee` with rubber-band box-select; repeated plain `LMB` clicks within `<= 2 px` at the same camera/scene revision cycle depth layers through glass & overlapping geometry (wrapping cleanly back to front-most on miss).
  - **Framing & Reset:** **`F`** frames the union bounds of the active `SelectionSet` via `Scene::computeSelectionBounds()` (supporting individual `PointInstancer` sub-instances, descendants, volumes, and hierarchy fallbacks, falling back to Frame All if empty); **`A`** always frames all scene geometry; **`Home`** resets to the active authored `UsdGeomCamera` (restoring exact `fovY` and roll).
- **Ordered Multi-Select Container (`src/scene/selection.{hpp,cpp}`):** `SelectionSet` stores deduplicated `SelectionItem{primPath, pointInstanceIndex}` (`-1` = whole prim & descendants, `>= 0` = `PointInstancer` element with `Scene::canonicalPrimPath()` stripping `[idx]/...`), maintains `primary() == &items().back()`, monotonic `revision()`, O(1) transparent-hash `PrimSelectionSummary` maps for 38K-prim Outliner rendering, and precomputed `isAncestorOfPrimary()` sets. `Scene::raycastPickCPU()` provides an AABB broad-phase + Möller–Trumbore narrow-phase CPU raycast fallback honoring `RaycastPickFilter` (`skipTransparentGlass`, `excludeSceneInstances`).

### 3.3 Transactional Command Bus (`src/command/`)
- Pure-C++23 `usd_vk_command` target (`<pxr>`-free, `<MaterialX>`-free, `ui`-free, `render`-free) implementing:
  - **`command_types.hpp`:** `RiskTier` (`ReadOnly`, `ViewportOnly`, `SessionMutate`, `DiskWrite`, `ExternalNetwork`), zero-dependency `CommandValue` (`std::variant` over null, `bool`, `int64_t`, `double`, `std::string`, `std::vector<std::string>`, `std::vector<SelectionItem>`), `CommandArgs`, `CommandParamSchema`, `CommandDescriptor`, and `CommandResult`.
  - **`command.hpp`:** `ICommand` (execute/undo/redo + `canMergeWith`/`mergeWith` coalescing), `CompoundCommand` (atomic multi-step execution with reverse rollback on mid-flight failure), and `CallbackCommand`.
  - **`command_history.{hpp,cpp}`:** Bounded undo/redo stack (`CommandHistory`, `kDefaultMaxDepth = 128`, coalescing + `breakCoalescing()`, preserving stacks across failed/no-op/non-undoable commands).
  - **`command_registry.{hpp,cpp}`:** Canonical ID lookup, schema validation + defaults, factory creation, and `invoke(id, args, history)`.

### 3.4 Application Lifecycle, Resize & Input Isolation (`src/app/`)
- **CLI & Diagnostics (`cli_options.{hpp,cpp}`, `application.cpp`, `main.cpp`):** Strict `std::from_chars` / `std::isfinite` parsing for all CLI options (documented in [`docs/cli.md`](cli.md)), including `--present-mode fifo|mailbox`, headless 24-frame convergence default when `--headless` is paired with `--screenshot`, `--screenshot-ui`, or `--exr-out`, plus `--ui-panels` and `--select-prim` (routed through `selection.set`). Emits structured `[Diagnostics]` summaries covering prototypes, instances, triangles, textures/UDIMs, VMA VRAM, `vmaAllocs`, peak RSS, steady-state frame times, per-pass `GpuProfiler` timings, stability counters (`waitIdle`, `singleTimeSubmits`, `graphicsSubmits`, `fenceTimeouts`, `tlasAllocs`, `tlasInPlace`, `blasRefits`, `blasCleanRebuilds`, `lightUploads`, `deviceLost`), and `validationErrors`. Also supports opt-in periodic `[Heartbeat]` logging (`USD_VK_HEARTBEAT_SEC`), inter-frame GPU duty-cycle sleep (`USD_VK_FRAME_SLEEP_MS`), and clean exit code `2` on `VK_ERROR_DEVICE_LOST`.
- **Command Bus Wiring & Unified Selection:** `Application` owns `CommandRegistry` and `CommandHistory`, registering **`selection.set`** (undoable), **`selection.clear`** (undoable), and **`selection.frame`** (non-undoable union framing). Viewport picks/marquees, Outliner clicks, `Esc` clear, `F` focus, `--select-prim`, and `Ctrl+Z` / `Ctrl+Shift+Z` / `Ctrl+Y` Undo/Redo all flow through the same command bus, normalizing cursor coordinates with `glfwGetWindowSize` for 1× and HiDPI parity.
- **Unified Timeline, Paused No-Op Guard & Resting Motion-Vector Hygiene:** Delegates playback to `usd_vk::AnimationPlayer` and short-circuits `Scene::updateAnimationAtTimeCode()` on unchanged timecodes (`~19 ns` early-out vs. full USD re-evaluation). `Scene::clearTransformMotionHistory(bool suppressDynamicVertexMotion)` (O(1) guarded by `m_hasPendingTransformVelocity`) flushes `prevTransform = transform` across regular, scenegraph-instanced, and `PointInstancer` instances without bumping geometry/transform revisions, pairing with `SceneGpuBridge::stageRestingMotionFlush()` (zero-TLAS `m_instanceBuffer`-only staged flush) so resting frames emit exact zero velocity. Clicking Pause (`Application::setPlaying(false)` / `togglePlayback()`) flushes motion immediately on the Pause click-frame (`clearTransformMotionHistory(true)`) and calls `Renderer::resetTemporalHistory()` whenever animation already stepped earlier on that same frame (`m_timeChangedThisFrame`), eliminating same-frame ghosting. Discontinuous `seekFrame()`, `stepFrames()`, and timeline loop wrap-around likewise flush motion and reset temporal history, while `Scene::setPrimVisible()` calls `clearTransformMotionHistory(false)` prior to bumping `m_transformRevision` so paused visibility toggles never resurrect stale velocities without clobbering active playback dynamic vertex motion.
- **ImGui Input Isolation & Non-Quitting Layered `Esc`:** Viewport drags never start when `imguiBlocksViewportMousePress()` is true, continue smoothly across panels once started, and cancel cleanly on window focus loss or cursor re-entry. `imguiBlocksViewportHotkeys()` checks active ImGui popups/text inputs so **`Esc`** follows a strict non-quitting cascade — 1) dismiss popup/menu/dialog (`ImGuiUI::dismissActiveDialog()`) → 2) cancel active marquee drag without mutating selection → 3) clear non-empty selection (`selection.clear`) — and **never quits**; quitting requires **`Ctrl+Q`**, **`Alt+F4`**, or **`File → Exit`**. **`Q`** activates `ViewportTool::Select`.
- **Real-Time Dynamic Viewport Resize:** Uses `glfwSetFramebufferSizeCallback` and re-entrancy-guarded `glfwSetWindowRefreshCallback` for live border-drag redraws and clean `0×0` minimize/restore without flicker or VMA leaks.
- **Zero-Copy Instanced Prototype Storage (`Scene`):** `MeshData` holds a non-owning `const Mesh* prototype` pointer so instanced meshes read prototype vertex/index/attribute vectors directly without deep-copying geometry per instance.
- **Async-Signal-Safe Shutdown & Reverse Teardown:** Lock-free `std::atomic<bool>` signal handling; reverse dependency teardown (`waitIdle()` → `ImGuiRenderer` → `ImGuiContext` → `Renderer` → `VulkanContext` → GLFW).

### 3.5 Floating Dear ImGui `v1.93.1` & Test Hooks (`src/ui/`)
- **Floating Panels & OS User-Config `imgui.ini` (`ImGuiContext`):** Uses Dear ImGui `v1.93.1` (non-docking release; all panels are floating windows positioned with zero default overlaps at `1920×1080`). Interactive runs persist layout to `$XDG_CONFIG_HOME/usd_vulkan_engine/imgui.ini` (Linux, fallback `$HOME/.config/...`), `%APPDATA%\usd_vulkan_engine\imgui.ini` (Windows), or `~/Library/Application Support/usd_vulkan_engine/imgui.ini` (macOS) — never writing a stray `./imgui.ini` into the repository root. Headless and test runs set `IniFilename = nullptr`. Automatically applies sRGB-to-linear style color conversion on sRGB swapchains and HiDPI scaling via `ImGui_ImplGlfw_GetContentScaleForWindow()`.
- **Bidirectional Viewport ↔ Outliner Sync, `Edit` Menu & Marquee Overlay (`ImGuiUI`):** Stores `SelectionSet m_selection` with one-shot `m_pendingOutlinerReveal` calling `ImGui::SetNextItemOpen(true, ImGuiCond_Always)` on `isAncestorOfPrimary()` rows (reliably expanding previously collapsed branches) and `ImGui::SetScrollHereY(0.5f)` on the primary row. Renders primary orange / secondary cyan row highlights via O(1) `getPrimSummary()`, inline `[#idx]` / `[#idx +N]` `PointInstancer` badges (`formatPrimBadge()`), header selection summary + `Frame (F)` / `Clear` buttons, the active GPU device name (`GPU: <deviceName>`) in both **Stats** and **GPU Profiler & Telemetry**, a concise selection line in **Stats**, the **`Edit`** menu (`Undo`, `Redo`, `Clear Selection`, `Frame Selected`), `View → Selection Outline`, and an sRGB-linearized rubber-band marquee overlay on `ImGui::GetBackgroundDrawList()`. Queues all Outliner/menu actions through deferred structs (`PendingOutlinerActions`) to stay UAF-free and allocation-free per frame.
- **Zero-Overhead Native Widget Hooks (`src/ui/imgui_test_hooks.{hpp,cpp}`):** When `USD_VULKAN_ENGINE_BUILD_TESTS=ON`, `IMGUI_ENABLE_TEST_ENGINE` routes Dear ImGui's native `IMGUI_TEST_ENGINE_ITEM_ADD` / `ITEM_INFO` hooks through `usd_vk::IImGuiWidgetRecorder` for exact widget bounding-box discovery in `usd_vk_gui_tests`, incurring zero per-widget overhead when detached in production runs.

---

## 4. Vulkan `1.3/1.4` Rendering Foundation (`src/render/`)

### 4.1 `usd_vk::VulkanContext` & Feature Negotiation
- Negotiates **Vulkan 1.3 / 1.4** (`vk::enumerateInstanceVersion`) against `Vulkan-Headers`/`Vulkan-Hpp`/`Vulkan-Loader v1.4.370` and LunarG Vulkan SDK `1.4.370.0`.
- Enables `VK_LAYER_KHRONOS_validation`, `VK_EXT_debug_utils`, and `VkDebugUtilsMessengerEXT` with atomic error counting (`getValidationErrorCount()`) when compiled with `USD_VULKAN_ENGINE_VALIDATION=1` and `--no-validation` is not set.
- Discovers a **dedicated async compute queue family** (`eCompute && !eGraphics`) with graphics-queue fallback and queries hardware timestamp period/valid bits.
- **Device & Instance Extensions (Verified against [`src/render/vulkan_context.cpp`](../src/render/vulkan_context.cpp)):**
  - **Core Vulkan 1.2/1.3 features (`PhysicalDeviceFeatures2`):** `bufferDeviceAddress`, descriptor indexing (`shaderSampledImageArrayNonUniformIndexing`, `descriptorBindingPartiallyBound`, `descriptorBindingSampledImageUpdateAfterBind`, `runtimeDescriptorArray`, up to `kMaxBindlessTextures = 8192`), `scalarBlockLayout`, `dynamicRendering`, `synchronization2`, `maintenance4`, `shaderDemoteToHelperInvocation`, `fillModeNonSolid`, `geometryShader` (for fragment `gl_PrimitiveID`), `multiDrawIndirect`, `drawIndirectFirstInstance`, `drawIndirectCount`, `timelineSemaphore`, and enforced `maxColorAttachments >= 6` for the 6-MRT G-Buffer.
  - **Hardware Ray Tracing (opportunistic, graceful `--no-rt` fallback):** Enables **`VK_KHR_deferred_host_operations`**, **`VK_KHR_acceleration_structure`**, and **`VK_KHR_ray_query`** (SPIR-V 1.4 and shader float controls are Vulkan 1.2 core, and the minimum required API version is Vulkan 1.3).
  - **Portability:** Enables **`VK_KHR_portability_subset`** unconditionally whenever exposed by the physical device (satisfying `VUID-VkDeviceCreateInfo-pProperties-04451`), and gates instance-level **`VK_KHR_portability_enumeration`** (`eEnumeratePortabilityKHR`) under `#ifdef __APPLE__` for macOS MoltenVK.

- **Move-Safe Runtime Telemetry, Bounded Waits & Clean `VK_ERROR_DEVICE_LOST` Shutdown:** `VulkanContext` stores atomic counters (`waitIdleCount`, `singleTimeSubmitCount`, `graphicsSubmitCount`, `fenceTimeoutCount`, and `deviceLost`) inside a heap-allocated, move-safe `VulkanContext::RuntimeState`. Hot-path queue submit/present/wait calls use non-throwing Vulkan-Hpp / C-API dispatch; **`waitForFenceBounded()`** and **`waitForTimelineSemaphoreBounded()`** wait in 10 s warning slices up to `USD_VK_FENCE_TIMEOUT_SEC` (default `90 s` Release / `120 s` Validation), latching `VK_ERROR_DEVICE_LOST` on timeout or device loss so `Application` halts GPU work cleanly and exits with status **`2`**. During teardown, **`waitIdleForShutdown()`** drains in-flight work cleanly unless a bounded fence timeout already latched.
- **Swapchain Present-Mode Selection (`usd_vk::PresentModePreference` in `VulkanSwapchain`):** Supports `Auto` (prefers `eMailbox`, falling back to `eFifo`), `Fifo` (VSync-paced `--present-mode fifo`), and `Mailbox` (`--present-mode mailbox`), preserved across swapchain recreation.

### 4.2 Thread-Safe Single-Time Commands, RAII & Composite Capture
- **`VulkanContext::SingleTimeCommandScope` (`acquireSingleTimeCommands()`):** Uses a dedicated transient `m_singleTimeCommandPool`, `m_singleTimeCmdMutex`, and `m_graphicsQueueMutex` (`submitGraphicsQueue(...)`) so background uploads or multi-threaded helpers safely serialize allocate → record → submit → wait → free with RAII cleanup (bounded by `waitForFenceBounded()`).
- **Deterministic RAII & Zero-Leak VMA Lifecycle:** `~Renderer()`, `Renderer::operator=(&&)`, and `~LumenGIPipeline()` perform deterministic resource cleanup without requiring manual `cleanup()` calls; `VulkanContext` and `VulkanDescriptor` destructors/moves are `noexcept` with zero throwing allocations; `TextureManager::evictUnreferenced()` / `resetToDefaults()` recycle freed bindless slots while monotonic **`TextureManager::getMutationRevision()`** tracks every slot write and eviction (including recycled free-slot reuse); `MaterialPipelineCache` uses RAII shader modules and clears `m_gbufferPipelines` on swapchain recreate and scene unload — verified at exact `0` leaked VMA allocations across multi-cycle resizes, `0×0` minimizes, and live variant switches.
- **Vulkan §8.2 Offscreen Composite UI Capture (`Renderer::captureCompositeRGBA8`, `saveCompositeScreenshotPNG`):** Allocates an on-demand VMA `eColorAttachment | eTransferSrc` image matching swapchain format/extent plus a Vulkan §8.2 render-pass-compatible temporary `captureRenderPass` (`finalLayout = eTransferSrcOptimal`, zero pipeline rebuilds), replays tonemap/wireframe + post-tonemap selection highlight (`selection_highlight.frag`) + `m_overlayRenderCallback(cmd)`, swizzles BGRA → RGBA with opaque alpha, writes PNG, and frees transient resources immediately (`0` persistent VRAM, `0` validation errors). Pre-UI `captureLinearHDR()` / `--exr-out` / `--screenshot` remain 100% outline-free.
- **Frame Synchronization:** `MAX_FRAMES_IN_FLIGHT` command buffers and fences, `imagesInFlight` tracking, per-swapchain-image render-finished semaphores (`VUID-00067` safe), and Vulkan 1.2 timeline semaphores (`AsyncComputeSync`).

### 4.3 Build-Time & Runtime Shader Compilation
- Build-time `glslc --target-env=vulkan1.3 -I src/shaders -MD -MF` compiles all **21 GLSL shader entrypoints** (24 files under `src/shaders/`) into `${PROJECT_BINARY_DIR}/shaders/<relpath>.spv`.
- Runtime in-process compilation via `shaderc::Compiler` (`ShaderCompiler`, `MaterialXCompiler`) powers live MaterialX G-Buffer specialization (`--mtlx-live-shaders`) and the live GLSL hot-reload watcher (`--shader-hot-reload`), which retains the previous working pipeline on syntax errors.

---

## 5. Hybrid Hardware-RT Lumen-Style GI & GPU Scalability Pipeline (`src/render/gi/`)

The default rendering path (`usd_vk::RenderMode::LumenGI`) executes a multi-stage GPU-driven hybrid hardware-RT pipeline (`Pass 0a–0b`, `Pass 1–5e`, `Pass 6–6b`):

```mermaid
flowchart LR
    USD["OpenUSD Scene\n(Meshes, Curves, Points,\nVolumes, Geocaches, UsdSkel)"] --> Bridge["SceneGpuBridge & TextureManager\n(8192 Bindless + Sampler Dedup,\nGPU UDIM 1001..1120, Unified VB/IB,\n2-Slot Zero-BAR1 Host Staging Rings)"]
    Bridge --> Skin["Pass 0a: SceneSync\n(Batched Staging Copies, GPU Skinning,\nStaggered Clean BLAS & In-Place TLAS)"]
    Skin --> Cull["Pass 0b: Deterministic 3-Pass Prefix-Sum\nGPU Frustum Culling (GpuFrustumCuller:\nfrustum_cull.comp -> IndirectCount)"]
    Cull --> P1["Pass 1: Deferred 6-MRT G-Buffer\n+ m_gObjectId (R32G32_UINT)\n+ UDIM textureGrad + TAAU Mip Bias\n(gbuffer + Live MtlX)"]
    P1 --> P2["Pass 2: Hi-Z Min/Max\nDepth Pyramid\n(gi/hiz_build.comp)"]
    P1 --> Pick["On-Demand GPU Picking\n(1x1 PickCopy / selection_marquee.comp\n/ selection_ray_pick.comp)"]
    Skin --> P3["Pass 3: Deterministic 4-Phase 256K\nVoxel Surface Cache\n(gi/surface_cache_update.comp)"]
    P1 --> P4["Pass 4: Hybrid Direct + GI Gather\nOpenPBR v1.1.2 + 4-Det / 2-Stratum CDF +\nVNDF-MIS + 8-Bounce Glass (lumen_gather)"]
    P2 --> P4
    P3 --> P4
    P4 --> P5["Pass 5a-5b: FP32 rgba32f Denoiser +\n4-Pass A-Trous w/ Clear-Glass Bypass\n(lumen_denoise + lumen_atrous .comp)"]
    P5 --> P6["Pass 5c: 3D Volumetric Raymarch\n(VolumetricPass:\nvolumetric_raymarch.comp)"]
    P6 --> P7["Pass 5d-5e: Temporal Upscaler + RCAS\n& SelectionMaskTAAU (temporal_upscale,\ntemporal_rcas, selection_mask_taau)"]
    P1 --> P7
    P7 --> P8["Pass 6-6b: ACES / AgX / None Tonemap\n(tonemap.{vert,frag}) -> Selection Outline\n(selection_highlight.frag) -> Swapchain + ImGui"]
```

### Subsystem Summary

1. **Scene GPU Bridge, 8192 Bindless Textures, Zero-BAR1 Staging Rings & Unified Merged VB/IB (`scene_gpu_bridge.{hpp,cpp}`):**
   - Uploads 240-byte `GpuOpenPBRMaterial[]` (flags bits `0..19`, including `kGiMatFlagOpaqueFabric = 1u << 19` packing `OpaqueFabric` matte yarn roughness floors in `subsurfaceColorPad.a`), 496-byte `GpuUdimTableEntry[]` (`1001..1120`, bit 30 UDIM tag, guarded against OOB with `uTile <= 10` in `gi_common.glsl`), 144-byte `GpuLight[]` (all 6 `UsdLux` schemas + `shadowLink` exclusion masks + `DomeLight` world rotation + `SceneLight::visible`), and 160-byte `GpuInstanceData[]` (`prevVertMeta` BDA metadata + `kGpuInstFlagNonOpaqueMaterial` / `kGpuInstFlagBasisCurves` / `kGpuInstFlagEmissive`).
   - **Zero-BAR1 2-Slot Staging Rings & Single-Submission `SceneSync` Pass:** Persistent 2-slot host staging rings (`kStagingRingSize = 2`, `VMA_MEMORY_USAGE_AUTO_PREFER_HOST`, `0 B` of BAR1 VRAM) cover dynamic vertices, instances, `m_subMeshRefBuffer`, lights, and TLAS instances. `needsColdSync()` distinguishes structural cold builds from steady-state animated updates; `syncSceneForFrame()` stages host deltas into the current `frameSlot` (`0` steady-state `vkDeviceWaitIdle` / `0` single-time submits); `recordPendingFrameUpdates()` records batched copies, RT-gated WAR/WAW + `Transfer -> AccelerationStructureBuildKHR` (`eShaderRead`) barriers, GPU skinning, dynamic BLAS refit/staggered clean rebuilds, and in-place TLAS `MODE_BUILD_KHR` inside the Pass 0a `SceneSync` scope; and `commitPendingFrameUpdates()` / `discardPendingFrameUpdates()` provide rollback-safe revision and `m_subMeshRefBuffer` / GPU skinning commitment after queue submission.
   - **Zero-TLAS Resting Motion Flush, `m_lightRevision` Light Diffing & Stationary/Dynamic Signaling:** When animation pauses or stops with no revision bumps (`!fullTransformUpdate && (m_hasDynamicMotion || m_hasTransformMotion)`), `stageRestingMotionFlush()` stages `prevModel = model` and `prevVertMeta.xy = 0` directly into `m_instanceBuffer` with zero light/TLAS/volume/cull rebuilds. Dedicated `Scene::m_lightRevision` (`getLightRevision()`) skips `buildAndUploadLights()` whenever lights did not change (paired with `TextureManager::getMutationRevision()` so free-slot recycled light textures still refresh descriptors), and `buildAndUploadLights()` diffs uploaded `GpuLight[]` against `m_lastUploadedLights` via `std::memcmp` to set `SceneSyncFlags::lightsChanged` (on non-`geomDirty` syncs). `Renderer::render()` calls `LumenGIPipeline::notifySceneDynamic(syncFlags.lightsChanged)` (`24`-frame cooldown), while `LumenGIPipeline::recordPreSwapchainPasses()` independently diffs unjittered `unjitteredViewProj` and GI parameters (immune to Halton jitter) to drive **`kFrameFlagSceneDynamic`** (`1u << 5`) and single-frame **`kFrameFlagLightsChanged`** (`1u << 6`) in `GpuFrameUniforms::flags.z`.
   - Maintains dense `m_gpuToSceneInstanceIdx` and `m_sceneToGpuInstanceIdx` reverse lookup tables in lockstep with `buildAndUploadInstancesAndTLAS()` plus monotonic `m_instanceMappingRevision`, exposing `mapGpuInstanceToSceneIndex()`, `mapSceneIndexToGpuInstance()`, and `buildSelectionMaskWords()` (packing 2 bits per `gpuInstId`: `0 = none`, `1 = secondary`, `2 = primary`).
   - Merges all static prototypes into ONE unified vertex/index buffer shared directly by rasterization and BLAS/RT BDA lookups (~50% static geometry VRAM savings); marks `BasisCurves` BLAS geometries non-opaque (`bi.opaque = !subNonOpaque && !isBasisCurvesProto`) for the `< 1.5 cm` zero-texture curve contact-acne skip; tracks separate `geometryRevision`, `dynamicVertexRevision` (constant-topology geocache/fur streaming with rollback-safe `Scene::getDirtyDynamicPrototypeIdsSince(uint64_t)`, `m_prevDynamicPosBuffer` BDA & `UPDATE_KHR` BLAS refit), `transformRevision`, and `lightRevision` counters.
   - **`geomDirty`-Gated Adaptive Core-Bounds Surface Cache `cellSize` (`scene_gpu_bridge.cpp`):** `updateSceneBoundsMetrics()` runs strictly on `geomDirty` (scene load / full geometry rebuild) with deduplicated `INFO` logging so animated prims touching outer bounds never drift the voxel grid mid-playback. Excludes giant sky/backdrop shells to compute `coreSpan`, then selects:
     - `coreSpan < 0.5 m`: `max(coreSpan / 64.0, 1e-4)`
     - `0.5 m <= coreSpan <= 36.0 m`: `clamp(coreSpan / 220.0, 0.05, 0.075)` (e.g., `0.05 m` on ALab's `9.29 m` room core)
     - `coreSpan > 36.0 m`: `coreSpan / 440.0`
2. **GPU Compute Skinning, Staggered Clean Dynamic BLAS & In-Place `shadowLink` TLAS (`gpu_skinning`, `accel_structure`):**
   - Ring-buffered joint matrices + 2-slot BLAS/TLAS scratch rings (`--gpu-skinning`) execute inside Pass 0a `SceneSync` alongside dynamic geocache updates. `SceneGpuBridge::recordPendingFrameUpdates()` schedules starvation-free most-overdue periodic clean dynamic BLAS rebuilds (`<= 2/frame`), while `AccelStructureManager` executes zero-allocation in-place TLAS **`MODE_BUILD_KHR`** rebuilds using staged host instance buffers (`0` steady-state TLAS VMA reallocations) and periodic clean dynamic BLAS `MODE_BUILD_KHR` rebuilds (`refitPrototypeBLAS()`, default interval `250`, preserving `ALLOW_UPDATE_BIT_KHR` for subsequent refits), hardens partial-failure cleanup in `buildAllBLAS`/`buildTLAS`, and maps up to 8 `UsdLux` `shadowLink:excludes` equivalence classes into hardware 8-bit TLAS instance cull masks.
3. **Deterministic 3-Pass Prefix-Sum GPU Frustum Culling (`gpu_culling.{hpp,cpp}`, `gi/frustum_cull.comp`):**
   - Extracts Vulkan `[0,1]` Gribb-Hartmann frustum planes and maintains ring-buffered lazy per-slot instance staging (`stageInstances()` / `invalidateSlotUpload()`, `0` steady-state `waitIdle` / single-time submits across both inline graphics and dedicated `--async-compute` execution). Executes deterministic, order-preserving stream compaction across per-frame-in-flight `m_scratchBuffers` (`GpuCullScratchEntry`, `newCap + maxGroups` entries) via three compute dispatches (`passMode = 0`: frustum AABB test + per-workgroup visible totals; `passMode = 1`: single-workgroup exclusive prefix sum over workgroup counts + `drawCount` write; `passMode = 2`: strictly ascending instance-order scatter into `VkDrawIndexedIndirectCommand` for `vkCmdDrawIndexedIndirectCount`), eliminating atomic draw-order races and coplanar Native `1.0×` z-fighting across multi-workgroup scenes (respecting `SceneInstance::visible`).
4. **Deferred 6-MRT G-Buffer & Hi-Z (`gbuffer.{vert,frag}`, `materialx_compiler.cpp`, `gi/hiz_build.comp`):**
   - Captures world position/depth, normals/roughness (with `dFdx(N)`/`dFdy(N)` evaluated in uniform control flow prior to `discard` for Kaplanyan/Toksvig geometric specular AA, plus `kGiMatFlagOpaqueFabric` matte yarn roughness clamping `max(roughness, clamp(subsurfaceColorPad.a, 0.45, 1.0))` on dielectrics), albedo/metalness (negative-alpha `-effTrans` glass/backlit encoding with rough-matte texel guard on opacity-derived glass), emissive/materialID (`CURVE_MATID_BIT`), jitter-free screen-space motion vectors (with `prevDynamicPos` BDA for animated geocaches/curves), and the 6th MRT **`m_gObjectId`** (`eR32G32Uint`, `location = 5`, depth shifted to attachment `6`: `.r = gpuInstId + 1u` where `0u = sky`, `.g = subMeshTriBase + uint(gl_PrimitiveID)` written after alpha-cutout `discard`, synchronized across `gbuffer.{vert,frag}`, `UsdVkGBufferShaderGenerator`, `MaterialPipelineCache`, and `LumenGIPipeline` including hot-reload).
   - Handles `BasisCurves` camera-facing ribbon billboarding (exact local centerline recovery + render-scale-aware footprint floor scaling from `0.28 / 1.35` at Native `1.0×` to `0.34 / 1.60` at `0.67×` TAAU in `gbuffer.vert`) and Kajiya-Kay cylindrical normals, plus `log2(renderScale)` TAAU mip-LOD bias on meshes with neutral `1.0` gradient scale on curves (`gbuffer.frag`) and uniform-control-flow UDIM `textureGrad`.
5. **Deterministic 4-Phase 256K 6-Face Voxel Surface Cache (`gi/surface_cache_update.comp`):**
   - **Pass 3a Deterministic `stride = 2` Seeding:** Scans visible G-Buffer pixels in a deterministic 4-phase `stride = 2` pattern (`uvec2(frameIdx & 1u, (frameIdx >> 1u) & 1u)`, covering 100% of visible pixels every 4 frames, with `512`-frame TTL and `0xFFFFFFFEu` tombstone eviction preserving linear-probe chains). Splits seeding into barriered warp-order-independent stages: Mode `0` lock-free key claim (`0xFFFFFFFFu` in-flight guard; `4` claim passes during initial `m_surfaceCacheAge < 4` to settle up to 4-way bucket collisions deterministically), Mode `2` `atomicMin` voxel-center rank election (`computeDeterministicCellRank` in `keyAndMeta.w`, upper byte `[0..254]` strictly disjoint from `0xFFFFFFFFu` and `packUnorm4x8(..., 1.0)`), Mode `3` unique-winner canonical payload write, and Mode `4` barriered `1/4` sub-grid off-screen 1-bounce discovery rays (enabled once `m_surfaceCacheAge >= 4`).
   - **Pass 3b Voxel-Keyed Multi-Bounce Update:** Seeds all direct QMC CDF (`evalDirectDiffuseIrradianceKeyed`) and 4-ray Cranley-Patterson `R2` QMC `2×2` stratified bounce streams from the deterministic world-space voxel `key` (never hash-table slot). Converges via unbiased `1/N` over frames `1..24` into a smooth stationary quadratic lock (`effN` up to `2048` when `!sceneDynamic`), drops sample count to `<= 5` on `FRAME_FLAG_LIGHTS_CHANGED`, and gates fast-vs-slow EMA shift resets (`packHalf2x16(fastLum, streak)` in `emissivePad.a`) strictly on `FRAME_FLAG_SCENE_DYNAMIC`.
6. **Hybrid Direct + GI Gather (`gi/gi_rt_helpers.glsl`, `gi/lumen_gather.comp`, `gi/lumen_gather_fallback.comp`):**
   - **Multi-Light Direct Sampling (`gi_rt_helpers.glsl`):** Evaluates all lights exactly for `<= 6` lights (`4` stratified samples per `RectLight`). For multi-light RT scenes (`6 < lightCount <= 128`), packs up to **4 unique deterministic top-K slots** (`DistantLight`s + top specular + top diffuse ranked via `estimateLocalLightSpecWeight` / `estimateLocalLightWeight`), plus **2-stratum antithetic QMC systematic CDF sampling** over all remaining local lights (`> 128`-light fallback uses a 32-candidate multi-lobe RIS reservoir), plus **Slot 6 unbiased Veach balance-heuristic VNDF-MIS** (`intersectLocalLightForMIS`, `localLightAreaPdfOmega`, `evalSpecCoatVndfPdf`) across all 4 deterministic local lights on glossy/coated surfaces (`effSpecRough < 0.35 || (coatWeight > 0.15 && coatRough < 0.30)`).
   - **Selective Matte Direct Demodulation (`computeDirectDemodFactor` in `gi_common.glsl`):** Smoothly demodulates matte dielectric direct lighting (`(1 - metalness) * smoothstep(0.35, 0.65, roughness)`, returning `vec3(1.0)` on metals, glossy surfaces, curves, and glass) before temporal/spatial denoising and re-modulates in `lumen_atrous.comp` so fine printed text stays sharp without specular halos.
   - **Hybrid RT, Converged Cache Reuse, Curve Skip & Refractive Glass Exit Shading:** Combines all 8 OpenPBR `v1.1.2` lobes (`openpbr_bsdf.glsl`, with `hitT`-wired Beer-Lambert transmission and `safeNormalize` guards), current-frame Hi-Z SSGI, `VK_KHR_ray_query` 4-spp QMC diffuse gather, converged Surface Cache reuse (`minSamples = 6u`) on mid/far diffuse/rough secondary hits (`hitT > max(cellSize * 3.0, 0.18)`), 2 stratified QMC GGX reflection rays on pure metals, `< 1.5 cm` zero-texture `BasisCurves` candidate acne skip in `traceShadowTransmittance`/`traceClosestHit` (`gi_rt_helpers.glsl`), warm backlit translucent skylights (`kOpenPBRFlagBacklitTranslucent`), and 8-bounce Snell refractive glass using a single post-loop deterministic top-4 + Surface Cache exit shading pass (`shadeHardwareHit(exitHit, curDir, false, true, rng)`) to eliminate unfiltered 1-spp RIS boiling behind clear glass. Non-RT fallback (`lumen_gather_fallback.comp`) pairs deterministic QMC per-light direct evaluation, selective matte demodulation, 4-ray `2×2` QMC SSGI, and damped (`0.85×`) SSR feedback.
   - **Soft-Knee Firefly Suppression (`lumen_gather.comp`):** Applies logarithmic soft-knee clamping at **`directLight > 60.0`** (when `lightCount > 4`), **`indirectDiff rayRad > 18.0`**, roughness-scaled glossy reflections **`36.0..18.0`** (`passRough >= 0.18 && transWeight <= 0.15`), and **`indirectSpec > 28.0` (opaque) / `> 120.0` (clear glass where `transWeight > 0.15 && specRough < 0.12`)**.
7. **FP32 Jitter-Compensated Spatiotemporal Denoiser & 4-Pass À-Trous (`gi/lumen_denoise.comp`, `gi/lumen_atrous.comp`):**
   - **FP32 Accumulation Targets:** `m_accumDirect[2]`, `m_accumDiff[2]`, and `m_accumSpec[2]` use **`rgba32f` (`VK_FORMAT_R32G32B32A32_SFLOAT`)** (matching `m_historyGeo[2]`), eliminating FP16 quantization floors during deep convergence while bit-exact packing integer `histLen [1..512]` and signed 5×5 shift streak `[-15..+15]` in `.a` (`1/32` steps via `packHistMeta`/`unpackHistMeta`).
   - **Zero-Diffusion Static Fetch, Stationary Lock & 3D-RGB 5×5 Shift Detector (`lumen_denoise.comp`):** Exact-pixel `texelFetch` when `motionPx < 0.08` (falling back to jitter-compensated 2×2 bilateral + 4-tap cross + 1.5 cm gated curve-to-mesh fallback on silhouettes). Runs responsive `1/N` accumulation over frames `1..24` (or while `FRAME_FLAG_SCENE_DYNAMIC` is set), transitioning to smooth quadratic progressive lock (`effN` up to `4096 / sliderScale`) when provably stationary (`!sceneDynamic && exactStaticMatch`), with immediate history-length clamping (`3 / 5 / 4`) on `FRAME_FLAG_LIGHTS_CHANGED`. When `FRAME_FLAG_SCENE_DYNAMIC` is active, `evalVectorShiftDetector()` evaluates 5×5 spatial-mean 3D RGB vector deltas and paired variance (`tRgb`) with persistent signed streaks to track dimming, moving lights, and isoluminant chroma swaps without false-firing on zero-inflated multi-light RIS.
   - **Neighbor-Only Firefly Guard & Variance Clamping (`lumen_denoise.comp`):** `suppressIsolatedFirefly()` computes neighbor-only statistics (excluding the center pixel so Samuelson's inequality cannot mask 1-px spikes), with a temporal soft-knee fallback when `nbCount < 4` and a stationary converged cap (`histLen >= 24 && !shift`). Exact static non-shifting pixels preserve converged FP32 history unclamped; moving, disoccluded, or shifting pixels clamp history at `m1 ± sigmaEff * gamma` (`dirGamma` `5.0..6.0` / `2.2..3.5` on shift, `diffGamma` `5.5` / `2.5..3.5`, `specGamma` `5.5..7.0` / `2.5..3.8`).
   - **4-Pass À-Trous (`lumen_atrous.comp`, `stepSizes = {1, 2, 4, 8}`):** Uses symmetric geometric-mean luminance edge-stopping (`sqrt(max(cLum, 1e-4) * max(sLum, 1e-4))`) on direct & specular (preventing 16×16 firefly blooming without dimming glints), chroma-aware `max(abs(cLumD - sLumD), length(centerDiff - sDiff) * 1.15)` diffuse edge-stopping, curve-restricted direct filtering (`stepSize <= 2`), full bypass on smooth clear glass (`cRough < 0.12 && cTransWeight > 0.15`) and opaque mirror chrome (`cRough < 0.05`), plus final-pass selective matte direct re-modulation (`computeDirectDemodFactor`) and unblurred emissive compositing into `R16G16B16A16_SFLOAT`.
8. **Volumetrics, Temporal Upscaling (TAAU), Async Compute, MT Recording & GPU Profiling:**
   - `VolumetricPass` (`volumetric_raymarch.comp`, Pass 5c): 32-step Beer-Lambert extinction + 6-step self-shadowing + Henyey-Greenstein scattering on `R16_SFLOAT` 3D voxel textures using frame-invariant spatial IGN (`interleavedGradientNoise(vec2(pix), 0u)`) so post-denoiser raymarching breaks slicing bands with `0.0` temporal boiling across Native `1.0×` and TAAU modes.
   - `TemporalUpscaler` (`temporal_upscaler.{hpp,cpp}`, `temporal_{upscale,rcas}.comp`, Pass 5d): 16-phase Halton `(2,3)` jitter, fixed `baseRenderPx` 3×3 YCoCg neighborhood (eliminating Halton box teleportation) + static 4-tap cardinal `±2` bracket probe for sub-pixel curves & thin micro-geometry, zero-drift `texelFetch` on static pixels (`motionPx < 0.08`) vs. 5-tap Catmull-Rom / monotone bilinear curve blend when moving, bit-exact RGBA16F `.a` `(conf [1..63], signed streak [-15..+15])` packing (`1/32` steps), aligned `1/(N+1)` settle over frames `1..24` → stationary quadratic lock (`effN` up to `8192`) when `!sceneDynamic`, 3-axis `(Y, Co, Cg)` dynamic streak clamping when `sceneDynamic`, instant `lightsChanged` confidence clamp (`min(histConf, 1.0)`), `DebugView::MotionVectors` temporal & RCAS bypass (plus automatic `resetHistory()` on `DebugView` changes), impulse-clamped FidelityFX RCAS, and `DLSS`/`FSR`/`XeSS` backend hooks.
   - `ThreadedCommandRecorder` (`--mt-recording`), `AsyncComputeSync` (`--async-compute`), and Vulkan hardware timestamp `GpuProfiler` (**11 baseline passes**: `SceneSync` [Pass 0a, replacing `Skinning` and also profiled in Wireframe mode], `Culling`, `GBuffer`, `HiZ`, `SurfaceCache`, `LumenGather`, `Denoise`, `Volumetrics`, `Upscale`, `Tonemap`, `ImGui` + **5 on-demand selection/picking scopes**: `SelectionMaskTAAU`, `SelectionHighlight`, `PickCopy`, `MarqueePick`, `RayPick`).
   - `tonemap.{vert,frag}` (Pass 6): ACES / AgX / None tonemapping and 9 debug views into the `B8G8R8A8_SRGB` swapchain prior to post-tonemap selection outline and ImGui overlay.
9. **Async 3D Picking, Bitset Marquee, Pass 5e `SelectionMaskTAAU` & Post-Tonemap / Wireframe Selection Highlighting:**
   - **Async Point Pick (`PickCopy`):** Issues an 8-byte 1×1 `vkCmdCopyImageToBuffer` from `m_gObjectId` into per-slot mapped VMA readback buffers (`0` `waitIdle`, `0.00 ms` idle), resolving `gpuInstId` via `m_gpuToSceneInstanceIdx` when the frame fence completes.
   - **Lock-Free Bitset Marquee (`gi/selection_marquee.comp`, `MarqueePick`):** Scans the projected render-res rectangle into a per-instance bitset SSBO (`ceil(instanceCount / 32)` `uint32` words with a pre-read guard before `atomicOr`, zero overflow even on 38K-prim scenes), read back via `std::countr_zero` (`<bit>`), with CPU projection fallback in Wireframe mode.
   - **RT / CPU Depth-Layer & Wireframe Ray Pick (`gi/selection_ray_pick.comp`, `RayPick`):** Single-invocation `1×1×1` `rayQueryEXT` pass (`gl_RayFlagsNoOpaqueEXT`) supporting `skipTransparentGlass`, alpha-cutout evaluation, and up to 16 excluded `gpuInstId`s for repeated-click depth cycling; falls back seamlessly to `Scene::raycastPickCPU()` when RT/TLAS is unavailable or in Wireframe mode.
   - **Pass 5e `SelectionMaskTAAU` (`gi/selection_mask_taau.comp`):** Runs ONLY when `TemporalUpscaler` is active AND a selection outline is enabled and non-empty (**`0.00 ms` idle or Native `1.0×`**). Writes ping-pong display-resolution **`rgba16f` (`VK_FORMAT_R16G16B16A16_SFLOAT`)** coverage targets (`m_selectionMaskResolved[2]`, `.rg = primary/secondary coverage`, `.b = accumulated frame count [1..16]`) using jitter-compensated manual `2×2` bilinear coverage from integer `m_gObjectId` and dilated closest-depth `3×3` motion vectors. Converges via exact `1/N` over all 16 unique Halton `(2,3)` phases → bit-exact static lock (`alpha = 0.0` once `prevCount >= 16`, eliminating `±1 px` outline crawl at `0.67×`/`0.50×`), while `3×3` `gObjectId` unanimity checks + `FLAG_SCENE_DYNAMIC` immediately unlock deforming/vacated selections behind static foreground occluders and `FLAG_RESET_HISTORY` delivers 0-frame selection switches.
   - **Post-Tonemap Selection Outline (`selection_highlight.frag`, Pass 6b `SelectionHighlight`) & Wireframe Highlight (`basic.{vert,frag}`):** Reuses `tonemap.vert` inside the swapchain pass immediately after `recordTonemapPass()` and before `m_overlayRenderCallback(cmd)` (both on-screen and in `captureCompositeRGBA8()`; skipped at `0.00 ms` when selection is empty or disabled; zero contamination of `captureLinearHDR()` / `--exr-out` / `--screenshot`). When `SelectionMaskTAAU` is active (`push.flags & 2u`), samples `resolvedSelectionMask` with smooth 21-tap circular coverage bands (`smoothstep(0.14, 0.42, cov)`) preserving 1-px thin rods and saturated outer silhouette cores; in Native `1.0×`, reads `m_gObjectId` + the 2-bit-per-instance SSBO (`1 = secondary cyan #38BDF8`, `2 = primary orange #FF7A1A`, linearized for sRGB swapchain) with Halton jitter compensation `clamp(inUV - push.jitterUV, 0, 1)`. Both paths render a 2–2.5 px outer silhouette (primary wins over secondary) + ~10% translucent fill + 1-px viewport-edge rim. Wireframe mode highlights selected meshes via 80-byte `DrawPushConstants` (`mat4 model` + `vec4 highlightColor`).

---

## 6. `[TO-DO]` Planned RT/PT, Stylized NPR & 3D Authoring Agent Architecture Evolution

> [!NOTE]
> **Status Separation:** Sections 1–5 above document what runs today — including **Phase 0 Selection ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), `f611b59`)**, the core **`src/command/`** transactional bus (Rail 2 core), the shared 6th G-Buffer ID MRT **`m_gObjectId`** (Rail 3 ID half), Phase 0 fixes [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#4`](https://github.com/predator17/usd_vulkan_engine/issues/4), [`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5), [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33), [`#34`](https://github.com/predator17/usd_vulkan_engine/issues/34), and [`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) (`7be6e85`, PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32), CLOSED), and Phase 0 animated ALab GPU stability ([`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), `6e657ce`, PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41), CLOSED). Items tagged **`[TO-DO]`** below are planned architecture tracked across GitHub Issues [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6), [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), and [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37). See [`docs/roadmap.md`](roadmap.md) for the complete 20-issue Phase 0–5 dependency DAG, target module graph, and open design questions.

### 6.1 Three Shared Architectural Rails (Status & `[TO-DO]` Work)

To evolve cleanly from a read-only viewer into a 3-gear RT/PT & Stylized NPR renderer and USD-Native 3D Authoring Agent without weakening any boundary in Section 2, all planned milestones build on three shared rails:

1. **Rail 1 `[TO-DO]` — Non-Destructive USD Edit-Layer Manager, `UsdNotice` Sync & Validation Gate (Phase 2 [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), shared by [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)):** Extend `USDStage` (behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp)) with session/override `SdfLayer` edit targets, `UsdNotice::ObjectsChanged` incremental single-prim patching in `Scene` (adding `m_materialRevision` and `m_volumeRevision` alongside existing `m_geometryRevision`, `m_dynamicVertexRevision`, `m_transformRevision`, and `#2`'s `m_lightRevision` shipped in `6e657ce`), and linking already-installed `libusd_usdValidation.so`, `libusd_ts.so`, and `libusd_usdRender.so` into [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) for in-process `usdchecker --strict` validation, scalar `TsSpline` curves (`double`/`float`/`half`; vector TRS and `TfToken visibility` author via `timeSamples`), and `UsdRenderSettings` persistence.
2. **Rail 2 (Core Implemented in `#9`; Expansion `[TO-DO]`) — Unified Transactional Command Bus (`src/command/`, [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)):** `ICommand`, `CompoundCommand`, `CallbackCommand`, `CommandRegistry` (typed schema + `RiskTier`), and `CommandHistory` (Undo/Redo + coalescing) are **implemented** in [`src/command/`](../src/command/CMakeLists.txt) and wired for `selection.set`, `selection.clear`, and `selection.frame`. Adding `render.*`/`style.*` commands, JSON Schema export, USD authoring, gizmo, AI tool, and MCP commands remains **`[TO-DO]`**.
3. **Rail 3 (`m_gObjectId` Implemented in `#9`; `RenderBackbone` & Vision Snapshot `[TO-DO]`) — Unified `RenderBackbone`, 6-MRT G-Buffer (`activeDepthView`/`m_gClipDepth`) & Async Vision Readback ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)):** The 6th G-Buffer attachment `m_gObjectId` (`eR32G32Uint`) and dense `m_gpuToSceneInstanceIdx` mapping in [`src/render/gi/scene_gpu_bridge.hpp`](../src/render/gi/scene_gpu_bridge.hpp) are **implemented** and power `#9` picking/highlighting. Phase 1 (`#36`) extracts `RenderBackbone` + `IRenderIntegrator`, adds `eStorage` to all 6 G-Buffer color MRTs plus storage-writable `R32_SFLOAT` `m_gClipDepth` (`activeDepthView`), and reuses `#33`'s FP32 `m_accumDirect/Diff/Spec` targets, while `#10` adds unified AOVs, Split-Compare, and non-blocking `Renderer::requestAsyncVisionSnapshot(ConvergenceCriteria)` for `#15`.

### 6.2 Hydra-Clean Module Extensions (Implemented & `[TO-DO]`)

Pure-C++23 modules and render subsystems inside `namespace usd_vk` extend Section 2's dependency graph while preserving **0 `<pxr/...>`** and **0 `<MaterialX*>`** header leaks, **0 `render` → `ui`** dependencies, and strict main-thread ownership of Vulkan/USD:

| Module | Status | CMake Target | Dependencies | Responsibility & Issues |
| :--- | :---: | :--- | :--- | :--- |
| `src/command/` | **Implemented** *(core)* | `usd_vk_command` | `scene`, `animation`, `material`, `camera`, `core` *(no `ui` / `render`)* | Typed `ICommand`, `CompoundCommand`, `CallbackCommand`, `CommandRegistry`, `CommandHistory` ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) live; render/style/authoring extensions `[TO-DO]` in [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)). |
| `src/render/stylized/` | `[TO-DO]` | `usd_vk_render` *(submodule)* | `core` *(within `usd_vk_render`; zero `ui` / `<pxr>` / `<MaterialX*>`)* | Dial 2 Stage 3 automatic PBR-to-Stylized transfer, 5-cue contours, anisotropic Kuwahara, 3D-coherent TAM/halftones & 4 presets ([`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)). |
| `src/agent/` | `[TO-DO]` | `usd_vk_agent` | `command`, `core` | BYOK `ILLMProvider` adapters, OS keychain `SecretString` + logger redaction, async `std::jthread` HTTP/SSE worker, vision loop, guardrails, optional MCP ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)). |
| `src/creation/` | `[TO-DO]` | `usd_vk_creation` | `command`, `scene`, `material`, `core` | Procedural USD primitives/kits, MaterialX templates, procedural anim, `UsdGeomPoints`/OpenVDB VFX, BYOK/local Text/Image-to-3D connectors, `AssetNormalizer` ([`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)). |

### 6.3 `[TO-DO]` Planned GPU Rendering, Scene Sync & Export Upgrades

- **Phase 0 GPU Stability & Zero-Stall Transform Sync (`#2` [`6e657ce`, PR `#41`, CLOSED], `#3`–`#5` & `#33`–`#35` [`7be6e85`, PR `#32`, CLOSED] Implemented; `[TO-DO]` [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11)):** With PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32) (`7be6e85`) and PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41) (`6e657ce`, `#2`) shipped (in-place TLAS `MODE_BUILD_KHR`, zero-BAR1 persistent mapped staging rings, single-submission animated `SceneSync`, `Scene::m_lightRevision`, staggered clean BLAS rebuilds, graceful `VK_ERROR_DEVICE_LOST`), `#11`'s `xfDirty` path can update transforms directly without `context.waitIdle()`.
- **`RenderBackbone` & 3-Gear Real-Time RT/PT Engine (`[TO-DO]` Phase 1 [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), Phase 4 [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)):** Refactor monolithic `LumenGIPipeline` into `RenderBackbone` + `IRenderIntegrator` (`LumenGIIntegrator`, `RayTracerIntegrator`, `PathTracerIntegrator`) with mode-scoped VRAM aliasing, Static BLAS Compaction (40–60% VRAM savings), unbiased OpenPBR BSDF/`MediumStack[4]` + Chiang hair BCSDF, `activeDepthView`/`m_gClipDepth`, Ray Cones, 2D HDRI CDF + Emissive Alias Table, GPU UV-bake MaterialX fallback, unbiased FP32 progressive PT (sample-0 lock + laptop thermal idle-sleep), dual-entrypoint `path_tracer.comp` + Ada HW SER `path_tracer.rgen` (gated on `m_hasHardwareSER`), and `IPathDenoiser` + MIT SVGF (`#36`). Phase 4 (`#37`, non-blocking leaf) adds LightBVH, ReSTIR DI/PT Enhanced (`<= 64 B` reservoirs), Opacity Micromaps, Compute Wavefront Ray Compaction, opt-in dynamic AI denoisers (DLSS 4/4.5 RR + Tier-B ratio split, OIDN 3.0 Pruned Vulkan, NRD — CMake `OFF` by default, `0` EULA in `release.yml`), and optional build-time `slangc`.
- **Rich AOVs, Multi-Pass EXR & Async Vision Readback (`[TO-DO]` Phase 1 [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), Phase 3 [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Built on `RenderBackbone` + `m_gObjectId` (`m_gpuToSceneInstanceIdx`) for ObjectID/Cryptomatte AOVs, on-demand `DirectDiffuse`/`DirectSpecular` split, AO/Shadow AOVs, `tonemap.frag` split-wipe (`PathTracer` Snapshot Reference & Physical-vs-Stylized), `ExrWriter` (`tinyexr v1.0.13` `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`; `DWAA`/`DWAB` via optional `ASWF/OpenEXR v3.x`), and non-blocking `Renderer::requestAsyncVisionSnapshot(ConvergenceCriteria)`.
- **Dial 2 Stylized / NPR Stage 3 Pipeline (`[TO-DO]` Phase 4 [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18)):** Enforces the immutable 4-stage contract (**Stage 1** Physical RT/PT → **Stage 2** Physical Denoise/Upscale → **Stage 3** Display-Res Stylized via `src/render/stylized/` + `activeDepthView` + `#35`-style `RG8` contour mask → **Stage 4** `tonemap.frag` → Selection Outline → Gizmos → ImGui) uniformly across all 3 Dial 1 gears (`LumenGI`, `RayTracer`, `PathTracer`), delivering 3-layer automatic PBR-to-Stylized transfer, `usd_vk:style:*` overrides, and 4 cinematic presets (*Arcane*, *Spider-Verse* 12 FPS + `kGpuInstFlagSteppedSnap`, *Codehunters*, *Fallen Art*).
- **Sparse NanoVDB Rendering & Decoupled `m_volumeRevision` (`[TO-DO]` Phase 5 [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Refactor per-volume `VolumetricPass` into shared `VolumetricRenderer` (`PNanoVDB.h` sparse HDDA raymarching, Planckian blackbody emission, volumetric shadows across all 3 gears via `RenderBackbone` + Set-0 `VolumeGridBDA`), decouple `Scene::m_volumeRevision` from `m_geometryRevision` in [`src/render/gi/scene_gpu_bridge.hpp`](../src/render/gi/scene_gpu_bridge.hpp) (zero BLAS rebuilds), and add async LRU `VdbSequenceCache`.
- **Two-Phase Sub-Object Mesh Editing (`[TO-DO]` Phase 5 [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)):** 5A (Item 4A) performs topology-preserving Vertex/Edge/Face picking (reusing `m_gObjectId.g` prototype-global triangle IDs) + TRS + soft selection via existing `Mesh::getOriginalPointIndices()` and `m_dynamicVertexRevision` BLAS refit; 5B (Item 4B, optional) adds an on-demand half-edge `EditablePolyMesh` for Extrude/Bevel/Delete/Weld with single-prototype GPU rebuild.

---

## 7. Further Documentation

- [`docs/roadmap.md`](roadmap.md) — 3-Gear RT/PT, Stylized NPR & USD-Native 3D Authoring Agent blueprint, 3 shared rails, Phase 0–5 DAG, RFC tracker (`#2`–`#6`, `#9`–`#18`, `#33`–`#37`), and open design questions.
- [`docs/cli.md`](cli.md) — Complete CLI flag reference, Strict Maya/Houdini controls, and floating ImGui panels.
- [`docs/building.md`](building.md) — Relocatable `third_party/openusd/`, all 9 `CMakePresets.json` presets, compiler warnings, and CI.
- [`docs/usd_and_materials.md`](usd_and_materials.md) — OpenUSD extraction, MaterialX ShaderGen, 8-lobe OpenPBR BSDF, and `TextureManager`.
- [`docs/testing.md`](testing.md) — 7 CTest suites (including `usd_vk_command_tests` and 5-file 100%-widget human-operation `usd_vk_gui_tests`), radiometric verification, and composite capture.
- [`docs/usd_test_datasets.md`](usd_test_datasets.md) — Tier-1 and Tier-2 dataset catalog and ASWF ALab tailoring guide.
