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
│   │                             zero-copy prototype MeshData, SelectionSet/SelectionItem/PrimSelectionSummary,
│   │                             canonical PointInstancer pathing, computeSelectionBounds, raycastPickCPU),
│   │                             SceneInstance (shadowExcludeGroupMask), SceneLight (6 UsdLux + shadowLink),
│   │                             SceneCamera, SceneVolume forwarding header, SkelInfo, GpuSkinnedMeshData,
│   │                             SceneHierarchyNode, SceneVariantSetInfo, SkeletonInspectorData
│   ├── animation/                Unified timecode-aware usd_vk::AnimationPlayer (NaN/Inf-guarded)
│   ├── command/                  Pure-C++23 transactional command bus (usd_vk_command: RiskTier, CommandValue,
│   │                             CommandArgs, CommandParamSchema, CommandDescriptor, CommandResult, ICommand,
│   │                             CompoundCommand, CallbackCommand, CommandHistory, CommandRegistry)
│   ├── material/                 OpenPBRParams, 240 B GpuOpenPBRMaterial (bits 0..18 + opacityThreshold),
│   │                             MaterialXCompiler (VkShaderGenerator + aligned Set-0 6-MRT
│   │                             UsdVkGBufferShaderGenerator + bakeProceduralMaps), Material (IOR/translucent
│   │                             refinement), stb/tinyexr I/O
│   ├── camera/                   Autodesk Maya spherical orbit usd_vk::Camera (Vulkan [0,1] depth + Y-flip + roll)
│   ├── render/                   VulkanContext (1.3/1.4 + maxColorAttachments>=6 + geometryShader +
│   │   │                         SingleTimeCommandScope + dedicated single-time cmd pool + graphics-queue mutex +
│   │   │                         async compute + 8192 bindless + portability subset), VulkanSwapchain, VMA buffers,
│   │   │                         ShaderCompiler, shader_loader (preset-agnostic), TextureManager (BC7/BC4/BC6H,
│   │   │                         tiled EXR, ACEScg, UDIM 1001..1120, sampler dedup, std::jthread EXR decode, RAII
│   │   │                         tinyexr guards, evictUnreferenced/resetToDefaults), MaterialPipelineCache (6-MRT),
│   │   │                         Renderer (decoupled OverlayRenderCallback & SwapchainRecreatedCallback + async/sync
│   │   │                         GPU picking & selection mask + Vulkan §8.2 composite capture + RAII ~Renderer)
│   │   └── gi/                   Hybrid Hardware-RT Lumen-style GI & GPU Scalability subsystem:
│   │                             gi_types.hpp, scene_gpu_bridge.{hpp,cpp} (m_gpuToSceneInstanceIdx &
│   │                             buildSelectionMaskWords), accel_structure.{hpp,cpp},
│   │                             lumen_gi_pipeline.{hpp,cpp} (6-MRT G-Buffer, picking, post-tonemap outline, RAII),
│   │                             gpu_culling.{hpp,cpp}, gpu_skinning.{hpp,cpp}, volumetric_pass.{hpp,cpp},
│   │                             temporal_upscaler.{hpp,cpp}, command_pool_ring.{hpp,cpp}, gpu_profiler.{hpp,cpp}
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
│   └── images/                   usd_and_materials, testing, usd_test_datasets) + 1920×1080 ALab screenshots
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
    usd --> core
    material --> core
    camera --> core
    anim --> core
