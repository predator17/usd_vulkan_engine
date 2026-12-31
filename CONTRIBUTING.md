# Contributing to `usd_vulkan_engine`

Thank you for helping improve `usd_vulkan_engine`! All development targets the canonical **`main`** branch. Please also review our [`GOVERNANCE.md`](GOVERNANCE.md), [`MAINTAINERS.md`](MAINTAINERS.md), [`CODE_OF_CONDUCT.md`](CODE_OF_CONDUCT.md), and [`SECURITY.md`](SECURITY.md).

**Developer Certificate of Origin (DCO):** Every non-merge commit in a pull request MUST include a `Signed-off-by:` trailer (verified automatically by [`.github/workflows/dco.yml`](.github/workflows/dco.yml)). Sign commits cleanly with `git commit -s` (or retroactively with `git rebase --signoff main`).

---

## 1. Development Environment & CI Matrix

- **Primary Live-GPU Target:** Native **Rocky Linux 9.9 (`x86_64`)**, `gcc-toolset-15` (GCC `15.2.1`, `-std=c++23`), and project-local hermetic dependencies provisioned via [`deps.manifest.json`](deps.manifest.json) + [`scripts/bootstrap.py`](scripts/bootstrap.py) into gitignored `.toolchain/` (CMake `3.31.8`, Ninja `1.12.1`, slim LunarG **Vulkan SDK `1.4.370.0`**), `third_party/src/`, `third_party/openusd/`, `cmake/LocalDeps.cmake`, and `CMakeUserPresets.json` (`local-{release,debug,asan,coverage}`). System `/usr/bin/cmake` (`3.31.8`, min `3.27`) + Ninja + `CMakePresets.json` (`gcc15-*`) remains supported alongside the hermetic flow.
- **GitHub Actions CI Matrix ([`.github/workflows/ci.yml`](.github/workflows/ci.yml) + Security/QA Workflows):**
  - **Linux (`ubuntu-24.04`, `linux-gcc-release`, `-DUSD_VK_WARNINGS_AS_ERRORS=ON`):** Full OpenUSD/MaterialX stack, `usdchecker --strict` Tier-1 scene validation, SPIR-V compilation + `spirv-val` verification (`21` SPIR-V entrypoints + `3` `.glsl` headers = `24` shader files), `usd_vulkan_ground_truth.py` + `check_spirv_contracts.py`, `usd_vk_core_tests`, `usd_vk_usd_tests` & `usd_vk_command_tests`, plus `xvfb-run` Mesa `llvmpipe` runs of `usd_vk_render_tests`, `usd_vk_material_tests`, `usd_vk_gui_tests`, and headless `--no-rt` smoke tests.
  - **Windows 11 (`windows-latest`, `msvc-release`, `-DUSD_VK_WARNINGS_AS_ERRORS=ON`):** MSVC 2022+ x64 + Ninja + C++23 + Vulkan SDK + `usd_vk_core_tests` (`-DUSD_VK_REQUIRE_USD=OFF`).
  - **macOS 15 (`macos-15`, `macos-release`, `-DUSD_VK_WARNINGS_AS_ERRORS=ON`):** AppleClang + Ninja + C++23 + LunarG Vulkan SDK / MoltenVK + `usd_vk_core_tests` (`-DUSD_VK_REQUIRE_USD=OFF`).
  - **Docs, Presets, Scripts & Tier-1 Assets Lint:** Validates all 9 `CMakePresets.json` user presets (including `linux-gcc-asan`), checks 100% of relative Markdown links across root docs (`README.md`, `GOVERNANCE.md`, `MAINTAINERS.md`, `CONTRIBUTING.md`, etc.) and all Markdown guides under `docs/`, validates `bash -n`, `py_compile`, 40-char SHA-pinned Actions, enforced `clang-format 22.1.8` (`--dry-run --Werror`), and Tier-1 asset budgets (`<= 500 KiB`).
  - **Dedicated Governance, Security & Docs Workflows:** [DCO Sign-Off](.github/workflows/dco.yml), [PR Auto-Labeler](.github/workflows/labeler.yml), [ASan/UBSan & `clang-tidy`](.github/workflows/asan-and-tidy.yml), [CodeQL](.github/workflows/codeql.yml), [OpenSSF Scorecard](.github/workflows/scorecard.yml), [Doxygen API Docs & Pages](.github/workflows/docs.yml), and [Tagged Release + SBOM/SLSA Attestation](.github/workflows/release.yml).
