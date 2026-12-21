# Contributing to `usd_vulkan_engine`

Thank you for helping improve `usd_vulkan_engine`!

---

## 1. Development Environment & Platform Policy

- **Primary Verified Target:** Native **Rocky Linux 9.9 (x86_64)**, `gcc-toolset-15` (GCC `15.2.1`, `-std=c++23`), `/usr/bin/cmake` (`3.31.8`, min `3.27`), Ninja, Vulkan `1.3/1.4` (`VK_LAYER_KHRONOS_validation` active).
- **Secondary Target:** WSL2 Rocky Linux 9/10 on Windows 11 (best-effort; keep X11/WSLg and non-RT fallback paths working).
- Open an issue before starting large architectural changes (e.g., new render passes, native Windows/MSVC or macOS/MoltenVK ports, or USD schema additions).

See [`doc/building.md`](doc/building.md) for full toolchain setup.

---

## 2. Build & Verification Checklist

Every pull request MUST pass the full clean build and verification checklist before merge:

```bash
# 1. Configure & build with zero compiler errors and zero warnings (GCC 15.2.1, C++23)
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release

# 2. Run all Catch2 / CTest suites with Vulkan validation enabled (must be 100% PASS, 0 validation errors)
/usr/bin/ctest --preset gcc15-release --output-on-failure

# 3. Validate any added or modified .usda files with Pixar usdchecker --strict (0 errors, 0 warnings)
./OpenUSD/install/26.11.1/bin/usdchecker --strict data/scenes/<modified_scene>.usda

# 4. Run a headless smoke test from the repository root (0 Vulkan validation errors, 0 stray files)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/01_cornell_box_gi.usda
```

Include your host OS, compiler version, GPU model, and Vulkan driver version in the pull request description whenever a change touches rendering, shaders, UI, or application lifecycle.

---

## 3. Code & Architecture Standards

- **C++23 & Warning Hygiene:** All targets compile with `-std=c++23 -Wall -Wextra` and must build with **0 warnings**. Check all `[[nodiscard]]` Vulkan-Hpp return values cleanly.
- **Namespace Policy (`namespace usd_vk`):**
  - All **new and refactored modules** (e.g., `src/core/`, `src/material/`, `src/ui/`, `src/render/texture_manager.*`, `src/render/material_pipeline_cache.*`, `src/render/gi/*`) MUST live in `namespace usd_vk`.
  - Legacy top-level classes (`Application`, `Camera`, `Scene`, `USDStage`, `Mesh`, `VulkanContext`, `VulkanSwapchain`, `Renderer`) remain in the global namespace for source compatibility until migrated deliberately; do not introduce new global-namespace types.
- **Clean Module Boundaries:**
  - Keep `<pxr/...>` OpenUSD headers strictly encapsulated inside `src/usd/` (and `src/scene/scene.cpp`); never leak `<pxr/...>` into `src/scene/scene.hpp` or `src/render/`.
  - Keep `MaterialX` headers encapsulated inside `src/material/` (pImpl pattern in `MaterialXCompiler`).
  - Keep `VMA_IMPLEMENTATION` exclusively in `src/render/vma_impl.cpp` and `STB_IMAGE_IMPLEMENTATION` / `TINYEXR_IMPLEMENTATION` exclusively in `src/material/image_io_impl.cpp`.
- **Vulkan Safety & Resource Ownership:**
  - Allocate GPU buffers and images through **VMA** (`VulkanContext::getVmaAllocator()`).
  - Keep creation, synchronization (`synchronization2` / per-frame fences / per-swapchain-image semaphores), resize recreation, and reverse-order destruction explicit and leak-free with **0 Vulkan validation errors**.
  - Support both Hardware-RT (`VK_KHR_ray_query` + `VK_KHR_acceleration_structure`) and non-RT fallback (`--no-rt` / devices without RT extensions).
- **No Placeholder / Theater Tests:**
  - Never mask failures behind `if (op())` skips or `REQUIRE(true)` stubs.
  - Add real Catch2 v3 assertions covering core utilities, OpenUSD extraction, MaterialX/OpenPBR compilation, and headless GPU rendering / radiometric checks.
- **Repository Hygiene:**
  - Never commit build outputs (`build/`), compiled SPIR-V (`*.spv`), CPM caches (`.cpm-cache/`), native builds (`OpenUSD/`), `imgui.ini`, or Tier-2 external datasets (`data/external/*`, `data/downloads/*`).
  - Keep Tier-1 committed synthetic assets under `data/` pure ASCII, MIT-compatible, and `< 500 KB` total.

---

## 4. Documentation Expectations

- Update [`README.md`](README.md) and the corresponding guides under `doc/` (`building.md`, `architecture.md`, `usd_and_materials.md`, `testing.md`, `TODO.md`, `THIRD_PARTY_LICENSES.md`) whenever CLI flags, dependencies, build steps, test suites, or rendering features change.
- Never claim a feature works until it is verified by automated tests.

---

## 5. License

By contributing to this repository, you agree that your contributions are licensed under the **MIT License** (see [`LICENSE`](LICENSE)).
