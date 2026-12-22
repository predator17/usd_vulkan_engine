# `usd_vulkan_engine` Architecture

This document describes the concrete software and GPU rendering architecture of `usd_vulkan_engine` (C++23, Vulkan `1.3/1.4`, OpenUSD `v26.11.1`, ASWF MaterialX `v1.39.6`, OpenPBR Surface `v1.1.2`). **100% of engine types across all `src/` modules reside strictly inside `namespace usd_vk`** (zero global-namespace engine symbols).

---

## 1. Repository & Module Layout

```text
usd_vulkan_engine/
├── CMakeLists.txt                Root C++23 build, platform flags (Linux/Win/macOS/Wayland) & CPM v0.43.2 pins
├── CMakePresets.json             8 cross-platform Ninja/C++23 user presets (+2 hidden bases: gcc15-release/debug,
│                                 linux-gcc-release/debug, msvc-release/debug, macos-release/debug)
├── .github/workflows/ci.yml      GitHub Actions CI (Linux + llvmpipe, Windows MSVC, macOS MoltenVK, Docs/Assets Lint)
├── cmake/
│   ├── CPM.cmake                 CPM.cmake v0.43.2
│   └── UsdConfig.cmake           OpenUSD v26.11.1 + MaterialX v1.39.6 + oneTBB v2023.2.0 discovery & RPATH
├── src/
│   ├── core/                     usd_vk::Logger, Color (HDR), Bounds, Transform, Timer, Assert
│   ├── usd/                      OpenUSD v26.11.1 boundary: USDStage, Mesh, MeshExtractor (meshes, Ribbon &
│   │                             Tubular BasisCurves, Points), MaterialExtractor (MaterialBindingCaches,
│   │                             purpose fallback, <UDIM> anchoring, glass/cutout), VolumeExtractor
│   ├── scene/                    <pxr>-free Scene (RenderPurposeMode, parallel WorkParallelForN geocache/fur),
│   │                             SceneInstance (shadowExcludeGroupMask), SceneLight (6 UsdLux: 5 + CylinderLight,
│   │                             shadowLink masks, physical mpu^2 units, DomeLight rotation), SceneCamera,
│   │                             SceneVolume, SkelInfo, GpuSkinnedMeshData, SceneHierarchyNode,
│   │                             SceneVariantSetInfo, SkeletonInspectorData
│   ├── animation/                Unified timecode-aware usd_vk::AnimationPlayer (NaN/Inf-guarded)
│   ├── material/                 OpenPBRParams, 240 B GpuOpenPBRMaterial (bits 0..18), MaterialXCompiler
│   │                             (VkShaderGenerator + aligned Set-0 UsdVkGBufferShaderGenerator + bakeProceduralMaps),
│   │                             Material (IOR/translucent texture refinement), stb/tinyexr I/O
│   ├── camera/                   Autodesk Maya spherical orbit usd_vk::Camera (Vulkan [0,1] depth + Y-flip + roll)
│   ├── render/                   VulkanContext (1.3/1.4 + shaderDemoteToHelperInvocation + 8192 bindless +
│   │   │                         async compute + single-time cmd mutex + MoltenVK), VulkanSwapchain, VMA buffers,
│   │   │                         ShaderCompiler, TextureManager (BC7/BC4/BC6H, tiled EXR, ACEScg, UDIM 1001..1120,
│   │   │                         sampler dedup, evictUnreferenced/resetToDefaults zero-leak lifecycle),
│   │   │                         MaterialPipelineCache (RAII modules + live G-Buffer pipelines + .meta/SPIR-V cache),
│   │   │                         Renderer
│   │   └── gi/                   Hybrid Hardware-RT Lumen-style GI & GPU Scalability subsystem:
│   │                             gi_types.hpp (kMaxBindlessTextures=8192, GpuUdimTableEntry, shadowLink,
│   │                             BasisCurves provenance flags, 160 B GpuInstanceData w/ prevVertMeta),
│   │                             scene_gpu_bridge.{hpp,cpp} (unified merged VB/IB + dynamic geocache +
│   │                             compact prevDynamicPos BDA + core bounds),
│   │                             accel_structure.{hpp,cpp} (BDA BLAS + 8-bit shadowLink TLAS + UPDATE_KHR refit),
│   │                             lumen_gi_pipeline.{hpp,cpp}, gpu_culling.{hpp,cpp} (ring-buffered),
│   │                             gpu_skinning.{hpp,cpp} (ring-buffered + same-frame TLAS update),
│   │                             volumetric_pass.{hpp,cpp}, temporal_upscaler.{hpp,cpp},
│   │                             command_pool_ring.{hpp,cpp}, gpu_profiler.{hpp,cpp}
│   ├── shaders/                  20 GLSL 460 files (17 compiled SPIR-V stages via glslc + 3 shared libraries):
│   │   ├── openpbr_bsdf.glsl     Shared 8-lobe OpenPBR Surface v1.1.2 BSDF library
│   │   ├── basic.{vert,frag}     Baseline solid/wireframe stages (2)
│   │   ├── gbuffer.{vert,frag}   Deferred 5-MRT G-Buffer + UDIM textureGrad + TAAU mip-LOD bias + glass effTrans + motion (2)
│   │   ├── tonemap.{vert,frag}   ACES / AgX / None linear HDR tonemap + 9 debug views (2)
│   │   └── gi/                   gi_common.glsl, gi_rt_helpers.glsl (deterministic+full-sweep RIS, shadowLink,
│   │                             8-bounce Snell glass, BDA) + 11 compute stages: skel_skin.comp, frustum_cull.comp,
│   │                             hiz_build.comp, surface_cache_update.comp (5 cm core bounds, tombstone),
│   │                             lumen_gather.comp, lumen_gather_fallback.comp, lumen_denoise.comp (jitter-compensated),
│   │                             lumen_atrous.comp (4-pass + clear-glass bypass), volumetric_raymarch.comp,
│   │                             temporal_upscale.comp, temporal_rcas.comp
│   ├── ui/                       Dear ImGui v1.93.1 (ImGuiContext w/ sRGB linearization + HiDPI, ImGuiRenderer,
│   │                             ImGuiUI w/ deferred UAF-free callbacks + ImGuiFileDialog)
│   └── app/                      Application lifecycle (exact fovY & roll), [Diagnostics] telemetry, GLFW callbacks, cli_options
├── data/                         Tier-1 git-committed synthetic USD/MaterialX suite (10 .usda + 1 .mtlx, 461.58 KiB)
├── scripts/                      setup_usd.sh, download_dependencies.sh, download_usd_test_assets.sh,
│                                 tailor_alab.py, bc_encode.cpp
└── tests/                        6 Catch2 v3.16.1 suites (170 default + 2 hidden = 172 cases: core incl.
                                  test_animation_player.cpp, usd + alab_compat, material, render + scalable_tex_geo,
                                  lumen_gi, gui; shared tests/render/glfw_test_fixture.hpp)
```