```

### Verified Hydra-Clean Encapsulation Boundaries

1. **Zero `<pxr/...>` leaks in public headers:** `<pxr/usd/usd/stage.h>` is isolated out of public [`src/usd/stage.hpp`](../src/usd/stage.hpp) into [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp) (`USDStageInternal::getRawStage`), with scoped `-Wcpp` suppression around `<pxr/...>` includes. `<pxr/...>` headers compile exclusively inside `src/usd/` and `src/scene/scene.cpp`; `src/scene/scene.hpp`, `src/scene/selection.hpp`, `src/command/`, `src/usd/volume_data.hpp`, `src/render/`, `src/ui/`, and `src/app/` contain **0 `<pxr/...>` includes**. Today `USDStage` opens stages read-only with live payload/variant toggles and multi-item `SelectionSet` viewport/Outliner sync; although `./scripts/setup_usd.sh` already builds `libusd_ts.so` and `libusd_usdValidation.so` into `third_party/openusd/install/26.11.1/lib/`, [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) does not link them yet.
2. **Acyclic `usd` → `scene` layering & pure-C++23 `command` isolation:** [`src/usd/volume_data.hpp`](../src/usd/volume_data.hpp) defines the pure-STL `VolumeFieldInfo` and `SceneVolume` structs inside `usd_vk_usd` (with [`src/scene/volume.hpp`](../src/scene/volume.hpp) acting as a thin forwarding header), eliminating the inverted `usd → scene` include cycle. [`src/command/`](../src/command/CMakeLists.txt) (`usd_vk_command`) depends solely on `usd_vk_core`, `usd_vk_scene`, `usd_vk_animation`, `usd_vk_material`, and `usd_vk_camera` — with **0** `usd_vk_ui`, `usd_vk_render`, `<pxr/...>`, or `<MaterialX*>` dependencies.
3. **Decoupled `render` ↔ `ui` callback boundary:** [`Renderer`](../src/render/renderer.hpp) has **zero** `#include "ui/..."` dependency. Instead, `Application` connects `ImGuiRenderer` to `Renderer` via `OverlayRenderCallback` (`Renderer::setOverlayRenderCallback`) and `SwapchainRecreatedCallback` (`Renderer::setSwapchainRecreatedCallback`).
4. **Zero `<MaterialX*>` leaks & strict `PRIVATE` CMake visibility:** `<MaterialX*>` headers compile exclusively inside `src/material/materialx_compiler.cpp` (`MaterialXCompiler::Impl`). Third-party targets (`MaterialX*`, `stb`, `tinyexr`, `shaderc_shared`, `glfw`, `usd_vk_usd` in `scene`) are linked `PRIVATE` where not part of a module's public ABI, and all CPM dependencies expose `SYSTEM` include directories so third-party warnings never leak into engine translation units.
5. **Single-TU third-party implementations & zero hardcoded build paths:** `VMA_IMPLEMENTATION` compiles once in `src/render/vma_impl.cpp`; `STB_IMAGE_*` and `TINYEXR_IMPLEMENTATION` compile once in `src/material/image_io_impl.cpp`. OS executable path lookup lives in [`src/core/path_utils.{hpp,cpp}`](../src/core/path_utils.hpp) and preset-agnostic shader discovery/SPIR-V loading lives in [`src/render/shader_loader.{hpp,cpp}`](../src/render/shader_loader.hpp) (zero hardcoded `build/<preset>` strings in `src/`).

---

## 3. Core, Camera, Application & UI Infrastructure

### 3.1 Core (`src/core/`)
- **`usd_vk::Logger`:** Thread-safe `spdlog v1.17.0` wrapper with C++23 `fmt::format_string<Args...>` templates, idempotent `init()` / `shutdown()`, and null-safe fallbacks.
- **`usd_vk::Color`, `Bounds`, `Transform`, `Timer`, `Assert`, `path_utils`:** Unclamped linear HDR color math, conservative AABB math, single-threaded scene-graph `Transform` hierarchies (matching Pixar/UE scene-graph ownership with zero-allocation `noexcept` moves via `replaceChildInternal()`), `ScopedTimer` routed through `Logger::info`, and cross-platform executable path discovery (`getExecutablePath()`, `getExecutableDirectory()`, `toLowerAscii()`).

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
- **CLI & Diagnostics (`cli_options.{hpp,cpp}`, `application.cpp`, `main.cpp`):** Strict `std::from_chars` / `std::isfinite` parsing for all CLI options (documented in [`docs/cli.md`](cli.md)), including headless 24-frame convergence default when `--headless` is paired with `--screenshot`, `--screenshot-ui`, or `--exr-out`, plus `--ui-panels` and `--select-prim` (routed through `selection.set`). Emits structured `[Diagnostics]` summaries covering prototypes, instances, triangles, textures/UDIMs, VMA VRAM, peak RSS, steady-state frame times, per-pass `GpuProfiler` timings, and `validationErrors`.
- **Command Bus Wiring & Unified Selection:** `Application` owns `CommandRegistry` and `CommandHistory`, registering **`selection.set`** (undoable), **`selection.clear`** (undoable), and **`selection.frame`** (non-undoable union framing). Viewport picks/marquees, Outliner clicks, `Esc` clear, `F` focus, `--select-prim`, and `Ctrl+Z` / `Ctrl+Shift+Z` / `Ctrl+Y` Undo/Redo all flow through the same command bus, normalizing cursor coordinates with `glfwGetWindowSize` for 1× and HiDPI parity.
- **Unified Timeline & Paused No-Op Guard:** Delegates playback to `usd_vk::AnimationPlayer` and short-circuits `Scene::updateAnimationAtTimeCode()` on unchanged timecodes (`~19 ns` early-out vs. full USD re-evaluation).
- **ImGui Input Isolation & Non-Quitting Layered `Esc`:** Viewport drags never start when `imguiBlocksViewportMousePress()` is true, continue smoothly across panels once started, and cancel cleanly on window focus loss or cursor re-entry. `imguiBlocksViewportHotkeys()` checks active ImGui popups/text inputs so **`Esc`** follows a strict non-quitting cascade — 1) dismiss popup/menu/dialog (`ImGuiUI::dismissActiveDialog()`) → 2) cancel active marquee drag without mutating selection → 3) clear non-empty selection (`selection.clear`) — and **never quits**; quitting requires **`Ctrl+Q`**, **`Alt+F4`**, or **`File → Exit`**. **`Q`** activates `ViewportTool::Select`.
- **Real-Time Dynamic Viewport Resize:** Uses `glfwSetFramebufferSizeCallback` and re-entrancy-guarded `glfwSetWindowRefreshCallback` for live border-drag redraws and clean `0×0` minimize/restore without flicker or VMA leaks.
- **Zero-Copy Instanced Prototype Storage (`Scene`):** `MeshData` holds a non-owning `const Mesh* prototype` pointer so instanced meshes read prototype vertex/index/attribute vectors directly without deep-copying geometry per instance.
- **Async-Signal-Safe Shutdown & Reverse Teardown:** Lock-free `std::atomic<bool>` signal handling; reverse dependency teardown (`waitIdle()` → `ImGuiRenderer` → `ImGuiContext` → `Renderer` → `VulkanContext` → GLFW).

