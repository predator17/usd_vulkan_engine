# Contributing to `usd_vulkan_engine`

Thank you for helping improve `usd_vulkan_engine`! All development targets the single canonical **`main`** branch.

---

## 1. Development Environment & CI Matrix

- **Primary Live-GPU Verified Target:** Native **Rocky Linux 9.9 (`x86_64`)**, `gcc-toolset-15` (GCC `15.2.1`, `-std=c++23`), `/usr/bin/cmake` (`3.31.8`, min `3.27`), Ninja, LunarG **Vulkan SDK `1.4.370.0`** (`VK_LAYER_KHRONOS_validation` active).
- **GitHub Actions CI Matrix (`main` branch, [`.github/workflows/ci.yml`](.github/workflows/ci.yml)):**
  - **Linux (`ubuntu-24.04`, `linux-gcc-release`):** GCC + Ninja + LunarG Vulkan SDK + full OpenUSD/MaterialX stack + SPIR-V validation + `usd_vk_core_tests`, `usd_vk_usd_tests`, `xvfb-run` Mesa `llvmpipe` `usd_vk_render_tests`, CLI checks, and headless `--no-rt` smoke tests.
  - **Windows 11 (`windows-latest`, `msvc-release`):** MSVC 2022+ x64 + Ninja + C++23 + Vulkan SDK + `usd_vk_core_tests` (`-DUSD_VK_REQUIRE_USD=OFF`).
  - **macOS 15 (`macos-15`, `macos-release`):** AppleClang + Ninja + C++23 + LunarG Vulkan SDK / MoltenVK + `usd_vk_core_tests` (`-DUSD_VK_REQUIRE_USD=OFF`).
  - **Docs & Assets Lint:** `CMakePresets.json` validation, relative Markdown link check across all tracked `.md` files, `bash -n scripts/*.sh`, and Tier-1 USD/MaterialX schema/header/budget verification (`<= 500 KiB`).
- **Secondary Target:** WSL2 Rocky Linux 9/10 on Windows 11 (best-effort; keep X11/WSLg and non-RT fallback paths working).
- Open an issue before starting large architectural changes (e.g., new render passes, external upscaler SDK integrations, or new USD schema extractors).

See [`doc/building.md`](doc/building.md) for full toolchain setup across all platforms.

---

## 2. Build & Verification Checklist

Every pull request targeting **`main`** MUST pass the full clean build and verification checklist before merge:

```bash
# 1. Configure & build with zero compiler errors and zero warnings (GCC 15.2.1, C++23)
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release

# 2. Run all 6 Catch2 / CTest suites with Vulkan validation enabled
#    (must be 6/6 PASS — 169 default + 2 hidden = 171 test cases, 5,960,754 assertions, 0 Vulkan 1.4.370.0 validation errors)
/usr/bin/ctest --preset gcc15-release --output-on-failure

# 3. Validate any added or modified .usda files with Pixar usdchecker --strict (0 errors, 0 warnings)
./OpenUSD/install/26.11.1/bin/usdchecker --strict data/scenes/<modified_scene>.usda

# 4. Run a headless smoke test from the repository root (0 Vulkan validation errors, 0 stray files)
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/01_cornell_box_gi.usda
```

Include your host OS, compiler version, GPU model, and Vulkan driver version in the pull request description whenever a change touches rendering, shaders, UI, or application lifecycle.

---

## 3. Code & Architecture Standards

- **C++23 & Cross-Platform Warning Hygiene:** All targets compile with `-std=c++23` and `-Wall -Wextra` (GCC/Clang) or `/W4` (MSVC) and MUST build with **0 warnings**. Check all `[[nodiscard]]` Vulkan-Hpp return values cleanly.
- **100% `namespace usd_vk` Policy:**
  - **Every** engine class, struct, enum, and utility across ALL `src/` modules (`core`, `camera`, `animation`, `usd`, `scene`, `material`, `render`, `ui`, `app`) lives strictly inside **`namespace usd_vk`** (**0 global-namespace engine symbols**).
  - Never introduce global-namespace engine types or free functions (outside `main()` and C/GLFW trampoline callbacks in anonymous namespaces).