---

## 2. Module Dependency Graph

```mermaid
flowchart TD
    app["usd_vk_app (Application + cli_options)"]
    ui["usd_vk_ui (ImGui v1.93.1 + Outliner/Inspector)"]
    render["usd_vk_render (Vulkan 1.3/1.4 + VMA + shaderc + GI)"]
    scene["usd_vk_scene (Scene / Lights / Cameras / Volumes)"]
    anim["usd_vk_animation (AnimationPlayer)"]
    material["usd_vk_material (MaterialX v1.39.6 + OpenPBR + stb/tinyexr)"]
    usd["usd_vk_usd (OpenUSD v26.11.1 + usdMtlx + usdVol)"]
    camera["usd_vk_camera (Maya Orbit Camera)"]
    core["usd_vk_core (spdlog / GLM)"]

    app --> ui
    app --> render
    app --> scene
    app --> anim
    app --> material
    app --> camera
    app --> core
    ui --> render
    ui --> scene
    ui --> core
    render --> material
    render --> core
    scene --> usd
    scene --> anim
    scene --> core
    usd --> core
    material --> core
    camera --> core
    anim --> core
```

### Verified Strict Encapsulation Boundaries

1. **Zero `<pxr/...>` leaks:** `<pxr/...>` OpenUSD headers are compiled **exclusively** inside `src/usd/` and `src/scene/scene.cpp`. `src/scene/scene.hpp`, `src/scene/volume.hpp`, `src/render/`, `src/ui/`, and `src/app/application.cpp` contain **0 `<pxr/...>` includes** — they consume pure-STL/GLM structs (`usd_vk::Scene`, `SceneInstance`, `SceneHierarchyNode`, `SceneVariantSetInfo`, `SkeletonInspectorData`, `GpuSkinnedMeshData`, `SceneVolume`, `UsdMaterialData`, `SceneLight`, `SceneCamera`).
2. **Zero `<MaterialX*>` leaks:** `<MaterialXCore/...>`, `<MaterialXFormat/...>`, and `<MaterialXGen*>` headers are compiled **exclusively** inside `src/material/materialx_compiler.cpp` (`usd_vk::MaterialXCompiler::Impl`). `src/render/gi/scene_gpu_bridge.cpp` contains **0 `<MaterialX*>` includes**, delegating procedural baking to `MaterialXCompiler::bakeProceduralMaps(...)` and live G-Buffer specialization to `MaterialXCompiler::compileGBufferShader(...)`.
3. **Single-TU third-party implementations:** `VMA_IMPLEMENTATION` compiles once in `src/render/vma_impl.cpp`; `STB_IMAGE_IMPLEMENTATION`, `STB_IMAGE_WRITE_IMPLEMENTATION`, and `TINYEXR_IMPLEMENTATION` compile once in `src/material/image_io_impl.cpp`.

---

## 3. Core, Camera, Application & UI Infrastructure

### 3.1 Core (`src/core/`)
- **`usd_vk::Logger`:** Thread-safe `spdlog v1.17.0` wrapper with C++23 `fmt::format_string<Args...>` templates, idempotent `init()` / `shutdown()` (`spdlog::drop`), and null-safe fallbacks.
- **`usd_vk::Color`:** Unclamped linear HDR RGB/RGBA math (preserving physical luminance values `> 1.0`, e.g., `2500`–`10000` nit emissives), sRGB conversions, and hex parsing.
- **`usd_vk::Bounds`, `usd_vk::Transform`, `usd_vk::Timer`, `usd_vk::Assert`:** Conservative AABB math with safe invalid-bounds handling, hierarchy transforms, monotonic high-resolution timing, and explicit assertion macros.

### 3.2 Autodesk Maya Camera (`src/camera/camera.{hpp,cpp}`)
- `usd_vk::Camera` is parameterized by spherical coordinates `(radius, azimuth, elevation)` around `target`, kept strictly synchronized with `m_position`, supporting pole-safe `setFromPose(...)` with orthonormalized basis vectors and **exact authored USD camera roll preservation** (`m_cameraHasAuthoredUp`).
- **Exact `UsdGeomCamera` `fovY` & Roll Contract (`Application::selectSceneCamera`):** Always applies the exact authored vertical FOV `cam.fovYDegrees` (`2 * atan(verticalAperture / (2 * focalLength))`, clamped `[10°, 150°]`, never `max(fovY, fovX)`) and preserves authored subtle USD camera roll (e.g., ALab `renderCam` `fovY = 52.87°`, `0.80°` roll) verbatim on camera select and `Home` reset, while smoothly leveling `setUp({0, 1, 0})` once the user initiates interactive Maya `Tumble` orbit.
- **Exact Autodesk Maya Navigation Conventions:**
  - **Tumble / Orbit (`Alt+LMB` or plain `LMB`):** `dx > 0` decreases azimuth (rotates object front right), `dy > 0` increases elevation (tilts front down), `dy < 0` decreases elevation (tilts front up); gimbal-safe elevation clamp `[-89.5°, +89.5°]`; interactive tumble locks world `+Y` up so 360° orbit stays level.
  - **Track / Pan (`Alt+MMB` or plain `MMB`):** Exact Maya 1:1 screen-space pixel tracking (`2 * radius * tan(fovY / 2) / max(viewportHeight, 1)`).
  - **Dolly / Zoom (`Alt+RMB` or plain `RMB` + Scroll Wheel):** Exponential scaling `radius *= exp(-(dx + dy) * 0.004f)` (drag right/down or scroll up = zoom in; drag left/up or scroll down = zoom out) with clamped min/max radius bounds.
  - **Framing & Reset:** `F` / `A` invokes `frameBounds()` on scene geometry (tested across 1 mm miniature to 1 km scenes); `Home` resets to the active authored `UsdGeomCamera` (restoring exact `fovY` and authored roll).
