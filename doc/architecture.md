# `usd_vulkan_engine` Architecture

This document describes the concrete software and GPU rendering architecture of `usd_vulkan_engine` (C++23, Vulkan `1.3/1.4`, OpenUSD `v26.11.1`, ASWF MaterialX `v1.39.6`, OpenPBR Surface `v1.1.2`).

---

## 1. Repository & Module Layout

```text
usd_vulkan_engine/
├── CMakeLists.txt                Root C++23 build + CPM v0.43.2 dependency pins
├── CMakePresets.json             GCC 15.2.1 + Ninja presets (gcc15-release, gcc15-debug)
├── cmake/
│   ├── CPM.cmake                 CPM.cmake v0.43.2
│   └── UsdConfig.cmake           OpenUSD v26.11.1 + MaterialX v1.39.6 + oneTBB v2023.2.0 discovery & RPATH
├── src/
│   ├── core/                     usd_vk::Logger, Color (HDR), Bounds, Transform, Timer, Assert
│   ├── usd/                      OpenUSD v26.11.1 boundary: USDStage, Mesh, MeshExtractor, MaterialExtractor
│   ├── scene/                    <pxr>-free Scene, SceneInstance, SceneLight (5 UsdLux), SceneCamera, SkelInfo
│   ├── animation/                Timecode-aware AnimationPlayer
│   ├── material/                 OpenPBRParams, 240 B GpuOpenPBRMaterial, MaterialXCompiler, Material, image I/O
│   ├── camera/                   Spherical orbit Camera with Vulkan [0,1] depth + Y-flip projection
│   ├── render/                   VulkanContext, VulkanSwapchain, VMA buffers, ShaderCompiler (shaderc),
│   │   │                         TextureManager, MaterialPipelineCache, Renderer
│   │   └── gi/                   Hybrid Hardware-RT Lumen-style GI subsystem:
│   │                             gi_types.hpp, scene_gpu_bridge.{hpp,cpp},
│   │                             accel_structure.{hpp,cpp}, lumen_gi_pipeline.{hpp,cpp}
│   ├── shaders/                  GLSL 460 sources compiled at build time via glslc (depfile-tracked)
│   │   ├── openpbr_bsdf.glsl     Shared 8-lobe OpenPBR Surface v1.1.2 BSDF library
│   │   ├── basic.{vert,frag}     Baseline solid/wireframe shaders
│   │   ├── gbuffer.{vert,frag}   Deferred G-Buffer + motion vectors pass
│   │   ├── tonemap.{vert,frag}   ACES / AgX / None linear HDR tonemap + debug views
│   │   └── gi/                   gi_common.glsl, gi_rt_helpers.glsl, hiz_build.comp,
│   │                             surface_cache_update.comp, lumen_gather.comp,
│   │                             lumen_gather_fallback.comp, lumen_denoise.comp, lumen_atrous.comp
│   ├── ui/                       Dear ImGui v1.93.1 (ImGuiContext, ImGuiRenderer, ImGuiUI + ImGuiFileDialog)
│   └── app/                      Application lifecycle, GLFW callbacks, CLI parser & asset path resolver
├── data/                         Tier-1 git-committed synthetic USD/MaterialX verification suite (< 500 KB)
├── scripts/                      setup_usd.sh, download_dependencies.sh, download_usd_test_assets.sh
└── tests/                        Catch2 v3.16.1 suites (core, usd, material, render, test_lumen_gi)
```

---

## 2. Module Dependency Graph

```mermaid
flowchart TD
    app["usd_vulkan_engine / usd_vk_app"]
    ui["usd_vk_ui (ImGui v1.93.1)"]
    render["usd_vk_render (Vulkan 1.3/1.4 + VMA + shaderc)"]
    scene["usd_vk_scene (Scene / Lights / Cameras)"]
    anim["usd_vk_animation (AnimationPlayer)"]
    material["usd_vk_material (MaterialX v1.39.6 + OpenPBR + stb/tinyexr)"]
    usd["usd_vk_usd (OpenUSD v26.11.1 + usdMtlx)"]
    camera["usd_vk_camera"]
    core["usd_vk_core (spdlog / GLM)"]

    app --> ui
    app --> render
    app --> scene
    app --> material
    app --> camera
    app --> core
    ui --> core
    render --> material
    render --> core
    scene --> usd
    scene --> anim
    scene --> core
    usd --> core
    material --> core
    camera --> core
```

### Strict Encapsulation Boundaries

