# `usd_vulkan_engine` Architecture

This document describes the concrete software and GPU rendering architecture of `usd_vulkan_engine` (C++23, Vulkan `1.3/1.4`, OpenUSD `v26.11.1`, ASWF MaterialX `v1.39.6`, OpenPBR Surface `v1.1.2`). **100% of engine types across all `src/` modules reside strictly inside `namespace usd_vk`** (zero global-namespace engine symbols).

---

## 1. Repository & Module Layout

```text
usd_vulkan_engine/
├── CMakeLists.txt                Root C++23 build, platform flags (Linux/Win/macOS/Wayland) & CPM v0.43.2 pins
├── CMakePresets.json             6 cross-platform Ninja/C++23 presets (gcc15-release/debug, linux-gcc-release,
│                                 msvc-release/debug, macos-release)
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
│   │                             SceneInstance, SceneLight (5 UsdLux + twoSided CylinderLight), SceneCamera,
│   │                             SceneVolume, SkelInfo, GpuSkinnedMeshData, SceneHierarchyNode,
│   │                             SceneVariantSetInfo, SkeletonInspectorData
│   ├── animation/                Unified timecode-aware usd_vk::AnimationPlayer
│   ├── material/                 OpenPBRParams, 240 B GpuOpenPBRMaterial, MaterialXCompiler (VkShaderGenerator +
│   │                             UsdVkGBufferShaderGenerator + bakeProceduralMaps), Material, stb/tinyexr I/O
│   ├── camera/                   Autodesk Maya spherical orbit usd_vk::Camera (Vulkan [0,1] depth + Y-flip)
│   ├── render/                   VulkanContext (1.3/1.4 + shaderDemoteToHelperInvocation + 8192 bindless +
│   │   │                         async compute + MoltenVK), VulkanSwapchain, VMA buffers, ShaderCompiler,
│   │   │                         TextureManager (BC7/BC4/BC6H, tiled EXR, ACEScg, UDIM 1001..1120, sampler dedup),
│   │   │                         MaterialPipelineCache (live G-Buffer pipelines + SPIR-V disk cache), Renderer
│   │   └── gi/                   Hybrid Hardware-RT Lumen-style GI & GPU Scalability subsystem:
│   │                             gi_types.hpp (kMaxBindlessTextures=8192, GpuUdimTableEntry),
│   │                             scene_gpu_bridge.{hpp,cpp} (unified merged VB/IB + dynamic geocache),
│   │                             accel_structure.{hpp,cpp} (BDA BLAS + UPDATE_KHR refit),
│   │                             lumen_gi_pipeline.{hpp,cpp}, gpu_culling.{hpp,cpp}, gpu_skinning.{hpp,cpp},
│   │                             volumetric_pass.{hpp,cpp}, temporal_upscaler.{hpp,cpp},
│   │                             command_pool_ring.{hpp,cpp}, gpu_profiler.{hpp,cpp}
│   ├── shaders/                  20 GLSL 460 files (17 compiled SPIR-V stages via glslc + 3 shared libraries):
│   │   ├── openpbr_bsdf.glsl     Shared 8-lobe OpenPBR Surface v1.1.2 BSDF library
│   │   ├── basic.{vert,frag}     Baseline solid/wireframe stages (2)
│   │   ├── gbuffer.{vert,frag}   Deferred 5-MRT G-Buffer + UDIM textureGrad + glass effTrans + motion (2)
│   │   ├── tonemap.{vert,frag}   ACES / AgX / None linear HDR tonemap + 9 debug views (2)
│   │   └── gi/                   gi_common.glsl, gi_rt_helpers.glsl (RIS, glass RT transmittance, BDA) +
│   │                             11 compute stages: skel_skin.comp, frustum_cull.comp, hiz_build.comp,
│   │                             surface_cache_update.comp, lumen_gather.comp, lumen_gather_fallback.comp,
│   │                             lumen_denoise.comp, lumen_atrous.comp (4-pass), volumetric_raymarch.comp,
│   │                             temporal_upscale.comp, temporal_rcas.comp
│   ├── ui/                       Dear ImGui v1.93.1 (ImGuiContext, ImGuiRenderer, ImGuiUI + ImGuiFileDialog)
│   └── app/                      Application lifecycle, [Diagnostics] telemetry, GLFW callbacks, cli_options
├── data/                         Tier-1 git-committed synthetic USD/MaterialX suite (10 .usda + 1 .mtlx, 461.0 KiB)
├── scripts/                      setup_usd.sh, download_dependencies.sh, download_usd_test_assets.sh,
│                                 tailor_alab.py, bc_encode.cpp
└── tests/                        6 Catch2 v3.16.1 suites (164 cases: core, usd + alab_compat, material,
                                  render + scalable_tex_geo, lumen_gi, gui)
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
- `usd_vk::Camera` is parameterized by spherical coordinates `(radius, azimuth, elevation)` around `target`, kept strictly synchronized with `m_position` and supporting pole-safe `setFromPose(...)`.
- **Exact Autodesk Maya Navigation Conventions:**
  - **Tumble / Orbit (`Alt+LMB` or plain `LMB`):** `dx > 0` decreases azimuth (rotates object front right), `dy > 0` increases elevation (tilts front down), `dy < 0` decreases elevation (tilts front up); gimbal-safe elevation clamp `[-89.5°, +89.5°]`; level-horizon USD cameras lock world `+Y` up so 360° orbit stays level.
  - **Track / Pan (`Alt+MMB` or plain `MMB`):** Exact Maya 1:1 screen-space pixel tracking (`2 * radius * tan(fovY / 2) / max(viewportHeight, 1)`).
  - **Dolly / Zoom (`Alt+RMB` or plain `RMB` + Scroll Wheel):** Exponential scaling `radius *= exp(-(dx + dy) * 0.004f)` (drag right/down or scroll up = zoom in; drag left/up or scroll down = zoom out) with clamped min/max radius bounds.
  - **Framing & Reset:** `F` / `A` invokes `frameBounds()` on scene geometry (tested across 1 mm miniature to 1 km scenes); `Home` resets to the active authored `UsdGeomCamera`.
- Vulkan clip-space projection (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, inverted clip Y, safe aspect/near/far guards).

### 3.3 Application Lifecycle, Resize & Input Isolation (`src/app/`)
- **CLI, Production Diagnostics & Cross-Platform Path Resolution (`src/app/cli_options.{hpp,cpp}`, `application.cpp`, `main.cpp`):** `usd_vk::parseCommandLineArgs(...)` parses all 33 CLI options (including production scene/texture/purpose/curve flags `--scene`, `--camera <idx|name|path>`, `--frame`, `--purpose`, `--mat-purpose`, `--curves`, `--max-curve-verts`, `--max-tex-dim`, `--vram-budget-mb`, `--acescg-exr`, and widened `--exposure` `[1e-5, 1000.0]`) with `std::isfinite` / range validation. `Application` emits structured `[Diagnostics]` summaries covering prototypes, instances, triangles, textures/UDIMs, texture/geometry/BLAS/total VMA VRAM, peak RSS, steady-state `avgFrame` + `firstFrame`, per-pass `GpuProfiler` breakdowns (`gpuTotal=XX.XX ms [Culling=..., GBuffer=..., HiZ=..., SurfaceCache=..., LumenGather=..., Denoise=..., Tonemap=...]`), and `validationErrors`. Cross-platform executable discovery uses `/proc/self/exe` (Linux), `GetModuleFileNameA` (Windows), and `_NSGetExecutablePath` (macOS) so shaders and USD assets resolve cleanly directly from the repository root.
- **Unified Timeline Playback & Paused No-Op Guard:** `usd_vk::Application` delegates frame stepping, looping, speed, pausing, and timecode mapping directly to `usd_vk::AnimationPlayer` (single source of truth), guarding `Scene::updateAnimationAtTimeCode()` against unchanged timecodes when paused (`~19 ns` early-out vs. `~158 ms` full USD re-evaluation on production scenes).
- **ImGui Mouse & Keyboard Isolation:** Viewport drags never start when `io.WantCaptureMouse` is true; an active viewport drag continues smoothly across ImGui panels and always ends cleanly on button release (zero drag-start or cursor-re-entry jumps via `glfwSetCursorEnterCallback`). Keyboard shortcuts (`Space`, `F`, `A`, `Home`, `Left`, `Right`, `Esc`) check `io.WantTextInput || ImGui::IsAnyItemActive()` so ImGui keyboard navigation never steals viewport hotkeys on startup.
- **Real-Time Dynamic Viewport Resize:** Configures `GLFW_RESIZABLE=GLFW_TRUE` and registers both `glfwSetFramebufferSizeCallback` and `glfwSetWindowRefreshCallback` (with a re-entrancy guard) so dragging window borders continuously redraws the Vulkan viewport in real time without black flicker or stalling, while `0×0` minimize/restore pauses swapchain presentation cleanly and recovers without errors.
- **Async-Signal-Safe Shutdown & Reverse Teardown:** POSIX `SIGINT`/`SIGTERM` and Windows `SetConsoleCtrlHandler` signal only lock-free `std::atomic<bool>` (`Application::requestGlobalShutdown()`). Teardown executes strictly in reverse dependency order: `device.waitIdle()` → `ImGuiRenderer` → `ImGuiContext` → `Renderer` → `VulkanContext` → `glfwDestroyWindow` → `glfwTerminate`.
- **Deterministic GUI Test Hooks:** Exposes `simulateMouseButton`, `simulateCursorPos`, `simulateScroll`, `simulateKey`, `simulateFramebufferResize`, `stepSingleFrame`, and `setIniPersistenceEnabled(false)` for the 10-scenario human-mimicking `usd_vk_gui_tests` suite.

### 3.4 Dear ImGui `v1.93.1` (`src/ui/`)
- Uses `ImGui_ImplVulkan_InitInfo::PipelineInfoMain` sharing the renderer's active swapchain render pass; `ImGuiRenderer::onSwapchainRecreated()` unconditionally rebuilds the ImGui graphics pipeline on every swapchain recreation (immune to recycled `VkRenderPass` handles).
- Panels & interactive tools in `usd_vk::ImGuiUI`:
  - **Menu Bar & File Loader:** `File -> Open USD...` (`Ctrl+O` + `ImGuiFileDialog v0.6.8` for `.usd/.usda/.usdc/.usdz/.mtlx`), recent-files LRU list, `File -> Exit`.
  - **Scene Outliner:** Live `Scene::getHierarchy()` tree with cascading visibility checkboxes (`Scene::setPrimVisible`), selection, and double-click/`F` framing.
  - **Skeleton Joint Inspector:** Live `Scene::getSkeletonInspectors()` joint hierarchy, world transforms, and interactive CPU ↔ GPU skinning toggle.
  - **GPU Timestamp Profiler & Telemetry Overlay:** Live per-pass `usd_vk::GpuProfiler` timings (ms), GPU frustum culling stats (`total`/`visible`/`culled`), `TextureManager` VRAM residency stats (`used/budget`, resident textures, dropped mips), and Hardware RT / Async Compute queue status.
  - **Render, GI, Upscaling & Hot-Reload Controls:** `RenderMode`, 9 `DebugView`s, `TonemapMode` (`ACES`/`AgX`/`None`), exposure, GI settings, temporal upscaling (`Off`/`BuiltinTAAU` + `DLSS`/`FSR`/`XeSS` hook status, scale `50/67/75/100%`, RCAS), `--mtlx-live-shaders`, `--async-compute`, `--mt-recording`, live Shader Hot-Reload watcher toggle, USD `VariantSet` switcher, authored `UsdGeomCamera` selector, and unified timeline controls.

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

### 4.2 VMA Resources, Dynamic Resize & Synchronization
- **VMA (`v3.5.0`):** Unified allocation across vertex/index/storage/uniform/indirect/acceleration-structure buffers and `TextureManager` 2D/3D/BCn images.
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
    Cull --> P1["Pass 1: Deferred 5-MRT G-Buffer\n+ UDIM textureGrad + Glass effTrans\n(gbuffer.{vert,frag} + Live MtlX)"]
    P1 --> P2["Pass 2: Hi-Z Min/Max\nDepth Pyramid\n(gi/hiz_build.comp)"]
    Skin --> P3["Pass 3: Persistent 256K\n6-Face Voxel Surface Cache\n(gi/surface_cache_update.comp)"]
    P1 --> P4["Pass 4: Hybrid Direct + GI Gather\nOpenPBR v1.1.2 + Weighted RIS +\nGlass RT Transmittance + 4-spp RT\n(lumen_gather / fallback .comp)"]
    P2 --> P4
    P3 --> P4
    P4 --> P5["Pass 5: Spatiotemporal Denoiser\n+ 4-Pass Direct/Diff/Spec A-Trous\n(lumen_denoise + lumen_atrous .comp)"]
    P5 --> P6["Pass 6: 3D Volumetric Raymarch\n(VolumetricPass:\nvolumetric_raymarch.comp)"]
    P6 --> P7["Pass 7: Temporal Upscaler\n(TemporalUpscaler: TAAU + RCAS /\nDLSS-FSR-XeSS Hook)"]
    P7 --> P8["Pass 8: ACES / AgX / None Tonemap\n(tonemap.{vert,frag})\n-> sRGB Swapchain + ImGui"]
```