- Vulkan clip-space projection (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, inverted clip Y, finite/safe aspect & near/far guards).

### 3.3 Application Lifecycle, Resize & Input Isolation (`src/app/`)
- **CLI, Production Diagnostics & Cross-Platform Path Resolution (`src/app/cli_options.{hpp,cpp}`, `application.cpp`, `main.cpp`):** `usd_vk::parseCommandLineArgs(...)` parses all 33 CLI options using strict `std::from_chars` / `errno == ERANGE` + `std::isfinite` validation (rejecting leading whitespace/signs/overflows, flag-swallowing on `--screenshot`/`--exr-out`, and duplicate positional scene arguments; `CliOptions::startFrame` is `double`), returning non-zero exit code `1` on explicit `--scene` / `--headless` load failure. `Application` emits structured `[Diagnostics]` summaries covering prototypes, instances, triangles, textures/UDIMs, texture/geometry/BLAS/total VMA VRAM, peak RSS, steady-state `avgFrame` + `firstFrame`, per-pass `GpuProfiler` breakdowns (`gpuTotal=XX.XX ms [Culling=..., GBuffer=..., HiZ=..., SurfaceCache=..., LumenGather=..., Denoise=..., Tonemap=...]`), and `validationErrors`. Cross-platform executable discovery uses `/proc/self/exe` (Linux), `GetModuleFileNameA` (Windows), and `_NSGetExecutablePath` (macOS) so shaders and USD assets resolve cleanly directly from the repository root.
- **Unified Timeline Playback & Paused No-Op Guard:** `usd_vk::Application` delegates frame stepping, looping, speed (`[-10, 10]` finite-guarded), pausing, and `double` timecode mapping directly to `usd_vk::AnimationPlayer` (single source of truth, NaN/Inf-safe), guarding `Scene::updateAnimationAtTimeCode()` against unchanged timecodes when paused (`~19 ns` early-out vs. `~158 ms` full USD re-evaluation on production scenes).
- **ImGui Mouse & Keyboard Isolation:** Viewport drags never start when `io.WantCaptureMouse` is true; an active viewport drag continues smoothly across ImGui panels and always ends cleanly on button release (zero drag-start or cursor-re-entry jumps via `glfwSetCursorEnterCallback`). Keyboard shortcuts (`Space`, `F`, `A`, `Home`, `Left`, `Right`, `Esc`) check `io.WantTextInput || ImGui::IsAnyItemActive()` so ImGui keyboard navigation never steals viewport hotkeys on startup.
- **Real-Time Dynamic Viewport Resize:** Configures `GLFW_RESIZABLE=GLFW_TRUE` and registers both `glfwSetFramebufferSizeCallback` and `glfwSetWindowRefreshCallback` (with a re-entrancy guard) so dragging window borders continuously redraws the Vulkan viewport in real time without black flicker or stalling, while `0×0` minimize/restore pauses swapchain presentation cleanly and recovers without errors.
- **Async-Signal-Safe Shutdown & Reverse Teardown:** POSIX `SIGINT`/`SIGTERM` and Windows `SetConsoleCtrlHandler` signal only lock-free `std::atomic<bool>` (`Application::requestGlobalShutdown()`). Teardown executes strictly in reverse dependency order: `device.waitIdle()` → `ImGuiRenderer` → `ImGuiContext` → `Renderer` → `VulkanContext` → `glfwDestroyWindow` → `glfwTerminate`.
- **Deterministic GUI Test Hooks:** Exposes `simulateMouseButton`, `simulateCursorPos`, `simulateScroll`, `simulateKey`, `simulateFramebufferResize`, `stepSingleFrame`, and `setIniPersistenceEnabled(false)` for the 10-scenario human-mimicking `usd_vk_gui_tests` suite.

### 3.4 Dear ImGui `v1.93.1` (`src/ui/`)
- **`ImGuiContext` & `ImGuiRenderer` Safety, Gamma & HiDPI:** `ImGuiContext` stores an opaque `void* m_context` guarded with `SetCurrentContext`/null checks across all lifecycle calls, automatically applies **sRGB → Linear style color conversion (`srgbToLinearChannel`)** when bound to an sRGB swapchain (`srgbLinearized=yes`, preventing washed-out UI gamma), and applies `ImGui_ImplGlfw_GetContentScaleForWindow()` to `ScaleAllSizes` / `FontScaleDpi` for crisp HiDPI rendering. `ImGuiRenderer` uses `ImGui_ImplVulkan_InitInfo::PipelineInfoMain` sharing the renderer's active swapchain render pass; `onSwapchainRecreated()` handles both `MinImageCount` and `ImageCount` changes (re-initializing `ImGui_ImplVulkan`, resetting `m_descriptorPool`, and re-uploading dynamic font/UI textures immediately so active `ImDrawData` remains valid).
- **Deferred UAF-Free Callbacks & Hardened Controls (`usd_vk::ImGuiUI`):**
  - **Deferred Menu & Outliner Dispatch:** `USD Variants`, `Scene Cameras`, `Reset / Frame Camera`, `Exit`, and `Scene Outliner` (`m_primSelectCallback`, `m_primVisibilityCallback`, `m_frameBoundsCallback`, `m_resetCameraCallback`) are queued by value during menu/hierarchy traversal and dispatched strictly *after* `ImGui::EndMainMenuBar()` / `ImGui::End()` finishes iterating `m_variantSets` and `m_hierarchy` — eliminating use-after-free when callbacks trigger scene/variant reloads.
  - **Clamped Controls & Input Hygiene:** All `SliderFloat`/`SliderInt`/`DragFloat` widgets use `ImGuiSliderFlags_AlwaysClamp` + finite `std::clamp` (eliminating Ctrl+Click `-1 → UINT_MAX` wraparound); `PlaybackControls` uses `NoNavFocus | NoNavInputs | AlwaysAutoResize` + responsive slider width (removing the invisible dead-zone); `IGFD::FileDialog` singleton closes cleanly on `Cancel`/`X`/`Load`/`~ImGuiUI()` with a 4096-byte path buffer and never pollutes recent files on failed loads.
  - **Panels & Tools:** Menu Bar + File Loader (`Ctrl+O` + `ImGuiFileDialog v0.6.8` for `.usd/.usda/.usdc/.usdz/.mtlx`), **Scene Outliner** (cascading visibility + frame bounds), **Skeleton Joint Inspector** (joint hierarchy + CPU/GPU skinning toggle), **GPU Timestamp Profiler & Telemetry Overlay** (`GpuProfiler` + culling + VRAM residency), and **Render / GI / Upscaling / Hot-Reload / Variants / Cameras / Playback** controls (dynamically listing available `DLSS`/`FSR`/`XeSS` backends).

