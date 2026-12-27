# Third-Party Licenses & Dataset Attributions

`usd_vulkan_engine` itself is licensed under the **MIT License** (see [`LICENSE`](LICENSE)).

This document records the verified versions, pinning mechanisms (exact commit SHA vs. upstream release tag), upstream sources, and licenses of all third-party software dependencies and external USD/MaterialX test datasets used by the project.

---

## 1. Native Dependency Stack (`deps.manifest.json` / `scripts/bootstrap.py native-stack`)

Declared with SHA-256 checksums in [`deps.manifest.json`](deps.manifest.json) and built locally from source into `third_party/openusd/` (gitignored, 100% `$ORIGIN`-relocatable) via `python3 scripts/bootstrap.py native-stack` (or the thin compatibility shim `./scripts/setup_usd.sh`) from release-tag source tarballs cached in `.toolchain/downloads/`.

| Dependency | Release Tag | Pin Type | Upstream Repository | License | Notes |
| --- | --- | --- | --- | --- | --- |
| **OpenUSD** | `v26.11.1` | Release tag | [PixarAnimationStudios/OpenUSD](https://github.com/PixarAnimationStudios/OpenUSD) | **Tomorrow Open Source Technology License 1.0** (Modified Apache-2.0; Section 6 Trademarks modified) | Built with `PXR_ENABLE_MATERIALX_SUPPORT=ON`, `PXR_ENABLE_PYTHON_SUPPORT=OFF`, `PXR_BUILD_IMAGING=OFF`. |
| **MaterialX** | `v1.39.6` | Release tag | [AcademySoftwareFoundation/MaterialX](https://github.com/AcademySoftwareFoundation/MaterialX) | **Apache License 2.0** | Single shared build consumed by both OpenUSD (`usdMtlx`) and `usd_vk_material` (`MaterialXGenGlsl` / `VkShaderGenerator`, OpenPBR Surface `v1.1.2`). |
| **oneTBB** | `v2023.2.0` | Release tag | [uxlfoundation/oneTBB](https://github.com/uxlfoundation/oneTBB) | **Apache License 2.0** | Threading Building Blocks runtime required by OpenUSD `v26.11.1`. |

---

## 2. Source-Packaged & CPM-Managed C/C++ Dependencies (`deps.manifest.json` & `CMakeLists.txt`)

Declared with SHA-256 checksums in [`deps.manifest.json`](deps.manifest.json), extracted by `python3 scripts/bootstrap.py deps` into gitignored `third_party/src/` (no `.git` bloat), and wired into `CMakeLists.txt` via generated gitignored `cmake/LocalDeps.cmake` (`USD_VK_LOCAL_SRC_*`) as `SYSTEM` includes. When `USD_VK_STRICT_LOCAL_DEPS=OFF`, `CPM.cmake` (`v0.43.2`) into legacy gitignored `.cpm-cache/` remains available as a fallback.

| Dependency | Version / Ref | Pin Type | Upstream Repository | License | Notes |
| --- | --- | --- | --- | --- | --- |
| **CPM.cmake** | `v0.43.2` | Vendored release | [cpm-cmake/CPM.cmake](https://github.com/cpm-cmake/CPM.cmake) | **MIT License** | Checked in at [`cmake/CPM.cmake`](cmake/CPM.cmake). |
| **Vulkan-Headers** | `v1.4.370` | Release tag | [KhronosGroup/Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) | **Apache License 2.0 / MIT** | Header-only Vulkan C API definitions (`VK_HEADER_VERSION == 370`). |
| **Vulkan-Hpp** | `v1.4.370` | Release tag | [KhronosGroup/Vulkan-Hpp](https://github.com/KhronosGroup/Vulkan-Hpp) | **Apache License 2.0** | Lockstep C++23 bindings matching `Vulkan-Headers v1.4.370`. |
| **Vulkan-Loader** | `v1.4.370` | Release tag | [KhronosGroup/Vulkan-Loader](https://github.com/KhronosGroup/Vulkan-Loader) | **Apache License 2.0** (with permissive exceptions) | Built locally: Linux XCB/Xlib WSI + optional Wayland (`USD_VK_ENABLE_WAYLAND=ON`), Windows Win32 WSI, macOS Cocoa/MoltenVK WSI. |
| **VulkanMemoryAllocator (VMA)** | `v3.5.0` | Release tag | [GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) | **MIT License** | Header-only allocator compiled in `src/render/vma_impl.cpp`. |
| **GLM** | `1.0.3` | Release tag | [g-truc/glm](https://github.com/g-truc/glm) | **MIT License** (dual-licensed with The Happy Bunny License) | Header-only math library (`GLM_FORCE_DEPTH_ZERO_TO_ONE`, `GLM_FORCE_RADIANS`). |
| **spdlog** | `v1.17.0` | Release tag | [gabime/spdlog](https://github.com/gabime/spdlog) | **MIT License** | Includes bundled `{fmt}` (`v12.1.0`, **MIT License**). |
| **GLFW** | `3.5.1` | Release tag | [glfw/glfw](https://github.com/glfw/glfw) | **zlib/libpng License** | Windowing & input (`GLFW_INCLUDE_NONE`): Linux X11 + optional Wayland, Windows Win32, macOS Cocoa. |
| **Dear ImGui** | `v1.93.1` | Release tag | [ocornut/imgui](https://github.com/ocornut/imgui) | **MIT License** | Non-docking floating-panel release (`imgui_impl_glfw` + `imgui_impl_vulkan` `PipelineInfoMain`). |
| **ImGuiFileDialog** | `v0.6.8` | Release tag | [aiekick/ImGuiFileDialog](https://github.com/aiekick/ImGuiFileDialog) | **MIT License** | File browser dialog for `.usd`/`.usda`/`.usdc`/`.usdz`/`.mtlx`. |
| **Catch2** | `v3.16.1` | Release tag | [catchorg/Catch2](https://github.com/catchorg/Catch2) | **Boost Software License 1.0 (BSL-1.0)** | Unit and integration testing framework (`USD_VULKAN_ENGINE_BUILD_TESTS=ON`). |
| **stb** | `21866938dc82` (`stb_image.h v2.34`, `stb_image_write.h`) | **Commit SHA pin** | [nothings/stb](https://github.com/nothings/stb) | **Public Domain (Unlicense) or MIT License** | LDR PNG/JPG/TGA/BMP and Radiance `.hdr` decoding, plus PNG screenshot writing. |
| **tinyexr** | `v1.0.13` | Release tag | [syoyo/tinyexr](https://github.com/syoyo/tinyexr) | **BSD 3-Clause License** | OpenEXR `.exr` fp16/fp32 reading & writing; bundles `deps/miniz/miniz.c` (**MIT License**). |

---

## 3. Hermetic Build Tools (`.toolchain/`) & Shader Compilation Stack (`shaderc`)

`python3 scripts/bootstrap.py toolchain` provisions SHA-256 verified project-local build tools from [`deps.manifest.json`](deps.manifest.json) into gitignored `.toolchain/`: **CMake `3.31.8`** (BSD 3-Clause), **Ninja `1.12.1`** (Apache License 2.0), and a slim **LunarG Vulkan SDK `1.4.370.0`** (`glslc`, `spirv-val`, `spirv-cross`, `spirv-reflect`, `shaderc_shared`, `VK_LAYER_KHRONOS_validation`).

| Mode | Dependency | Version / Ref | Pin Type | Upstream Repository | License |
| --- | --- | --- | --- | --- | --- |
| **Primary (Default)** | **shaderc** (`shaderc_shared`) & **`glslc`** | Project-local `.toolchain/vulkan/1.4.370.0` (or host `$VULKAN_SDK` `1.4.370.0`) | Manifest SHA-256 / Host SDK | [google/shaderc](https://github.com/google/shaderc) | **Apache License 2.0** |
| **Optional Source Fallback** (`-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON`) | **shaderc** | `v2026.5` | Release tag | [google/shaderc](https://github.com/google/shaderc) | **Apache License 2.0** |
| **Optional Source Fallback** | **glslang** | `16.7.0` | Release tag | [KhronosGroup/glslang](https://github.com/KhronosGroup/glslang) | **BSD 3-Clause / Apache-2.0 / MIT** (see upstream `LICENSE.txt`) |
| **Optional Source Fallback** | **SPIRV-Headers** | `vulkan-sdk-1.4.370.0` | Release tag | [KhronosGroup/SPIRV-Headers](https://github.com/KhronosGroup/SPIRV-Headers) | **MIT / Khronos Permissive** |
| **Optional Source Fallback** | **SPIRV-Tools** | `bae21b0eccf2959ae63addd37723403a30eb1070` | **Commit SHA pin** | [KhronosGroup/SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools) | **Apache License 2.0** |

---

## 4. Test Datasets Attribution (Tier-1 & Tier-2)

### 4.1 Tier-1 Git-Committed Synthetic Verification Suite (`data/`)

All files committed directly under `data/` (`data/scenes/{spinning_cube,walk_cycle,01..06}.usda`, `data/scenes/lib/*`, and `data/materials/procedural_showcase.mtlx`) are original pure-ASCII synthetic test assets authored specifically for `usd_vulkan_engine`. They contain zero third-party binary blobs or EULA-restricted media and are released under this repository's **MIT License**.

### 4.2 Tier-2 Gitignored Industry Datasets (`data/external/`)

Tier-2 datasets are **NOT committed to or redistributed by this repository**. They are downloaded on demand by the user via [`scripts/download_usd_test_assets.sh`](scripts/download_usd_test_assets.sh) (with explicit CLI license gates for non-permissive or EULA-governed content) and remain gitignored under `data/external/`. See [`docs/usd_test_datasets.md`](docs/usd_test_datasets.md) for full details.

| Dataset ID | Upstream Asset & Source | Ref / Version | Pin Type | License | CLI Gate Required |
| --- | --- | --- | --- | --- | --- |
| `usd-wg-assets` | **ASWF `usd-wg/assets`** ([github.com/usd-wg/assets](https://github.com/usd-wg/assets)) | `091bb5c6f8eb665ad4cf9d6c10025cecc07eda88` | **Commit SHA pin** | **Apache License 2.0 / CC BY 4.0** | None (`minimal` tier) |
| `materialx-resources` | **ASWF MaterialX Resources** ([github.com/AcademySoftwareFoundation/MaterialX](https://github.com/AcademySoftwareFoundation/MaterialX)) | `v1.39.6` | Release tag | **Apache License 2.0** | None (`minimal` tier) |
| `openpbr-spec` | **ASWF OpenPBR Reference Spec** ([github.com/AcademySoftwareFoundation/OpenPBR](https://github.com/AcademySoftwareFoundation/OpenPBR)) | `v1.1.2` | Release tag | **Apache License 2.0** | None (`minimal` tier) |
| `openpbr-playground` | **ASWF DPEL OpenPBR Shader Playground** ([dpel.aswf.io/openpbr-shader-playground/](https://dpel.aswf.io/openpbr-shader-playground/)) | `v1.1` | Release tag | **ASWF Digital Assets License v1.1** | `--accept-aswf-license` |
| `moore-lane` | **Intel "4004 Moore Lane"** ([dpel.aswf.io/4004-moore-lane/](https://dpel.aswf.io/4004-moore-lane/)) | `v1.2.0` | Portal release | **ASWF Digital Assets License v1.1** | `--accept-aswf-license` |
| `intel-sponza` | **Intel Sponza Atrium 2.0 (USD)** ([intel.com/graphics-research/samples](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html)) | `2022+` Base (+ optional add-ons) | Portal archive | **Intel Open Research Samples License** | Manual browser drop-in (`data/downloads/`) |
| `alab` | **ASWF DPEL Netflix Animation Studios / Animal Logic ALab** ([dpel.aswf.io/alab/](https://dpel.aswf.io/alab/)) | `v2.3.0` / `v2.2.0` packages (non-3DGS) | Release tag / portal packages | **ASWF Digital Assets License v1.1** (external & gitignored; **not vendored**) | `--accept-aswf-license` / external symlink `data/external/alab` |
| `pixar-samples` | **Pixar OpenUSD Samples** (`Kitchen_set`, `PointInstancedMedCity`, `UsdSkelExamples`) ([openusd.org/release/downloads.html](https://openusd.org/release/downloads.html)) | Official Pixar releases | Portal archive | **Pixar USD Asset EULA** (non-commercial evaluation only; no redistribution) | `--accept-pixar-eula` + manual drop-in |
| `caldera` | **Activision Call of Duty: Caldera USD** ([github.com/Activision/caldera](https://github.com/Activision/caldera)) | `v1.0.1` | Release tag | **Activision Non-Commercial Use License** | `--accept-noncommercial` |
| `gltf-pbr-samples` | **Khronos `glTF-Sample-Assets`** (PBR Calibration Subset) ([github.com/KhronosGroup/glTF-Sample-Assets](https://github.com/KhronosGroup/glTF-Sample-Assets)) | `6927e3f720516e33929f0361d564a2c075f4b3d2` | **Commit SHA pin** | **CC0 / CC BY 4.0 / MIT** (per-model) | None (`full` tier) |
| *Manual Drop-In* | **Amazon Lumberyard Bistro (ORCA)** ([developer.nvidia.com/orca/amazon-lumberyard-bistro](https://developer.nvidia.com/orca/amazon-lumberyard-bistro)) | ORCA FBX → USD | Manual archive | **CC BY 4.0** | Manual download |
| *Manual Drop-In* | **Disney Moana Island Scene (USD)** ([disneyanimation.com/resources/moana-island-scene/](https://www.disneyanimation.com/resources/moana-island-scene/)) | Official USD package | Manual archive | **Disney Research License** | Manual download |
| *Manual Drop-In* | **NVIDIA Omniverse USD Sample Scenes** ([docs.omniverse.nvidia.com/usd/latest/usd_datasets/](https://docs.omniverse.nvidia.com/usd/latest/usd_datasets/index.html)) | Official Pack | Manual archive | **NVIDIA Omniverse EULA** | Manual download |

When Tier-2 datasets are installed locally, `scripts/download_usd_test_assets.sh` generates a local gitignored `data/external/LICENSES_SUMMARY.md` reflecting the exact refs and licenses present on disk.

> **ASWF ALab Non-Vendored External Asset Notice:** The **ASWF DPEL ALab** production dataset (created by Animal Logic / Netflix Animation Studios and distributed via the Academy Software Foundation Digital Production Example Library under the **ASWF Digital Assets License v1.1**) is strictly **external and gitignored** (`data/external/alab`, `*.zip`, `*.tar.gz`, `*.tgz`, `*.tar.xz` in `.gitignore`). Zero ALab geometry, animation caches, textures, optional `--lookdev-screens` tailoring outputs, or 3DGS splat data are vendored or redistributed in this repository. Only the MIT-licensed reproducible tailoring scripts ([`tools/alab_tailor/tailor_alab.py`](tools/alab_tailor/tailor_alab.py) and zero-dependency C++20 [`tools/alab_tailor/bc_encode.cpp`](tools/alab_tailor/bc_encode.cpp)) reside in Git. Rendered screenshots of ALab under `docs/images/` are used strictly for visual engine demonstration with attribution under the ASWF Digital Assets License v1.1.

---

## 5. Vendored CI Tooling (`.github/actions/`)

| Component | Version / Ref | Pin Type | Upstream Repository | License | Notes |
| --- | --- | --- | --- | --- | --- |
| **install-vulkan-sdk** | `e7d6e7b937bde4503c7ba5c9584c9dc68f44c4b8` | **Commit SHA pin** | [humbletim/install-vulkan-sdk](https://github.com/humbletim/install-vulkan-sdk) | **MIT License** | Vendored under `.github/actions/install-vulkan-sdk/` (license at [`.github/actions/install-vulkan-sdk/LICENSE`](.github/actions/install-vulkan-sdk/LICENSE)) with internal `actions/cache` pinned to a 40-char commit SHA for `sha_pinning_required` compliance. |

---

## 6. System & Runtime Components (Not Bundled)

- **GPU Vulkan ICD Driver:** Provided by the host graphics driver (Vulkan 1.3+ required; hardware ray tracing uses `VK_KHR_deferred_host_operations`, `VK_KHR_acceleration_structure`, and `VK_KHR_ray_query`, with automatic non-RT fallback on devices without ray-query support).
- **Vulkan Validation Layers (`VK_LAYER_KHRONOS_validation`):** Provided by the host LunarG Vulkan SDK / `vulkan-validation-layers` package (**Apache License 2.0**).
- **Platform Windowing & Runtime Libraries:** Provided by the host OS — Linux X11/XCB (plus optional Wayland when `USD_VK_ENABLE_WAYLAND=ON`) & C++ standard library, Windows Win32 & MSVC runtime, or macOS Cocoa & MoltenVK (**Apache License 2.0**).