1. **OpenUSD isolation:** `<pxr/...>` headers are compiled only inside `src/usd/` and `src/scene/scene.cpp`. Downstream targets (`src/render/`, `src/ui/`, `src/app/`) consume plain C++/GLM structs (`Scene`, `Mesh`, `SceneInstance`, `UsdMaterialData`, `SceneLight`, `SceneCamera`).
2. **MaterialX isolation:** `MaterialX` headers are hidden behind `usd_vk::MaterialXCompiler::Impl` so `src/render/` stays decoupled from MaterialX XML internals.
3. **Single-TU third-party implementations:** `VMA_IMPLEMENTATION` compiles once in `src/render/vma_impl.cpp`; `STB_IMAGE_IMPLEMENTATION`, `STB_IMAGE_WRITE_IMPLEMENTATION`, and `TINYEXR_IMPLEMENTATION` compile once in `src/material/image_io_impl.cpp`.

---

## 3. Core, Camera, Application & UI Infrastructure

### 3.1 Core (`src/core/`)
- **`usd_vk::Logger`:** Thread-safe `spdlog v1.17.0` wrapper with C++23 `fmt::format_string<Args...>` templates, idempotent `init()` / `shutdown()` (`spdlog::drop`), and null-safe fallbacks.
- **`usd_vk::Color`:** Unclamped linear HDR RGB/RGBA math (preserving physical luminance values `> 1.0`, e.g., `2500`–`10000` nit emissives), sRGB conversions, and hex parsing.
- **`usd_vk::Bounds`, `usd_vk::Transform`, `usd_vk::Timer`, `Assert`:** Conservative AABB math with safe invalid-bounds handling, hierarchy transforms, monotonic high-resolution timing, and explicit assertion macros.

### 3.2 Camera (`src/camera/`)
- Orbit camera parameterized by spherical coordinates `(radius, azimuth, elevation)` around `target`, initialized in sync with `m_position` to prevent first-drag jumps.
- Exponential zoom scaling, camera-space-up panning, automatic `frameBounds()` scene framing, and Vulkan clip-space projection (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, inverted clip Y).
- Supports authored `UsdGeomCamera` rigs extracted from USD stages.

### 3.3 Application Lifecycle & Deterministic Shutdown (`src/app/`)
- **CLI & Path Resolution (`main.cpp`):** Resolves shader paths relative to the executable directory and resolves USD scene paths across CWD and executable ancestor directories, so binaries run cleanly directly from the repository root (`./build/gcc15-release/src/app/usd_vulkan_engine`).
- **Async-Signal-Safe Shutdown:** POSIX `SIGINT`/`SIGTERM` handlers mutate only `volatile std::sig_atomic_t` and lock-free `std::atomic<bool>` (`Application::requestGlobalShutdown()`).
- **Reverse Dependency Teardown:** `device.waitIdle()` → `ImGuiRenderer` → `ImGuiContext` → `Renderer` → `VulkanContext` (destroys VMA, command pool, swapchain, device, surface, debug messenger, instance) → `glfwDestroyWindow` → `glfwTerminate` (eliminating WSI surface use-after-free).
- **Headless Mode (`--headless --frames N`):** Creates a hidden GLFW window, disables `imgui.ini` / `imgui_log.txt` file writes, runs `N` complete frames with full Vulkan validation, and exits cleanly with code `0`.

### 3.4 Dear ImGui `v1.93.1` (`src/ui/`)
- Migrated to Dear ImGui `v1.93.1` `ImGui_ImplVulkan_InitInfo::PipelineInfoMain` sharing the renderer's active render pass / dynamic rendering format (zero attachment-count mismatches).
- Provides menu bar (`File -> Open USD...` / `Ctrl+O`, `File -> Exit`), `ImGuiFileDialog v0.6.8` browser (`.usd`, `.usda`, `.usdc`, `.usdz`, `.mtlx`), authored `UsdGeomCamera` selector, USD `VariantSet` switcher, render/debug/tonemap/GI controls panel, coherent animation timeline scrubber/playback controls, and frame telemetry overlay.

---

## 4. Vulkan `1.3/1.4` Rendering Foundation (`src/render/`)

### 4.1 `VulkanContext` & Feature Negotiation
- Negotiates **Vulkan 1.3 / 1.4** (`vk::enumerateInstanceVersion`) against `Vulkan-Headers`/`Vulkan-Hpp`/`Vulkan-Loader v1.4.370`.
- When `USD_VULKAN_ENGINE_VALIDATION=1` (default) and not disabled via `--no-validation`, enables `VK_LAYER_KHRONOS_validation`, `VK_EXT_debug_utils`, and `VkDebugUtilsMessengerEXT` with atomic error counting (`getValidationErrorCount()`).
- Ranks physical devices favoring discrete GPUs (`eDiscreteGpu`), resets queue-family probes cleanly per candidate, and enables a modern `PhysicalDeviceFeatures2` chain:
  - Core Vulkan 1.2/1.3: `bufferDeviceAddress`, `descriptorIndexing` (partially bound / nonuniform sampled images), `scalarBlockLayout`, `dynamicRendering`, `synchronization2`, `fillModeNonSolid` (wireframe).
  - Hardware Ray Tracing (when supported by device, e.g., RTX 3080): `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`, `VK_KHR_spirv_1_4`, `VK_KHR_shader_float_controls`.
  - Clean capability queries (`supportsRayTracing()`, `supportsDynamicRendering()`, `supportsBufferDeviceAddress()`, `supportsFillModeNonSolid()`) so non-RT devices degrade cleanly without validation errors.