---

## 4. Vulkan `1.3/1.4` Rendering Foundation (`src/render/`)

### 4.1 `usd_vk::VulkanContext` & Feature Negotiation
- Negotiates **Vulkan 1.3 / 1.4** (`vk::enumerateInstanceVersion`) against `Vulkan-Headers`/`Vulkan-Hpp`/`Vulkan-Loader v1.4.370` and LunarG Vulkan SDK `1.4.370.0`.
- Enables `VK_LAYER_KHRONOS_validation`, `VK_EXT_debug_utils`, and `VkDebugUtilsMessengerEXT` with atomic error counting (`getValidationErrorCount()`) when `USD_VULKAN_ENGINE_VALIDATION=1` and `--no-validation` is not set.
- Scans all queue families without premature exit to discover a **dedicated async compute queue family** (`eCompute && !eGraphics`, e.g., family 2 on RTX 3080) with automatic graphics-queue fallback (`getComputeQueue()`, `hasDedicatedComputeQueue()`), plus timestamp query period and valid bits (`getTimestampPeriodNs()`, `getGraphicsTimestampValidBits()`).
- Enables modern `PhysicalDeviceFeatures2` features safely when supported:
  - Core Vulkan 1.2/1.3: `bufferDeviceAddress`, Vulkan 1.2 descriptor indexing (`shaderSampledImageArrayNonUniformIndexing`, `descriptorBindingPartiallyBound`, `descriptorBindingSampledImageUpdateAfterBind`, `runtimeDescriptorArray`) with runtime `getMaxBindlessTextures()` clamped to `kMaxBindlessTextures` (`8192` on RTX 3080), `scalarBlockLayout`, `dynamicRendering`, `synchronization2`, `maintenance4`, **`shaderDemoteToHelperInvocation`** (required by Vulkan 1.4.370 SPIR-V validation for fragment `discard` / helper-lane derivative safety), `fillModeNonSolid`, `multiDrawIndirect`, `drawIndirectFirstInstance`, `drawIndirectCount`, `timelineSemaphore`.
  - Hardware Ray Tracing: `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`, `VK_KHR_spirv_1_4`, `VK_KHR_shader_float_controls`.
  - macOS MoltenVK Portability (`#ifdef __APPLE__`): `VK_KHR_portability_enumeration` (`eEnumeratePortabilityKHR`) + `VK_KHR_portability_subset`.

### 4.2 VMA Resources, Zero-Leak Lifecycle, Dynamic Resize & Synchronization
- **VMA (`v3.5.0`) & Zero-Leak Resource Lifecycle:** Unified allocation across vertex/index/storage/uniform/indirect/acceleration-structure buffers and `TextureManager` 2D/3D/BCn images. `TextureManager::evictUnreferenced(usedSlots)` and `resetToDefaults()` recycle freed bindless slots and overwrite descriptors on shrink; `AccelStructureManager` frees transient `m_scratchBuffer` post-build and destroys old TLAS/BLAS prior to VB/IB reallocation; `MaterialPipelineCache` uses RAII shader modules, persists `.meta` reflection sidecars, and clears `m_gbufferPipelines` on swapchain recreate and scene unload — verified at exact **`0` leaked VMA allocations (`+0.00 MiB`)** across 15-cycle swapchain resizes, `0×0` minimizes, and live USD variant switches.
- **Vulkan Safety Guards:** `VulkanContext` guards debug-messenger `pNext` attachment on `hasDebugUtils` and serializes its single-time command pool with a mutex; `VulkanSwapchain` queries supported `compositeAlpha` flags and preserves depth `eStore`; `VulkanBuffer` guards `offset + size` wraparound and null mappings.
- **Swapchain & Dynamic Resize Lifecycle (`VulkanSwapchain`, `Renderer::handleResize` / `recreateSwapchain`):**
  1. Detects resize events (`glfwSetFramebufferSizeCallback`, `eErrorOutOfDateKHR`, or mismatched extent on `eSuboptimalKHR`).
  2. Handles `0×0` minimized framebuffers cleanly by pausing rendering without destroying persistent state until restored.
  3. Waits idle, recreates `VulkanSwapchain` (`glfwGetFramebufferSize()`, `eExclusive`/`eConcurrent` queue sharing, `D32_SFLOAT` depth), calls `LumenGIPipeline::resize()` (preserving `m_gbufferRenderPass` while recreating all G-Buffer MRTs, depth, Hi-Z pyramid, denoiser ping-pong, HDR color targets, framebuffers, tonemap pipeline, and descriptor sets + resetting temporal history), calls `TemporalUpscaler::resize()` (syncing internal render extent vs display extent), calls `ImGuiRenderer::onSwapchainRecreated()`, and updates `usd_vk::Camera` viewport/aspect ratio.
- **Frame Synchronization:** `MAX_FRAMES_IN_FLIGHT` command buffers + in-flight fences, `imagesInFlight` tracking, **per-swapchain-image** render-finished semaphores (`VUID-00067` safe), and Vulkan 1.2 timeline semaphores (`AsyncComputeSync`) for cross-queue compute/graphics overlap.