- **Secondary Target:** WSL2 Linux on Windows 11 (best-effort; preserve X11/WSLg and `--no-rt` fallback paths).
- Review [`docs/roadmap.md`](docs/roadmap.md) and open GitHub Issues — all 9 Phase 0 milestones are now implemented on `main` ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9) on `main @ f611b59`; [`#3`](https://github.com/predator17/usd_vulkan_engine/issues/3)–[`#5`](https://github.com/predator17/usd_vulkan_engine/issues/5) & [`#33`](https://github.com/predator17/usd_vulkan_engine/issues/33)–[`#35`](https://github.com/predator17/usd_vulkan_engine/issues/35) on `main @ 7be6e85` via PR [`#32`](https://github.com/predator17/usd_vulkan_engine/pull/32); [`#2`](https://github.com/predator17/usd_vulkan_engine/issues/2) on `main @ 6e657ce` via PR [`#41`](https://github.com/predator17/usd_vulkan_engine/pull/41); [`#6`](https://github.com/predator17/usd_vulkan_engine/issues/6) on `main @ bad4396` via PR [`#44`](https://github.com/predator17/usd_vulkan_engine/pull/44)), leaving the 11 **`[TO-DO]`** 3-gear RT/PT, Stylized NPR & 3D Authoring Agent RFCs ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)–[`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36)–[`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) — or open a new GitHub Issue before starting major architectural changes (e.g., new render passes, vendor upscaler/denoiser integrations, new USD schema extractors, or roadmap phase milestones).

See [`docs/building.md`](docs/building.md) for full cross-platform build setup.

---

## 2. Build & Verification Checklist

Every pull request targeting **`main`** MUST pass the clean build and verification checklist before merge (hermetic project-local flow preferred; classic `gcc15-release` / `linux-gcc-release` presets also work):

```bash
# 0. One-time hermetic bootstrap (.toolchain/, third_party/src/, third_party/openusd/, CMakeUserPresets.json)
python3 scripts/bootstrap.py all

# 1. Configure & build with zero compiler errors and zero warnings (opt-in -DUSD_VK_WARNINGS_AS_ERRORS=ON)
.toolchain/cmake/3.31.8/bin/cmake --preset local-release
.toolchain/cmake/3.31.8/bin/cmake --build --preset local-release --parallel

# 2. Pre-compile clangd diagnostics & header-leak audit (0 forbidden external headers)
.agents/scripts/check_clangd.sh --changed
python3 scripts/bootstrap.py audit-headers --build-dir build/local-release

# 3. Run all 7 Catch2 / CTest suites (core, usd, command, material, render, lumen_gi, gui — 7/7 PASS)
#    Use local-debug / gcc15-debug (or -DUSD_VULKAN_ENGINE_VALIDATION=ON) to verify 0 Vulkan validation errors
.toolchain/cmake/3.31.8/bin/ctest --preset local-release --output-on-failure

# 4. Run architecture ground-truth, SPIR-V ABI contracts, Sync-Val (Debug build), and usdchecker --strict
python3 .agents/scripts/usd_vulkan_ground_truth.py
python3 .agents/scripts/check_spirv_contracts.py --build-dir build/local-release
.agents/scripts/run_sync_val.sh
./third_party/openusd/install/26.11.1/bin/usdchecker --strict data/scenes/<modified_scene>.usda

# 5. Run a headless smoke test from the repository root (0 validation errors, 0 stray files)
./build/local-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/01_cornell_box_gi.usda
```

When changing memory management, concurrency, or parser code, also consider running the **`local-asan`** or **`linux-gcc-asan`** preset (Debug + ASan/UBSan). Include your host OS, compiler version, GPU model, and Vulkan driver version in the pull request description whenever a change touches rendering, shaders, UI, or application lifecycle.

---

## 3. Code Formatting, Static Analysis & Architecture Standards

- **Formatting & Editor Hygiene:** Follow [`.clang-format`](.clang-format) (C++23, 4-space indentation, 120-column limit; strictly enforced in CI Job 4 with pinned **`clang-format 22.1.8`**), [`.clang-tidy`](.clang-tidy), and [`.editorconfig`](.editorconfig) (LF line endings enforced via [`.gitattributes`](.gitattributes)). Keep all engine targets warning-free under [`cmake/CompilerWarnings.cmake`](cmake/CompilerWarnings.cmake) (`-Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Woverloaded-virtual -Wformat=2 -Wimplicit-fallthrough` / `/W4 /permissive-`).
- **100% `namespace usd_vk` Policy:**
  - **Every** engine class, struct, enum, and utility across ALL `src/` modules lives strictly inside **`namespace usd_vk`** (zero global-namespace engine symbols outside `main()` and C/GLFW trampoline callbacks in anonymous namespaces).
- **Strict Hydra-Clean Module Boundaries:**
  - Isolate `<pxr/...>` OpenUSD headers strictly inside `src/usd/` (`src/usd/stage_internal.hpp` keeps `<pxr/usd/usd/stage.h>` out of public `src/usd/stage.hpp`) and `src/scene/scene.cpp`. Never include `<pxr/...>` in `src/scene/*.hpp`, `src/command/`, `src/render/`, `src/ui/`, or `src/app/`.
  - Keep `usd` acyclic with `scene` (`src/usd/volume_data.hpp` owns `SceneVolume`; `src/scene/volume.hpp` forwards it).
  - Keep `render` decoupled from `ui` (connect overlays via `Renderer::setOverlayRenderCallback` and `Renderer::setSwapchainRecreatedCallback`; never `#include "ui/..."` in `src/render/`).
  - Keep `<MaterialX*>` headers strictly inside `src/material/materialx_compiler.cpp` (`MaterialXCompiler` pImpl); shared material helpers such as `src/material/opacity_classifier.{hpp,cpp}` in `usd_vk_material` stay `<MaterialX*>`-free so `usd_vk_usd` can link `usd_vk_material` privately without leaking `<MaterialX*>`.
  - Keep `VMA_IMPLEMENTATION` exclusively in `src/render/vma_impl.cpp` and `STB_IMAGE_*` / `TINYEXR_IMPLEMENTATION` exclusively in `src/material/image_io_impl.cpp`.
  - **Command Bus & `[TO-DO]` Planned Render/Authoring Modules / Secret Hygiene ([`#9`](https://github.com/predator17/usd_vulkan_engine/issues/9), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17), [`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37), see [`docs/roadmap.md`](docs/roadmap.md)):** The implemented `src/command/` (`usd_vk_command`) module and future `[TO-DO]` `src/render/stylized/`, `src/agent/` (`usd_vk_agent`), and `src/creation/` modules MUST live strictly inside `namespace usd_vk`, MUST NEVER include `<pxr/...>` or `<MaterialX*>` headers directly (routing USD mutations through `src/usd/` PIMPL APIs and `src/scene/`), and MUST keep `src/command/` and `src/render/` decoupled from `src/ui/`. Any future BYOK LLM or generative-asset provider code MUST store API keys strictly in OS native keychains or ephemeral environment variables (never in repository files, `imgui.ini`, JSON config files, USD layers/`customData`, session transcripts, or logs) and MUST scrub active secrets via `usd_vk::Logger` redaction.
- **Vulkan Safety & Resource Ownership:**
  - Allocate GPU buffers and images through **VMA** (`usd_vk::VulkanContext::getVmaAllocator()`).
  - Use `VulkanContext::acquireSingleTimeCommands()` (`SingleTimeCommandScope`) for transient one-shot command buffers, keep destructors and move operations `noexcept` and deterministic (RAII), maintain zero VMA leaks across dynamic viewport resizes and `0×0` minimize/restore, and ensure zero Vulkan validation errors.
  - Preserve both Hardware-RT (`VK_KHR_ray_query` + `VK_KHR_acceleration_structure`) and non-RT fallback (`--no-rt`) paths, and use `std::filesystem::temp_directory_path()` instead of hardcoded `/tmp/`.
- **Real Automated Tests Only:**
  - Never mask failures behind silent early returns or tautological assertions; use explicit Catch2 `SKIP` for optional external datasets and keep zero hardcoded developer paths (`USD_VK_ALAB_DIR` + `TEST_DATA_DIR/external/alab`).
  - Add Catch2 v3 assertions in the appropriate suite (`core`, `usd`, `command`, `material`, `render`, `lumen_gi`, or the 5-file 100%-widget `usd_vk_gui_tests` harness using `WidgetRectTracker` + `GuiHumanDriver`).
- **Repository Hygiene:**
  - Never commit build outputs (`build/`), compiled SPIR-V (`*.spv`), hermetic toolchain/source/native installs (`.toolchain/`, `third_party/src/`, `third_party/openusd/`), generated local CMake files (`cmake/LocalDeps.cmake`, `CMakeUserPresets.json`), local visual baselines (`.agents/baselines/`), legacy CPM caches (`.cpm-cache/`), `imgui.ini` (interactive runs write to OS user-config dirs), compressed archives, or Tier-2 external datasets (`data/external/*`, `data/external/alab`, `data/downloads/`).
  - Keep Tier-1 committed synthetic assets under `data/scenes/` and `data/materials/` pure ASCII, MIT-compatible, `usdchecker --strict` clean, and `<= 500 KiB` total.

---

## 4. Documentation Expectations

- Update [`README.md`](README.md), [`CHANGELOG.md`](CHANGELOG.md), and the corresponding guides under `docs/` (`roadmap.md`, `cli.md`, `building.md`, `architecture.md`, `usd_and_materials.md`, `testing.md`, `usd_test_datasets.md`) plus [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) whenever CLI flags, presets, dependencies, test suites, rendering features, or roadmap milestones change.
- **Mandatory `[TO-DO]` Documentation Discipline:** Keep all "Implemented Today" sections 100% faithful to `main`. Every planned capability, module, CLI flag, hotkey, build option, security boundary, or test gate not yet implemented in code MUST carry an explicit **`[TO-DO]`** tag with its GitHub issue link and cross-link to [`docs/roadmap.md`](docs/roadmap.md). When a PR implements a planned RFC, remove its `[TO-DO]` markers and update [`docs/roadmap.md`](docs/roadmap.md) in the same PR.
- Verify all relative Markdown links and images resolve cleanly with zero personal/machine-specific paths, and avoid hardcoding volatile assertion counts in documentation.

---

## 5. License

By contributing to this repository, you agree that your contributions are licensed under the **MIT License** (see [`LICENSE`](LICENSE)).
