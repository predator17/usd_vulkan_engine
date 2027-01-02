# Building `usd_vulkan_engine`

This guide covers prerequisites, the 100% `$ORIGIN`-relocatable native OpenUSD stack (`third_party/openusd/`), all **9 user-facing cross-platform `CMakePresets.json` presets** (including `linux-gcc-asan`), centralized compiler warnings, optional Wayland WSI, proxy configuration, offline asset tooling, and GitHub Actions CI.

---

## 1. Verified Reference Toolchain

| Component | Verified Primary Environment |
| --- | --- |
| **OS / Platform** | Native **Rocky Linux 9.9** (`x86_64`) (CI also verifies **Ubuntu 24.04**, **Windows 11**, and **macOS 15**) |
| **Compiler** | `gcc-toolset-15` — GCC `15.2.1` (`/opt/rh/gcc-toolset-15/root/usr/bin/g++`), **C++23** (`-std=c++23`) |
| **CMake** | `/usr/bin/cmake` **`3.31.8`** (minimum required: `3.27`) |
| **Build Generator** | Ninja `1.10.2` (`/usr/bin/ninja`) |
| **Vulkan SDK** | LunarG **Vulkan SDK `1.4.370.0`** (`$VULKAN_SDK`: `shaderc_shared`, `glslc`, `VK_LAYER_KHRONOS_validation`) |
| **Native USD Stack** | `oneTBB v2023.2.0` → `MaterialX v1.39.6` → `OpenUSD v26.11.1` (installed in `third_party/openusd/` via `./scripts/setup_usd.sh`) |

> **Important `PATH` Note:** On hosts where an older user-local CMake (e.g., `~/.local/bin/cmake`) shadows `/usr/bin/cmake`, invoke `/usr/bin/cmake` explicitly, set `CMAKE_BIN=/usr/bin/cmake`, or use the hermetic project-local `.toolchain/cmake/3.31.8/bin/cmake`.

### VFX Reference Platform CY2026 Compatibility Matrix

`usd_vulkan_engine` tracks **VFX Reference Platform CY2026** (while adopting `C++23` for engine code and `oneTBB 2023.2.0` / EL9 `glibc 2.34` ahead of CY2027). Core version pins are verified automatically on every CI run by `.agents/scripts/usd_vulkan_ground_truth.py` (`vfx_cy2026_versions`):

| Component | VFX Platform CY2025 | VFX Platform CY2026 | VFX Platform CY2027 | `usd_vulkan_engine` Pin & ABI Policy |
| --- | --- | --- | --- | --- |
| **C++ Language Standard** | `C++20` | `C++20` | `C++20` | **`C++23`** (`-std=c++23` on engine targets; native USD/MaterialX/oneTBB stack compiled with `-DCMAKE_CXX_STANDARD=17` for ABI interoperability) |
| **Linux Compiler & `glibc`** | GCC `11.2.1` (`glibc 2.28`) | GCC `14.2` (`glibc 2.28`) | GCC `14.2` (`glibc 2.34`, EL9) | **Rocky Linux 9.9** (`glibc 2.34`) + **GCC `15.2.1`** (`gcc-toolset-15`, min GCC `13.0` / Clang `18.0`; Ubuntu 24.04 CI; `--compiler=system` preserves host GPU ICD `libstdc++` ABI) |
| **Windows / macOS Toolsets** | VS 2022 / Xcode | VS 2022 (`v17.6+`) / AppleClang | VS Build Tools `v14.44+` / AppleClang | **MSVC 2022+** (`>= 14.38`, x64 Ninja) & **macOS 15 AppleClang** (`>= 15.0`, MoltenVK) |
| **oneTBB / TBB** | `2021.x` / `2022.x` | `oneTBB 2022.x` | `oneTBB 2023.x` | **`oneTBB 2023.2.0`** (local `$ORIGIN`-relocatable install in `third_party/openusd/deps/onetbb/2023.2.0`, CY2027-aligned for OpenUSD `26.11.1`) |
| **OpenUSD** *(AOUSD-aligned)* | `24.xx`–`25.xx` | `25.xx`–`26.xx` | `26.xx`–`27.xx` | **`OpenUSD 26.11.1`** (`PXR_ENABLE_MATERIALX_SUPPORT=ON`, `PXR_ENABLE_PYTHON_SUPPORT=OFF`, `PXR_BUILD_IMAGING=OFF`; strict `<pxr/...>` isolation) |
| **MaterialX & OpenPBR** *(ASWF-aligned)* | `1.38.x`–`1.39.x` | `1.39.x` (OpenPBR `1.x`) | `1.39.x+` | **`MaterialX 1.39.6`** + **OpenPBR Surface `1.1.2`** (single shared build consumed by both `usdMtlx` and `usd_vk_material`) |
| **Vulkan SDK & Loader** *(Engine-specific)* | *(Not mandated)* | *(Not mandated)* | *(Not mandated)* | **Vulkan `1.3–1.4`** via **LunarG Vulkan SDK `1.4.370.0`** + lockstep `Vulkan-Headers`/`Hpp`/`Loader v1.4.370` + `VMA v3.5.0` |
| **EXR & Volumetric I/O** | OpenEXR `3.3.x`, OpenVDB `12.x` | OpenEXR `3.4.x`, OpenVDB `13.x` | OpenEXR `3.5.x`, OpenVDB `14.x` | `tinyexr v1.0.13` (current); `[TO-DO]` optional CY2027 `ASWF/OpenEXR 3.5.x` (`>= 3.5.5`, [`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)) & opt-in Apache-2.0 OpenVDB `14.0+`/NanoVDB ([`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14)) |
| **Python / UI Runtime** | Python `3.12`, Qt `6.5` | Python `3.13`, Qt `6.8` | Python `3.13.x`, Qt `6.8.x` | **Not embedded** (`PXR_ENABLE_PYTHON_SUPPORT=OFF`, Dear ImGui `v1.93.1` viewport; bootstrap/verification scripts require stdlib-only Python `3.9+`) |

