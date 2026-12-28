# `usd_vulkan_engine` — Repository Agent Adapter

Repo-specific ground truth for `usd_vulkan_engine` (paired with global `predator-harness` and [`.agents/harness.json`](.agents/harness.json)).

## 1. Project Identity & Core Architecture Map

Real-time **C++23 / Vulkan 1.3–1.4 / OpenUSD `v26.11.1` / MaterialX `v1.39.6` / OpenPBR `v1.1.2`** hybrid hardware-RT Lumen GI viewer evolving into a USD-Native 3D Authoring Agent.

- **Modules (`src/`):** `core/`, `usd/`, `scene/`, `animation/`, `command/`, `material/`, `camera/`, `render/` (+ `render/gi/`), `shaders/` (21 SPIR-V entrypoints + 3 `.glsl` headers), `ui/` (floating Dear ImGui `v1.93.1`), `app/`.
- **Authoritative Docs:** [`docs/architecture.md`](docs/architecture.md), [`docs/roadmap.md`](docs/roadmap.md), [`docs/building.md`](docs/building.md), [`docs/testing.md`](docs/testing.md), [`docs/cli.md`](docs/cli.md), [`docs/usd_and_materials.md`](docs/usd_and_materials.md), [`CONTRIBUTING.md`](CONTRIBUTING.md).
- **CI Gates ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)):** 4 required checks on `main` (`Linux (Ubuntu 24.04, GCC + Ninja + llvmpipe)`, `Windows (MSVC 2022 + Ninja + C++23)`, `macOS 15 (AppleClang + Ninja + MoltenVK)`, `Docs, CMakePresets, Scripts & Tier-1 Assets Lint`). Keep all remote `uses:` 40-char SHA-pinned and Vulkan SDK at `1.4.370.0`.

## 2. Verified Build, Static Check, Test & Validation Commands

> **Hermetic Flow:** `python3 scripts/bootstrap.py all` populates gitignored `.toolchain/` (CMake `3.31.8`, Ninja `1.12.1`, slim Vulkan SDK `1.4.370.0`), `third_party/{src,openusd}/`, `cmake/LocalDeps.cmake`, and `CMakeUserPresets.json`.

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

# Strict OpenUSD (10 Tier-1 .usda), SPIR-V (21 .spv), & Phase 3A verification oracles
( set -euo pipefail; shopt -s nullglob; files=(data/scenes/*.usda data/scenes/lib/*.usda); test "${#files[@]}" -eq 10; \
  for f in "${files[@]}"; do ./third_party/openusd/install/26.11.1/bin/usdchecker --strict "$f"; done )
( set -euo pipefail; mapfile -d '' -t files < <(find build/local-release/shaders -name '*.spv' -print0 | sort -z); test "${#files[@]}" -gt 0; \
  for f in "${files[@]}"; do .toolchain/vulkan/1.4.370.0/x86_64/bin/spirv-val --target-env vulkan1.3 "$f"; done )
python3 .agents/scripts/usd_vulkan_ground_truth.py
python3 .agents/scripts/check_spirv_contracts.py --build-dir build/local-release
.agents/scripts/run_sync_val.sh                       # Sync-Val (~1s); opt-in --sync-heuristic/--gpu-av/--gdb
python3 .agents/scripts/coverage_report.py --build-dir build/local-coverage
python3 .agents/scripts/mutate_cpp.py --targets src/core/transform.cpp --max-mutants 5
```

## 3. Hard Module Boundaries & Invariants

- **Test integrity gate:** `qa.test_integrity_gate: true` in [`.agents/harness.json`](.agents/harness.json) blocks tautologies, unapproved `SKIP`s, and `--warn NoAssertions` removal.
- **100% `namespace usd_vk`:** All engine types/utilities across `src/` live inside `namespace usd_vk`.
- **Zero `<pxr/...>` / `<MaterialX*>` leaks:** `<pxr/...>` compiles ONLY in `src/usd/` (`stage_internal.hpp` shields `stage.hpp`) and `src/scene/scene.cpp`; `<MaterialX*>` compiles ONLY in `src/material/materialx_compiler.cpp`.
- **Acyclic layering:** `src/render/` NEVER includes `ui/...` (use callbacks); `src/command/` has zero `ui`/`render`/`<pxr>`/`<MaterialX*>` deps; `src/usd/volume_data.hpp` owns `SceneVolume`.
- **Vulkan / VMA / portability:** GPU memory via VMA (`0` leaks across resizes/`0×0` minimize); `SingleTimeCommandScope` for transient uploads; preserve RT & `--no-rt`/`llvmpipe` paths; no `std::jthread` in macOS core (`src/{core,camera,animation}`, `tests/core`); no stray `./imgui.ini` or hardcoded `/tmp/` in C++.
- **Hermetic deps:** [`deps.manifest.json`](deps.manifest.json) + [`scripts/bootstrap.py`](scripts/bootstrap.py) provision gitignored `.toolchain/`, `third_party/`, `cmake/LocalDeps.cmake`, `CMakeUserPresets.json`. Run `audit-headers`; use `/bootstrap-deps` before adding native deps.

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