### 3.5 Floating Dear ImGui `v1.93.1` & Test Hooks (`src/ui/`)
- **Floating Panels & OS User-Config `imgui.ini` (`ImGuiContext`):** Uses Dear ImGui `v1.93.1` (non-docking release; all panels are floating windows positioned with zero default overlaps at `1920×1080`). Interactive runs persist layout to `$XDG_CONFIG_HOME/usd_vulkan_engine/imgui.ini` (Linux, fallback `$HOME/.config/...`), `%APPDATA%\usd_vulkan_engine\imgui.ini` (Windows), or `~/Library/Application Support/usd_vulkan_engine/imgui.ini` (macOS) — never writing a stray `./imgui.ini` into the repository root. Headless and test runs set `IniFilename = nullptr`. Automatically applies sRGB-to-linear style color conversion on sRGB swapchains and HiDPI scaling via `ImGui_ImplGlfw_GetContentScaleForWindow()`.
- **Bidirectional Viewport ↔ Outliner Sync, `Edit` Menu & Marquee Overlay (`ImGuiUI`):** Stores `SelectionSet m_selection` with one-shot `m_pendingOutlinerReveal` calling `ImGui::SetNextItemOpen(true, ImGuiCond_Always)` on `isAncestorOfPrimary()` rows (reliably expanding previously collapsed branches) and `ImGui::SetScrollHereY(0.5f)` on the primary row. Renders primary orange / secondary cyan row highlights via O(1) `getPrimSummary()`, inline `[#idx]` / `[#idx +N]` `PointInstancer` badges (`formatPrimBadge()`), header selection summary + `Frame (F)` / `Clear` buttons, a concise selection line in **Stats**, the **`Edit`** menu (`Undo`, `Redo`, `Clear Selection`, `Frame Selected`), `View → Selection Outline`, and an sRGB-linearized rubber-band marquee overlay on `ImGui::GetBackgroundDrawList()`. Queues all Outliner/menu actions through deferred structs (`PendingOutlinerActions`) to stay UAF-free and allocation-free per frame.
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

### 4.2 Thread-Safe Single-Time Commands, RAII & Composite Capture
- **`VulkanContext::SingleTimeCommandScope` (`acquireSingleTimeCommands()`):** Uses a dedicated transient `m_singleTimeCommandPool`, `m_singleTimeCmdMutex`, and `m_graphicsQueueMutex` (`submitGraphicsQueue(...)`) so background uploads or multi-threaded helpers safely serialize allocate → record → submit → wait → free with RAII cleanup.
- **Deterministic RAII & Zero-Leak VMA Lifecycle:** `~Renderer()`, `Renderer::operator=(&&)`, and `~LumenGIPipeline()` perform deterministic resource cleanup without requiring manual `cleanup()` calls; `VulkanContext` and `VulkanDescriptor` destructors/moves are `noexcept` with zero throwing allocations; `TextureManager::evictUnreferenced()` / `resetToDefaults()` recycle freed bindless slots; `MaterialPipelineCache` uses RAII shader modules and clears `m_gbufferPipelines` on swapchain recreate and scene unload — verified at exact `0` leaked VMA allocations across multi-cycle resizes, `0×0` minimizes, and live variant switches.
- **Vulkan §8.2 Offscreen Composite UI Capture (`Renderer::captureCompositeRGBA8`, `saveCompositeScreenshotPNG`):** Allocates an on-demand VMA `eColorAttachment | eTransferSrc` image matching swapchain format/extent plus a Vulkan §8.2 render-pass-compatible temporary `captureRenderPass` (`finalLayout = eTransferSrcOptimal`, zero pipeline rebuilds), replays tonemap/wireframe + post-tonemap selection highlight (`selection_highlight.frag`) + `m_overlayRenderCallback(cmd)`, swizzles BGRA → RGBA with opaque alpha, writes PNG, and frees transient resources immediately (`0` persistent VRAM, `0` validation errors). Pre-UI `captureLinearHDR()` / `--exr-out` / `--screenshot` remain 100% outline-free.
- **Frame Synchronization:** `MAX_FRAMES_IN_FLIGHT` command buffers and fences, `imagesInFlight` tracking, per-swapchain-image render-finished semaphores (`VUID-00067` safe), and Vulkan 1.2 timeline semaphores (`AsyncComputeSync`).