### Subsystem Breakdown

1. **Scene GPU Bridge, 8192 Bindless Textures, GPU Multi-UDIM & Unified Single-VB Geometry (`src/render/gi/scene_gpu_bridge.{hpp,cpp}`):**
   - Converts `Scene::getMaterials()` (`UsdMaterialData`, including `isDielectricGlass`, `isAlphaCutout`, and `useVertexColor` → `kGiMatFlagUseVertexColor` bit 5) into `usd_vk::OpenPBRParams` and uploads the 240-byte `GpuOpenPBRMaterial[]` SSBO.
   - **8192 Bindless Textures & `VkSampler` Deduplication:** Raises `kMaxBindlessTextures` to **`8192`** (clamped to `VulkanContext::getMaxBindlessTextures()`), uses `ePartiallyBound | eUpdateAfterBind` on Set 0 binding 5 with GLSL `nonuniformEXT(...)`, skips redundant descriptor rewrites when texture count is unchanged, and deduplicates samplers in `TextureManager::m_samplerCache` (~3 samplers for 4,650+ production textures, staying well under RTX 3080's `maxSamplerAllocationCount = 4000`).
   - **True GPU Multi-UDIM Table (`1001..1120`):** Uploads 496-byte `GpuUdimTableEntry` (`tileSlots[120]` + `fallbackSlot`) on Set 0 binding 6 and packs UDIM sets into `texIndices0/1` via bit 30 (`0x40000000`, preserving the 240-byte `GpuOpenPBRMaterial` layout). `gbuffer.frag` computes `dFdx(inUV)` / `dFdy(inUV)` in uniform control flow prior to branches/`discard`/`fract(uv)` and samples via `sampleSceneTextureGrad()` (`textureGrad` + `eClampToEdge` per tile for seam-free mips); RT gather and surface-cache compute passes call `sampleSceneTexture()`.
   - **50% Static Geometry VRAM Reduction (Unified Merged VB/IB BLAS/BDA):** All static prototypes share ONE unified `m_mergedVertexBuffer` + `m_mergedIndexBuffer`, with BLAS builds and RT `GpuSubMeshRef` `vertexBDA`/`indexBDA` offsetting directly into the merged buffers (zero duplicate per-prototype vertex/index buffers). Dedicated per-mesh VBs are allocated only for GPU-skinned meshes.
   - Uploads all `UsdLux` light types (including `SceneLight::twoSided` packed into `GpuLight::extra.w` for `UsdLuxCylinderLight`), delegates MaterialX procedural baking to `MaterialXCompiler::bakeProceduralMaps(...)` (zero `<MaterialX*>` includes in `src/render/`), and compiles live MaterialX G-Buffer pipelines via `MaterialXCompiler::compileGBufferShader` + `MaterialPipelineCache::getOrCreateGBufferPipeline` (`--mtlx-live-shaders`).
   - Tracks three distinct revision counters: `Scene::getGeometryRevision()` (structural vertex/index/BLAS rebuild), `Scene::getDynamicVertexRevision()` (in-place constant-topology geocache/fur vertex streaming + BLAS refit only), and `Scene::getTransformRevision()` (instance SSBO + TLAS + `prevTransform` motion vectors only).
2. **GPU Compute Skinning, Dynamic Geocache Streaming & In-Place `UPDATE_KHR` BLAS Refit (`gpu_skinning.{hpp,cpp}`, `accel_structure.{hpp,cpp}`, `gi/skel_skin.comp`):**
   - `usd_vk::GpuSkinner` runs linear blend skinning on the GPU (`--gpu-skinning`), mirrors skinned vertices into merged buffers, and emits compute → vertex-input / AS-build barriers.
   - **Dynamic Geocache & Fur In-Place Playback:** Constant-topology animated meshes and `Ribbon` `UsdGeomBasisCurves` (`mesh.isDynamicGeometry() == true`, updated in parallel on CPU via `pxr::WorkParallelForN`) are built with `eAllowUpdate | ePreferFastBuild` BLASes inside the unified merged VB. On `dynamicVertexRevision`-only updates, `SceneGpuBridge` streams ONLY dirty dynamic vertex slices via a persistent staging buffer and invokes `AccelStructureManager::refitPrototypeBLAS()` (`UPDATE_KHR`) — skipping static VB/BLAS rebuilds, `rebuildMaterials()`, `SurfaceCache` clears, and temporal history wipes (**27.2× faster** live playback on ALab).
   - `usd_vk::AccelStructureManager` marks static opaque submeshes opaque for 100% RT-core traversal speed while clearing the opaque flag on dielectric-glass and alpha-cutout submeshes (and clearing TLAS `geom.flags = 0`) so ray queries invoke candidate hits selectively. Cleanly bypassed when `--no-rt` is set or RT is unsupported.
3. **GPU Frustum Culling & Indirect Multi-Draw (`gpu_culling.{hpp,cpp}`, `gi/frustum_cull.comp`):**
   - `usd_vk::GpuFrustumCuller` uploads 48-byte std430 `GpuCullInstance` AABBs (respecting `SceneInstance::visible`), extracts Vulkan `[0,1]` Gribb-Hartmann frustum planes, compacts visible draws into `vk::DrawIndexedIndirectCommand[]` + atomic draw count, and drives `vkCmdDrawIndexedIndirectCount` (default ON when supported; `--no-gpu-culling` disables).
4. **Deferred G-Buffer, Hi-Z, Surface Cache, Hybrid Gather & 4-Pass Denoiser (`lumen_gi_pipeline.{hpp,cpp}`):**
   - **Deferred G-Buffer (`gbuffer.{vert,frag}` + live MaterialX pipelines):** 5 MRT attachments + `D32_SFLOAT` depth capturing world position/depth, normals/roughness (with `gl_FrontFacing` mirrored-scale fix), albedo/metalness (encoding signed per-texel dielectric glass `effTrans` into `RGBA16F` `outAlbedoMetal.a` so mixed opaque-frame + glass-pane UDIMs shade without discarding clear glass), emissive/materialID, and jitter-free screen-space motion vectors. Guards vertex-color multiplication behind `kGiMatFlagUseVertexColor`.
   - **Hi-Z Depth Pyramid (`gi/hiz_build.comp`):** Min/max hierarchical depth mipmaps for screen-space tracing.
   - **Persistent 256K 6-Face Voxel Surface/Radiance Cache (`gi/surface_cache_update.comp`):** 31-bit lossless radiance cards (`cellSize <= 0.075 m`) with multi-bounce injection, off-screen discovery, transparent-glass bounce passthrough, RIS multi-light sampling, and thin-wall leak protection.
   - **Hybrid Direct + GI Gather (`gi/lumen_gather.comp` & `gi/lumen_gather_fallback.comp`):**
     - **Unbiased Weighted RIS Multi-Light Sampling:** Uses exact multi-sample evaluation for small scenes (`<= 6` lights) and switches multi-light production scenes (`> 6` lights) to deterministic `DistantLight` + unbiased power/distance/BRDF-weighted RIS (`K=2, M=16` primary direct → 3 shadow rays/px; `K=1, M=12` bounces & surface cache → 2 shadow rays/hit), yielding **5.8× faster GPU ray tracing** on 53-light ALab.
     - **Transparent Dielectric Glass RT Shadows & Fresnel/RT Shading:** `traceShadowTransmittance()` (`gl_RayFlagsNoneEXT`) transmits attenuated light through dielectric glass panes/skylights while opaque frames and alpha-cutout masks block; diffuse GI bounce rays pass through clear glass (`skipTransparentGlass = true`), while primary glass pixels evaluate Fresnel + RT transmission.
     - Combines full 8-lobe OpenPBR `v1.1.2` (`openpbr_bsdf.glsl`), Hi-Z SSGI, and `VK_KHR_ray_query` stratified 4-spp diffuse/GGX/coat/thin-film/fuzz/transmission gather. Non-RT fallback runs cleanly with 0 validation errors.
   - **Spatiotemporal Denoiser + 4-Pass Direct/Diffuse/Specular À-Trous (`gi/lumen_denoise.comp`, `gi/lumen_atrous.comp`):** Motion-vector temporal reprojection with dedicated direct-lighting accumulation (`m_accumDirect[2]`), soft-knee firefly clamping (`indirectSpec > 24.0`, stochastic `directLight > 40.0`), and a **4-pass** edge-stopping À-Trous filter (`stepSizes = {1, 2, 4, 8}`, keeping specular filtering at `stepSize < 8` and tight `stepSize <= 2` smooth-surface direct filtering for `cRough < 0.08`) with albedo + shading-normal edge-stopping and crisp post-denoise emissive compositing into linear HDR `R16G16B16A16_SFLOAT`.
5. **3D Volumetric Raymarching (`volumetric_pass.{hpp,cpp}`, `gi/volumetric_raymarch.comp`):**
   - Uploads `SceneVolume` density/emission grids into `R16_SFLOAT` 3D VMA images and performs depth-aware ray-AABB 32-step jittered Beer-Lambert extinction + 6-step light self-shadowing + Henyey-Greenstein phase scattering + emissive glow directly into the linear HDR buffer prior to upscaling/tonemapping.
6. **Temporal Super-Resolution Upscaler (`temporal_upscaler.{hpp,cpp}`, `gi/temporal_{upscale,rcas}.comp`):**
   - Supports `UpscalerBackend::{None, BuiltinTAAU, DLSS, FSR, XeSS}` (`--upscaler taau --upscale-scale 0.67`). Applies 16-phase Halton `(2,3)` projection jitter, jitter-free motion vectors, 3×3 closest-depth velocity dilation, 5-tap Catmull-Rom bicubic history reconstruction, tone-weighted YCoCg 3×3 variance clipping, disocclusion reset, and optional HDR-safe FidelityFX-style RCAS sharpening.
7. **Multi-Threaded Recording, Async Compute & GPU Profiling (`command_pool_ring.{hpp,cpp}`, `gpu_profiler.{hpp,cpp}`):**
   - `usd_vk::ThreadedCommandRecorder` (`--mt-recording`): `std::jthread` worker pool with per-worker per-frame `vk::CommandPool` recording secondary draw buffers in parallel.
   - `usd_vk::AsyncComputeSync` (`--async-compute`): Dedicated compute-queue submission synchronized with graphics via Vulkan 1.2 timeline semaphores and queue-family ownership barriers.
   - `usd_vk::GpuProfiler`: Vulkan hardware timestamp queries instrumenting all 11 passes (`Skinning`, `Culling`, `GBuffer`, `HiZ`, `SurfaceCache`, `LumenGather`, `Denoise`, `Volumetrics`, `Upscale`, `Tonemap`, `ImGui`), displayed live in the ImGui overlay and appended to headless/CLI `[Diagnostics]` logs.
8. **HDR Tonemapping (`tonemap.{vert,frag}`) & Pre-ImGui Capture:**
   - Applies selectable **ACES**, **AgX**, or **None** tonemapping (or 9 debug views) into the `B8G8R8A8_SRGB` swapchain (single hardware sRGB encode; zero double gamma) prior to ImGui overlay. Exposes pre-ImGui `captureLinearHDR()`, `captureTonemappedRGBA8()`, `saveScreenshotPNG()`, and `saveScreenshotEXR()`.
   - Render modes (`usd_vk::RenderMode`): `LumenGI` (default), `OpenPBR`, `Solid`, `Wireframe`.

---

## 6. Further Documentation

- [`doc/usd_and_materials.md`](usd_and_materials.md) — OpenUSD extraction (meshes, curves, points, volumes, `UsdSkel`, USDZ), MaterialX live G-Buffer ShaderGen, 8-lobe OpenPBR BSDF, and BC7/BC6H/UDIM `TextureManager`.
- [`doc/building.md`](building.md) — Rocky Linux 9.9 + cross-platform `CMakePresets.json` (Linux/Windows/macOS) + Wayland + GitHub Actions CI build guide.
- [`doc/testing.md`](testing.md) — 6/6 CTest suites (including 10-scenario human-mimicking `usd_vk_gui_tests`), `usdchecker --strict`, radiometric verification, and Tier-1/Tier-2 datasets.
- [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md) — Complete Tier-1 (Scenes 01–06) and Tier-2 dataset catalog.
- [`doc/FORENSIC_AUDIT.md`](FORENSIC_AUDIT.md) — Historical baseline `a9a126d` forensic audit & Section 7 complete remediation summary.
- [`doc/reference/`](reference/beginners_guide.md) — General graphics-engineering companion study notes.