---

## 2. System Prerequisites (Linux)

### Rocky Linux 9.9 / RHEL 9

```bash
sudo dnf install -y \
  gcc-toolset-15 \
  cmake ninja-build git curl tar unzip python3 \
  libX11-devel libXext-devel libXcursor-devel libXrandr-devel \
  libXinerama-devel libXi-devel libXrender-devel libxkbcommon-devel
```

### Ubuntu 24.04 / Debian

```bash
sudo apt-get update && sudo apt-get install -y \
  build-essential cmake ninja-build pkg-config git curl tar unzip python3 \
  libx11-dev libxext-dev libxcursor-dev libxrandr-dev libxinerama-dev \
  libxi-dev libxrender-dev libxkbcommon-dev libxcb1-dev
```

### Key Platform Notes

1. **Optional Native Wayland WSI** (`USD_VK_ENABLE_WAYLAND`): Default `OFF` (X11/XCB only, zero Wayland headers required). Pass `-DUSD_VK_ENABLE_WAYLAND=ON` with `wayland-devel` / `libwayland-dev` installed to opt in on Linux (ignored on Windows and macOS).
2. **Do not rely on legacy system `tbb-devel` (2020.3):** OpenUSD `v26.11.1` requires modern **oneTBB** (`v2023.2.0`), built locally into `third_party/openusd/deps/onetbb/2023.2.0`. If legacy `/usr/include/tbb/tbb_stddef.h` is installed on the host, `scripts/setup_usd.sh` patches OpenUSD's `workTBB/tbb_version.h` to prefer `<tbb/version.h>` cleanly.
3. **Portable Vulkan SDK / shaderc Discovery:** `CMakeLists.txt` locates `shaderc_shared` and `glslc` from `$ENV{VULKAN_SDK}` and standard OS/multiarch prefixes (`/usr`, `/usr/local`, `/opt/vulkan`, Debian/Ubuntu multiarch, Windows `$ENV{ProgramFiles}/VulkanSDK`, macOS `/opt/homebrew` & `~/VulkanSDK`). If no local Vulkan SDK is installed, pass `-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON` to build `shaderc v2026.5` + `glslang 16.7.0` + `SPIRV-Tools` + `SPIRV-Headers` from source via CPM.

---

## 3. Step-by-Step Build Instructions

### Recommended: Unified Hermetic Bootstrap (`scripts/bootstrap.py`)

