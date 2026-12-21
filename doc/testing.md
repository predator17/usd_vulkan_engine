# Testing & Verification Guide

`usd_vulkan_engine` uses **Catch2 `v3.16.1`** registered via CTest (`CMakePresets.json`), Pixar's **`usdchecker --strict`** validator, and headless Vulkan RTX 3080 rendering tests with **`VK_LAYER_KHRONOS_validation` active**.

---

## 1. Running All Test Suites (CTest)

From the repository root (no `LD_LIBRARY_PATH` required — `CMAKE_BUILD_RPATH` is embedded cleanly):

```bash
# Build and run all registered CTest suites
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure
```

Run an individual suite or filter by Catch2 tag/name directly from the repository root:

```bash
./build/gcc15-release/tests/usd_vk_core_tests -s
./build/gcc15-release/tests/usd_vk_usd_tests -s
./build/gcc15-release/tests/usd_vk_material_tests -s
./build/gcc15-release/tests/usd_vk_render_tests -s
./build/gcc15-release/tests/usd_vk_lumen_gi_tests -s

# Example Catch2 tag or test-case filter
./build/gcc15-release/tests/usd_vk_render_tests "[shader]"
./build/gcc15-release/tests/usd_vk_usd_tests "[instancing]"
```

---

## 2. Test Suite Inventory & Verified Coverage

| CTest Target | Test Files (`tests/`) | Verified Counts (RTX 3080, Validation ON) | What It Validates |
| --- | --- | --- | --- |
| **`usd_vk_core_tests`** | `tests/core/test_{assert,bounds,color,logger,timer,transform}.cpp` | **44 cases / 379 assertions** (`1.23 s`, PASS) | Real `Logger::init`/`info`/`shutdown` (C++23 `fmt::v12`), HDR unclamped `Color`, invalid/valid `Bounds`, `Transform` hierarchies, `Timer`, `USD_TRUE`/`USD_FALSE`. |
| **`usd_vk_usd_tests`** | `tests/usd/test_{stage_load,mesh_extraction,transform_extraction,material_extraction}.cpp` | **23 cases / 771 assertions** (`0.29 s`, PASS) | Real OpenUSD `v26.11.1` stage loading, failure containment, `LoadNone`↔`LoadAll` payloads, `lodVariant` (`512` vs `48` tris), 3-level `OrbitRig` world transforms (`<= 1e-5`), `PointInstancer` (`98/100` visible across 2 prototypes), 4 scenegraph instances, `UsdGeomSubset`, Z-up/cm conversion, all 5 `UsdLux` lights, `UsdGeomCamera`, `UsdSkel` 19-joint zero-drift scrubbing, 8×6 OpenPBR matrix, Scene 03 `external_mtlx`/`inline_usdshade`, `UsdPreviewSurface` + `UsdUVTexture`, `AnimationPlayer`. |
| **`usd_vk_material_tests`** | `tests/material/test_materialx_openpbr.cpp` | **7 cases / 492 assertions** (`9.10 s`, PASS, 0 validation errors) | Official MaterialX `v1.39.6` `VkShaderGenerator` → `shaderc` SPIR-V 1.6 on all 4 `procedural_showcase.mtlx` graphs and all 8 ASWF `Examples/OpenPbr/*.mtlx`, 8-lobe & 8-texture OpenPBR, `UsdPreviewSurface` translation, `openpbr_bsdf.glsl` frag/compute/`GL_EXT_ray_query` → live `vkCreateShaderModule`, memory+disk SPIR-V cache hits, PNG/HDR/EXR fp16+fp32 `TextureManager` GPU upload + mipmaps + 16-slot bindless descriptor update + clean VMA teardown. |
| **`usd_vk_render_tests`** | `tests/render/test_{shader,vulkan_buffer,vulkan_context,vulkan_descriptor,vulkan_pipeline,vulkan_swapchain}.cpp` + `glfw_test_fixture.hpp` | **32 cases / 374 assertions** (`11.81 s`, PASS, 0 validation errors) | Shared `GLFWTestFixture` (zero ODR/terminate issues), Vulkan 1.3/1.4 context & validation messenger, RT/BDA/dynamic-rendering capability probing, swapchain & depth formats, VMA vertex/index/uniform buffer uploads & mapping, descriptor pools/sets, pipelines, and `ShaderCompiler` (`shaderc`) + SPIR-V loading. |
| **`usd_vk_lumen_gi_tests`** | `tests/render/test_lumen_gi.cpp` | **5 cases / 252 assertions** (`26.31 s`, PASS, 0 validation errors) | Headless 1280×720 RTX 3080 radiometric & visual regression suite covering Scenes 01, 02, 03, 05 and `--no-rt` non-RT fallback. |

**Verified Full-Suite Aggregate (5/5 CTest suites):** **111 test cases, 2,268 assertions, 100% PASS, 0 compiler warnings, 0 Vulkan validation errors** on NVIDIA GeForce RTX 3080 (Vulkan 1.3/1.4, `USD_VULKAN_ENGINE_VALIDATION=ON`).

### Verified Radiometric Benchmarks (`usd_vk_lumen_gi_tests`, 1280×720, Validation ON)

