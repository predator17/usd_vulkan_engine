# `usd_vulkan_engine` — Repository Agent Adapter

Repo-specific ground truth for `usd_vulkan_engine` (paired with global `predator-harness` and [`.agents/harness.json`](.agents/harness.json)).

## 1. Project Identity & Core Architecture Map

Real-time **C++23 / Vulkan 1.3–1.4 / OpenUSD `v26.11.1` / MaterialX `v1.39.6` / OpenPBR `v1.1.2`** hybrid hardware-RT Lumen GI viewer evolving into a USD-Native 3D Authoring Agent.

- **Modules (`src/`):** `core/`, `usd/`, `scene/`, `animation/`, `command/`, `material/`, `camera/`, `render/` (+ `render/gi/`), `shaders/` (20 SPIR-V entrypoints + 3 `.glsl` headers), `ui/` (floating Dear ImGui `v1.93.1`), `app/`.
- **Authoritative Docs:** [`docs/architecture.md`](docs/architecture.md), [`docs/roadmap.md`](docs/roadmap.md), [`docs/building.md`](docs/building.md), [`docs/testing.md`](docs/testing.md), [`docs/cli.md`](docs/cli.md), [`docs/usd_and_materials.md`](docs/usd_and_materials.md), [`CONTRIBUTING.md`](CONTRIBUTING.md).
- **CI Gates ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)):** 4 required checks on `main` (`Linux (Ubuntu 24.04, GCC + Ninja + llvmpipe)`, `Windows (MSVC 2022 + Ninja + C++23)`, `macOS 15 (AppleClang + Ninja + MoltenVK)`, `Docs, CMakePresets, Scripts & Tier-1 Assets Lint`). Keep all remote `uses:` 40-char SHA-pinned and Vulkan SDK at `1.4.370.0`.

## 2. Verified Build, Static Check, Test & Validation Commands

> **Hermetic Flow:** Run `python3 scripts/bootstrap.py all` once to populate gitignored `.toolchain/` (CMake `3.31.8`, Ninja `1.12.1`, slim Vulkan SDK `1.4.370.0`), `third_party/{src,openusd}/`, `cmake/LocalDeps.cmake`, and `CMakeUserPresets.json`. Without `.toolchain/`, invoke `/usr/bin/cmake` explicitly on Rocky 9.9.

```bash
# Hermetic project-local build, test, pre-compile clangd & header-leak audit (preferred)
python3 scripts/bootstrap.py all
.toolchain/cmake/3.31.8/bin/cmake --preset local-release && .toolchain/cmake/3.31.8/bin/cmake --build --preset local-release --parallel
.agents/scripts/check_clangd.sh --changed
.toolchain/cmake/3.31.8/bin/ctest --preset local-release --output-on-failure
python3 scripts/bootstrap.py audit-headers --build-dir build/local-release

# Classic Rocky 9.9 GCC 15 presets (Debug enables validation; 7 Catch2 suites w/ --warn NoAssertions --warn UnmatchedTestSpec)
/usr/bin/cmake --preset gcc15-release && /usr/bin/cmake --build --preset gcc15-release --parallel
/usr/bin/cmake --preset gcc15-debug   && /usr/bin/cmake --build --preset gcc15-debug --parallel
/usr/bin/ctest --preset gcc15-release --output-on-failure

# Strict OpenUSD (10 Tier-1 .usda) & SPIR-V (20 .spv) validation
( set -euo pipefail; shopt -s nullglob; files=(data/scenes/*.usda data/scenes/lib/*.usda); test "${#files[@]}" -eq 10; \
  for f in "${files[@]}"; do ./third_party/openusd/install/26.11.1/bin/usdchecker --strict "$f"; done )
( set -euo pipefail; mapfile -d '' -t files < <(find build/local-release/shaders -name '*.spv' -print0 | sort -z); test "${#files[@]}" -gt 0; \
  for f in "${files[@]}"; do .toolchain/vulkan/1.4.370.0/x86_64/bin/spirv-val --target-env vulkan1.3 "$f"; done )
```

## 3. Hard Module Boundaries & Invariants

- **100% `namespace usd_vk`:** Every engine type and utility across `src/` lives inside `namespace usd_vk`.
- **Zero `<pxr/...>` / `<MaterialX*>` leaks:** `<pxr/...>` compiles ONLY in `src/usd/` (`stage_internal.hpp` keeps `<pxr/usd/usd/stage.h>` out of `stage.hpp`) and `src/scene/scene.cpp`; `<MaterialX*>` compiles ONLY in `src/material/materialx_compiler.cpp`.
- **Decoupled acyclic layering:** `src/render/` NEVER includes `ui/...` (use `OverlayRenderCallback` / `SwapchainRecreatedCallback`); `src/command/` (`usd_vk_command`) has zero `ui`, `render`, `<pxr>`, or `<MaterialX*>` deps; `src/usd/volume_data.hpp` owns `SceneVolume`.
- **Vulkan / VMA / portability:** Allocate GPU memory via VMA (`0` leaks across resizes/`0×0` minimize); use `SingleTimeCommandScope` for transient uploads; preserve both Hardware-RT and non-RT (`--no-rt` / `eCpu` llvmpipe) paths; avoid `std::jthread` in macOS core targets (`src/{core,camera,animation}`, `tests/core`); never write stray `./imgui.ini` or hardcode `/tmp/` paths in C++ source/tests.
- **Hermetic deps:** [`deps.manifest.json`](deps.manifest.json) + [`scripts/bootstrap.py`](scripts/bootstrap.py) provision gitignored `.toolchain/`, `third_party/`, `cmake/LocalDeps.cmake`, and `CMakeUserPresets.json`. Run `audit-headers` for zero `/usr/include` leaks; use `/bootstrap-deps` before adding native deps.

## 4. Dual Visual Oracle & Interactive UAT (`DISPLAY=:1`)

```bash
# Pre-flight Dual Visual UAT (24-frame headless clean/UI/EXR + pure-NumPy/PIL SSIM/MAE/heatmap; warns on validation=OFF)
.agents/scripts/preflight_uat.sh                      # compares vs local gitignored .agents/baselines/
.agents/scripts/preflight_uat.sh --require-validation # prefers Debug preset & fails closed if validation=OFF
.agents/scripts/preflight_uat.sh --update-baseline    # records validated golden PNGs locally
.agents/scripts/preflight_uat.sh --launch-ui          # opt-in detached live GUI (setsid -f + liveness check)
```

## 5. Risk Tiers (`S / M / L`) & Founder Confirmation

- **Tier S (Mechanical):** Typos, stale doc counts, warning fixes, isolated test assertions with zero API/behavior trade-offs.
- **Tier M (Confirm first):** New CLI flags, shader/GI changes, CMake/preset options, CI/CTest policy, USD semantics.
- **Tier L (Mandatory explicit confirmation):** PR merges, GitHub Rulesets/settings, adding CPM/native deps or SDKs, ABI/module boundary changes, destructive git/file ops, BYOK/keychain/secret code.
