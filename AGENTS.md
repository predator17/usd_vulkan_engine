# `usd_vulkan_engine` — Repository Agent Adapter

Repository-specific ground truth for `usd_vulkan_engine` (paired with the global `predator-harness` plugin and [`.agents/harness.json`](.agents/harness.json)).

## 1. Project Identity & Core Architecture Map

Real-time **C++23 / Vulkan 1.3–1.4 / OpenUSD `v26.11.1` / MaterialX `v1.39.6` / OpenPBR `v1.1.2`** hybrid hardware-RT Lumen GI viewer evolving toward a USD-Native 3D Authoring Agent.

- **Modules (`src/`):** `core/`, `usd/`, `scene/`, `animation/`, `command/`, `material/`, `camera/`, `render/` (+ `render/gi/`), `shaders/` (20 SPIR-V entrypoints + 3 shared `.glsl` headers), `ui/` (floating Dear ImGui `v1.93.1`), `app/`.
- **Authoritative Docs:** [`docs/architecture.md`](docs/architecture.md), [`docs/roadmap.md`](docs/roadmap.md), [`docs/building.md`](docs/building.md), [`docs/testing.md`](docs/testing.md), [`docs/cli.md`](docs/cli.md), [`docs/usd_and_materials.md`](docs/usd_and_materials.md), [`CONTRIBUTING.md`](CONTRIBUTING.md).
- **CI Gates ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)):** 4 required status checks on `main` — `Linux (Ubuntu 24.04, GCC + Ninja + llvmpipe)`, `Windows (MSVC 2022 + Ninja + C++23)`, `macOS 15 (AppleClang + Ninja + MoltenVK)`, and `Docs, CMakePresets, Scripts & Tier-1 Assets Lint`. All GitHub Actions `uses:` lines MUST stay pinned to full 40-char commit SHAs and Vulkan SDK `1.4.370.0`.

## 2. Exact Verified Build, Test & Validation Commands

> Invoke `/usr/bin/cmake` (`3.31.8`) explicitly on Rocky Linux 9.9 if an older user-local `cmake` shadows `PATH`.

```bash
# Release & Debug (Debug enables Vulkan validation layers)
/usr/bin/cmake --preset gcc15-release && /usr/bin/cmake --build --preset gcc15-release --parallel
/usr/bin/cmake --preset gcc15-debug   && /usr/bin/cmake --build --preset gcc15-debug --parallel

# All 7 Catch2 v3.16.1 suites (core, usd, command, material, render, lumen_gi, gui)
# Registered with --warn NoAssertions --warn UnmatchedTestSpec (NEVER --warn NoTests)
/usr/bin/ctest --preset gcc15-release --output-on-failure

# Strict OpenUSD validation on all 10 Tier-1 .usda scenes (0 errors, 0 warnings)
( set -euo pipefail; shopt -s nullglob; files=(data/scenes/*.usda data/scenes/lib/*.usda); test "${#files[@]}" -eq 10; \
  for f in "${files[@]}"; do ./third_party/openusd/install/26.11.1/bin/usdchecker --strict "$f"; done )

# SPIR-V validation on all 20 compiled .spv binaries
( set -euo pipefail; mapfile -d '' -t files < <(find build/gcc15-release/shaders -name '*.spv' -print0 | sort -z); test "${#files[@]}" -gt 0; \
  for f in "${files[@]}"; do spirv-val --target-env vulkan1.3 "$f"; done )
```

## 3. Hard Module Boundaries & Invariants

- **100% `namespace usd_vk`:** Every engine class, struct, enum, and utility across `src/` lives inside `namespace usd_vk`.
- **Zero `<pxr/...>` header leaks:** `<pxr/...>` compiles ONLY in `src/usd/` (`src/usd/stage_internal.hpp` keeps `<pxr/usd/usd/stage.h>` out of public `src/usd/stage.hpp`) and `src/scene/scene.cpp` — NEVER in `src/scene/*.hpp`, `src/command/`, `src/render/`, `src/ui/`, or `src/app/`.
- **Zero `<MaterialX*>` header leaks:** `<MaterialX*>` compiles ONLY inside `src/material/materialx_compiler.cpp`.
- **Decoupled `render` ↔ `ui` & acyclic layering:** `src/render/` NEVER includes `ui/...` (use `OverlayRenderCallback` / `SwapchainRecreatedCallback`); `src/command/` (`usd_vk_command`) has zero `ui`, `render`, `<pxr>`, or `<MaterialX*>` deps; `src/usd/volume_data.hpp` owns `SceneVolume`.
- **Vulkan / VMA / cross-platform safety:** Allocate GPU resources via VMA (`0` leaked allocations across resizes/`0×0` minimize); use `SingleTimeCommandScope` for transient uploads; preserve both Hardware-RT and non-RT (`--no-rt` / `eCpu` llvmpipe) paths; avoid `std::jthread` in macOS-compiled core targets (`src/core`, `src/camera`, `src/animation`, `tests/core`); never write stray `./imgui.ini` or hardcode `/tmp/` paths in C++ source/tests.
- **Hermetic dependencies:** Native stack lives in gitignored `third_party/openusd/` ([`scripts/setup_usd.sh`](scripts/setup_usd.sh)) and `.cpm-cache/` ([`scripts/download_dependencies.sh`](scripts/download_dependencies.sh)). Use `/bootstrap-deps` before adding any new native dependency.

## 4. Visual & Interactive UAT (`DISPLAY=:1`)

```bash
# Deterministic headless 24-frame visual capture (pre-UI PNG, composite UI PNG, clean linear HDR EXR)
DISPLAY=:1 ./build/gcc15-release/src/app/usd_vulkan_engine \
  --headless --frames 24 \
  --screenshot /tmp/uat_clean.png --screenshot-ui /tmp/uat_ui.png --exr-out /tmp/uat_hdr.exr \
  --ui-panels stats,gi,outliner --select-prim /World/Geometry/TallBox \
  data/scenes/01_cornell_box_gi.usda

# Interactive desktop launch (pass --no-rt to verify non-RT fallback; --camera <idx|name|path>)
DISPLAY=:1 ./build/gcc15-release/src/app/usd_vulkan_engine data/scenes/01_cornell_box_gi.usda
```

## 5. Repo-Specific Risk Tiers (`S / M / L`) & Founder Confirmation

- **Tier S (Mechanical — proceed cleanly):** Typos, stale doc counts, compiler warning fixes, isolated test assertions with zero behavior/API trade-offs.
- **Tier M (Non-trivial trade-offs — confirm with founder first):** New CLI flags, shader/GI pass changes, CMake/preset options, CI workflow or CTest policy changes, USD extraction/authoring semantics.
- **Tier L (High-impact / irreversible — mandatory explicit founder confirmation):** Merging PRs, GitHub Rulesets/repo settings, adding CPM/native dependencies or SDKs, public ABI/module boundary changes, destructive git/file operations, BYOK/keychain/secret-handling code.
