# Building `usd_vulkan_engine`

This guide documents the verified toolchain, dependency setup, all 8 user-facing cross-platform `CMakePresets.json` presets (Linux, Windows 11, macOS 15; plus 2 hidden base presets), optional Wayland WSI, GitHub Actions CI, proxy configuration, and troubleshooting procedures for building `usd_vulkan_engine` on **`main`**.

---

## 1. Verified Reference Environment

| Component | Verified Primary Environment |
| --- | --- |
| **OS / Platform** | **Native Rocky Linux 9.9 (Blue Onyx, `x86_64`)** |
| **GPU & Driver** | NVIDIA GeForce RTX 3080 (10 GB VRAM), Driver `595.99.02`, Vulkan Device `1.4.329` |
| **Compiler** | `gcc-toolset-15` — GCC `15.2.1` (`/opt/rh/gcc-toolset-15/root/usr/bin/g++`), **C++23** (`-std=c++23`) |
| **CMake** | `/usr/bin/cmake` **`3.31.8`** (minimum required: `3.27`) |
| **Build Generator** | Ninja `1.10.2` (`/usr/bin/ninja`) |
| **Vulkan SDK (Shader Tools)** | LunarG **Vulkan SDK `1.4.370.0`** (`$VULKAN_SDK`: `shaderc_shared`, `glslc`, `VK_LAYER_KHRONOS_validation 1.4.370.0`) |
| **Native USD Stack** | `oneTBB v2023.2.0` → `MaterialX v1.39.6` → `OpenUSD v26.11.1` (built via `./scripts/setup_usd.sh`) |

> **Important `PATH` Note:** On hosts where an older user-local CMake (e.g., `~/.local/bin/cmake` `3.27.6`) shadows `/usr/bin/cmake` (`3.31.8`), invoke `/usr/bin/cmake` explicitly (as used in `scripts/setup_usd.sh` and `scripts/download_dependencies.sh`).

---

## 2. System Prerequisites (Linux)

### Rocky Linux 9.9 / RHEL 9

Install the compiler toolset, build tools, and X11 development libraries required by GLFW and Vulkan-Loader:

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

1. **Optional Native Wayland WSI (`USD_VK_ENABLE_WAYLAND`):** By default (`USD_VK_ENABLE_WAYLAND=OFF`), Linux builds target X11/XCB only (`BUILD_WSI_WAYLAND_SUPPORT=OFF`, `GLFW_BUILD_WAYLAND=OFF`), so no Wayland headers are required. To opt in to native Linux Wayland WSI alongside X11/XCB, install `wayland-devel` / `libwayland-dev` (and `wayland-protocols` + `extra-cmake-modules` if needed) and configure with `-DUSD_VK_ENABLE_WAYLAND=ON` (automatically ignored on Windows and macOS).
2. **Do not rely on Rocky 9's legacy `tbb-devel` (2020.3):** OpenUSD `v26.11.1` requires modern **oneTBB** (`v2023.2.0`), which `./scripts/setup_usd.sh` builds and installs locally into `OpenUSD/deps/onetbb/2023.2.0`. If legacy `/usr/include/tbb/tbb_stddef.h` happens to be installed on the host, `setup_usd.sh` automatically patches OpenUSD's `pxr/base/work/workTBB/tbb_version.h` to check `<tbb/version.h>` first so local oneTBB always wins cleanly.
3. **Portable Vulkan SDK / `shaderc` Discovery:** `CMakeLists.txt` discovers `shaderc_shared` and `glslc` from `$ENV{VULKAN_SDK}` and standard OS/multiarch install prefixes (`/usr`, `/usr/local`, `/opt/vulkan`, `lib/${CMAKE_LIBRARY_ARCHITECTURE}` on Debian/Ubuntu without restrictive `NO_DEFAULT_PATH`, Windows `$ENV{ProgramFiles}/VulkanSDK`, macOS `/opt/homebrew` & `~/VulkanSDK` — zero hardcoded developer paths). If no local Vulkan SDK is installed, pass `-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON` to build `shaderc v2026.5` + `glslang 16.7.0` + `SPIRV-Tools` + `SPIRV-Headers` from source via CPM. Core-only builds (`-DUSD_VK_REQUIRE_USD=OFF`) skip fetching GUI, `Vulkan-Loader`, and `shaderc` dependencies.