### 4.3 Shaders, Live Hot-Reload & Multi-Threaded Recording
- Build-time GLSL → SPIR-V compilation via `glslc --target-env=vulkan1.3` with Ninja depfiles (`-MD -MF`) across all **17 compiled shader entrypoints** (20 files total under `src/shaders/`).
- Runtime in-process GLSL → SPIR-V compilation via `usd_vk::ShaderCompiler` (`shaderc::Compiler`, zero shell `popen()`) and `usd_vk::MaterialXCompiler` + `usd_vk::MaterialPipelineCache`.
- **Live Shader Hot-Reload Watcher (`Renderer::setShaderHotReloadEnabled`, `pollShaderHotReload`):** Polls `src/shaders/**/*.{vert,frag,comp,glsl}` (~0.25 s cadence), recompiles modified shaders via in-process `shaderc`, atomically rebuilds affected graphics/compute pipelines after `waitIdle()`, and retains the previous working pipeline cleanly on invalid-GLSL syntax errors.

---

## 5. Hybrid Hardware-RT Lumen-Style GI & GPU Scalability Pipeline (`src/render/gi/`)

The default rendering path (`usd_vk::RenderMode::LumenGI`, `--render-mode lumen`) combines Hybrid Hardware-RT Lumen-style Global Illumination with GPU-driven culling, compute skinning, live MaterialX specialization, 3D volumetrics, temporal upscaling, async compute, multi-threaded command recording, and Vulkan GPU timestamp profiling:

```mermaid
flowchart LR
    USD["OpenUSD Scene\n(RenderPurposeMode, Meshes,\nRibbon/Tube Curves, Points,\nVolumes, Geocaches, UsdSkel)"] --> Bridge["SceneGpuBridge & TextureManager\n(8192 Bindless + Sampler Dedup,\nGPU UDIM 1001..1120, Unified VB/IB,\nBC7/BC4/BC6H, Tiled EXR + ACEScg)"]
    Bridge --> Skin["Compute Skinning + Dynamic Geocache\nIn-Place VB & UPDATE_KHR BLAS Refit\n(GpuSkinner + AccelStructureManager)"]
    Skin --> Cull["GPU Frustum Culling\n(GpuFrustumCuller: frustum_cull.comp\n-> vkCmdDrawIndexedIndirectCount)"]
    Cull --> P1["Pass 1: Deferred 5-MRT G-Buffer\n+ UDIM textureGrad + TAAU Mip Bias\n+ Glass effTrans (gbuffer + Live MtlX)"]
    P1 --> P2["Pass 2: Hi-Z Min/Max\nDepth Pyramid\n(gi/hiz_build.comp)"]
    Skin --> P3["Pass 3: Persistent 256K 5 cm\nCore-Bounds Voxel Surface Cache\n(gi/surface_cache_update.comp)"]
    P1 --> P4["Pass 4: Hybrid Direct + GI Gather\nOpenPBR v1.1.2 + Full-Sweep RIS +\nshadowLink + 8-Bounce Snell Glass\n+ Backlit Skylights (lumen_gather)"]
    P2 --> P4
    P3 --> P4
    P4 --> P5["Pass 5: Jitter-Compensated Denoiser\n+ 4-Pass A-Trous w/ Clear-Glass Bypass\n(lumen_denoise + lumen_atrous .comp)"]
    P5 --> P6["Pass 6: 3D Volumetric Raymarch\n(VolumetricPass:\nvolumetric_raymarch.comp)"]
    P6 --> P7["Pass 7: Temporal Upscaler\n(TemporalUpscaler: TAAU + Fixed RCAS /\nDLSS-FSR-XeSS Hook)"]
    P7 --> P8["Pass 8: ACES / AgX / None Tonemap\n(tonemap.{vert,frag})\n-> sRGB Swapchain + ImGui"]
```

### Subsystem Breakdown

