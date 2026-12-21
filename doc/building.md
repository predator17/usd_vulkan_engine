# Building `usd_vulkan_engine`

This guide documents the exact verified toolchain, dependency setup, CMake presets, proxy configuration, and troubleshooting procedures for building `usd_vulkan_engine`.

---

## 1. Verified Reference Environment

| Component | Verified Primary Environment |
| --- | --- |
| **OS / Platform** | **Native Rocky Linux 9.9 (Blue Onyx, `x86_64`)** |
| **GPU & Driver** | NVIDIA GeForce RTX 3080 (10 GB VRAM), Driver `595.99.02`, Vulkan `1.4.329` |
| **Compiler** | `gcc-toolset-15` — GCC `15.2.1` (`/opt/rh/gcc-toolset-15/root/usr/bin/g++`), **C++23** (`-std=c++23`) |
| **CMake** | `/usr/bin/cmake` **`3.31.8`** (minimum required: `3.27`) |
| **Build Generator** | Ninja `1.10.2` (`/usr/bin/ninja`) |
| **Vulkan SDK (Shader Tools)** | Local Vulkan SDK `1.3.290.0` (`libshaderc_shared.so`, `glslc`, `VK_LAYER_KHRONOS_validation`) |
| **Native USD Stack** | `oneTBB v2023.2.0` → `MaterialX v1.39.6` → `OpenUSD v26.11.1` (built via `./scripts/setup_usd.sh`) |

> **Important `PATH` Note:** On hosts where an older user-local CMake (e.g., `~/.local/bin/cmake` `3.27.6`) shadows `/usr/bin/cmake` (`3.31.8`), invoke `/usr/bin/cmake` explicitly (as used in `scripts/setup_usd.sh` and `scripts/download_dependencies.sh`).

---

## 2. System Prerequisites (Rocky Linux 9.9 / RHEL 9)

Install the compiler toolset, build tools, and X11 development libraries required by GLFW and Vulkan-Loader:

```bash
sudo dnf install -y \
  gcc-toolset-15 \
  cmake ninja-build git curl tar unzip python3 \
  libX11-devel libXext-devel libXcursor-devel libXrandr-devel \
  libXinerama-devel libXi-devel libXrender-devel libxkbcommon-devel
```

### Key Platform Notes

1. **No `wayland-devel` required:** Both `Vulkan-Loader` (`BUILD_WSI_WAYLAND_SUPPORT=OFF`) and `GLFW` (`GLFW_BUILD_WAYLAND=OFF`) target X11/XCB WSI in `CMakeLists.txt`.
2. **Do not rely on Rocky 9's legacy `tbb-devel` (2020.3):** OpenUSD `v26.11.1` requires modern **oneTBB** (`v2023.2.0`), which `./scripts/setup_usd.sh` builds and installs locally into `OpenUSD/deps/onetbb/2023.2.0`. If legacy `/usr/include/tbb/tbb_stddef.h` happens to be installed on the host, `setup_usd.sh` automatically patches OpenUSD's `pxr/base/work/workTBB/tbb_version.h` to check `<tbb/version.h>` first so local oneTBB always wins cleanly.
3. **Vulkan SDK / `shaderc`:** Ensure `$VULKAN_SDK` points to a Vulkan SDK providing `include/shaderc/shaderc.hpp`, `lib/libshaderc_shared.so`, and `bin/glslc` (or `glslangValidator`). If you do not have a local Vulkan SDK installed, pass `-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON` to build `shaderc v2026.5` + `glslang 16.7.0` + `SPIRV-Tools` + `SPIRV-Headers` from source via CPM.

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

# Override toolchain or versions
CMAKE_BIN=/usr/bin/cmake CC=/opt/rh/gcc-toolset-15/root/usr/bin/gcc \
  CXX=/opt/rh/gcc-toolset-15/root/usr/bin/g++ ./scripts/setup_usd.sh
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