### 4.2 VMA Resource Management & Swapchain Synchronization
- **VMA (`v3.5.0`):** Unified device-local and host-visible memory allocation across vertex/index/storage/uniform/acceleration-structure buffers and `TextureManager` images.
- **Swapchain (`VulkanSwapchain`):** Queries framebuffer size via `glfwGetFramebufferSize()` (HiDPI safe), supports both `eExclusive` and `eConcurrent` graphics/present queue sharing, selects supported depth formats (`eD32Sfloat` / `eD32SfloatS8Uint` / `eD24UnormS8Uint`), and recreates cleanly on resize (`VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`).
- **Frame Synchronization:** Uses `MAX_FRAMES_IN_FLIGHT` command buffers + in-flight fences, `imagesInFlight` tracking per swapchain image, **per-swapchain-image** render-finished semaphores (eliminating `VUID-00067` present reuse hazards), and proper depth/color barriers.

### 4.3 Shaders & Runtime Compilation
- Build-time GLSL → SPIR-V compilation via `glslc --target-env=vulkan1.3` with Ninja depfiles (`-MD -MF`).
- Runtime in-process GLSL → SPIR-V compilation via `usd_vk::ShaderCompiler` (`shaderc::Compiler`, zero shell `popen()`) and `usd_vk::MaterialXCompiler` + `usd_vk::MaterialPipelineCache`.

---

## 5. Hybrid Hardware-RT Lumen-Style GI Pipeline (`src/render/gi/`)

The default rendering path (`RenderMode::LumenGI`, `--render-mode lumen`) implements a 6-pass Hybrid Hardware-RT Lumen-style global illumination pipeline in `src/render/gi/` (`SceneGpuBridge`, `AccelStructure`, `LumenGIPipeline`) driven by 10 GLSL 460 shaders under `src/shaders/`:

```mermaid
flowchart LR
    USD["OpenUSD Scene\n(Prototypes, Instances,\nMaterials, UsdLux Lights)"] --> Bridge["SceneGpuBridge & AccelStructure\n(240 B GpuOpenPBRMaterial SSBO,\n256-Slot Bindless Textures,\nProcedural MtlX Bake, BLAS/TLAS + BDA)"]
    Bridge --> P1["Pass 1: Deferred G-Buffer\n5 MRT + D32 Depth\n(gbuffer.vert / gbuffer.frag)"]
    P1 --> P2["Pass 2: Hi-Z Min/Max\nDepth Pyramid\n(gi/hiz_build.comp)"]
    Bridge --> P3["Pass 3: Persistent 256K\n6-Face Voxel Surface Cache\n(gi/surface_cache_update.comp)"]
    P1 --> P4["Pass 4: Hybrid Direct + GI Gather\nOpenPBR v1.1.2 + Hi-Z SSGI +\nVK_KHR_ray_query 4-spp\n(lumen_gather / fallback .comp)"]
    P2 --> P4
    P3 --> P4
    P4 --> P5["Pass 5: Spatiotemporal Denoiser\n+ 3-Pass 5x5 A-Trous Filter\n(lumen_denoise + lumen_atrous .comp)"]
    P5 --> P6["Pass 6: Linear R16G16B16A16F HDR\n-> ACES / AgX / None Tonemap\n(tonemap.vert / tonemap.frag)\n-> sRGB Swapchain + ImGui"]
```

### Subsystem Breakdown

1. **Scene GPU Bridge (`src/render/gi/scene_gpu_bridge.{hpp,cpp}`):**
   - Converts `Scene::getMaterials()` (`UsdMaterialData`) into `usd_vk::OpenPBRParams` and uploads the exact 240-byte `GpuOpenPBRMaterial[]` SSBO.
   - Loads referenced textures into `usd_vk::TextureManager` (256 bindless descriptor slots).
   - Compiles external `.mtlx` documents via `MaterialXCompiler` + `MaterialPipelineCache` and evaluates procedural MaterialX NodeGraph DAGs into 256×256 procedural albedo/metallic/roughness/normal maps (so Scene 03 renders checker, marble noise, normal-perturbed brushed metal, and layered patina copper).
   - Uploads all 5 `UsdLux` light types (`Distant`, `Rect`, `Sphere`, `Disk`, `Dome`) into `GpuLight[]` SSBO.
   - Watches `Scene::getGeometryRevision()` (rebuilds prototype buffers + BLAS) and `Scene::getTransformRevision()` (rebuilds instance SSBO + TLAS, preserving `prevTransform` for motion vectors).