### 4.3 Build-Time & Runtime Shader Compilation
- Build-time `glslc --target-env=vulkan1.3 -I src/shaders -MD -MF` compiles all **21 GLSL shader entrypoints** (24 files under `src/shaders/`) into `${PROJECT_BINARY_DIR}/shaders/<relpath>.spv`.
- Runtime in-process compilation via `shaderc::Compiler` (`ShaderCompiler`, `MaterialXCompiler`) powers live MaterialX G-Buffer specialization (`--mtlx-live-shaders`) and the live GLSL hot-reload watcher (`--shader-hot-reload`), which retains the previous working pipeline on syntax errors.

---

## 5. Hybrid Hardware-RT Lumen-Style GI & GPU Scalability Pipeline (`src/render/gi/`)

The default rendering path (`usd_vk::RenderMode::LumenGI`) executes an 8-pass GPU-driven hybrid hardware-RT pipeline:

```mermaid
flowchart LR
    USD["OpenUSD Scene\n(Meshes, Curves, Points,\nVolumes, Geocaches, UsdSkel)"] --> Bridge["SceneGpuBridge & TextureManager\n(8192 Bindless + Sampler Dedup,\nGPU UDIM 1001..1120, Unified VB/IB,\nm_gpuToSceneInstanceIdx)"]
    Bridge --> Skin["Compute Skinning + Dynamic Geocache\nIn-Place VB & UPDATE_KHR BLAS Refit\n(GpuSkinner + AccelStructureManager)"]
    Skin --> Cull["GPU Frustum Culling\n(GpuFrustumCuller: frustum_cull.comp\n-> vkCmdDrawIndexedIndirectCount)"]
    Cull --> P1["Pass 1: Deferred 6-MRT G-Buffer\n+ m_gObjectId (R32G32_UINT)\n+ UDIM textureGrad + TAAU Mip Bias\n(gbuffer + Live MtlX)"]
    P1 --> P2["Pass 2: Hi-Z Min/Max\nDepth Pyramid\n(gi/hiz_build.comp)"]
    P1 --> Pick["On-Demand GPU Picking\n(1x1 PickCopy / selection_marquee.comp\n/ selection_ray_pick.comp)"]
    Skin --> P3["Pass 3: Persistent 256K Adaptive\nCore-Bounds Voxel Surface Cache\n(gi/surface_cache_update.comp)"]
    P1 --> P4["Pass 4: Hybrid Direct + GI Gather\nOpenPBR v1.1.2 + Full-Sweep RIS +\nshadowLink + 8-Bounce Snell Glass\n+ Backlit Skylights (lumen_gather)"]
    P2 --> P4
    P3 --> P4
    P4 --> P5["Pass 5: Jitter-Compensated Denoiser\n+ 4-Pass A-Trous w/ Clear-Glass Bypass\n(lumen_denoise + lumen_atrous .comp)"]
    P5 --> P6["Pass 6: 3D Volumetric Raymarch\n(VolumetricPass:\nvolumetric_raymarch.comp)"]
    P6 --> P7["Pass 7: Temporal Upscaler\n(TemporalUpscaler: BuiltinTAAU + RCAS /\nDLSS-FSR-XeSS Hook)"]
    P7 --> P8["Pass 8: ACES / AgX / None Tonemap\n(tonemap.{vert,frag}) -> Post-Tonemap\nOutline (selection_highlight.frag)\n-> sRGB Swapchain + ImGui Overlay"]
```

### Subsystem Summary