- **Strict Module Boundaries (Verified Zero Leaks):**
  - Keep `<pxr/...>` OpenUSD headers strictly encapsulated inside `src/usd/` and `src/scene/scene.cpp`. Never include `<pxr/...>` in `src/scene/*.hpp`, `src/render/`, `src/ui/`, or `src/app/`.
  - Keep `<MaterialX*>` headers strictly encapsulated inside `src/material/` (`MaterialXCompiler` pImpl and `bakeProceduralMaps`/`compileGBufferShader`). Never include `<MaterialX*>` in `src/render/` or `src/app/`.
  - Keep `VMA_IMPLEMENTATION` exclusively in `src/render/vma_impl.cpp` and `STB_IMAGE_IMPLEMENTATION` / `STB_IMAGE_WRITE_IMPLEMENTATION` / `TINYEXR_IMPLEMENTATION` exclusively in `src/material/image_io_impl.cpp`.
- **Vulkan Safety & Resource Ownership:**
  - Allocate GPU buffers and images through **VMA** (`usd_vk::VulkanContext::getVmaAllocator()`).
  - Keep creation, synchronization (`synchronization2`, per-frame fences, per-swapchain-image present semaphores, timeline semaphores for async compute), real-time viewport resize (`0×0` minimize/restore + swapchain/GI/upscaler/ImGui recreation), and reverse-order destruction explicit and leak-free with **0 Vulkan validation errors**.
  - Support both Hardware-RT (`VK_KHR_ray_query` + `VK_KHR_acceleration_structure`) and non-RT fallback (`--no-rt` / devices without RT extensions), as well as portable temp directories (`std::filesystem::temp_directory_path()`, never hardcoded `/tmp/`).
- **No Placeholder / Theater Tests:**
  - Never mask failures behind `if (op())` skips, silent early returns, or `REQUIRE(true)` stubs; use explicit Catch2 `SKIP` for optional external datasets and keep zero hardcoded developer paths (`USD_VK_ALAB_DIR` + `TEST_DATA_DIR/external/alab`).
  - Add real Catch2 v3 assertions covering core/camera/animation utilities, OpenUSD extraction, MaterialX/OpenPBR/BCn/UDIM/upscaling, Vulkan GPU scalability passes, headless radiometric/temporal-stability/VMA-leak checks, and real ID-verified interactive GUI scenarios (`usd_vk_gui_tests`).
- **Repository Hygiene:**
  - Never commit build outputs (`build/`, `out/`, `cmake-build-*/`), compiled SPIR-V (`*.spv`), CPM caches (`.cpm-cache/`), native builds (`OpenUSD/`), `imgui.ini`, compressed archives (`*.zip`, `*.tar.gz`, `*.tgz`, `*.tar.xz`), or Tier-2 external datasets (`data/external/*`, `data/external/alab`, `data/downloads/` — all explicitly gitignored in `.gitignore`).
  - Keep Tier-1 committed synthetic assets under `data/` pure ASCII, MIT-compatible, `usdchecker --strict` clean (with `inputs:normalize = true` on `DistantLight`s and explicit `verticalAperture`), and `<= 500 KiB` total (`461.58 KiB`).

---

## 4. Documentation Expectations

- Update [`README.md`](README.md) and the corresponding guides under `doc/` (`building.md`, `architecture.md`, `usd_and_materials.md`, `testing.md`, `USD_TEST_DATASETS.md`, `TODO.md`, `THIRD_PARTY_LICENSES.md`) whenever CLI flags, presets, dependencies, test suites, or rendering features change.
- Verify all relative Markdown links and GFM heading anchors resolve cleanly, and never claim a feature works until it is verified by automated tests.

---

## 5. License

By contributing to this repository, you agree that your contributions are licensed under the **MIT License** (see [`LICENSE`](LICENSE)).