[`deps.manifest.json`](../deps.manifest.json) + [`scripts/bootstrap.py`](../scripts/bootstrap.py) (stdlib-only Python 3.9+, inspired by Pixar OpenUSD's `build_usd.py`) provisions **every build tool, SHA-256 verified source archive, and native CMake stack strictly inside gitignored project-local directories** (`.toolchain/` + `third_party/`):

```bash
# 1. Check host C++23 compiler & OS boundaries (X11/XCB, GPU ICD)
python3 scripts/bootstrap.py doctor

# 2. Provision .toolchain/ (CMake 3.31.8, Ninja 1.12.1, slim Vulkan SDK 1.4.370.0),
#    SHA-256 verified third_party/src/, relocatable third_party/openusd/, and
#    generated gitignored cmake/LocalDeps.cmake + CMakeUserPresets.json
python3 scripts/bootstrap.py all

# 3. Configure, build, test, and audit zero /usr/include third-party header leaks
#    Generated CMakeUserPresets.json provides: local-release, local-debug, local-asan, local-coverage (GCC/Clang gcov)
.toolchain/cmake/3.31.8/bin/cmake --preset local-release
.toolchain/cmake/3.31.8/bin/cmake --build --preset local-release --parallel
.toolchain/cmake/3.31.8/bin/ctest --preset local-release --output-on-failure
python3 scripts/bootstrap.py audit-headers --build-dir build/local-release
```

Key guarantees of the hermetic flow:
- **Zero GitHub bloat:** `.toolchain/`, `third_party/`, `cmake/LocalDeps.cmake`, and `CMakeUserPresets.json` are gitignored.
- **Zero `.git` cache bloat & SHA-256 verification:** Source packages extract verified release tarballs into `third_party/src/` (no `.git` packs) and wire directly into `CMakeLists.txt` via `USD_VK_LOCAL_SRC_<NAME>` with zero CPM override warnings.
- **Strict-local isolation (`USD_VK_STRICT_LOCAL_DEPS=ON`):** Auto-enabled by `cmake/LocalDeps.cmake` whenever the project-local Vulkan SDK (`.toolchain/vulkan`) is installed (while remaining user `-D` overridable), sealing `Vulkan-Loader` (`CMAKE_DISABLE_FIND_PACKAGE_VulkanHeaders=ON`), `shaderc_shared`/`glslc`, and `pxr`/`TBB`/`MaterialX` strictly to project-local paths (`NO_DEFAULT_PATH`) and failing closed if any required local source tree is missing.
- **Relocatable `pxrConfig.cmake`:** `bootstrap.py native-stack` patches `third_party/openusd/install/26.11.1/pxrConfig.cmake` in-place to use `${PXR_CMAKE_DIR}/../../deps/...` relative paths even when reusing an existing install (zero rebuild!).
- **Sub-second header-leak gate (`audit-headers`):** Queries `ninja -t deps` and performs case-insensitive scanning across **all** external headers outside the repository and build directory (excluding allowlisted compiler/OS stdlib roots) to catch both `/usr/include` and external host `$VULKAN_SDK` leaks (`GLFW`, `glm`, `tbb`, `vulkan`, `shaderc`, `imgui`, `Catch2`, `spdlog`, `pxr`, `MaterialX`, etc.). Pass `--allow-external-sdk` for non-hermetic external-SDK builds (e.g., `build/gcc15-release`) to restrict leak scanning to `/usr/include` and `/usr/local/include`.
- **Compiler policy:** Defaults to `--compiler=system` (`gcc-toolset-15` / `g++-13+` / MSVC `vswhere` / AppleClang — preserving GPU Vulkan driver `libstdc++` ABI safety); Linux hosts lacking a modern compiler can opt into `--compiler=micromamba-gcc15`.
- **Subcommands:** `toolchain`, `deps` (`--profile core|full|shaderc-source`), `native-stack`, `generate-configs`, `cache-keys` (`--github-output`), `assets` (delegates to [`scripts/download_usd_test_assets.sh`](../scripts/download_usd_test_assets.sh)), `doctor`, `audit-headers` (`--allow-external-sdk`), `clean`, plus `--dry-run`, `--offline`, `--no-proxy`, `--prune-sources` (deletes `.toolchain/downloads/` archives & temporary build dirs after extraction so CI caches stay minimal), `--jobs N` (`>= 1`).

---

### Legacy Compatibility Shims (`scripts/download_dependencies.sh` & `scripts/setup_usd.sh`)

Both legacy shell scripts remain available as thin compatibility shims forwarding directly to `python3 scripts/bootstrap.py`:

```bash
./scripts/download_dependencies.sh   # forwards to: python3 scripts/bootstrap.py deps --profile full
./scripts/setup_usd.sh               # forwards to: python3 scripts/bootstrap.py native-stack
```

`scripts/setup_usd.sh` builds and installs all three native C++17 libraries in dependency order into `third_party/openusd/` (gitignored):

1. **`oneTBB v2023.2.0`** → `third_party/openusd/deps/onetbb/2023.2.0`
2. **`MaterialX v1.39.6`** → `third_party/openusd/deps/materialx/1.39.6` (shared build with `MATERIALX_BUILD_GEN_GLSL=ON`)
3. **`OpenUSD v26.11.1`** → `third_party/openusd/install/26.11.1` (`PXR_ENABLE_MATERIALX_SUPPORT=ON`, `PXR_ENABLE_PYTHON_SUPPORT=OFF`, `PXR_BUILD_IMAGING=OFF`)

**100% Relocatable `$ORIGIN` Installation:**
- `deps.manifest.json` + `scripts/bootstrap.py` patch MaterialX (`MATERIALX_SAME_DIR_RPATH`), OpenUSD (`_pxr_install_rpath` in `cmake/macros/Private.cmake` and `workTBB/tbb_version.h`), and installed `pxrConfig.cmake` (`${PXR_CMAKE_DIR}/../../deps/...`), set `-DCMAKE_INSTALL_RPATH_USE_LINK_PATH=OFF`, and embed `$ORIGIN`-relative `DT_RUNPATH`s across all installed CLI tools (`bin/*`), shared libraries (`lib/libusd_*.so`), plugins (`plugin/usd/usdShaders.so`), and dependencies (`deps/materialx/...`, `deps/onetbb/...`) — **zero hardcoded absolute paths**.
- Convenience symlinks under `third_party/openusd/install/{bin,include,lib,deps}` are created with **relative targets** (`26.11.1/{bin,include,lib}`, `../deps`).
- [`cmake/UsdConfig.cmake`](../cmake/UsdConfig.cmake) searches `third_party/openusd/` (and `cmake/LocalDeps.cmake`) first, with optional `USD_ROOT`/`ONETBB_ROOT`/`MATERIALX_ROOT` environment overrides when `USD_VK_STRICT_LOCAL_DEPS=OFF`.

> **Why a Single Shared MaterialX Build?** OpenUSD's `usdMtlx` plugin and `usd_vk_material` (`MaterialXGenGlsl` / `VkShaderGenerator`) MUST link the exact same `MaterialX v1.39.6` shared libraries to avoid duplicate symbols or mismatched standard-library paths.

Useful flags and overrides:

```bash
./scripts/setup_usd.sh --no-proxy --jobs 8
./scripts/setup_usd.sh --clean
CMAKE_BIN=/usr/bin/cmake CC=/usr/bin/gcc CXX=/usr/bin/g++ ./scripts/setup_usd.sh
```

Resulting local directory layout (gitignored):

```text
third_party/openusd/
├── deps/
│   ├── onetbb/2023.2.0/      # libtbb.so.12, lib/cmake/TBB/TBBConfig.cmake
│   └── materialx/1.39.6/     # libMaterialX*.so, libraries/bxdf/open_pbr_surface.mtlx
└── install/
    ├── 26.11.1/              # pxrConfig.cmake, lib/libusd_*.so, bin/usdchecker
    ├── lib     -> 26.11.1/lib
    ├── include -> 26.11.1/include
    ├── bin     -> 26.11.1/bin
    └── deps    -> ../deps
```

### Step 3: Configure, Build, and Test via `CMakePresets.json`

[`CMakePresets.json`](../CMakePresets.json) (schema v6) defines **9 user-facing cross-platform C++23 + Ninja presets** (inheriting from 2 hidden base presets `gcc15-base` and `msvc-base`):

| Preset | Host OS | Compiler / Generator | Build Type | Validation | Binary Directory |
| --- | --- | --- | --- | :---: | --- |
| **`gcc15-release`** | Linux (Rocky 9.9) | GCC 15.2.1 (`gcc-toolset-15`) + Ninja | `Release` | `OFF` | `build/gcc15-release` |
| **`gcc15-debug`** | Linux (Rocky 9.9) | GCC 15.2.1 (`gcc-toolset-15`) + Ninja | `Debug` | `ON` | `build/gcc15-debug` |
| **`linux-gcc-release`** | Linux (Ubuntu / CI) | System `gcc`/`g++` + Ninja | `Release` | `OFF` | `build/linux-gcc-release` |
| **`linux-gcc-debug`** | Linux (Ubuntu / Generic) | System `gcc`/`g++` + Ninja | `Debug` | `ON` | `build/linux-gcc-debug` |
| **`linux-gcc-asan`** | Linux (Ubuntu / Generic) | System `gcc`/`g++` + Ninja + **ASan/UBSan** | `Debug` | `ON` | `build/linux-gcc-asan` |
| **`msvc-release`** | Windows 11 (`x64`) | MSVC 2022+ (`cl`) + Ninja | `Release` | `OFF` | `build/msvc-release` |
| **`msvc-debug`** | Windows 11 (`x64`) | MSVC 2022+ (`cl`) + Ninja | `Debug` | `ON` | `build/msvc-debug` |
| **`macos-release`** | macOS 15 (`Darwin`) | AppleClang + Ninja (MoltenVK) | `Release` | `OFF` | `build/macos-release` |
| **`macos-debug`** | macOS 15 (`Darwin`) | AppleClang + Ninja (MoltenVK) | `Debug` | `ON` | `build/macos-debug` |

> **Validation Layers Policy:** Release presets set `USD_VULKAN_ENGINE_VALIDATION=OFF` for maximum runtime performance, while all Debug presets (including `linux-gcc-asan`) set `USD_VULKAN_ENGINE_VALIDATION=ON`. You can also enable validation on any Release build explicitly via `-DUSD_VULKAN_ENGINE_VALIDATION=ON`.

```bash
# Rocky Linux 9.9 Release build (recommended for rendering & radiometric tests)
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure

# Generic Linux (Ubuntu 24.04 / standard distros)
cmake --preset linux-gcc-release
cmake --build --preset linux-gcc-release
ctest --preset linux-gcc-release --output-on-failure

# Sanitizer build (Debug + ASan/UBSan + Vulkan validation)
cmake --preset linux-gcc-asan
cmake --build --preset linux-gcc-asan
ctest --preset linux-gcc-asan -L cpu --output-on-failure
```

Because `CMakeLists.txt` and `cmake/UsdConfig.cmake` populate `CMAKE_BUILD_RPATH` in strict precedence order (CPM `Vulkan-Loader` → `third_party/openusd/` → non-system `$VULKAN_SDK` libs), **no `LD_LIBRARY_PATH` override is required** to run binaries or tests from the build tree (and Windows builds copy `TARGET_RUNTIME_DLLS` next to the executable):

```bash
./build/gcc15-release/src/app/usd_vulkan_engine
```

---

## 4. CMake Options, Compiler Warnings & Environment Variables

### Centralized Compiler Warnings ([`cmake/CompilerWarnings.cmake`](../cmake/CompilerWarnings.cmake))

All engine targets link the `usd_vk_compiler_options` `INTERFACE` library, enforcing `-Wall -Wextra -Wpedantic -Wshadow -Wformat=2 -Wimplicit-fallthrough -Wnon-virtual-dtor -Woverloaded-virtual` on GCC/Clang/AppleClang and `/W4 /permissive-` on MSVC, while marking all CPM third-party dependencies `SYSTEM` so third-party headers produce zero warnings. Pass `-DUSD_VK_WARNINGS_AS_ERRORS=ON` to promote all engine warnings to `-Werror` / `/WX`.

### Project CMake Options

| Option | Default | Description |
| --- | :---: | --- |
| `USD_VULKAN_ENGINE_BUILD_TESTS` | `ON` | Build all 7 Catch2 `v3.16.1` test suites, register them with CTest, and define `IMGUI_ENABLE_TEST_ENGINE` on `imgui` for widget-rect test hooks. |
| `USD_VULKAN_ENGINE_VALIDATION` | `ON` *(overridden `OFF` in Release presets)* | Defines `USD_VULKAN_ENGINE_VALIDATION=1` so `VK_LAYER_KHRONOS_validation` and `VkDebugUtilsMessengerEXT` are active unless `--no-validation` is passed. |
| `USD_VK_WARNINGS_AS_ERRORS` | `OFF` | Promote engine compiler warnings to errors (`-Werror` / `/WX`) via `cmake/CompilerWarnings.cmake`. |
| `USD_VK_ENABLE_WAYLAND` | `OFF` | Enable native Linux Wayland WSI in `Vulkan-Loader` and `GLFW`. Ignored on Windows/macOS. |
| `USD_VK_REQUIRE_USD` | `ON` | Require local OpenUSD + MaterialX stack. Set `OFF` for core/camera/animation builds (`usd_vk_core_tests`) without OpenUSD. |
| `USD_VK_BUILD_SHADERC_FROM_SOURCE` | `OFF` | Build `shaderc v2026.5` + `glslang 16.7.0` + `SPIRV-Headers` + `SPIRV-Tools` from source via CPM instead of linking local `$VULKAN_SDK` `shaderc_shared`. |
| `USD_VK_PREFETCH_DEPS_ONLY` | `OFF` | Populate `.cpm-cache/` and return early (legacy CPM-only prefetch mode). |
| `USD_VK_STRICT_LOCAL_DEPS` | `OFF` *(auto `ON` via `cmake/LocalDeps.cmake` when `.toolchain/vulkan` is present)* | Restrict third-party discovery (`shaderc_shared`, `glslc`, `MoltenVK`, `pxr`, `TBB`, `MaterialX`) strictly to project-local paths (`NO_DEFAULT_PATH`) and fail closed on missing local CPM source directories, blocking ambient `/usr`, external SDK, or silent GitHub fallback leaks. |

### Environment Overrides

| Variable | Effect |
| --- | --- |
| `USD_ROOT` | Override OpenUSD install prefix (default: `third_party/openusd/install/26.11.1`). |
| `ONETBB_ROOT` | Override oneTBB install prefix (default: `third_party/openusd/deps/onetbb/2023.2.0`). |
| `MATERIALX_ROOT` | Override MaterialX install prefix (default: `third_party/openusd/deps/materialx/1.39.6`). |
| `MATERIALX_SEARCH_PATH` | Runtime override for MaterialX standard library search directory. |
| `VULKAN_SDK` | Path to local LunarG Vulkan SDK (`shaderc_shared`, `glslc`, validation layers, MoltenVK on macOS). |
| `USD_VK_ALLOW_CPU_RT` | Set to `1` to opt into experimental ray tracing on CPU Vulkan devices (e.g., Mesa `llvmpipe`); disabled by default so `eCpu` devices use the non-RT fallback path. |
| `PXR_PLUGINPATH_NAME` | OpenUSD runtime plugin discovery path. |

> For runtime diagnostic and host-safety environment variables (`USD_VK_HEARTBEAT_SEC`, `USD_VK_FRAME_SLEEP_MS`, `USD_VK_FENCE_TIMEOUT_SEC`), see [`docs/cli.md`](cli.md).

### `[TO-DO]` Planned Optional Build Flags & Dependencies

> [!NOTE]
> **Not yet implemented in `CMakeLists.txt` or `src/usd/CMakeLists.txt`:** The opt-in flags, library linkages, and candidate dependencies below track planned 3D Authoring Agent phases in [`docs/roadmap.md`](roadmap.md) and are not active on `main` today.

| Planned Flag / Dependency | Phase & Issue | Planned Scope & Integration Notes |
| --- | --- | --- |
| **`src/usd/CMakeLists.txt` linkage for `libusd_ts.so`, `libusd_usdValidation.so`, `libusd_usdRender.so`, `libusd_usdMedia.so` & `libusd_usdSemantics.so`** | Phase 1 / 2 / 3 / 4 / 5 ([`#36`](https://github.com/predator17/usd_vulkan_engine/issues/36), [`#11`](https://github.com/predator17/usd_vulkan_engine/issues/11), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#18`](https://github.com/predator17/usd_vulkan_engine/issues/18), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) | Already built into `third_party/openusd/install/26.11.1/lib/` by `scripts/setup_usd.sh` with zero rebuild required (incl. all 7 domain validator libraries `usdGeom`/`usdShade`/`usdLux`/`usdSkel`/`usdPhysics`/`usdMedia`/`usdUtils` + `UsdValidationFixer` and future `libusd_execUsd.so`), not yet linked into `usd_vk_usd`. Enables scalar `TsSpline` curves, in-process `usdchecker --strict` validation, `UsdRenderSettings`/`UsdRenderVar`, `UsdMediaAuthorshipAPI` provenance, and `UsdSemanticsLabelsAPI`. |
| **Optional `ASWF/OpenEXR 3.5.x` (`>= 3.5.5`, via CPM)** | Phase 1 ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10)) | Open choice: current `tinyexr v1.0.13` already supports multi-channel and multi-part `ZIP`/`PIZ`/`ZIPS`/`PXR24` export, but **not** `DWAA`/`DWAB` or `HTJ2K`; CY2027 `ASWF/OpenEXR 3.5.x` (`>= 3.5.5` CVE-hardened) is only needed if `DWAA`/`DWAB` or `HTJ2K` is required in v1. |
| **Optional Dear ImGui `v1.93.1-docking` Pin** | Phase 2–4 ([`#10`](https://github.com/predator17/usd_vulkan_engine/issues/10), [`#13`](https://github.com/predator17/usd_vulkan_engine/issues/13), [`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15), [`#17`](https://github.com/predator17/usd_vulkan_engine/issues/17)) | Open workspace RFC evaluating migration from non-docking `v1.93.1` to `v1.93.1-docking` while preserving `IMGUI_ENABLE_TEST_ENGINE` hooks for `usd_vk_gui_tests`. |
| **`USD_VK_ENABLE_AGENT`** *(opt-in)* | Phase 3 ([`#15`](https://github.com/predator17/usd_vulkan_engine/issues/15)) | Enables `src/agent/` (`usd_vk_agent`), cross-platform HTTPS + SSE streaming (`libcurl` vs. embedded HTTP+TLS library — open RFC, portable `std::thread` + `CancelToken`), `nlohmann/json` (CPM `SYSTEM`), and OS native keychain bindings (`libsecret` on Linux, `Security.framework` on macOS, Windows Credential Manager). |
| **Opt-In AI Denoiser Plugins & Build-Time `slangc`** *(CMake `OFF` by default)* | Phase 4 ([`#37`](https://github.com/predator17/usd_vulkan_engine/issues/37)) | Dynamic `dlopen`/`LoadLibrary` `IPathDenoiser` plugins (NVIDIA DLSS 4.5 Ray Reconstruction [EULA, RTX 20–50], stable Apache-2.0 Intel OIDN `2.3`/`2.4` offline/paused + future official cross-vendor OIDN 3.0 GA [`v3.0.0-alpha` is Intel XMX only], optional NVIDIA NRD [proprietary RTX SDK License, NOT MIT], AMD FSR Redstone guide readiness) and optional build-time-only `slangc` from Vulkan SDK `1.4.370.0` (never runtime-linked `libslang.so`). Default MIT build ships **`0` EULA binaries** in `deps.manifest.json` / `release.yml`. |
| **`USD_VK_ENABLE_OPENVDB`** *(opt-in)* | Phase 5 ([`#14`](https://github.com/predator17/usd_vulkan_engine/issues/14), [`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) | Native Apache-2.0 **OpenVDB `14.0+`** (Boost-free, vendored Blosc, FP16 `HalfGrid`, isolated in `src/usd/`) + NanoVDB (`PNanoVDB.h`) sparse volumetric IO, HDDA raymarching & unbiased null-scattering volumetric PT, reusing local `oneTBB v2023.2.0` (`third_party/openusd/deps/onetbb/2023.2.0`). Packaging strategy (full OpenVDB `14.0+` in `bootstrap.py`/`scripts/setup_usd.sh` vs. header-only NanoVDB `.nvdb` path) is an open RFC in [`docs/roadmap.md`](roadmap.md). |
| **glTF 2.0 Loader (`fastgltf` / `tinygltf` via CPM)** | Phase 5 ([`#16`](https://github.com/predator17/usd_vulkan_engine/issues/16)) | Ingests `.glb`/`.gltf` meshes and KHR PBR extensions into `AssetNormalizer` for canonical OpenPBR `v1.1.2` / OpenUSD component packaging. |

---

## 5. Build-Time Shader Compilation & Module Targets

Compiled `.spv` binaries are gitignored (`*.spv`). [`src/render/CMakeLists.txt`](../src/render/CMakeLists.txt) automatically discovers all **25 GLSL shader entrypoints** under `src/shaders/` (plus **7 `.glsl` headers** = **32 shader files** total, including `gi/selection_mask_taau.comp` and the `rt/` RayTracer/PathTracer shaders) and compiles them into `${PROJECT_BINARY_DIR}/shaders/<relpath>.spv` targeting `--target-env=vulkan1.3`:

- **Primary compiler:** `glslc` with `-I src/shaders -MD -MF <out>.spv.d` (Ninja tracks `#include` headers `openpbr_bsdf.glsl`, `gi/gi_common.glsl`, `gi/gi_rt_helpers.glsl`, `rt/hair_bcsdf.glsl`, `rt/path_tracer_core.glsl`, `rt/rt_hit_eval.glsl`, and `rt/rt_light_sampling.glsl`).
- **Fallback compiler:** `glslangValidator -V --target-env vulkan1.3`.

Runtime shaders (`--mtlx-live-shaders` and `--shader-hot-reload`) compile in-process via `shaderc::Compiler`.

**Engine Build Targets (`src/CMakeLists.txt`):** Builds **11 engine targets** — 10 libraries (`usd_vk_core`, `usd_vk_animation`, `usd_vk_material`, `usd_vk_usd`, `usd_vk_scene`, `usd_vk_camera`, `usd_vk_command`, `usd_vk_render`, `usd_vk_ui`, `usd_vk_app`) plus the `usd_vulkan_engine` executable — and **7 Catch2 test targets**. `usd_vk_material` (`src/material/`, configured before `usd`) includes the shared 3-way texture opacity/roughness classifier [`src/material/opacity_classifier.{hpp,cpp}`](../src/material/opacity_classifier.hpp), linked `PRIVATE` by `usd_vk_usd` (`MaterialExtractor`) while keeping `<MaterialX*>` strictly isolated inside [`src/material/materialx_compiler.cpp`](../src/material/materialx_compiler.cpp).

---

## 6. Optional Offline ALab Tailoring Toolchain (`tools/alab_tailor/`)

This offline asset-prep toolchain is **strictly optional** and is not required to build or test `usd_vulkan_engine`:

- **Zero-dependency C++20 DDS DX10 block compressor ([`tools/alab_tailor/bc_encode.cpp`](../tools/alab_tailor/bc_encode.cpp)):** Compiled automatically once into `tempfile.gettempdir()` (`usd_vk_bc_encode_<hash>.so` via `g++ -O3 -march=native -std=c++20 -Wall -Wextra -shared -fPIC` on Linux, or `usd_vk_bc_encode_<hash>.dll` via `vswhere.exe`/`vcvars64.bat` MSVC `cl.exe` on Windows) and loaded via `ctypes` by `tailor_alab.py`. Encodes `BC7_UNORM_SRGB`, `BC7_UNORM` (with UV-gutter repair and unit-renormalized mipchains), `BC4_UNORM`, and `BC6H_UF16`.
- **Python tailoring driver ([`tools/alab_tailor/tailor_alab.py`](../tools/alab_tailor/tailor_alab.py)):** Requires Python 3 with OpenUSD (`pxr`), `OpenImageIO`, and `numpy` (auto-discovers Houdini's `hython` on Linux or `hython.exe` on Windows via `PATH` / `$HFS/bin` / SideFX install dirs).
- See [`docs/usd_test_datasets.md`](usd_test_datasets.md#6-production-stress-test-aswf-alab-tailoring-pipeline) for full CLI options and verified outputs.

---

## 7. Proxy Configuration & Bypass

- **Unified Python bootstrapper (`scripts/bootstrap.py`, plus the `scripts/setup_usd.sh` and `scripts/download_dependencies.sh` compatibility shims):** Uses Python's standard-library `urllib.request`:
  1. **Explicit disable (`--no-proxy`):** Installs an empty `urllib.request.ProxyHandler({})` to bypass all proxy environment variables and connect directly.
  2. **Environment variables (`HTTP_PROXY` / `HTTPS_PROXY` / `NO_PROXY`):** Honored automatically when set; unset or empty variables connect directly (zero implicit localhost port probing).
  3. **Offline mode (`--offline`):** Disables all network requests and uses pre-populated `.toolchain/downloads/` archives only.
- **Tier-2 dataset downloader (`scripts/download_usd_test_assets.sh`, also invoked by `scripts/bootstrap.py assets`):** Retains direct-first `curl` proxy handling — `--no-proxy` forces `curl --noproxy '*'`, explicit empty `HTTP_PROXY=""` / `HTTPS_PROXY=""` forces a direct connection, inherited proxy variables are honored verbatim, and when unset it verifies direct `https://github.com` reachability first before probing optional localhost fallbacks (`127.0.0.1:8118` on native Linux / `127.0.0.1:10808` on WSL2).

```bash
python3 scripts/bootstrap.py all --no-proxy
./scripts/setup_usd.sh --no-proxy
./scripts/download_dependencies.sh --no-proxy
./scripts/download_usd_test_assets.sh --tier minimal --no-proxy
```

---

## 8. Cross-Platform Builds & GitHub Actions CI

### GitHub Actions CI ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml))

Runs on every `push` and `pull_request` to **`main`** (plus `workflow_dispatch`) across 4 jobs:

1. **`linux-build-and-test` (`ubuntu-24.04`):** Installs Linux OS boundaries (`build-essential`, X11/XCB, Mesa `llvmpipe`, `xvfb`), computes section-specific `bootstrap.py cache-keys`, restores/bootstraps 3 independent caches — **Tier 1** `.toolchain/{cmake,ninja,vulkan}` (`--ci --prune-sources`), **Tier 2** `third_party/src` (`--profile full`), and **Tier 3** `third_party/openusd/` — generates `cmake/LocalDeps.cmake`, runs `usdchecker --strict` on all 10 Tier-1 `.usda` scenes, configures & builds `linux-gcc-release` with `USD_VK_STRICT_LOCAL_DEPS=ON` and `USD_VK_WARNINGS_AS_ERRORS=ON` (all 11 engine targets — 10 libraries + `usd_vulkan_engine` executable — plus all 7 test targets linked with `usd_vk_compiler_options`), runs `bootstrap.py audit-headers`, validates all 25 compiled SPIR-V shaders via `.toolchain/.../spirv-val --target-env vulkan1.3`, runs `.agents/scripts/usd_vulkan_ground_truth.py` and `.agents/scripts/check_spirv_contracts.py`, runs CPU CTests (`core`, `usd`, `command`), and runs `xvfb-run` Mesa `llvmpipe` GPU/GUI tests and headless `--no-rt` smoke renders on Scenes 01 & 06.
2. **`windows-msvc-build` (`windows-latest`):** Activates MSVC 2022 x64 + Ninja + LunarG Vulkan SDK `1.4.370.0`, restores/bootstraps Tier-2 `third_party/src` (`--profile core` via `bootstrap.py`), builds `msvc-release` (`-DUSD_VK_REQUIRE_USD=OFF -DUSD_VK_STRICT_LOCAL_DEPS=OFF -DUSD_VK_WARNINGS_AS_ERRORS=ON`), runs `bootstrap.py audit-headers --build-dir build/msvc-release --allow-external-sdk`, and runs `usd_vk_core_tests`.
3. **`macos-appleclang-build` (`macos-15`):** Installs Ninja + LunarG Vulkan SDK `1.4.370.0` (MoltenVK), restores/bootstraps Tier-2 `third_party/src` (`--profile core` via `bootstrap.py`), builds `macos-release` (`-DUSD_VK_REQUIRE_USD=OFF -DUSD_VK_STRICT_LOCAL_DEPS=OFF -DUSD_VK_WARNINGS_AS_ERRORS=ON`), runs `bootstrap.py audit-headers --build-dir build/macos-release --allow-external-sdk`, and runs `usd_vk_core_tests`.
4. **`docs-and-assets-lint` (`ubuntu-24.04`):** Validates all 9 `CMakePresets.json` user presets across configure/build/test, checks 100% of relative Markdown links across root docs (`README.md`, `AGENTS.md`, `CONTRIBUTING.md`, `GOVERNANCE.md`, `MAINTAINERS.md`, etc.), `data/external/README.md`, and all Markdown guides under `docs/`, validates `bash -n` on `scripts/*.sh`, `.github/actions/install-vulkan-sdk/vulkan_prebuilt_helpers.sh`, and `.agents/scripts/*.sh`, compiles `scripts/bootstrap.py` and all `.agents/scripts/*.py` via `py_compile`, runs `.agents/scripts/usd_vulkan_ground_truth.py`, runs `bootstrap.py cache-keys`, checks `deps.manifest.json` SHA-256s, enforces 100% 40-char SHA action pins across all workflow files under `.github/workflows/` and composite actions under `.github/actions/`, enforces exact `clang-format 22.1.8` (`--dry-run --Werror` across all tracked C/C++ files under `src/`, `tests/`, and `tools/`), and verifies all 10 Tier-1 `.usda` files + `data/materials/procedural_showcase.mtlx` stay under the `500 KiB` budget (`461.58 KiB`).

### Companion Governance, Security, Sanitizer & Documentation Workflows

All companion workflows enforce 100% 40-char SHA-pinned remote Actions and least-privilege `permissions:`:

- **DCO, PR Labeling & Dependabot:** [`.github/workflows/dco.yml`](../.github/workflows/dco.yml) (`git commit -s` `Signed-off-by:` check), [`.github/workflows/labeler.yml`](../.github/workflows/labeler.yml) ([`.github/labeler.yml`](../.github/labeler.yml), `pull_request` with same-repo guard so fork PRs cleanly skip), and [`.github/dependabot.yml`](../.github/dependabot.yml) (grouping GitHub Actions updates into one monthly PR with a 7-day cooldown).
- **ASan/UBSan & `clang-tidy`:** [`.github/workflows/asan-and-tidy.yml`](../.github/workflows/asan-and-tidy.yml) runs `linux-gcc-asan` across `usd_vk_core_tests`, `usd_vk_command_tests`, and `usd_vk_usd_tests` with [`.agents/lsan.supp`](../.agents/lsan.supp), plus `clang-tidy` (`-DUSD_VK_REQUIRE_USD=ON -DUSD_VK_STRICT_LOCAL_DEPS=ON`) across all 46 first-party `<pxr>`/`<MaterialX*>`-free engine C++23 translation units using [`.clang-tidy`](../.clang-tidy).
- **Security & Supply Chain:** [`.github/workflows/codeql.yml`](../.github/workflows/codeql.yml) (C/C++ `security-extended` across the full engine build with `-DUSD_VK_REQUIRE_USD=ON -DUSD_VK_STRICT_LOCAL_DEPS=ON`, excluding `third_party/` and `.toolchain/` via [`.github/codeql/codeql-config.yml`](../.github/codeql/codeql-config.yml)), [`.github/workflows/scorecard.yml`](../.github/workflows/scorecard.yml) (OpenSSF Scorecard), and [`.github/workflows/release.yml`](../.github/workflows/release.yml) (tagged `v*.*.*` archive, dual Syft + deterministic manifest SPDX 2.3 JSON SBOMs, SHA-256 checksums, and SLSA Build Provenance + SBOM attestations).
- **Doxygen API Docs:** [`.github/workflows/docs.yml`](../.github/workflows/docs.yml) builds [`Doxyfile`](../Doxyfile) (`mkdir -p build/doxygen && doxygen Doxyfile` locally -> `build/doxygen/html/index.html`) and publishes `main` live to [GitHub Pages](https://predator17.github.io/usd_vulkan_engine/).

### Windows 11 (MSVC 2022+ / Ninja / CLion)

From an **x64 Native Tools Command Prompt for VS 2022** (or CLion with the MSVC x64 toolchain):

- **Full Native Windows 11 Build with Local OpenUSD (`77bf1f0`, PR [`#40`](https://github.com/predator17/usd_vulkan_engine/pull/40)):** Once the local Windows `third_party/openusd/` stack (oneTBB + MaterialX + OpenUSD `v26.11.1`) is built, configure `msvc-release` / `msvc-debug` with OpenUSD enabled (`-DUSD_VK_REQUIRE_USD=ON`, default). `CMakeLists.txt` automatically aligns `CMAKE_MSVC_RUNTIME_LIBRARY` to `MultiThreadedDLL` (`/MD`) when linking the Release native stack (paired with `__TBB_NO_IMPLICIT_LINKAGE=1` in `cmake/UsdConfig.cmake`) to avoid `/MDd` vs `/MD` CRT and `tbb12_debug.lib` mismatches while keeping full `/Zi /Od` debug symbols and Vulkan validation in `msvc-debug`. `cmake/UsdConfig.cmake` also provides `usd_vk_stage_windows_runtime` (`src/app/CMakeLists.txt`) and serialized shared-directory `usd_vk_create_windows_runtime_stage_target` (`tests/CMakeLists.txt`), automatically colocating `TARGET_RUNTIME_DLLS` and OpenUSD `usd/` plugin metadata next to executables and tests without manual `PATH` or `PXR_PLUGINPATH_NAME` edits. `src/app/main.cpp` exports `NvOptimusEnablement` and `AmdPowerXpressRequestHighPerformance` so hybrid/Optimus laptops select the discrete GPU automatically.

```powershell
# Full native Windows 11 build (requires local third_party/openusd/ stack)
cmake --preset msvc-release
cmake --build --preset msvc-release --parallel
ctest --preset msvc-release --output-on-failure

# Core-only CI build (no OpenUSD required)
cmake --preset msvc-release -DUSD_VK_REQUIRE_USD=OFF
cmake --build --preset msvc-release --parallel
ctest --preset msvc-release -R "^usd_vk_core_tests$" --output-on-failure
```

### macOS 15 (AppleClang / Ninja / MoltenVK)

```bash
cmake --preset macos-release -DUSD_VK_REQUIRE_USD=OFF
cmake --build --preset macos-release --parallel
ctest --preset macos-release -R "^usd_vk_core_tests$" --output-on-failure
```

`CMakeLists.txt` enables `USD_VK_APPLE_MOLTENVK=1` and Cocoa WSI; `VulkanContext` enables `VK_KHR_portability_enumeration` under `#ifdef __APPLE__` and `VK_KHR_portability_subset` whenever exposed.

### WSL2 (Secondary Support)

Install the Linux prerequisites from Section 2, ensure WSLg (`$DISPLAY`) and a Vulkan ICD are available, and run with `--no-rt` on software/translation ICDs.

---

## 9. Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| `CMake >= 3.27 required` | Older `~/.local/bin/cmake` shadows `/usr/bin/cmake` | Run `/usr/bin/cmake --preset ...` or export `CMAKE_BIN=/usr/bin/cmake`. |
| OpenUSD fails with `tbb_stddef.h` errors | Host has legacy `tbb-devel-2020.3` in `/usr/include/tbb/` | Run `./scripts/setup_usd.sh --clean`; it patches `workTBB/tbb_version.h` to prefer local oneTBB. |
| `find_package(pxr)` fails looking for `TBB` | Missing local stack or `ONETBB_ROOT` | Verify `third_party/openusd/deps/onetbb/2023.2.0/lib/cmake/TBB/TBBConfig.cmake` exists (run `./scripts/setup_usd.sh`). |
| `shaderc_shared` not found | `$VULKAN_SDK` is unset | Export `VULKAN_SDK=/path/to/vulkan/sdk/x86_64`, or pass `-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON`. |
| Validation layer not found | Validation layers unavailable or Release preset (`OFF`) | Configure a Debug preset or pass `-DUSD_VULKAN_ENGINE_VALIDATION=ON`, and ensure LunarG Vulkan SDK layers are on `VK_ADD_LAYER_PATH` (or run `--no-validation`). |
| Headless SSH / CI without display | No X11 server for GLFW surface creation | Wrap commands in `xvfb-run -a` and pass `--headless --frames N`. |
| Verify `.usda` schema compliance | Authoring or modifying Tier-1 scenes | Run `./third_party/openusd/install/26.11.1/bin/usdchecker --strict data/scenes/<file>.usda`. |