1. **Scene GPU Bridge, 8192 Bindless Textures, GPU Multi-UDIM & Unified Single-VB Geometry (`src/render/gi/scene_gpu_bridge.{hpp,cpp}`):**
   - Converts `Scene::getMaterials()` (`UsdMaterialData`, including `isDielectricGlass`, `isAlphaCutout`, `isBacklitTranslucent` → `kOpenPBRFlagBacklitTranslucent` bit 6, `useVertexColor` → `kGiMatFlagUseVertexColor` bit 5, auto-synthesized fur/knit `kGiMatFlagFuzzTintAlbedo` bit 7, per-slot `UsdUVTexture` channel swizzles in bits `8..17`, and OpenUSD `BasisCurves` provenance `kGiMatFlagBasisCurves = 1u << 18`) into `usd_vk::OpenPBRParams` and uploads the 240-byte `GpuOpenPBRMaterial[]` SSBO.
   - **8192 Bindless Textures, Zero-Leak Eviction & `VkSampler` Deduplication:** Raises `kMaxBindlessTextures` to **`8192`** (clamped to `VulkanContext::getMaxBindlessTextures()`), uses `ePartiallyBound | eUpdateAfterBind` on Set 0 binding 5 with GLSL `nonuniformEXT(...)`, skips redundant descriptor rewrites when texture count is unchanged, calls `TextureManager::evictUnreferenced(usedSlots)` / `resetToDefaults()` on reload/variant switch (0 leaked allocations), and deduplicates samplers in `TextureManager::m_samplerCache` (~3 samplers for 4,675+ production textures, staying well under RTX 3080's `maxSamplerAllocationCount = 4000`).
   - **True GPU Multi-UDIM Table (`1001..1120`):** Uploads 496-byte `GpuUdimTableEntry` (`tileSlots[120]` + `fallbackSlot`) on Set 0 binding 6 and packs UDIM sets into `texIndices0/1` via bit 30 (`0x40000000`, preserving the 240-byte `GpuOpenPBRMaterial` layout). `gbuffer.frag` computes `dFdx(inUV)` / `dFdy(inUV)` in uniform control flow prior to branches/`discard`/`fract(uv)`, scales derivatives by TAAU `renderScale` (`ubo.flags.w` bits `8..23`, exact `log2(renderScale)` hardware mip-LOD bias), and samples via `sampleSceneTextureGrad()` (`textureGrad` + `eClampToEdge` per tile for seam-free mips); RT gather and surface-cache compute passes call `sampleSceneTexture()`.
   - **50% Static Geometry VRAM Reduction (Unified Merged VB/IB BLAS/BDA) & Compact Per-Vertex `prevDynamicPos` BDA:** All static prototypes share ONE unified `m_mergedVertexBuffer` + `m_mergedIndexBuffer` (`GpuVertex::colorPad.a` packs signed ribbon half-widths `±radius`, `0.0` for meshes/tubes), with BLAS builds and RT `GpuSubMeshRef` `vertexBDA`/`indexBDA` offsetting directly into the merged buffers (zero duplicate per-prototype vertex/index buffers) and strict 1:1 filtering of `< 3`-index submeshes vs BLAS `geomId`. Dedicated per-mesh VBs are allocated only for GPU-skinned meshes. For dynamic geocache/curve prototypes (`isDynamicGeocache`), `SceneGpuBridge` maintains a compact device-local BDA buffer `m_prevDynamicPosBuffer` storing previous-frame `vec4(localPos, signedHalfWidth)` (0 B on static scenes), staged alongside updated `GpuVertex` slices in the same single-time upload and bound through `GpuInstanceData::prevVertMeta` (`160 B` total, synced in `MaterialXCompiler`). A pause catch-up guard in `syncScene()` immediately clears `prevVertMeta.xy -> 0` on the first paused/static frame so zero stale per-vertex velocity persists.
   - Uploads all 6 `UsdLux` light types (`GpuLight` 144 B: physical `mpu²`-scaled intensity, `DomeLight` orthonormal `domeWorldToLocal`, `UsdLux` `shadowLink` exclusion masks in `domeRotRow0.w`, `twoSided`/`treatAsPoint`/`treatAsLine` flags in `domeRotRow1.w`, shaping cone in `domeRotRow2.w`), packs `kGpuInstFlagEmissive` (`1u << 0`), `kGpuInstFlagBasisCurves` (`1u << 1`), and `shadowExcludeGroupMask` (`bits 8..15`) into `GpuInstanceData::meta.w`, delegates MaterialX procedural baking to `MaterialXCompiler::bakeProceduralMaps(...)` (zero `<MaterialX*>` includes in `src/render/`), and compiles live MaterialX G-Buffer pipelines via `MaterialXCompiler::compileGBufferShader` + `MaterialPipelineCache::getOrCreateGBufferPipeline` (`--mtlx-live-shaders`).
   - Tracks three distinct revision counters: `Scene::getGeometryRevision()` (structural vertex/index/BLAS rebuild), `Scene::getDynamicVertexRevision()` (in-place constant-topology geocache/fur vertex streaming + BLAS refit only), and `Scene::getTransformRevision()` (instance SSBO + TLAS + `prevTransform` motion vectors only).
2. **Ring-Buffered GPU Compute Skinning, Dynamic Geocache Streaming & Hardware `shadowLink` TLAS (`gpu_skinning.{hpp,cpp}`, `accel_structure.{hpp,cpp}`, `gi/skel_skin.comp`):**
   - `usd_vk::GpuSkinner` uses per-frame **ring-buffered** joint matrices + BLAS/TLAS update scratch buffers (`--gpu-skinning`), mirrors skinned vertices into merged buffers, emits compute → vertex-input / fragment / AS-build barriers, and triggers a **same-frame `recordTLASUpdate()`** right after `refitPrototypeBLAS()`.
   - **Dynamic Geocache & Fur In-Place Playback:** Constant-topology animated meshes and `Ribbon` `UsdGeomBasisCurves` (`mesh.isDynamicGeometry() == true`, updated in parallel on CPU via `pxr::WorkParallelForN`) are built with `eAllowUpdate | ePreferFastBuild` BLASes inside the unified merged VB. On `dynamicVertexRevision`-only updates, `SceneGpuBridge` streams ONLY dirty dynamic vertex slices via a persistent staging buffer and invokes `AccelStructureManager::refitPrototypeBLAS()` (`UPDATE_KHR`) — skipping static VB/BLAS rebuilds, `rebuildMaterials()`, `SurfaceCache` clears, and temporal history wipes.
   - **Hardware 8-Bit `shadowLink` TLAS Masks (`AccelStructureManager`):** Maps up to 8 `UsdLux` `shadowLink:excludes` equivalence classes into hardware TLAS instance cull masks (`0x80u` default unexcluded; single-group exclusion bits `0..6` skipped directly in RT-core hardware; multi-group instances candidate-filtered in `gi_rt_helpers.glsl`). Static opaque submeshes remain opaque for full RT-core traversal speed while dielectric-glass, backlit-skylight, and alpha-cutout submeshes clear the opaque flag. Cleanly bypassed when `--no-rt` is set or RT is unsupported.
3. **Ring-Buffered GPU Frustum Culling & Indirect Multi-Draw (`gpu_culling.{hpp,cpp}`, `gi/frustum_cull.comp`):**
   - `usd_vk::GpuFrustumCuller` uses **ring-buffered** indirect command, draw-count, and descriptor buffers (with `CONCURRENT` sharing for dedicated async compute, WAR pre-barriers, `waitIdle()` before `uploadInstances`, and `atomicMin(maxDrawCount)` clamping in `frustum_cull.comp`), uploads 48-byte std430 `GpuCullInstance` AABBs (respecting `SceneInstance::visible`), extracts Vulkan `[0,1]` Gribb-Hartmann frustum planes, and drives `vkCmdDrawIndexedIndirectCount` (default ON when supported; `--no-gpu-culling` disables).
4. **Deferred G-Buffer, Hi-Z, 5 cm Core-Bounds Surface Cache, Zero-Flicker Hybrid Gather & Jitter-Compensated 4-Pass Denoiser (`lumen_gi_pipeline.{hpp,cpp}`):**
   - **Deferred G-Buffer (`gbuffer.{vert,frag}` + aligned live MaterialX pipelines):** 5 MRT attachments + `D32_SFLOAT` depth capturing world position/depth, normals/roughness (with `gl_FrontFacing` mirrored-scale fix, zero-scale `inverse(mat3)` guards, and screen-space **Kaplanyan/Toksvig geometric specular AA** via unconditional `dFdx(N)`/`dFdy(N)` on opaque non-curve geometry), albedo/metalness (encoding signed per-texel dielectric glass `-effTrans` into `RGBA16F` `outAlbedoMetal.a`), emissive/materialID (packing `CURVE_MATID_BIT = 0x00800000u` via `packMatIdCurve()`), and jitter-free screen-space motion vectors (guarded against `prevClip.w <= 0` near-plane blowup and loading per-vertex previous positions via `GL_EXT_buffer_reference` `PrevPosBuffer` when `prevVertMeta.xy != 0`). For `BasisCurves` ribbons (`kGpuInstFlagBasisCurves && abs(colorPad.a) > 1e-6`), `gbuffer.vert` recovers exact local centerlines (`cross(faceNormal, tangent) == +sideAxis`), performs camera-facing ribbon billboarding with a conservative sub-pixel footprint floor (`min(0.28 * worldPx, worldRadius * 1.35)`), computes unjittered motion from `worldCenter`/`prevWorldCenter` (zero billboard orbit velocity), and `gbuffer.frag` outputs smooth **Kajiya-Kay cylindrical normals** `normalize(V - T * dot(V, T))`. Guards vertex-color multiplication behind `kGiMatFlagUseVertexColor` and applies `log2(renderScale)` TAAU derivative mip bias.
   - **Hi-Z Depth Pyramid (`gi/hiz_build.comp`):** Min/max hierarchical depth mipmaps with odd-extent conservative rounding for current-frame screen-space tracing.
   - **Persistent 256K 5 cm Core-Bounds 6-Face Voxel Surface Cache (`gi/surface_cache_update.comp`):** Computes core scene bounds excluding giant skydomes (e.g., ALab `7000 m → 9.29 m coreSpan`, **`cellSize = 0.05 m`** instead of room-wide voxels), enforces Pass-3a-only cell seeding (`0xFFFFFFFFu` in-flight skip, zero Pass-3b write races), uses **`0xFFFFFFFEu` tombstone eviction** to keep linear-probing chains intact, skips glass (`albMet.a < 0`) and `BasisCurves` pixels/hits (`unpackIsCurvePixel`, `hit.isCurve`), lowers steady-state EMA to **`max(1/N, 0.05)`**, evaluates deterministic distant + top-1 + full-sweep local RIS (`N <= 128`), and traces 2×2 stratified bounces with `domeExMask`, warm backlit skylight bounce, and deterministic secondary curve shading.
   - **Zero-Flicker Hybrid Direct + GI Gather (`gi/lumen_gather.comp` & `gi/lumen_gather_fallback.comp`):**
     - **Deterministic Sun + Top-2 Key Lights + Full-Sweep Local RIS (`0.0%` Miss Rate):** For `<= 6` lights evaluates all lights exactly; for multi-light production scenes (`> 6` lights, `gi_rt_helpers.glsl`) deterministically evaluates all `DistantLight`s + top-2 brightest local key lights (with R2 low-discrepancy jitter) and performs a **`K=2` full-sweep RIS pass over all remaining local lights when `lightCount <= 128`** (eliminating candidate-miss flicker from `54.4% → 0.0%`, inside single-site `[[dont_unroll]]` loops). Applies soft-knee firefly clamping (`indirectSpec > 24.0`, `directLight > 40.0`) strictly in `lumen_gather.comp`.
     - **Curve-Aware Primary & Deterministic Secondary RT Shading (`gi_rt_helpers.glsl`, `lumen_gather.comp`):** `traceClosestHit` tags `hit.isCurve` from `kGpuInstFlagBasisCurves` / `kGiMatFlagBasisCurves` and reconstructs Kajiya-Kay cylindrical normals on ribbon hits. Primary curve pixels use view-aligned micro-offsets with tuft-span `tMinShadow = 0.025 m` and `tMinGI = 0.018 m`, skip SSGI Hi-Z (and reject SSGI hits landing on curve pixels), clamp grazing Zeltner sheen `NdotV >= 0.12`, and bypass noisy 1-spp GGX rays on rough fur (`specRough >= 0.70, metalness < 0.1`) in favor of smooth hemisphere directional albedo. Secondary curve hits in `shadeHardwareHit()` and Surface Cache Pass 3b evaluate deterministic distant + top-2 key lighting (`deterministicOnly = true`, `tMinShadow >= 0.025 m`, `0.75` multiple-scattering + clamped ambient fill) with zero stochastic RIS roulette, extinguishing glossy reflection puddles beneath fur.
     - **8-Bounce Snell Refractive Glass & Backlit Translucent Skylights:** Closed solid refractive glass (`geometryThinWalled = false`) runs an **8-bounce Snell refraction loop** (`tEps <= 2e-4`, `det(mat3(inst.model)) < 0` `frontFace` flip, Beer-Lambert edge tint, TIR rim glint, post-loop `shadeHardwareHit`, unscaled by `giIntensity`). Backlit translucent skylights (`kOpenPBRFlagBacklitTranslucent = 1u << 6`) transmit warm amber sunlight (`0.45..0.60`, `(1.04, 0.90, 0.70)`) through partial-opacity panels while opaque beams block 100%, paired with `-geoN` thin-walled backlit scattering (`0.62`, `(1.0, 0.88, 0.66)`).
     - **Current-Frame SSGI Hi-Z, OpenPBR Fuzz Tint & QMC Specular:** `traceScreenSpaceHiZ`/`Fallback` traces against the current frame's `viewProj`/`hizPyramid` and reprojects hits via `prevViewProj` into `prevLitHdr`; specular/clearcoat VNDF uses QMC `lowDiscrepancyXi`; `kGiMatFlagFuzzTintAlbedo` (`1u << 7`) tints auto-synthesized fur/knit sheen from sampled `albMet.rgb` (`mix(albMet.rgb, 1.0, 0.12)`) using strictly indoor `indirectDiffIrrad * OPENPBR_INV_PI` (zero unoccluded outdoor sky sparkle). Combines all 8 OpenPBR `v1.1.2` lobes (`openpbr_bsdf.glsl`) with `VK_KHR_ray_query` 4-spp gather and clean `--no-rt` fallback.
   - **Jitter-Compensated Curve-Aware Spatiotemporal Denoiser + 4-Pass À-Trous (`gi/lumen_denoise.comp`, `gi/lumen_atrous.comp`):**
     - `lumen_denoise.comp` performs exact Halton `jitterParams` (`currJitterUV`/`prevJitterUV`) reprojection with 2×2 bilateral disocclusion fallback, dedicated direct-light temporal accumulation (`m_accumDirect[2]`), sparse-support std-dev flooring (`nCount < 4`), curve-aware reprojection (`unpackIsCurvePixel`, 4-tap 1-px cross fallback & relaxed 5×5 stats), static 5×5 glossy specular variance stats with converged-history floor, neighborhood sigma outlier clamping (`m1 + sigma * 3.0 / 3.5`), conservative variance z-score history guarding, and scene-scaled camera-cut resets (`max(1.25 * extent, 15 m)` or `> 45°` view-dir turn).
     - `lumen_atrous.comp` runs a **4-pass** edge-stopping À-Trous filter (`stepSizes = {1, 2, 4, 8}`) with albedo + shading-normal edge-stopping, **disables À-Trous blur completely on smooth clear glass** (`cRough < 0.12 && cTransWeight > 0.15`), runs full 4-step symmetric specular À-Trous on glossy opaque surfaces (`cRough >= 0.08`, bypass `< 0.05`), applies curve-aware weights (`pow(dot, 4)`, `stepSize <= 2` direct filter) strictly on curve pixels, and composites crisp post-denoise emissives into linear HDR `R16G16B16A16_SFLOAT`.
5. **3D Volumetric Raymarching (`volumetric_pass.{hpp,cpp}`, `gi/volumetric_raymarch.comp`):**
   - Uploads `SceneVolume` density/emission grids into `R16_SFLOAT` 3D VMA images and performs depth-aware ray-AABB 32-step jittered Beer-Lambert extinction + 6-step light self-shadowing + Henyey-Greenstein phase scattering + emissive glow directly into the linear HDR buffer prior to upscaling/tonemapping.
6. **Curve-Aware Temporal Super-Resolution Upscaler (`temporal_upscaler.{hpp,cpp}`, `gi/temporal_{upscale,rcas}.comp`):**
   - Supports `UpscalerBackend::{None, BuiltinTAAU, DLSS, FSR, XeSS}` (`--upscaler taau --upscale-scale 0.67`). Applies 16-phase Halton `(2,3)` projection jitter, jitter-free motion vectors, 3×3 closest-depth velocity dilation, 5-tap Catmull-Rom bicubic history reconstruction with tightened `exp(-3.6 * d2)` current-sample kernel, tone-weighted YCoCg 3×3 variance clipping, disocclusion reset, explicit nearest-sampled `uEmissiveMatId` (`CURVE_MATID_BIT`) curve mask + 3×3 normal-incoherence/thin-strand detector modulating `gaussSharpness`/`varianceGamma`/`clipBoost`/confidence decay and full 16-phase accumulation on static curves (zero softening on flat walls/chalkboard/text), and fixed HDR-safe impulse-clamped FidelityFX RCAS sharpening (`temporal_rcas.comp`, `(1.0 - mx4)`).
7. **Multi-Threaded Recording, Async Compute & GPU Profiling (`command_pool_ring.{hpp,cpp}`, `gpu_profiler.{hpp,cpp}`):**
   - `usd_vk::ThreadedCommandRecorder` (`--mt-recording`): `std::jthread` worker pool with per-worker per-frame `vk::CommandPool` and `std::vector<uint8_t> workerSucceeded` tracking.
   - `usd_vk::AsyncComputeSync` (`--async-compute`): Dedicated compute-queue submission synchronized with graphics via Vulkan 1.2 timeline semaphores and queue-family ownership barriers.
   - `usd_vk::GpuProfiler`: Vulkan hardware timestamp queries with `markFrameSubmitted()`/`cancelFrame()` lifecycle safety instrumenting all 11 passes (`Skinning`, `Culling`, `GBuffer`, `HiZ`, `SurfaceCache`, `LumenGather`, `Denoise`, `Volumetrics`, `Upscale`, `Tonemap`, `ImGui`), displayed live in the ImGui overlay and appended to headless/CLI `[Diagnostics]` logs.
8. **HDR Tonemapping (`tonemap.{vert,frag}`) & Pre-ImGui Capture:**
   - Applies selectable **ACES**, **AgX**, or **None** tonemapping (or 9 debug views) into the `B8G8R8A8_SRGB` swapchain (single hardware sRGB encode; zero double gamma) prior to ImGui overlay. Exposes pre-ImGui `captureLinearHDR()`, `captureTonemappedRGBA8()`, `saveScreenshotPNG()`, and `saveScreenshotEXR()`.
   - Render modes (`usd_vk::RenderMode`): `LumenGI` (default), `OpenPBR`, `Solid`, `Wireframe`.

---

## 6. Further Documentation

- [`doc/usd_and_materials.md`](usd_and_materials.md) — OpenUSD extraction (meshes, curves, points, volumes, `UsdSkel`, USDZ), MaterialX live G-Buffer ShaderGen, 8-lobe OpenPBR BSDF, and BC7/BC6H/UDIM `TextureManager`.
- [`doc/building.md`](building.md) — Rocky Linux 9.9 + cross-platform `CMakePresets.json` (Linux/Windows/macOS) + Wayland + GitHub Actions CI build guide.
- [`doc/testing.md`](testing.md) — 6/6 CTest suites (including 10-scenario human-mimicking `usd_vk_gui_tests`), `usdchecker --strict`, radiometric verification, and Tier-1/Tier-2 datasets.
- [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md) — Complete Tier-1 (Scenes 01–06) and Tier-2 dataset catalog.
- [`doc/FORENSIC_AUDIT.md`](FORENSIC_AUDIT.md) — Historical baseline `a9a126d` forensic audit & Sections 7–9 complete remediation summary.
- [`doc/reference/`](reference/beginners_guide.md) — General graphics-engineering companion study notes.