---

## 3. Step-by-Step Build Instructions

### Step 1: Populate the CPM Dependency Cache (Optional Pre-Fetch)

CMake fetches CPM dependencies automatically during configure, or you can pre-populate `.cpm-cache/` explicitly:

```bash
./scripts/download_dependencies.sh
```

What this script does:
- Ensures [`cmake/CPM.cmake`](../cmake/CPM.cmake) is at `v0.43.2`.
- Invokes CMake with `-DUSD_VK_PREFETCH_DEPS_ONLY=ON` into a temporary build directory so CPM populates `.cpm-cache/` using the exact pinned versions declared in [`CMakeLists.txt`](../CMakeLists.txt) (single source of truth; zero duplicate `<pkg>/<pkg>` clones).

Useful flags:
- `--no-proxy`: Force direct connection (bypass proxy auto-detection).
- `--clean-cache`: Wipe `.cpm-cache/` before re-fetching.
- `--with-shaderc-source`: Also pre-fetch the `shaderc`/`glslang`/`SPIRV-*` from-source fallback repositories.

### Step 2: Build the Native Stack (`oneTBB` → `MaterialX` → `OpenUSD`)

```bash
./scripts/setup_usd.sh
```

This builds and installs the three native C++17 libraries in exact dependency order using GCC 15.2.1 (`-DCMAKE_C_FLAGS="-std=gnu17"`, `-DCMAKE_CXX_STANDARD=17`), `/usr/bin/cmake`, and Ninja:

1. **`oneTBB v2023.2.0`** → `OpenUSD/deps/onetbb/2023.2.0`
   (`-DTBB_TEST=OFF -DTBB_STRICT=OFF -DTBB_ENABLE_IPO=OFF -DTCM_BUILD=OFF -DCMAKE_INSTALL_LIBDIR=lib`)
2. **`MaterialX v1.39.6`** → `OpenUSD/deps/materialx/1.39.6`
   (`-DMATERIALX_BUILD_SHARED_LIBS=ON -DMATERIALX_BUILD_GEN_GLSL=ON -DCMAKE_INSTALL_LIBDIR=lib`, with Python/viewer/MSL/OSL/MDL disabled)
3. **`OpenUSD v26.11.1`** → `OpenUSD/install/26.11.1`
   (`-DPXR_ENABLE_MATERIALX_SUPPORT=ON -DPXR_ENABLE_PYTHON_SUPPORT=OFF -DPXR_BUILD_IMAGING=OFF -DPXR_BUILD_USDVIEW=OFF -DPXR_BUILD_TESTS=OFF -DPXR_BUILD_EXAMPLES=OFF -DPXR_BUILD_TUTORIALS=OFF`)

> **Why a Single Shared MaterialX Build?** OpenUSD's `usdMtlx` plugin and the engine's `usd_vk_material` target (`MaterialXGenGlsl` / `VkShaderGenerator`) MUST link the exact same `MaterialX v1.39.6` shared libraries to avoid duplicate symbols, ABI skew, or mismatched standard-library search paths.

After building, `setup_usd.sh` verifies all required artifacts (`TBBConfig.cmake`, `libMaterialXGenGlsl.so`, `libraries/bxdf/open_pbr_surface.mtlx`, `pxrConfig.cmake`, `libusd_usd.so`, `libusd_usdMtlx.so`, `bin/usdchecker`) and atomically updates convenience symlinks (`ln -sfn`) under `OpenUSD/install/{lib,include,bin,deps}`.