[`CMakePresets.json`](../CMakePresets.json) defines two first-class GCC 15 + Ninja + C++23 presets:

| Preset | Build Type | Binary Directory | Key Settings |
| --- | --- | --- | --- |
| `gcc15-release` | `Release` | `build/gcc15-release` | GCC 15.2.1, Ninja, C++23, Tests ON, Validation ON |
| `gcc15-debug` | `Debug` | `build/gcc15-debug` | GCC 15.2.1, Ninja, C++23, Tests ON, Validation ON |

Configure, build, and run the full test suite from the repository root:

```bash
# Release build (recommended for rendering & radiometric tests)
/usr/bin/cmake --preset gcc15-release
/usr/bin/cmake --build --preset gcc15-release
/usr/bin/ctest --preset gcc15-release --output-on-failure

# Debug build
/usr/bin/cmake --preset gcc15-debug
/usr/bin/cmake --build --preset gcc15-debug
/usr/bin/ctest --preset gcc15-debug --output-on-failure
```

Because `cmake/UsdConfig.cmake` and `CMakeLists.txt` populate `CMAKE_BUILD_RPATH` cleanly (no leading colon) with the OpenUSD, oneTBB, MaterialX, and `shaderc` library directories, **no `LD_LIBRARY_PATH` override is required** to run binaries or tests from the build tree:

```bash
./build/gcc15-release/src/app/usd_vulkan_engine
```

---

## 4. CMake Options & Environment Variables

### Project CMake Options

| Option | Default | Description |
| --- | :---: | --- |
| `USD_VULKAN_ENGINE_BUILD_TESTS` | `ON` | Build all Catch2 v3.16.1 test executables and register them with CTest. |
| `USD_VULKAN_ENGINE_VALIDATION` | `ON` | Defines `USD_VULKAN_ENGINE_VALIDATION=1` globally so Vulkan validation layers and `VkDebugUtilsMessengerEXT` are active by default. |
| `USD_VK_BUILD_SHADERC_FROM_SOURCE` | `OFF` | Build `shaderc v2026.5` + `glslang 16.7.0` + `SPIRV-Headers` + `SPIRV-Tools` from source via CPM instead of linking local `$VULKAN_SDK/lib/libshaderc_shared.so`. |
| `USD_VK_PREFETCH_DEPS_ONLY` | `OFF` | Populate `.cpm-cache/` and return early without configuring OpenUSD or engine targets (used by `scripts/download_dependencies.sh`). |

Example overriding options on top of a preset:

```bash
/usr/bin/cmake --preset gcc15-release -DUSD_VULKAN_ENGINE_BUILD_TESTS=OFF
/usr/bin/cmake --preset gcc15-release -DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON
```

### Environment Overrides

| Variable | Effect |
| --- | --- |
| `USD_ROOT` | Override OpenUSD install prefix (default: `OpenUSD/install/26.11.1`). |
| `ONETBB_ROOT` | Override oneTBB install prefix (default: `OpenUSD/deps/onetbb/2023.2.0`). |
| `MATERIALX_ROOT` | Override MaterialX install prefix (default: `OpenUSD/deps/materialx/1.39.6`). |
| `MATERIALX_SEARCH_PATH` | Runtime override for MaterialX standard library search directory. |
| `VULKAN_SDK` | Path to local LunarG Vulkan SDK (`libshaderc_shared.so`, `glslc`, validation layers). |
| `PXR_PLUGINPATH_NAME` | OpenUSD runtime plugin discovery path (note: OpenUSD uses `PXR_PLUGINPATH_NAME`, not `PXR_PLUGINPATH`). |

---

## 5. Build-Time Shader Compilation

Compiled `.spv` binaries are **not** tracked in Git (ignored via `*.spv` in `.gitignore`). Instead, [`src/render/CMakeLists.txt`](../src/render/CMakeLists.txt) automatically discovers all GLSL shader files under `src/shaders/` (`*.vert`, `*.frag`, `*.comp`, `*.geom`, `*.tesc`, `*.tese`, `*.rgen`, `*.rmiss`, `*.rchit`, `*.rahit`, `*.rint`) and compiles them into `${CMAKE_BINARY_DIR}/shaders/<relpath>.spv` targeting `--target-env=vulkan1.3`:

- **Primary compiler:** `glslc` with `-I src/shaders -MD -MF <out>.spv.d` (Ninja tracks `#include` dependencies such as `openpbr_bsdf.glsl` automatically).
- **Fallback compiler:** `glslangValidator -V --target-env vulkan1.3`.

At runtime, shaders are also compiled in-process via `shaderc::Compiler` (`src/render/shader_compiler.cpp` and `src/material/materialx_compiler.cpp`) for MaterialX ShaderGen and shader hot-reloading.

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

---

## 7. WSL2 & Windows / macOS Notes

### WSL2 (Rocky Linux 9 / 10 on Windows 11) — Secondary Support

- Install the same `dnf` packages listed in Section 2 (`gcc-toolset-15`, `cmake`, `ninja-build`, X11 dev libs).
- Ensure WSLg is active (`echo $DISPLAY` is set) and a Vulkan ICD driver is available (`vulkaninfo --summary`). Note that software/translation ICDs (e.g., Mesa Dozen/lavapipe) may lack `VK_KHR_ray_query` and `VK_KHR_acceleration_structure`; in that case the engine automatically runs its non-RT fallback path (also testable with `--no-rt`).
- If running behind a Windows host proxy, export `HTTP_PROXY` / `HTTPS_PROXY` explicitly or rely on the WSL2 port `10808` fallback.

### Native Windows & macOS — Not Yet Verified

- Native Windows (MSVC 2022+ / Ninja) and macOS (AppleClang / MoltenVK) are **not** currently CI-verified. Key differences (OpenUSD MSVC flags, Windows DLL `PATH` vs ELF `RPATH`, and MoltenVK ray-query limitations) are tracked in [`doc/TODO.md`](TODO.md).

---

## 8. Troubleshooting

| Symptom | Cause | Fix |
| --- | --- | --- |
| `CMake >= 3.27 required` or old CMake error | `~/.local/bin/cmake` shadows `/usr/bin/cmake` | Run `/usr/bin/cmake --preset gcc15-release` explicitly or export `CMAKE_BIN=/usr/bin/cmake`. |
| OpenUSD build fails with `tbb_stddef.h` / TBB 2020 API errors | Host has legacy `tbb-devel-2020.3` in `/usr/include/tbb/` | Run `./scripts/setup_usd.sh --clean`; the script patches `workTBB/tbb_version.h` to prefer local oneTBB `<tbb/version.h>`. |
| `find_package(pxr)` fails looking for `TBB` | Missing `ONETBB_ROOT` or `CMAKE_PREFIX_PATH` | `cmake/UsdConfig.cmake` prepends `OpenUSD/deps/onetbb/2023.2.0` automatically; verify `OpenUSD/deps/onetbb/2023.2.0/lib/cmake/TBB/TBBConfig.cmake` exists. |
| `shaderc_shared` not found | `$VULKAN_SDK` is not set | Set `export VULKAN_SDK=/path/to/vulkan/sdk/x86_64`, or configure with `-DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON`. |
| `VK_LAYER_KHRONOS_validation` not available | Validation layer package/SDK not installed | Install `vulkan-validation-layers` or source Vulkan SDK `setup-env.sh`, or run with `--no-validation`. |
| Running tests in a headless SSH / CI session | No active X11 display or hidden window desired | Use `--headless --frames N` for the app; ensure `$DISPLAY` (or `xvfb-run`) is available for GLFW surface creation in render tests. |
| OpenUSD `usdchecker` check on modified `.usda` | Verifying USD schema compliance | Run `./OpenUSD/install/26.11.1/bin/usdchecker --strict data/scenes/<file>.usda`. |