2. **Hardware RT Acceleration Structures (`src/render/gi/accel_structure.{hpp,cpp}`):**
   - Loads RT extension functions via `vkGetDeviceProcAddr`, builds one multi-submesh BLAS per unique prototype (`ePreferFastTrace`), updates the dynamic per-frame TLAS (`instanceCustomIndex = instanceId`), and publishes a BDA `GpuSubMeshRef[]` geometry table so `rayQueryEXT` shaders (`gi/gi_rt_helpers.glsl`) read exact hit attributes and OpenPBR materials.
   - Cleanly bypasses BLAS/TLAS construction when `--no-rt` is passed or when `VulkanContext::supportsRayTracing()` is false.
3. **6-Pass Pipeline (`src/render/gi/lumen_gi_pipeline.{hpp,cpp}`):**
   - **Pass 1 — Deferred G-Buffer + Motion Vectors (`gbuffer.{vert,frag}`):** 5 MRT attachments + `D32_SFLOAT` depth capturing world position/depth, normals/roughness, albedo/metalness, emissive/materialID, and screen-space motion vectors.
   - **Pass 2 — Hi-Z Depth Pyramid (`gi/hiz_build.comp`):** Generates min/max hierarchical depth mipmaps for screen-space ray marching.
   - **Pass 3 — Persistent World-Space Surface/Radiance Cache (`gi/surface_cache_update.comp`):** Maintains 256K 31-bit lossless 6-face voxel radiance cards (`cellSize <= 0.075 m`) with multi-bounce injection, off-screen surface discovery, and a brand-new slot guard preventing eviction ghosting and thin-wall light leaks.
   - **Pass 4 — Hybrid Direct + GI Gather (`gi/lumen_gather.comp` & `gi/lumen_gather_fallback.comp`):** Evaluates direct OpenPBR Surface `v1.1.2` (`openpbr_bsdf.glsl`) with 4-sample stratified `RectLight` area shadows, Hi-Z screen-space trace, and `VK_KHR_ray_query` stratified 4-spp diffuse + GGX specular, coat, thin-film, fuzz, and dual-refraction transmission rays shaded against the multi-bounce Surface Cache. Non-RT devices (`--no-rt`) execute `lumen_gather_fallback.comp` cleanly with **0 Vulkan validation errors**.
   - **Pass 5 — Spatiotemporal Denoiser & Edge-Stopping À-Trous (`gi/lumen_denoise.comp`, `gi/lumen_atrous.comp`):** Performs motion-vector temporal reprojection with 5×5 shift-aware clamping (for responsive dynamic light/shutter transitions), followed by a 3-pass 5×5 geometric edge-stopping À-Trous filter and linear HDR composition into `VK_FORMAT_R16G16B16A16_SFLOAT`.
   - **Pass 6 — HDR Tonemapping (`tonemap.{vert,frag}`) & Capture:** Applies selectable **ACES**, **AgX**, or **None** tonemapping (or debug views: `final`, `albedo`, `normals`, `roughness_metallic`, `direct`, `indirect`, `reflections`, `surface_cache`, `motion`) into the `VK_FORMAT_B8G8R8A8_SRGB` swapchain (single hardware sRGB encode; zero double gamma) prior to Dear ImGui overlay. Exposes pre-ImGui `captureLinearHDR()`, `captureTonemappedRGBA8()`, `saveScreenshotPNG()`, and `saveScreenshotEXR()`.
- **Render Modes (`usd_vk::RenderMode`):** `LumenGI` (default), `OpenPBR` (direct + environment), `Solid`, and `Wireframe`.

---

## 6. Further Documentation

- [`doc/usd_and_materials.md`](usd_and_materials.md) — OpenUSD extraction, MaterialX ShaderGen, 8-lobe OpenPBR BSDF, and bindless `TextureManager`.
- [`doc/building.md`](building.md) — Verified Rocky Linux 9.9 + GCC 15 + CMake presets build guide.
- [`doc/testing.md`](testing.md) — CTest suites, `usdchecker`, radiometric verification, and Tier-1/Tier-2 datasets.
- [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md) — Complete Tier-1 and Tier-2 dataset catalog.
- [`doc/FORENSIC_AUDIT.md`](FORENSIC_AUDIT.md) — Baseline `a9a126d` forensic audit and modernization blueprint.
- [`doc/reference/`](reference/beginners_guide.md) — General graphics-engineering companion study notes.