Useful flags and overrides:

```bash
# Force direct connection and limit parallel jobs
./scripts/setup_usd.sh --no-proxy --jobs 8

# Clean rebuild of oneTBB + MaterialX + OpenUSD
./scripts/setup_usd.sh --clean

# Override toolchain or versions (e.g., Ubuntu system GCC)
CMAKE_BIN=/usr/bin/cmake CC=/usr/bin/gcc CXX=/usr/bin/g++ ./scripts/setup_usd.sh
```

Resulting local directory layout (gitignored):

```text
OpenUSD/
├── deps/
│   ├── onetbb/2023.2.0/      # libtbb.so.12, lib/cmake/TBB/TBBConfig.cmake
│   └── materialx/1.39.6/     # libMaterialX*.so, libraries/bxdf/open_pbr_surface.mtlx
└── install/
    ├── 26.11.1/              # pxrConfig.cmake, lib/libusd_*.so, bin/usdchecker
    ├── lib  -> 26.11.1/lib
    ├── include -> 26.11.1/include
    ├── bin  -> 26.11.1/bin
    └── deps -> ../deps
```

### Step 3: Configure, Build, and Test Using `CMakePresets.json`

[`CMakePresets.json`](../CMakePresets.json) (schema v6) defines **8 user-facing cross-platform C++23 + Ninja presets** (inheriting from 2 hidden base presets `gcc15-base` and `msvc-base` = 10 `configurePresets`, 8 `buildPresets`, and 8 `testPresets`):

| Preset | Host OS | Compiler / Generator | Build Type | Binary Directory | Key Settings |
| --- | --- | --- | --- | --- | --- |
| **`gcc15-release`** | Linux (Rocky 9.9) | GCC 15.2.1 (`gcc-toolset-15`) + Ninja | `Release` | `build/gcc15-release` | C++23, Tests ON, Validation ON |
| **`gcc15-debug`** | Linux (Rocky 9.9) | GCC 15.2.1 (`gcc-toolset-15`) + Ninja | `Debug` | `build/gcc15-debug` | C++23, Tests ON, Validation ON |
| **`linux-gcc-release`** | Linux (Ubuntu / CI) | System `gcc`/`g++` + Ninja | `Release` | `build/linux-gcc-release` | C++23, Tests ON, Validation ON, `USD_VK_ENABLE_WAYLAND=OFF` |
| **`linux-gcc-debug`** | Linux (Ubuntu / Generic) | System `gcc`/`g++` + Ninja | `Debug` | `build/linux-gcc-debug` | C++23, Tests ON, Validation ON, `USD_VK_ENABLE_WAYLAND=OFF` |
| **`msvc-release`** | Windows 11 (`x64`) | MSVC 2022+ (`cl`) + Ninja | `Release` | `build/msvc-release` | C++23, `/utf-8 /permissive- /Zc:__cplusplus /W4`, Win32 WSI |
| **`msvc-debug`** | Windows 11 (`x64`) | MSVC 2022+ (`cl`) + Ninja | `Debug` | `build/msvc-debug` | C++23, Validation ON, Win32 WSI |
| **`macos-release`** | macOS 15 (`Darwin`) | AppleClang + Ninja | `Release` | `build/macos-release` | C++23, MoltenVK (`VK_KHR_portability_enumeration`, non-RT fallback) |
| **`macos-debug`** | macOS 15 (`Darwin`) | AppleClang + Ninja | `Debug` | `build/macos-debug` | C++23, Validation ON, MoltenVK (`VK_KHR_portability_enumeration`, non-RT fallback) |

Configure, build, and run all 6 test suites from the repository root:

```bash
# Rocky Linux 9.9 Release build (recommended for rendering & radiometric tests)
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure

# Generic Linux (Ubuntu 24.04 / standard distros)
cmake --preset linux-gcc-release
cmake --build --preset linux-gcc-release
ctest --preset linux-gcc-release --output-on-failure

# Rocky Linux 9.9 Debug build
/usr/bin/cmake --preset gcc15-debug
/usr/bin/cmake --build --preset gcc15-debug
/usr/bin/ctest --preset gcc15-debug --output-on-failure
```