| Test Case / Scene | Verified Radiometric & Quantitative Ground Truth |
| --- | --- |
| **Scene 01 (`01_cornell_box_gi.usda`)** | Red floor color bleed `RGB=(0.2253, 0.1598, 0.1654)` (`R > 1.36×B`); green floor bleed `RGB=(0.2900, 0.4820, 0.5112)` (`G > 1.66×R`); emissive blue bounce `RGB=(1.0284, 2.2726, 3.6188)`; chrome reflection contrast `Flank=(0.2310, 0.0200, 0.0223)` vs diffuse `Lum=0.2269`; 2nd-bounce ceiling `GI Lum=0.3758` vs `DirectOnly=0.0000`. |
| **Scene 02 (`02_openpbr_calibration_matrix.usda`)** | All 8 OpenPBR `v1.1.2` lobes finite & non-black (`0` NaN/Inf); Row 7 linear HDR emission rises monotonically `C0=0.090 → C2=0.898 → C5=80.34` (`max=100.25`). |
| **Scene 03 (`03_materialx_nodegraph_showcase.usda`)** | All 4 procedural MaterialX graphs baked & rendered with verified spatial luminance stddev: checker `0.60–0.63`, marble `0.32–0.38`, brushed normal `0.24–0.57`, patina copper `0.19–0.45`. |
| **Scene 05 (`05_lumen_gi_alcove_corridor.usda`)** | Indirect-only alcove `t=0` `fullLum=0.0460`, `sphereRGB=(0.0691, 0.0763, 0.0817)` (`lum=0.0751`, zero magenta wash after watertight `MagentaLeakShroud`); sealed `0.10 m` thin-wall chamber against 8000-nit magenta panel `meanLum=0.000044`, `max=(0.00018, 0.00012, 0.00014)` (`< 0.01`, zero thin-wall leak); dynamic cyan beacon at `t=60f` (`2.5 s`) raises alcove **25.5×** (`0.0460 → 1.1719`, `sphereRGB=(0.2189, 0.9377, 1.3159)`, `lum=0.8122`). |
| **Non-RT Fallback (`--no-rt`)** | `rtActive=false`, `meanLum=0.1682`, `0` NaN/Inf, `0` Vulkan validation errors. |

---

## 3. OpenUSD Schema Gate (`usdchecker --strict`)

Every committed `.usda` file under `data/` MUST pass Pixar's strict validator with **0 errors and 0 warnings**:

```bash
for f in data/spinning_cube.usda data/walk_cycle.usda data/scenes/*.usda data/scenes/lib/*.usda; do
  ./OpenUSD/install/26.11.1/bin/usdchecker --strict "$f"
done
```

All 9 committed `.usda` files (including all variant combinations in Scenes 02, 03, 04, and `prop_unit.usda`) are verified `usdchecker --strict` clean.

---

## 4. Headless Application Smoke Tests

The engine binary runs directly from the repository root in headless mode (hidden window, zero `imgui.ini` writes, full Vulkan validation active):

```bash
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/01_cornell_box_gi.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/02_openpbr_calibration_matrix.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/03_materialx_nodegraph_showcase.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/04_usd_composition_instancing.usda
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 3 data/scenes/05_lumen_gi_alcove_corridor.usda

# Non-RT fallback + AgX tonemap + PNG/EXR capture smoke test
./build/gcc15-release/src/app/usd_vulkan_engine --headless --frames 8 --no-rt \
  --tonemap agx --screenshot /tmp/smoke.png --exr-out /tmp/smoke.exr \
  data/scenes/01_cornell_box_gi.usda
```

All 5 Tier-1 scenes exit with status `0`, **0 Vulkan validation errors**, and **0 stray files** created in the repository root.

---

## 5. Tier-1 vs. Tier-2 Test Datasets

| Tier | Location | Tracked in Git? | How to Obtain / Verify |
| --- | --- | :---: | --- |
| **Tier-1 Synthetic Verification Suite** | `data/spinning_cube.usda`, `data/walk_cycle.usda`, `data/scenes/01..05`, `data/materials/procedural_showcase.mtlx` (`~400 KB`) | **Yes** | Ready immediately on clone; verified via `usdchecker --strict` and CTest. |
| **Tier-2 Industry Benchmarks** | `data/external/` (`minimal` ~200 MB, `standard` ~13.5 GB, `full` 30–50+ GB) | **No** (gitignored) | Managed via `./scripts/download_usd_test_assets.sh`. |

### Tier-2 Dataset Commands

```bash
# Inspect catalog, sizes, licenses, and install status
./scripts/download_usd_test_assets.sh --list

# Preview disk requirements & actions without downloading
./scripts/download_usd_test_assets.sh --tier minimal --dry-run

# Download CI-safe permissive minimal tier (usd-wg/assets, MaterialX v1.39.6, OpenPBR v1.1.2)
./scripts/download_usd_test_assets.sh --tier minimal

# Download RTX 3080 lookdev & GI standard tier (+ OpenPBR Shader Playground, 4004 Moore Lane, Intel Sponza)
./scripts/download_usd_test_assets.sh --tier standard --accept-aswf-license

# Verify installed datasets against pinned SHAs and data/external/manifest.sha256
./scripts/download_usd_test_assets.sh --verify
```

See [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md) for the complete dataset catalog, VRAM budgets, drop-in portal workflow, and per-subsystem test matrix, and [`THIRD_PARTY_LICENSES.md`](../THIRD_PARTY_LICENSES.md) for all license attributions.