1. **Scene GPU Bridge, 8192 Bindless Textures, Reverse Instance Mapping & Unified Merged VB/IB (`scene_gpu_bridge.{hpp,cpp}`):**
   - Uploads 240-byte `GpuOpenPBRMaterial[]`, 496-byte `GpuUdimTableEntry[]` (`1001..1120`, bit 30 UDIM tag, guarded against OOB with `uTile <= 10` in `gi_common.glsl`), 144-byte `GpuLight[]` (all 6 `UsdLux` schemas + `shadowLink` exclusion masks + `DomeLight` world rotation), and 160-byte `GpuInstanceData[]` (`prevVertMeta` BDA metadata).
   - Maintains dense `m_gpuToSceneInstanceIdx` and `m_sceneToGpuInstanceIdx` reverse lookup tables in lockstep with `rebuildInstancesAndTLAS()` plus monotonic `m_instanceMappingRevision`, exposing `mapGpuInstanceToSceneIndex()`, `mapSceneIndexToGpuInstance()`, and `buildSelectionMaskWords()` (packing 2 bits per `gpuInstId`: `0 = none`, `1 = secondary`, `2 = primary`).
   - Merges all static prototypes into ONE unified vertex/index buffer shared directly by rasterization and BLAS/RT BDA lookups (~50% static geometry VRAM savings); tracks separate `geometryRevision`, `dynamicVertexRevision` (constant-topology geocache/fur streaming + `m_prevDynamicPosBuffer` BDA + `UPDATE_KHR` BLAS refit), and `transformRevision` counters.
   - **Adaptive Core-Bounds Surface Cache `cellSize` (`scene_gpu_bridge.cpp`):** Excludes giant sky/backdrop shells to compute `coreSpan`, then selects:
     - `coreSpan < 0.5 m`: `max(coreSpan / 64.0, 1e-4)`
     - `0.5 m <= coreSpan <= 36.0 m`: `clamp(coreSpan / 220.0, 0.05, 0.075)` (e.g., `0.05 m` on ALab's `9.29 m` room core)
     - `coreSpan > 36.0 m`: `coreSpan / 440.0`
2. **GPU Compute Skinning, Dynamic Geocache Refit & Hardware `shadowLink` TLAS (`gpu_skinning`, `accel_structure`):**
   - Ring-buffered joint matrices + BLAS/TLAS scratch buffers (`--gpu-skinning`) with same-frame `recordTLASUpdate()`; hardens partial-failure cleanup in `buildAllBLAS`/`buildTLAS`; maps up to 8 `UsdLux` `shadowLink:excludes` equivalence classes into hardware 8-bit TLAS instance cull masks.
3. **Ring-Buffered GPU Frustum Culling (`gpu_culling`, `gi/frustum_cull.comp`):**
   - Extracts Vulkan `[0,1]` Gribb-Hartmann frustum planes and emits compacted `vkCmdDrawIndexedIndirectCount` draws (respecting `SceneInstance::visible`).
4. **Deferred 6-MRT G-Buffer & Hi-Z (`gbuffer.{vert,frag}`, `materialx_compiler.cpp`, `gi/hiz_build.comp`):**
   - Captures world position/depth, normals/roughness (with `dFdx(N)`/`dFdy(N)` evaluated in uniform control flow prior to `discard` for Kaplanyan/Toksvig geometric specular AA), albedo/metalness (negative-alpha `-effTrans` glass encoding), emissive/materialID (`CURVE_MATID_BIT`), jitter-free screen-space motion vectors (with `prevDynamicPos` BDA for animated geocaches/curves), and the 6th MRT **`m_gObjectId`** (`eR32G32Uint`, `location = 5`, depth shifted to attachment `6`: `.r = gpuInstId + 1u` where `0u = sky`, `.g = subMeshTriBase + uint(gl_PrimitiveID)` written after alpha-cutout `discard`, synchronized across `gbuffer.{vert,frag}`, `UsdVkGBufferShaderGenerator`, `MaterialPipelineCache`, and `LumenGIPipeline` including hot-reload).
   - Handles `BasisCurves` camera-facing ribbon billboarding (exact local centerline recovery) and Kajiya-Kay cylindrical normals, plus `log2(renderScale)` TAAU mip-LOD bias and uniform-control-flow UDIM `textureGrad`.
5. **Persistent 256K 6-Face Voxel Surface Cache (`gi/surface_cache_update.comp`):**
   - Pass-3a-only cell seeding (`0xFFFFFFFFu` in-flight guard), `0xFFFFFFFEu` tombstone eviction preserving linear-probing chains, `max(1/N, 0.05)` steady-state EMA, deterministic distant + top-1 + full-sweep local RIS, and 2×2 stratified bounce tracing.
6. **Hybrid Direct + GI Gather (`gi/lumen_gather.comp` & `lumen_gather_fallback.comp`):**
   - Evaluates all lights exactly for `<= 6` lights; for multi-light scenes (`> 6`), deterministically evaluates all `DistantLight`s + top-2 brightest local key lights plus a `K=2` full-sweep local RIS pass when `lightCount <= 128` (`0.0%` candidate-miss rate).
   - Combines all 8 OpenPBR `v1.1.2` lobes (`openpbr_bsdf.glsl`, with `hitT`-wired Beer-Lambert transmission and `safeNormalize` guards), current-frame Hi-Z SSGI, `VK_KHR_ray_query` 4-spp QMC gather, 8-bounce Snell refractive glass, warm backlit translucent skylights (`kOpenPBRFlagBacklitTranslucent`), and deterministic secondary curve shading.
   - **Soft-Knee Firefly Suppression (`lumen_gather.comp`):** Applies logarithmic soft-knee clamping at **`directLight > 60.0`** (when `lightCount > 4`), **`indirectDiff rayRad > 18.0`**, and **`indirectSpec > 28.0` (opaque) / `> 120.0` (clear glass where `transWeight > 0.15 && specRough < 0.12`)**.
7. **Jitter-Compensated Spatiotemporal Denoiser & 4-Pass À-Trous (`gi/lumen_denoise.comp`, `gi/lumen_atrous.comp`):**
   - Exact Halton jitter-compensated reprojection, dedicated direct-light temporal accumulation, sparse-support variance flooring, curve-aware reprojection, and scene-scaled camera-cut resets.
   - **Exact Variance Clamping (`lumen_denoise.comp`):** History clamps at **`m1 ± sigmaEff * 5.0`** (direct), **`m1 ± sigmaEff * 5.5`** (diffuse), and **`m1 ± sigmaEff * specClampGamma`** (`5.5..6.5` specular); single-frame current spikes clamp at **`m1 + sigma * 4.0 + 0.45`** (direct) and **`m1 + sigma * 4.0 + 0.50`** (specular).
   - 4-pass edge-stopping À-Trous (`stepSizes = {1, 2, 4, 8}`) with full bypass on smooth clear glass (`cRough < 0.12 && cTransWeight > 0.15`) and post-denoise emissive compositing into `R16G16B16A16_SFLOAT`.
8. **Volumetrics, Temporal Upscaling, Async Compute, MT Recording & GPU Profiling:**
   - `VolumetricPass` (`volumetric_raymarch.comp`): 32-step jittered Beer-Lambert extinction + 6-step self-shadowing + Henyey-Greenstein scattering on `R16_SFLOAT` 3D voxel textures.
   - `TemporalUpscaler` (`temporal_{upscale,rcas}.comp`): 16-phase Halton `(2,3)` jitter, 5-tap Catmull-Rom bicubic history reconstruction, curve-aware YCoCg variance clipping, impulse-clamped FidelityFX RCAS, and `DLSS`/`FSR`/`XeSS` backend hooks.
   - `ThreadedCommandRecorder` (`--mt-recording`), `AsyncComputeSync` (`--async-compute`), and Vulkan hardware timestamp `GpuProfiler` (11 baseline passes + 4 on-demand selection/picking scopes: `SelectionHighlight`, `PickCopy`, `MarqueePick`, `RayPick`).
   - `tonemap.{vert,frag}`: ACES / AgX / None tonemapping and 9 debug views into the `B8G8R8A8_SRGB` swapchain prior to post-tonemap selection outline and ImGui overlay.
9. **Async 3D Picking, Bitset Marquee & Post-Tonemap / Wireframe Selection Highlighting:**
   - **Async Point Pick (`PickCopy`):** Issues an 8-byte 1×1 `vkCmdCopyImageToBuffer` from `m_gObjectId` into per-slot mapped VMA readback buffers (`0` `waitIdle`, `0.00 ms` idle), resolving `gpuInstId` via `m_gpuToSceneInstanceIdx` when the frame fence completes.
   - **Lock-Free Bitset Marquee (`gi/selection_marquee.comp`, `MarqueePick`):** Scans the projected render-res rectangle into a per-instance bitset SSBO (`ceil(instanceCount / 32)` `uint32` words with a pre-read guard before `atomicOr`, zero overflow even on 38K-prim scenes), read back via `std::countr_zero` (`<bit>`), with CPU projection fallback in Wireframe mode.
   - **RT / CPU Depth-Layer & Wireframe Ray Pick (`gi/selection_ray_pick.comp`, `RayPick`):** Single-invocation `1×1×1` `rayQueryEXT` pass (`gl_RayFlagsNoOpaqueEXT`) supporting `skipTransparentGlass`, alpha-cutout evaluation, and up to 16 excluded `gpuInstId`s for repeated-click depth cycling; falls back seamlessly to `Scene::raycastPickCPU()` when RT/TLAS is unavailable or in Wireframe mode.
   - **Post-Tonemap Jitter-Compensated Selection Outline (`selection_highlight.frag`, `SelectionHighlight`) & Wireframe Highlight (`basic.{vert,frag}`):** Reuses `tonemap.vert` inside the swapchain pass immediately after `recordTonemapPass()` and before `m_overlayRenderCallback(cmd)` (both on-screen and in `captureCompositeRGBA8()`; skipped at `0.00 ms` when selection is empty or disabled; zero contamination of `captureLinearHDR()` / `--exr-out` / `--screenshot`). Reads the 2-bit-per-instance SSBO (`1 = secondary cyan #38BDF8`, `2 = primary orange #FF7A1A`, linearized for sRGB swapchain), compensates Halton jitter via `clamp(inUV - push.jitterUV, 0, 1)`, and draws a 21-tap circular anti-aliased 2–2.5 px outer silhouette (primary wins over secondary) + ~10% translucent fill + 1-px viewport-edge rim. Wireframe mode highlights selected meshes via 80-byte `DrawPushConstants` (`mat4 model` + `vec4 highlightColor`).

---

## 6. `[TO-DO]` Planned 3D Authoring Agent Architecture Evolution

> [!NOTE]
> **Status Separation:** Sections 1–5 above document what runs on `main` today — including **Phase 1A ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9))**, the core **`src/command/`** transactional bus (Rail 2 core), and the shared 6th G-Buffer ID MRT **`m_gObjectId`** (Rail 3 ID half). Items tagged **`[TO-DO]`** below are planned architecture tracked across GitHub Issues [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2)–[`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) and [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16). See [`docs/roadmap.md`](roadmap.md) for the complete Phase 0–5 dependency DAG, target module graph, and open design questions.

### 6.1 Three Shared Architectural Rails (Status & `[TO-DO]` Work)

To evolve cleanly from a read-only viewer into a USD-Native 3D Authoring Agent without weakening any boundary in Section 2, all planned milestones build on three shared rails:

1. **Rail 1 `[TO-DO]` — Non-Destructive USD Edit-Layer Manager, `UsdNotice` Sync & Validation Gate ([`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Extend `USDStage` (behind [`src/usd/stage_internal.hpp`](../src/usd/stage_internal.hpp)) with session/override `SdfLayer` edit targets, `UsdNotice::ObjectsChanged` incremental single-prim patching in `Scene` (adding `m_materialRevision`, `m_lightRevision`, and `m_volumeRevision`), and linking already-installed `libusd_usdValidation.so` into [`src/usd/CMakeLists.txt`](../src/usd/CMakeLists.txt) for in-process `usdchecker --strict` validation. For `#13` keyframe authoring, OpenUSD `v26.11.1`'s `TsSpline` (`libusd_ts.so`) is strictly **scalar floating-point only** (`double`/`float`/`half`), so vector TRS (`GfVec3d`/`GfVec3f`) and `TfToken visibility` will author via `timeSamples` while native `TsSpline` applies to scalar attributes (`rotateX/Y/Z`, `focalLength`, `intensity`).
2. **Rail 2 (Core Implemented in `#9`; Authoring Commands `[TO-DO]`) — Unified Transactional Command Bus (`src/command/`, [`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** `ICommand`, `CompoundCommand`, `CallbackCommand`, `CommandRegistry` (typed schema + `RiskTier`), and `CommandHistory` (Undo/Redo + coalescing) are **implemented** in [`src/command/`](../src/command/CMakeLists.txt) and wired for `selection.set`, `selection.clear`, and `selection.frame`. Progressively consolidating remaining `ImGuiUI` callbacks and adding JSON Schema export, USD authoring, gizmo, AI tool, and MCP commands remains **`[TO-DO]`**.
3. **Rail 3 (`m_gObjectId` Implemented in `#9`; Vision Snapshot `[TO-DO]`) — Shared 6th G-Buffer ID MRT & Async Vision Readback ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** The 6th G-Buffer attachment `m_gObjectId` (`eR32G32Uint`) and dense `m_gpuToSceneInstanceIdx` mapping in [`src/render/gi/scene_gpu_bridge.{hpp,cpp}`](../src/render/gi/scene_gpu_bridge.hpp) are **implemented** and already power `#9` 3D picking/highlighting (ready to share with `#10` ObjectID/Cryptomatte AOVs and `#12` polygon face picking). Non-blocking `Renderer::requestAsyncVisionSnapshot()` for multimodal AI verification remains **`[TO-DO]`**.

### 6.2 Hydra-Clean Module Extensions (Implemented & `[TO-DO]`)

Three pure-C++23 modules inside `namespace usd_vk` extend Section 2's dependency graph while preserving **0 `<pxr/...>`** and **0 `<MaterialX*>`** header leaks, **0 `render` → `ui`** dependencies, and strict main-thread ownership of Vulkan/USD:

| Module | Status | CMake Target | Dependencies | Responsibility & Issues |
| :--- | :---: | :--- | :--- | :--- |
| `src/command/` | **Implemented** *(core)* | `usd_vk_command` | `scene`, `animation`, `material`, `camera`, `core` *(no `ui` / `render`)* | Typed `ICommand`, `CompoundCommand`, `CallbackCommand`, `CommandRegistry`, `CommandHistory` ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) live; authoring extensions `[TO-DO]` in [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)). |
| `src/agent/` | `[TO-DO]` | `usd_vk_agent` | `command`, `core` | BYOK `ILLMProvider` adapters, OS keychain `SecretString` + logger redaction, async `std::jthread` HTTP/SSE worker, vision loop, guardrails, optional MCP ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)). |
| `src/creation/` | `[TO-DO]` | `usd_vk_creation` | `command`, `scene`, `material`, `core` | Procedural USD primitives/kits, MaterialX templates, procedural anim, `UsdGeomPoints`/OpenVDB VFX, BYOK/local Text/Image-to-3D connectors, `AssetNormalizer` ([`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)). |

### 6.3 `[TO-DO]` Planned GPU Rendering, Scene Sync & Export Upgrades

- **Zero-Stall Transform Sync & Phase 0 GPU Stability (`[TO-DO]` [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2), [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11)):** Resolve Phase 0 stability blockers (`#2` TLAS/BDA churn lockup, `#3` stale `prevTransform` temporal boiling) and upgrade the `xfDirty` path in [`src/render/gi/scene_gpu_bridge.{hpp,cpp}`](../src/render/gi/scene_gpu_bridge.hpp) to double-buffered `m_instanceBuffer` uploads + in-frame `AccelStructureManager::recordTLASUpdate()` without `context.waitIdle()` or unneeded light rebuilds.
- **Rich AOVs, Multi-Pass EXR & Async Vision Readback (`[TO-DO]` [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)):** Reuse the implemented 6th G-Buffer ID MRT (`m_gObjectId` + `m_gpuToSceneInstanceIdx`) for ObjectID/Cryptomatte AOVs alongside on-demand `DirectDiffuse`/`DirectSpecular` split, AO/Shadow AOVs, `tonemap.frag` split-wipe, `ExrWriter` (`tinyexr v1.0.13` supports multi-channel/multi-part `ZIP`/`PIZ`/`ZIPS`/`PXR24`/`NONE`, while `DWAA`/`DWAB` requires `ASWF/OpenEXR v3.x`), and non-blocking `Renderer::requestAsyncVisionSnapshot()` (`768×432` / `1024×576` downscale ring).
- **Sparse NanoVDB Rendering & Decoupled `m_volumeRevision` (`[TO-DO]` [`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)):** Refactor per-volume `VolumetricPass` into a shared `VolumetricRenderer` (`PNanoVDB.h` sparse HDDA raymarching, Planckian blackbody emission, Lumen GI volumetric shadows), decouple `Scene::m_volumeRevision` from `m_geometryRevision` in [`src/render/gi/scene_gpu_bridge.{hpp,cpp}`](../src/render/gi/scene_gpu_bridge.hpp) to avoid per-frame BLAS rebuilds, and add async LRU `VdbSequenceCache`.
- **Two-Phase Sub-Object Mesh Editing (`[TO-DO]` [`#12`](https://github.com/predator17/usd_vulkan_engine/issues/12)):** Phase 5A (Item 4A) performs topology-preserving Vertex/Edge/Face picking (reusing `m_gObjectId.g` prototype-global triangle IDs) + TRS + soft selection via existing `Mesh::getOriginalPointIndices()` and `m_dynamicVertexRevision` BLAS refit; Phase 5B (Item 4B, optional) adds an on-demand half-edge `EditablePolyMesh` for Extrude/Bevel/Delete/Weld with single-prototype GPU rebuild.

---

## 7. Further Documentation

- [`docs/roadmap.md`](roadmap.md) — USD-Native 3D Authoring Agent blueprint, 3 shared rails, Phase 0–5 DAG, RFC tracker (`#2`–`#16`), and open design questions.
- [`docs/cli.md`](cli.md) — Complete CLI flag reference, Strict Maya/Houdini controls, and floating ImGui panels.
- [`docs/building.md`](building.md) — Relocatable `third_party/openusd/`, all 9 `CMakePresets.json` presets, compiler warnings, and CI.
- [`docs/usd_and_materials.md`](usd_and_materials.md) — OpenUSD extraction, MaterialX ShaderGen, 8-lobe OpenPBR BSDF, and `TextureManager`.
- [`docs/testing.md`](testing.md) — 7 CTest suites (including `usd_vk_command_tests` and 5-file 100%-widget human-operation `usd_vk_gui_tests`), radiometric verification, and composite capture.
- [`docs/usd_test_datasets.md`](usd_test_datasets.md) — Tier-1 and Tier-2 dataset catalog and ASWF ALab tailoring guide.