Because `CMakeLists.txt` and `cmake/UsdConfig.cmake` populate `CMAKE_BUILD_RPATH` in strict precedence order — **CPM `Vulkan-Loader` (`$<TARGET_FILE_DIR:vulkan>`) → local `OpenUSD` / `oneTBB` / `MaterialX` → non-system `$VULKAN_SDK` `VulkanLoader/lib` & `shaderc` lib dir** (never injecting `/usr/lib64` or system multiarch directories, and with no leading colon) — **no `LD_LIBRARY_PATH` override is required** to run binaries or tests from the build tree (and Windows builds automatically copy `TARGET_RUNTIME_DLLS` next to the executable):

```bash
./build/gcc15-release/src/app/usd_vulkan_engine
```

---

## 4. CMake Options & Environment Variables

### Project CMake Options

| Option | Default | Description |
| --- | :---: | --- |
| `USD_VULKAN_ENGINE_BUILD_TESTS` | `ON` | Build all Catch2 v3.16.1 test executables (`6` full-stack suites) and register them with CTest. |
| `USD_VULKAN_ENGINE_VALIDATION` | `ON` | Defines `USD_VULKAN_ENGINE_VALIDATION=1` globally so Vulkan validation layers and `VkDebugUtilsMessengerEXT` are active by default. |
| `USD_VK_ENABLE_WAYLAND` | `OFF` | Enable native Linux Wayland WSI in `Vulkan-Loader` (`BUILD_WSI_WAYLAND_SUPPORT`) and `GLFW` (`GLFW_BUILD_WAYLAND`) and define `USD_VK_ENABLE_WAYLAND=1`. Ignored cleanly on Windows/macOS. |
| `USD_VK_REQUIRE_USD` | `ON` | Require local OpenUSD + MaterialX stack. Set `OFF` to build core/camera/animation targets and `usd_vk_core_tests` on CI runners where OpenUSD is not installed. |
| `USD_VK_BUILD_SHADERC_FROM_SOURCE` | `OFF` | Build `shaderc v2026.5` + `glslang 16.7.0` + `SPIRV-Headers` + `SPIRV-Tools` from source via CPM instead of linking local `$VULKAN_SDK` `shaderc_shared`. |
| `USD_VK_PREFETCH_DEPS_ONLY` | `OFF` | Populate `.cpm-cache/` and return early without configuring OpenUSD or engine targets (used by `scripts/download_dependencies.sh`). |

Example overriding options on top of a preset:

```bash
/usr/bin/cmake --preset gcc15-release -DUSD_VK_ENABLE_WAYLAND=ON
/usr/bin/cmake --preset gcc15-release -DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON
cmake --preset msvc-release -DUSD_VK_REQUIRE_USD=OFF
```

### Environment Overrides

| Variable | Effect |
| --- | --- |
| `USD_ROOT` | Override OpenUSD install prefix (default: `OpenUSD/install/26.11.1`). |
| `ONETBB_ROOT` | Override oneTBB install prefix (default: `OpenUSD/deps/onetbb/2023.2.0`). |
| `MATERIALX_ROOT` | Override MaterialX install prefix (default: `OpenUSD/deps/materialx/1.39.6`). |
| `MATERIALX_SEARCH_PATH` | Runtime override for MaterialX standard library search directory. |
| `VULKAN_SDK` | Path to local LunarG Vulkan SDK (`shaderc_shared`, `glslc`, validation layers, MoltenVK on macOS). |
| `PXR_PLUGINPATH_NAME` | OpenUSD runtime plugin discovery path (note: OpenUSD uses `PXR_PLUGINPATH_NAME`, not `PXR_PLUGINPATH`). |

---

