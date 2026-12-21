# `usd_vulkan_engine` — Roadmap & Milestone Tracker

This tracker reflects verified project ground truth as of December 2026 on branch `feat/modernize-cpp23-openpbr-lumen` (reconciled against [`doc/FORENSIC_AUDIT.md`](FORENSIC_AUDIT.md)).

---

## Completed Milestones

### Phase 2 — Foundation, Toolchain & Vulkan Safety Remediation (Completed)
- [x] Upgraded build system to **GCC 15.2.1 + C++23**, `/usr/bin/cmake` (min `3.27`), Ninja, and [`CMakePresets.json`](../CMakePresets.json) (`gcc15-release`, `gcc15-debug`).
- [x] Built native C++17 dependency stack via [`scripts/setup_usd.sh`](../scripts/setup_usd.sh): **`oneTBB v2023.2.0` → `MaterialX v1.39.6` → `OpenUSD v26.11.1`** (`PXR_ENABLE_MATERIALX_SUPPORT=ON`, `libusd_usdMtlx.so`, `bin/usdchecker`).
- [x] Upgraded all CPM dependencies (`CMakeLists.txt` + `CPM.cmake v0.43.2`): `Vulkan-{Headers,Hpp,Loader} v1.4.370`, `VMA v3.5.0`, `GLM 1.0.3`, `spdlog v1.17.0`, `GLFW 3.5.1`, `Dear ImGui v1.93.1`, `ImGuiFileDialog v0.6.8`, `Catch2 v3.16.1`, `stb@21866938dc82`, `tinyexr v1.0.13`, plus in-process `shaderc_shared`.
- [x] Fixed proxy bypass (`--no-proxy` / `${HTTP_PROXY+x}`), eliminated `.cpm-cache/` duplication, removed hardcoded `/usr/lib64/libpython3.9.so`, fixed leading-colon RPATH, untracked `*.spv`, and wired build-time `glslc` depfile shader compilation.
- [x] Remediated all 10 Critical (`C-01`–`C-10`) and 17 High (`H-01`–`H-17`) baseline defects: real Vulkan 1.3/1.4 instance + validation layers + `VkDebugUtilsMessengerEXT`, VMA buffer/image allocation, per-swapchain-image present semaphores & `imagesInFlight` sync, `GLM_FORCE_DEPTH_ZERO_TO_ONE`, ImGui `v1.93.1` `PipelineInfoMain` shared render pass, clean reverse-order shutdown, async-signal-safe shutdown, coherent playback clock, `Camera` spherical init/pan/zoom, `Logger` C++23 `fmt::v12` fix, HDR `Color`, and shared `GLFWTestFixture`.

### Phase 3A — Real OpenUSD `v26.11.1` Scene Ingestion (Completed)
- [x] Real `USDStage` (`pxr::UsdStage::Open`, `LoadAll`/`LoadNone` payloads, `VariantSet` selection, `metersPerUnit`/`upAxis` canonical Y-up meter transform).
- [x] `MeshExtractor` (arbitrary n-gon triangulation, all 5 primvar interpolation modes, auto smooth normals, Gram-Schmidt `vec4` tangents, `UsdGeomSubset` `materialBind` submeshes).
- [x] Scenegraph Instancing (`instanceable=true`) + `UsdGeomPointInstancer` (`ComputeMaskAtTime`, `invisibleIds`), prototype/instance split for BLAS/TLAS reuse.
- [x] All 5 `UsdLux` light schemas (`Distant`, `Rect`, `Sphere`, `Disk`, `Dome`), `UsdGeomCamera`, `UsdSkel` deterministic rest-pose skinning, and `AnimationPlayer`.
- [x] Full `usd_vk_usd_tests` suite (23 test cases, 771 assertions).

### Phase 3B — ASWF MaterialX `v1.39.6`, OpenPBR `v1.1.2` & Bindless Textures (Completed)
- [x] `OpenPBRParams` + exact 240-byte `GpuOpenPBRMaterial` std430/std140 layout + `translateUsdPreviewSurfaceToOpenPBR()`.
- [x] Official ASWF `MaterialX::VkShaderGenerator` + `VkResourceBindingContext` → in-process `shaderc` (Vulkan 1.3 / SPIR-V 1.6) via `MaterialXCompiler`.
- [x] Full 8-lobe GLSL 460 OpenPBR Surface `v1.1.2` BSDF library (`src/shaders/openpbr_bsdf.glsl`).
- [x] VMA-backed bindless `TextureManager` (PNG/JPG/TGA/BMP/HDR/EXR, strict sRGB vs linear formats, GPU blit mipmaps + CPU fallback, 4 default slots) and FNV-1a memory+disk `MaterialPipelineCache`.
- [x] Full `usd_vk_material_tests` suite (7 test cases, 492 assertions).

### Phase 3D-1 — Tier-1 & Tier-2 USD/MaterialX Verification Assets (Completed)
- [x] Repaired `data/spinning_cube.usda` and `data/walk_cycle.usda`; authored 5 Tier-1 synthetic verification scenes (`data/scenes/01..05`) + `data/materials/procedural_showcase.mtlx` (`9/9` pass `usdchecker --strict` with 0 errors/warnings).
- [x] Added reproducible Tier-2 downloader & checksum verifier [`scripts/download_usd_test_assets.sh`](../scripts/download_usd_test_assets.sh) and [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md).