## 5. Build-Time Shader Compilation

Compiled `.spv` binaries are **not** tracked in Git (ignored via `*.spv` in `.gitignore`). Instead, [`src/render/CMakeLists.txt`](../src/render/CMakeLists.txt) automatically discovers all **17 GLSL shader entrypoints** under `src/shaders/` (`*.vert`, `*.frag`, `*.comp`, plus any `*.geom`/`*.tesc`/`*.tese`/`*.rgen`/`*.rmiss`/`*.rchit`/`*.rahit`/`*.rint`) and compiles them into `${CMAKE_BINARY_DIR}/shaders/<relpath>.spv` targeting `--target-env=vulkan1.3`:

- **Primary compiler:** `glslc` with `-I src/shaders -MD -MF <out>.spv.d` (Ninja tracks `#include` dependencies such as `openpbr_bsdf.glsl`, `gi/gi_common.glsl`, and `gi/gi_rt_helpers.glsl` automatically).
- **Fallback compiler:** `glslangValidator -V --target-env vulkan1.3`.

At runtime, shaders are also compiled in-process via `shaderc::Compiler` (`src/render/shader_compiler.cpp` and `src/material/materialx_compiler.cpp`) for live MaterialX G-Buffer ShaderGen (`--mtlx-live-shaders`) and the live Shader Hot-Reload watcher (`--shader-hot-reload`).

---

## 5.1 Optional ASWF ALab Asset Tailoring Toolchain (`scripts/tailor_alab.py` + `scripts/bc_encode.cpp`)

This offline asset-prep pipeline is **strictly optional** and is NOT required to configure, build, or run `usd_vulkan_engine` or its 6 CTest suites. It is used only when preparing a local external copy of the ASWF DPEL ALab dataset (`alab_techvars/` or `alab_full/`) for 10 GB real-time GPU rendering:

- **Zero-dependency C++20 DDS DX10 block compressor ([`scripts/bc_encode.cpp`](../scripts/bc_encode.cpp)):** Compiled automatically once into `/tmp/usd_vk_bc_encode_<hash>.so` (via GCC 15.2.1 / `g++ -O3 -march=native -std=c++20 -Wall -Wextra -shared -fPIC`) and loaded through `ctypes` by `scripts/tailor_alab.py`. Encodes `BC7_UNORM_SRGB`, `BC7_UNORM` (with normal UV-gutter repair and unit-renormalized mipchains), `BC4_UNORM`, and `BC6H_UF16`.
- **Python runtime ([`scripts/tailor_alab.py`](../scripts/tailor_alab.py)):** Requires Python 3 with OpenUSD (`pxr`), `OpenImageIO`, and `numpy` (automatically re-executes under Houdini's `hython` if available, e.g., `/opt/hfs22.0.508/bin/hython` with OpenUSD `26.05` + `OpenImageIO 2.5.18` + `numpy 2.3.2`).
- See [`doc/USD_TEST_DATASETS.md`](USD_TEST_DATASETS.md#6-production-stress-test-aswf-alab-v230--v220-non-3dgs--rtx-3080-tailoring-pipeline) for full CLI flags and verified outputs.

---

## 6. Proxy Configuration & Bypass

All three scripts (`scripts/setup_usd.sh`, `scripts/download_dependencies.sh`, `scripts/download_usd_test_assets.sh`) use identical, safe proxy detection:

1. **Explicit disable (`--no-proxy`):** Clears `HTTP_PROXY`/`HTTPS_PROXY`/`ALL_PROXY` and passes `--noproxy '*'` to `curl`.
2. **Explicit empty environment (`HTTP_PROXY="" HTTPS_PROXY=""`):** Uses bash `${HTTP_PROXY+x}` parameter-set detection so an explicitly empty string is respected as **direct connection** (never overridden by a hardcoded localhost proxy).
3. **Inherited proxy (`HTTP_PROXY=http://...`):** Honors the caller's configured proxy verbatim.
4. **Unset environment:** Tests direct connectivity first (or probes localhost `127.0.0.1:8118` on native Linux / `127.0.0.1:10808` on WSL2 only if a local proxy is needed and listening).

```bash
# Always bypass proxy
./scripts/setup_usd.sh --no-proxy
./scripts/download_dependencies.sh --no-proxy
./scripts/download_usd_test_assets.sh --tier minimal --no-proxy

# Equivalent via explicit empty environment variables
HTTP_PROXY="" HTTPS_PROXY="" ./scripts/setup_usd.sh
```

Note that portal-downloaded archives placed in `data/downloads/` are explicitly gitignored in `.gitignore`.

---

## 7. Cross-Platform Builds (Windows 11, macOS 15, WSL2) & GitHub Actions CI

### GitHub Actions CI ([`.github/workflows/ci.yml`](../.github/workflows/ci.yml))

CI runs automatically on every `push` and `pull_request` targeting **`main`** (and `workflow_dispatch`) with 4 jobs:

1. **`linux-build-and-test` (`ubuntu-24.04`):** Installs GCC/Ninja/X11/Mesa `llvmpipe`/`xvfb`, LunarG Vulkan SDK, cached CPM + OpenUSD/MaterialX/oneTBB stack, configures `linux-gcc-release`, verifies all compiled SPIR-V shaders, runs `usd_vk_core_tests` + `usd_vk_usd_tests`, and runs `xvfb-run` Mesa `llvmpipe` `usd_vk_render_tests`, `usd_vk_gui_tests "[cli]"`, and headless `--no-rt` smoke tests on Scenes 01 & 06.
2. **`windows-msvc-build` (`windows-latest`):** Activates MSVC 2022 x64 Developer Environment + Ninja + LunarG Vulkan SDK, configures `msvc-release` (`-DUSD_VK_REQUIRE_USD=OFF`), builds with `/W4` (0 warnings), and runs `usd_vk_core_tests` (including `Camera` Maya tests).
3. **`macos-appleclang-build` (`macos-15`):** Installs Ninja + LunarG Vulkan SDK (with MoltenVK), configures `macos-release` (`-DUSD_VK_REQUIRE_USD=OFF`), builds with AppleClang + `-Wall -Wextra`, and runs `usd_vk_core_tests`.
4. **`docs-and-assets-lint` (`ubuntu-24.04`):** Validates `CMakePresets.json` across configure/build/test, checks 100% of relative Markdown links across `README.md`, `CONTRIBUTING.md`, `THIRD_PARTY_LICENSES.md`, `data/external/README.md`, and `doc/**/*.md`, runs `bash -n scripts/*.sh`, and verifies all 10 Tier-1 `.usda` + 1 `.mtlx` files exist with valid `#usda 1.0` headers under the `500 KiB` budget (`461.58 KiB`).

### Windows 11 (MSVC 2022+ / Ninja)

From an **x64 Native Tools Command Prompt for VS 2022** (with LunarG Vulkan SDK and Ninja on `PATH`):

```powershell
# Core-only build (no local OpenUSD required)
cmake --preset msvc-release -DUSD_VK_REQUIRE_USD=OFF
cmake --build --preset msvc-release --parallel
ctest --preset msvc-release -R "^usd_vk_core_tests$" --output-on-failure

# Full build (after pointing USD_ROOT / ONETBB_ROOT / MATERIALX_ROOT to MSVC OpenUSD install)
cmake --preset msvc-release
cmake --build --preset msvc-release --parallel
```

`CMakeLists.txt` automatically applies `NOMINMAX`, `WIN32_LEAN_AND_MEAN`, `/utf-8`, `/permissive-`, `/Zc:__cplusplus`, `GLFW_BUILD_WIN32=ON`, `DYNAMIC_LINK_MSVC_RUNTIME_LIBRARY=ON` for `Vulkan-Loader`, and discovers `shaderc_shared.lib`/`.dll` from `$ENV{VULKAN_SDK}`.

### macOS 15 (AppleClang / Ninja / MoltenVK)

With Homebrew Ninja and LunarG Vulkan SDK (including MoltenVK) installed:

```bash
# Core-only build (no local OpenUSD required)
cmake --preset macos-release -DUSD_VK_REQUIRE_USD=OFF
cmake --build --preset macos-release --parallel
ctest --preset macos-release -R "^usd_vk_core_tests$" --output-on-failure
```

`CMakeLists.txt` defines `USD_VK_APPLE_MOLTENVK=1`, discovers `libMoltenVK` and `MoltenVK_icd.json` from `$VULKAN_SDK`/`/opt/homebrew`/`/usr/local`, configures `GLFW_BUILD_COCOA=ON`, and `usd_vk::VulkanContext` automatically enables `VK_KHR_portability_enumeration` (`eEnumeratePortabilityKHR`) and `VK_KHR_portability_subset` (using the engine's non-RT fallback path where hardware ray query is unavailable).

### WSL2 (Rocky Linux 9 / 10 on Windows 11) — Secondary Support

- Install the same `dnf` packages listed in Section 2 (`gcc-toolset-15`, `cmake`, `ninja-build`, X11 dev libs).
- Ensure WSLg is active (`echo $DISPLAY` is set) and a Vulkan ICD driver is available (`vulkaninfo --summary`). Software/translation ICDs (e.g., Mesa Dozen/lavapipe) run the non-RT fallback path cleanly (also testable with `--no-rt`).

---

## 8. Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| `CMake >= 3.27 required` or old CMake error | `~/.local/bin/cmake` shadows `/usr/bin/cmake` | Run `/usr/bin/cmake --preset gcc15-release` explicitly or export `CMAKE_BIN=/usr/bin/cmake`. |
| OpenUSD build fails with `tbb_stddef.h` / TBB 2020 API errors | Host has legacy `tbb-devel-2020.3` in `/usr/include/tbb/` | Run `./scripts/setup_usd.sh --clean`; the script patches `workTBB/tbb_version.h` to prefer local oneTBB `<tbb/version.h>`. |
| `find_package(pxr)` fails looking for `TBB` | Missing `ONETBB_ROOT` or `CMAKE_PREFIX_PATH` | `cmake/UsdConfig.cmake` prepends `OpenUSD/deps/onetbb/2023.2.0` automatically; verify `OpenUSD/deps/onetbb/2023.2.0/lib/cmake/TBB/TBBConfig.cmake` exists. |
| `shaderc_shared` not found | `$VULKAN_SDK` is not set | Set `export VULKAN_SDK=/path/to/vulkan/sdk/x86_64`, or configure with `-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON`. |
| Shell `$VULKAN_SDK` points to older SDK (e.g., `1.3.290.0` vs `1.4.370.0`) | Default shell profile activates an older Vulkan SDK than the configured build cache | Export `VULKAN_SDK=/path/to/vulkan/1.4.370.0/x86_64` (and prepend `$VULKAN_SDK/bin` to `PATH` / `$VULKAN_SDK/share/vulkan/explicit_layer.d` to `VK_ADD_LAYER_PATH`) before reconfiguring or running validation suites. |
| `VK_LAYER_KHRONOS_validation` not available | Validation layer package/SDK not installed | Install `vulkan-validation-layers` or source Vulkan SDK `setup-env.sh`, or run with `--no-validation`. |
| Running tests in a headless SSH / CI session | No active X11 display or hidden window desired | Use `--headless --frames N` for the app; ensure `$DISPLAY` (or `xvfb-run`) is available for GLFW surface creation in render/GUI tests. |
| OpenUSD `usdchecker` check on modified `.usda` | Verifying USD schema compliance | Run `./OpenUSD/install/26.11.1/bin/usdchecker --strict data/scenes/<file>.usda`. |