### Phase 3C — Hybrid Hardware-RT Lumen-Style GI Renderer (Completed)
- [x] Implemented `SceneGpuBridge` (`src/render/gi/scene_gpu_bridge.{hpp,cpp}`): 240 B `GpuOpenPBRMaterial[]` SSBO, 256-slot bindless textures, procedural MaterialX NodeGraph DAG baking (256×256), all 5 `UsdLux` GPU lights, and geometry/transform revision tracking with `prevTransform` motion vectors.
- [x] Implemented Hardware-RT BLAS/TLAS + BDA `GpuSubMeshRef[]` tables (`src/render/gi/accel_structure.{hpp,cpp}`) via `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`, plus clean non-RT fallback (`--no-rt`).
- [x] Implemented 6-pass Hybrid Lumen-style GI pipeline (`src/render/gi/lumen_gi_pipeline.{hpp,cpp}` + 10 GLSL 460 shaders): Deferred G-Buffer + Motion Vectors → Hi-Z Depth Pyramid → Persistent 256K 6-face voxel Surface/Radiance Cache (`cellSize <= 0.075 m`) → Hybrid Direct OpenPBR + Hi-Z SSGI + `VK_KHR_ray_query` 4-spp Diffuse/Specular/Coat/Transmission Gather → Spatiotemporal Denoiser + 3-pass 5×5 À-Trous Filter → Linear HDR ACES/AgX/None Tonemap + pre-ImGui PNG/EXR capture.
- [x] Wired authored `UsdGeomCamera` auto-selection (`--camera`), USD `VariantSet` UI switcher, GI controls panel, and full CLI flags (`--render-mode`, `--debug-view`, `--tonemap`, `--no-rt`, `--exposure`, `--start-frame`, `--pause`, `--screenshot`, `--exr-out`).
- [x] Verified headless radiometric & visual regression suite `usd_vk_lumen_gi_tests` (5 cases / 252 assertions; **5/5 CTest suites = 111 cases / 2,268 assertions**, 0 warnings, 0 Vulkan validation errors in both RT and `--no-rt` modes).

### Phase 3D-2 — Documentation Reconciliation (Completed)
- [x] Created [`THIRD_PARTY_LICENSES.md`](../THIRD_PARTY_LICENSES.md), [`doc/building.md`](building.md), [`doc/usd_and_materials.md`](usd_and_materials.md), [`doc/architecture.md`](architecture.md), [`doc/testing.md`](testing.md).
- [x] Reorganized and repaired `doc/reference/{beginners_guide,cpp_techniques,research}.md`; archived [`doc/refactor_dependencies.md`](refactor_dependencies.md).
- [x] Synced `README.md`, `CONTRIBUTING.md`, `doc/architecture.md`, `doc/testing.md`, and `doc/TODO.md` with verified Phase 3C Lumen GI CLI flags, render/debug modes, radiometric metrics, and 5/5 CTest counts (100% internal link verification passing).

---

## Upcoming Backlog (Post-Phase 3)

### Rendering & Scalability
- [ ] GPU frustum culling & indirect multi-draw (`vkCmdDrawIndexedIndirectCount`) for production scenes (ALab, Caldera).
- [ ] BC7 / BC6H compressed texture streaming and virtual mip residency cap (4K/UDIM textures on 10 GB VRAM).
- [ ] Dedicated compute-shader skinning (move `UsdSkel` vertex deformation from CPU to GPU + BLAS refit).
- [ ] Full MaterialX custom procedural fragment/hit-shader specialization pipelines beyond baked/evaluated procedural maps.
- [ ] Optional DLSS / FSR / XeSS temporal upscaling integration.
- [ ] Multi-threaded command-buffer recording & async compute queue overlap for GI ray-query passes.

### USD & Authoring Features
- [ ] `UsdGeomBasisCurves` hair/fur tessellation and `UsdGeomPoints` rendering.
- [ ] `UsdVol` / OpenVDB volumetric rendering support.
- [ ] Live scene hierarchy & skeleton joint inspector panel in Dear ImGui.
- [ ] Live shader hot-reload file watcher UI toggle and timing profiler overlay (Vulkan timestamp queries).

### Platform & Infrastructure
- [ ] Native Windows 11 (MSVC 2022+ / Ninja) CI build & verification.
- [ ] macOS (AppleClang / MoltenVK) build support (non-RT fallback path).
- [ ] Optional Wayland WSI toggle (`USD_VK_ENABLE_WAYLAND`) for native Linux Wayland sessions.
- [ ] Consolidate legacy `origin/main` vs `origin/master` remote default branch split (see [`doc/FORENSIC_AUDIT.md`](FORENSIC_AUDIT.md)).
- [ ] Namespace migration of remaining legacy global classes (`Application`, `Camera`, `Scene`, `USDStage`, `Mesh`, `VulkanContext`, `Renderer`) into `namespace usd_vk`.
