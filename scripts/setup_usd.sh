#!/usr/bin/env bash
#==============================================================================
# USD Vulkan Engine - Native Dependency Stack Setup Script
#==============================================================================
#
# Builds and installs the versioned native C++17 dependency stack using
# GCC 15.2.1, /usr/bin/cmake (>= 3.27), and Ninja:
#
#   1. oneTBB   v2023.2.0 -> third_party/openusd/deps/onetbb/2023.2.0
#   2. MaterialX v1.39.6  -> third_party/openusd/deps/materialx/1.39.6
#   3. OpenUSD  v26.11.1  -> third_party/openusd/install/26.11.1 (with usdMtlx enabled)
#
# Usage:
#   ./scripts/setup_usd.sh [OPTIONS] [USD_VERSION]
#
# Options:
#   --no-proxy        Disable all proxy usage (direct connection)
#   --clean           Remove existing build and install directories before build
#   --jobs N          Parallel build jobs (default: nproc)
#   --help, -h        Show this help message
#
# Environment Overrides:
#   HTTP_PROXY / HTTPS_PROXY  Honored if set (including empty "" to bypass)
#   CMAKE_BIN                 CMake executable (default: /usr/bin/cmake)
#   CC / CXX                  C/C++ compilers (default: gcc-toolset-15)
#   NINJA_BIN                 Ninja executable (default: /usr/bin/ninja)
#   ONETBB_VERSION            Default: v2023.2.0
#   MATERIALX_VERSION         Default: v1.39.6
#   USD_VERSION               Default: v26.11.1
#
#==============================================================================

set -euo pipefail

#==============================================================================
# Paths & Default Versions
#==============================================================================

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
OPENUSD_DIR="$PROJECT_ROOT/third_party/openusd"

ONETBB_VERSION="${ONETBB_VERSION:-v2023.2.0}"
MATERIALX_VERSION="${MATERIALX_VERSION:-v1.39.6}"
USD_VERSION="${USD_VERSION:-v26.11.1}"

NO_PROXY_FLAG=0
CLEAN_BUILD=0
NPROC="$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)"

# Toolchain defaults (explicitly avoid stale ~/.local/bin/cmake 3.27.6)
CMAKE_BIN="${CMAKE_BIN:-/usr/bin/cmake}"
NINJA_BIN="${NINJA_BIN:-/usr/bin/ninja}"
CC="${CC:-/opt/rh/gcc-toolset-15/root/usr/bin/gcc}"
CXX="${CXX:-/opt/rh/gcc-toolset-15/root/usr/bin/g++}"

# Download settings
DOWNLOAD_TIMEOUT=600
MAX_RETRIES=3
RETRY_DELAY=5

# Colors
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
NC='\033[0m'

log_info()    { echo -e "${BLUE}[INFO]${NC} $*"; }
log_success() { echo -e "${GREEN}[SUCCESS]${NC} $*"; }
log_warning() { echo -e "${YELLOW}[WARNING]${NC} $*"; }
log_error()   { echo -e "${RED}[ERROR]${NC} $*" >&2; }

usage() {
    sed -n '2,32p' "$0" | sed 's/^# \{0,1\}//'
}

#==============================================================================
# Parse Arguments
#==============================================================================

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-proxy)
            NO_PROXY_FLAG=1
            shift
            ;;
        --clean)
            CLEAN_BUILD=1
            shift
            ;;
        --jobs|-j)
            if [[ $# -lt 2 ]]; then
                log_error "--jobs requires a numeric argument"
                exit 1
            fi
            NPROC="$2"
            shift 2
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        -*)
            log_error "Unknown option: $1"
            usage
            exit 1
            ;;
        *)
            USD_VERSION="$1"
            shift
            ;;
    esac
done

ONETBB_VER_DIR="${ONETBB_VERSION#v}"
MATERIALX_VER_DIR="${MATERIALX_VERSION#v}"
USD_VER_DIR="${USD_VERSION#v}"

# Directories
DEPS_SRC_DIR="$OPENUSD_DIR/deps/src"
DEPS_BUILD_DIR="$OPENUSD_DIR/deps/build"

ONETBB_ARCHIVE="$DEPS_SRC_DIR/oneTBB-${ONETBB_VERSION}.tar.gz"
ONETBB_SRC_DIR="$DEPS_SRC_DIR/onetbb-${ONETBB_VER_DIR}"
ONETBB_BUILD_DIR="$DEPS_BUILD_DIR/onetbb-${ONETBB_VER_DIR}"
ONETBB_INSTALL_DIR="$OPENUSD_DIR/deps/onetbb/${ONETBB_VER_DIR}"

MTLX_ARCHIVE="$DEPS_SRC_DIR/MaterialX-${MATERIALX_VERSION}.tar.gz"
MTLX_SRC_DIR="$DEPS_SRC_DIR/materialx-${MATERIALX_VER_DIR}"
MTLX_BUILD_DIR="$DEPS_BUILD_DIR/materialx-${MATERIALX_VER_DIR}"
MTLX_INSTALL_DIR="$OPENUSD_DIR/deps/materialx/${MATERIALX_VER_DIR}"

USD_ARCHIVE="$OPENUSD_DIR/src/OpenUSD-${USD_VERSION}.tar.gz"
USD_SRC_DIR="$OPENUSD_DIR/src/${USD_VER_DIR}"
USD_BUILD_DIR="$OPENUSD_DIR/build/${USD_VER_DIR}"
USD_INSTALL_DIR="$OPENUSD_DIR/install/${USD_VER_DIR}"

#==============================================================================
# Proxy Configuration (Respects explicit empty HTTP_PROXY="" and --no-proxy)
#==============================================================================

ACTIVE_PROXY=""
PROXY_MODE="direct"
CURL_PROXY_ARGS=()

configure_proxy() {
    if [[ "$NO_PROXY_FLAG" -eq 1 ]]; then
        unset HTTP_PROXY HTTPS_PROXY http_proxy https_proxy ALL_PROXY all_proxy
        ACTIVE_PROXY=""
        PROXY_MODE="disabled (--no-proxy)"
        CURL_PROXY_ARGS=(--noproxy '*')
        return 0
    fi

    # Check whether proxy variables were explicitly set in the caller environment
    # (including explicitly set to empty string "").
    if [[ -n "${HTTPS_PROXY+x}" || -n "${HTTP_PROXY+x}" || -n "${https_proxy+x}" || -n "${http_proxy+x}" ]]; then
        ACTIVE_PROXY="${HTTPS_PROXY:-${HTTP_PROXY:-${https_proxy:-${http_proxy:-}}}}"
        if [[ -n "$ACTIVE_PROXY" ]]; then
            PROXY_MODE="inherited ($ACTIVE_PROXY)"
            CURL_PROXY_ARGS=(--proxy "$ACTIVE_PROXY")
        else
            unset HTTP_PROXY HTTPS_PROXY http_proxy https_proxy ALL_PROXY all_proxy
            PROXY_MODE="explicitly empty (direct)"
            CURL_PROXY_ARGS=(--noproxy '*')
        fi
        return 0
    fi

    # Neither HTTP_PROXY nor HTTPS_PROXY is set in the environment.
    # Never force a proxy when a direct connection works!
    if curl --noproxy '*' --silent --head --max-time 5 https://github.com >/dev/null 2>&1; then
        ACTIVE_PROXY=""
        PROXY_MODE="direct (verified)"
        CURL_PROXY_ARGS=()
        return 0
    fi

    # Only fall back to local proxy probing if direct failed and port is listening.
    local probe_port="8118"
    if grep -qi "microsoft" /proc/version 2>/dev/null; then
        probe_port="10808"
    fi
    local candidate="http://127.0.0.1:${probe_port}"
    if curl --proxy "$candidate" --silent --head --max-time 5 https://github.com >/dev/null 2>&1; then
        export HTTP_PROXY="$candidate"
        export HTTPS_PROXY="$candidate"
        ACTIVE_PROXY="$candidate"
        PROXY_MODE="auto-fallback ($candidate)"
        CURL_PROXY_ARGS=(--proxy "$ACTIVE_PROXY")
    else
        ACTIVE_PROXY=""
        PROXY_MODE="direct (no proxy detected)"
        CURL_PROXY_ARGS=()
    fi
}

#==============================================================================
# Toolchain Verification
#==============================================================================

verify_toolchain() {
    if [[ ! -x "$CMAKE_BIN" ]]; then
        CMAKE_BIN="$(command -v cmake || true)"
    fi
    if [[ -z "$CMAKE_BIN" || ! -x "$CMAKE_BIN" ]]; then
        log_error "CMake not found. Expected /usr/bin/cmake (>= 3.27)."
        exit 1
    fi

    local cmake_ver
    cmake_ver="$("$CMAKE_BIN" --version | head -n 1 | awk '{print $3}')"
    local cmake_major cmake_minor
    cmake_major="$(echo "$cmake_ver" | cut -d. -f1)"
    cmake_minor="$(echo "$cmake_ver" | cut -d. -f2)"
    if [[ "$cmake_major" -lt 3 || ( "$cmake_major" -eq 3 && "$cmake_minor" -lt 27 ) ]]; then
        log_error "CMake >= 3.27 required for OpenUSD ${USD_VERSION}, got ${cmake_ver} (${CMAKE_BIN})."
        exit 1
    fi

    if [[ ! -x "$CC" ]]; then
        local fallback_cc
        fallback_cc="$(command -v gcc || command -v cc || true)"
        if [[ -n "$fallback_cc" ]]; then
            log_warning "Default C compiler not found at ${CC}; falling back to ${fallback_cc}."
            CC="$fallback_cc"
        fi
    fi
    if [[ ! -x "$CXX" ]]; then
        local fallback_cxx
        fallback_cxx="$(command -v g++ || command -v c++ || true)"
        if [[ -n "$fallback_cxx" ]]; then
            log_warning "Default C++ compiler not found at ${CXX}; falling back to ${fallback_cxx}."
            CXX="$fallback_cxx"
        fi
    fi
    if [[ -z "$CC" || ! -x "$CC" || -z "$CXX" || ! -x "$CXX" ]]; then
        log_error "C/C++ compiler not found (CC=${CC}, CXX=${CXX})."
        log_error "Install gcc-toolset-15 (or GCC/Clang in PATH) or override CC/CXX environment variables."
        exit 1
    fi

    if [[ ! -x "$NINJA_BIN" ]]; then
        NINJA_BIN="$(command -v ninja || command -v ninja-build || true)"
    fi
    if [[ -z "$NINJA_BIN" || ! -x "$NINJA_BIN" ]]; then
        log_error "Ninja build tool not found (expected /usr/bin/ninja)."
        exit 1
    fi

    log_info "Toolchain verified:"
    log_info "  CMake: ${CMAKE_BIN} (${cmake_ver})"
    log_info "  C:     ${CC} ($("$CC" --version | head -n 1))"
    log_info "  C++:   ${CXX} ($("$CXX" --version | head -n 1))"
    log_info "  Ninja: ${NINJA_BIN} ($("$NINJA_BIN" --version))"
    log_info "  Jobs:  ${NPROC}"
}

#==============================================================================
# Download & Extract Helpers
#==============================================================================

download_file() {
    local url="$1"
    local output="$2"
    local description="$3"

    mkdir -p "$(dirname "$output")"
    local tmp_output="${output}.part"

    log_info "Downloading ${description}..."
    local attempt=1
    while [[ $attempt -le $MAX_RETRIES ]]; do
        if curl ${CURL_PROXY_ARGS[@]+"${CURL_PROXY_ARGS[@]}"} \
                --fail \
                --location \
                --retry 2 \
                --retry-delay "$RETRY_DELAY" \
                --max-time "$DOWNLOAD_TIMEOUT" \
                --show-error \
                -o "$tmp_output" \
                "$url"; then
            mv -f "$tmp_output" "$output"
            local size
            size="$(du -h "$output" | cut -f1)"
            log_success "Downloaded ${description} (${size})"
            return 0
        fi
        rm -f "$tmp_output"
        log_warning "Download attempt ${attempt}/${MAX_RETRIES} failed for ${description}"
        if [[ $attempt -lt $MAX_RETRIES ]]; then
            sleep "$RETRY_DELAY"
        fi
        attempt=$((attempt + 1))
    done

    log_error "Failed to download ${description} from ${url}"
    return 1
}

ensure_source_extracted() {
    local url="$1"
    local archive="$2"
    local src_dir="$3"
    local description="$4"

    if [[ -f "$src_dir/CMakeLists.txt" ]]; then
        log_info "${description} source already extracted at ${src_dir}"
        return 0
    fi

    if [[ ! -f "$archive" ]]; then
        download_file "$url" "$archive" "$description"
    else
        log_info "Using cached archive ${archive}"
    fi

    log_info "Extracting ${description} to ${src_dir}..."
    rm -rf "$src_dir"
    mkdir -p "$src_dir"
    tar -xzf "$archive" -C "$src_dir" --strip-components=1
    log_success "Extracted ${description}"
}

#==============================================================================
# Step 1: Build oneTBB v2023.2.0
#==============================================================================

build_onetbb() {
    log_info "=========================================="
    log_info "Step 1/3: oneTBB ${ONETBB_VERSION}"
    log_info "=========================================="

    if [[ "$CLEAN_BUILD" -eq 1 ]]; then
        rm -rf "$ONETBB_BUILD_DIR" "$ONETBB_INSTALL_DIR"
    fi

    if [[ -f "$ONETBB_INSTALL_DIR/lib/cmake/TBB/TBBConfig.cmake" && -f "$ONETBB_INSTALL_DIR/include/tbb/version.h" ]]; then
        log_success "oneTBB ${ONETBB_VERSION} already installed at ${ONETBB_INSTALL_DIR} (use --clean to rebuild)"
        return 0
    fi

    ensure_source_extracted \
        "https://github.com/uxlfoundation/oneTBB/archive/refs/tags/${ONETBB_VERSION}.tar.gz" \
        "$ONETBB_ARCHIVE" \
        "$ONETBB_SRC_DIR" \
        "oneTBB ${ONETBB_VERSION}"

    local rpath_origin='$ORIGIN'
    if [[ "$(uname -s)" == "Darwin" ]]; then
        rpath_origin='@loader_path'
    fi

    rm -rf "$ONETBB_BUILD_DIR"
    "$CMAKE_BIN" -G Ninja \
        -S "$ONETBB_SRC_DIR" \
        -B "$ONETBB_BUILD_DIR" \
        -DCMAKE_MAKE_PROGRAM="$NINJA_BIN" \
        -DCMAKE_C_COMPILER="$CC" \
        -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_C_FLAGS="-std=gnu17" \
        -DCMAKE_CXX_STANDARD=17 \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$ONETBB_INSTALL_DIR" \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_INSTALL_RPATH="$rpath_origin" \
        -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=OFF \
        -DTBB_TEST=OFF \
        -DTBB_STRICT=OFF \
        -DTBB_ENABLE_IPO=OFF \
        -DTCM_BUILD=OFF

    "$CMAKE_BIN" --build "$ONETBB_BUILD_DIR" -j "$NPROC"
    "$CMAKE_BIN" --install "$ONETBB_BUILD_DIR"

    if [[ ! -f "$ONETBB_INSTALL_DIR/lib/cmake/TBB/TBBConfig.cmake" ]]; then
        log_error "oneTBB verification failed: missing $ONETBB_INSTALL_DIR/lib/cmake/TBB/TBBConfig.cmake"
        exit 1
    fi
    log_success "Installed oneTBB ${ONETBB_VERSION} -> ${ONETBB_INSTALL_DIR}"
}

#==============================================================================
# Step 2: Build MaterialX v1.39.6
#==============================================================================

build_materialx() {
    log_info "=========================================="
    log_info "Step 2/3: MaterialX ${MATERIALX_VERSION}"
    log_info "=========================================="

    if [[ "$CLEAN_BUILD" -eq 1 ]]; then
        rm -rf "$MTLX_BUILD_DIR" "$MTLX_INSTALL_DIR"
    fi

    if [[ -f "$MTLX_INSTALL_DIR/lib/cmake/MaterialX/MaterialXConfig.cmake" \
       && -f "$MTLX_INSTALL_DIR/lib/libMaterialXGenGlsl.so" \
       && -f "$MTLX_INSTALL_DIR/libraries/bxdf/open_pbr_surface.mtlx" ]]; then
        log_success "MaterialX ${MATERIALX_VERSION} already installed at ${MTLX_INSTALL_DIR} (use --clean to rebuild)"
        return 0
    fi

    ensure_source_extracted \
        "https://github.com/AcademySoftwareFoundation/MaterialX/archive/refs/tags/${MATERIALX_VERSION}.tar.gz" \
        "$MTLX_ARCHIVE" \
        "$MTLX_SRC_DIR" \
        "MaterialX ${MATERIALX_VERSION}"

    # Ensure MaterialX shared libraries emit strictly $ORIGIN/@loader_path RUNPATHs
    # without appending an absolute ${CMAKE_INSTALL_PREFIX}/lib tail.
    local mtlx_cmake="$MTLX_SRC_DIR/CMakeLists.txt"
    if [[ -f "$mtlx_cmake" ]] && grep -q 'set(MATERIALX_SAME_DIR_RPATH "${RPATH_RELATIVE_SYMBOL};${CMAKE_INSTALL_PREFIX}/${MATERIALX_INSTALL_LIB_PATH}")' "$mtlx_cmake"; then
        log_info "Patching MaterialX CMakeLists.txt for relocatable \$ORIGIN RPATH"
        python3 - "$mtlx_cmake" <<'PY'
import sys
p = sys.argv[1]
txt = open(p, "r", encoding="utf-8").read()
old = 'set(MATERIALX_SAME_DIR_RPATH "${RPATH_RELATIVE_SYMBOL};${CMAKE_INSTALL_PREFIX}/${MATERIALX_INSTALL_LIB_PATH}")'
new = 'set(MATERIALX_SAME_DIR_RPATH "${RPATH_RELATIVE_SYMBOL}")'
assert old in txt, f"Unexpected MaterialX RPATH definition in {p}"
open(p, "w", encoding="utf-8").write(txt.replace(old, new, 1))
PY
    fi

    local rpath_origin='$ORIGIN'
    if [[ "$(uname -s)" == "Darwin" ]]; then
        rpath_origin='@loader_path'
    fi

    rm -rf "$MTLX_BUILD_DIR"
    "$CMAKE_BIN" -G Ninja \
        -S "$MTLX_SRC_DIR" \
        -B "$MTLX_BUILD_DIR" \
        -DCMAKE_MAKE_PROGRAM="$NINJA_BIN" \
        -DCMAKE_C_COMPILER="$CC" \
        -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_C_FLAGS="-std=gnu17" \
        -DCMAKE_CXX_STANDARD=17 \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$MTLX_INSTALL_DIR" \
        -DCMAKE_INSTALL_LIBDIR=lib \
        -DCMAKE_INSTALL_RPATH="$rpath_origin" \
        -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=OFF \
        -DMATERIALX_BUILD_SHARED_LIBS=ON \
        -DMATERIALX_BUILD_GEN_GLSL=ON \
        -DMATERIALX_BUILD_GEN_MSL=OFF \
        -DMATERIALX_BUILD_GEN_OSL=OFF \
        -DMATERIALX_BUILD_GEN_MDL=OFF \
        -DMATERIALX_BUILD_RENDER=OFF \
        -DMATERIALX_BUILD_VIEWER=OFF \
        -DMATERIALX_BUILD_PYTHON=OFF \
        -DMATERIALX_BUILD_TESTS=OFF

    "$CMAKE_BIN" --build "$MTLX_BUILD_DIR" -j "$NPROC"
    "$CMAKE_BIN" --install "$MTLX_BUILD_DIR"

    if [[ ! -f "$MTLX_INSTALL_DIR/lib/cmake/MaterialX/MaterialXConfig.cmake" \
       || ! -f "$MTLX_INSTALL_DIR/libraries/bxdf/open_pbr_surface.mtlx" ]]; then
        log_error "MaterialX verification failed in ${MTLX_INSTALL_DIR}"
        exit 1
    fi
    log_success "Installed MaterialX ${MATERIALX_VERSION} -> ${MTLX_INSTALL_DIR}"
}

#==============================================================================
# Step 3: Build OpenUSD v26.11.1 (with MaterialX + oneTBB)
#==============================================================================

build_openusd() {
    log_info "=========================================="
    log_info "Step 3/3: OpenUSD ${USD_VERSION}"
    log_info "=========================================="

    if [[ "$CLEAN_BUILD" -eq 1 ]]; then
        rm -rf "$USD_BUILD_DIR" "$USD_INSTALL_DIR"
    fi

    if [[ -f "$USD_INSTALL_DIR/lib/libusd_usd.so" \
       && -f "$USD_INSTALL_DIR/lib/libusd_usdMtlx.so" \
       && -x "$USD_INSTALL_DIR/bin/usdchecker" \
       && -f "$USD_INSTALL_DIR/pxrConfig.cmake" ]]; then
        log_success "OpenUSD ${USD_VERSION} already installed at ${USD_INSTALL_DIR} (use --clean to rebuild)"
        return 0
    fi

    ensure_source_extracted \
        "https://github.com/PixarAnimationStudios/OpenUSD/archive/refs/tags/${USD_VERSION}.tar.gz" \
        "$USD_ARCHIVE" \
        "$USD_SRC_DIR" \
        "OpenUSD ${USD_VERSION}"

    # Fix upstream OpenUSD header-detection order on Linux hosts that have legacy
    # system tbb-devel (/usr/include/tbb/tbb_stddef.h) installed alongside local oneTBB:
    # check oneTBB's <tbb/version.h> BEFORE legacy <tbb/tbb_stddef.h>.
    local tbb_ver_hdr="$USD_SRC_DIR/pxr/base/work/workTBB/tbb_version.h"
    if [[ -f "$tbb_ver_hdr" ]] && grep -q '^#if __has_include(<tbb/tbb_stddef.h>)' "$tbb_ver_hdr"; then
        log_info "Patching workTBB/tbb_version.h to prefer oneTBB <tbb/version.h> over system legacy <tbb/tbb_stddef.h>"
        python3 - "$tbb_ver_hdr" <<'PY'
import sys
p = sys.argv[1]
txt = open(p, "r", encoding="utf-8").read()
old = """#if __has_include(<tbb/tbb_stddef.h>)
#include <tbb/tbb_stddef.h>
#elif __has_include(<tbb/version.h>)
#include <tbb/version.h>
#endif"""
new = """#if __has_include(<tbb/version.h>)
#include <tbb/version.h>
#elif __has_include(<tbb/tbb_stddef.h>)
#include <tbb/tbb_stddef.h>
#endif"""
assert old in txt, f"Unexpected tbb_version.h content in {p}"
open(p, "w", encoding="utf-8").write(txt.replace(old, new, 1))
PY
    fi

    # Make OpenUSD's _pxr_install_rpath honor CMAKE_INSTALL_RPATH and
    # CMAKE_INSTALL_RPATH_USE_LINK_PATH so all installed ELFs (bin/*, lib/*,
    # plugin/usd/*) carry pure $ORIGIN-relative RUNPATHs with zero absolute paths.
    local pxr_private_cmake="$USD_SRC_DIR/cmake/macros/Private.cmake"
    if [[ -f "$pxr_private_cmake" ]] && grep -q 'INSTALL_RPATH_USE_LINK_PATH TRUE' "$pxr_private_cmake"; then
        log_info "Patching OpenUSD cmake/macros/Private.cmake for relocatable \$ORIGIN RPATHs"
        python3 - "$pxr_private_cmake" <<'PY'
import sys
p = sys.argv[1]
txt = open(p, "r", encoding="utf-8").read()
old = """    # Get and remove the origin.
    list(GET ${rpathRef} 0 origin)
    set(rpath ${${rpathRef}})
    list(REMOVE_AT rpath 0)

    # Canonicalize and uniquify paths.
    set(final "")
    foreach(path ${rpath})
        # Replace $ORIGIN with @loader_path
        if(APPLE)
            if("${path}/" MATCHES "^[$]ORIGIN/")
                # Replace with origin path.
                string(REPLACE "$ORIGIN/" "@loader_path/" path "${path}/")
            endif()
        endif()

        # Strip trailing slashes.
        string(REGEX REPLACE "/+$" "" path "${path}")

        # Ignore paths we already have.
        if (NOT ";${final};" MATCHES ";${path};")
            list(APPEND final "${path}")
        endif()
    endforeach()

    set_target_properties(${NAME}
        PROPERTIES
            INSTALL_RPATH_USE_LINK_PATH TRUE
            INSTALL_RPATH "${final}"
    )"""
new = """    # Get and remove the origin.
    list(GET ${rpathRef} 0 origin)
    set(rpath ${${rpathRef}})
    list(REMOVE_AT rpath 0)

    # Append any user-specified CMAKE_INSTALL_RPATH entries (e.g. $ORIGIN relative deps).
    if (CMAKE_INSTALL_RPATH)
        foreach(_extra_rpath ${CMAKE_INSTALL_RPATH})
            list(APPEND rpath "${_extra_rpath}")
        endforeach()
    endif()

    # Canonicalize and uniquify paths.
    set(final "")
    foreach(path ${rpath})
        # Replace $ORIGIN with @loader_path
        if(APPLE)
            if("${path}/" MATCHES "^[$]ORIGIN/")
                # Replace with origin path.
                string(REPLACE "$ORIGIN/" "@loader_path/" path "${path}/")
            endif()
        endif()

        # Strip trailing slashes.
        string(REGEX REPLACE "/+$" "" path "${path}")

        # Ignore paths we already have (exact string match, safe with $ORIGIN and ..).
        list(FIND final "${path}" _rpath_existing_idx)
        if (_rpath_existing_idx EQUAL -1)
            list(APPEND final "${path}")
        endif()
    endforeach()

    set(_pxr_use_link_path TRUE)
    if (DEFINED CMAKE_INSTALL_RPATH_USE_LINK_PATH)
        set(_pxr_use_link_path "${CMAKE_INSTALL_RPATH_USE_LINK_PATH}")
    endif()

    set_target_properties(${NAME}
        PROPERTIES
            INSTALL_RPATH_USE_LINK_PATH "${_pxr_use_link_path}"
            INSTALL_RPATH "${final}"
    )"""
assert old in txt, f"Unexpected _pxr_install_rpath block in {p}"
open(p, "w", encoding="utf-8").write(txt.replace(old, new, 1))
PY
    fi

    # Relative $ORIGIN RPATH covering install/<ver>/{bin,lib} (3 levels up to third_party/openusd)
    # and install/<ver>/{plugin/usd,tests/lib} (4 levels up to third_party/openusd).
    local usd_install_rpath
    usd_install_rpath="\$ORIGIN;\$ORIGIN/../lib;\$ORIGIN/../../../deps/onetbb/${ONETBB_VER_DIR}/lib;\$ORIGIN/../../../deps/materialx/${MATERIALX_VER_DIR}/lib;\$ORIGIN/../../../../deps/onetbb/${ONETBB_VER_DIR}/lib;\$ORIGIN/../../../../deps/materialx/${MATERIALX_VER_DIR}/lib"

    rm -rf "$USD_BUILD_DIR"
    "$CMAKE_BIN" -G Ninja \
        -S "$USD_SRC_DIR" \
        -B "$USD_BUILD_DIR" \
        -DCMAKE_MAKE_PROGRAM="$NINJA_BIN" \
        -DCMAKE_C_COMPILER="$CC" \
        -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_C_FLAGS="-std=gnu17" \
        -DCMAKE_CXX_STANDARD=17 \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$USD_INSTALL_DIR" \
        -DCMAKE_INSTALL_RPATH="$usd_install_rpath" \
        -DCMAKE_INSTALL_RPATH_USE_LINK_PATH=OFF \
        -DCMAKE_PREFIX_PATH="${ONETBB_INSTALL_DIR};${MTLX_INSTALL_DIR}" \
        -DTBB_ROOT="$ONETBB_INSTALL_DIR" \
        -DTBB_DIR="$ONETBB_INSTALL_DIR/lib/cmake/TBB" \
        -DPXR_ENABLE_PYTHON_SUPPORT=OFF \
        -DPXR_BUILD_IMAGING=OFF \
        -DPXR_BUILD_USDVIEW=OFF \
        -DPXR_BUILD_TESTS=OFF \
        -DPXR_BUILD_EXAMPLES=OFF \
        -DPXR_BUILD_TUTORIALS=OFF \
        -DPXR_ENABLE_MATERIALX_SUPPORT=ON \
        -DMaterialX_DIR="$MTLX_INSTALL_DIR/lib/cmake/MaterialX" \
        -DMATERIALX_STDLIB_DIR="$MTLX_INSTALL_DIR/libraries"

    "$CMAKE_BIN" --build "$USD_BUILD_DIR" -j "$NPROC"
    "$CMAKE_BIN" --install "$USD_BUILD_DIR"
}

#==============================================================================
# Verification & Symlinks
#==============================================================================

verify_and_link() {
    log_info "=========================================="
    log_info "Verifying Installation & Updating Symlinks"
    log_info "=========================================="

    local required_files=(
        "$ONETBB_INSTALL_DIR/lib/cmake/TBB/TBBConfig.cmake"
        "$ONETBB_INSTALL_DIR/include/tbb/version.h"
        "$MTLX_INSTALL_DIR/lib/cmake/MaterialX/MaterialXConfig.cmake"
        "$MTLX_INSTALL_DIR/lib/libMaterialXGenGlsl.so"
        "$MTLX_INSTALL_DIR/libraries/bxdf/open_pbr_surface.mtlx"
        "$USD_INSTALL_DIR/pxrConfig.cmake"
        "$USD_INSTALL_DIR/lib/libusd_usd.so"
        "$USD_INSTALL_DIR/lib/libusd_usdMtlx.so"
        "$USD_INSTALL_DIR/bin/usdchecker"
    )

    local missing=0
    for f in "${required_files[@]}"; do
        if [[ -e "$f" ]]; then
            log_success "Verified: $f"
        else
            log_error "Missing required artifact: $f"
            missing=1
        fi
    done

    if [[ "$missing" -ne 0 ]]; then
        exit 1
    fi

    # Update convenience symlinks atomically with relative targets (100% relocatable)
    mkdir -p "$OPENUSD_DIR/install"
    ln -sfn "${USD_VER_DIR}/lib"     "$OPENUSD_DIR/install/lib"
    ln -sfn "${USD_VER_DIR}/include" "$OPENUSD_DIR/install/include"
    ln -sfn "${USD_VER_DIR}/bin"     "$OPENUSD_DIR/install/bin"
    ln -sfn "../deps"                "$OPENUSD_DIR/install/deps"
    log_success "Updated relative symlinks in $OPENUSD_DIR/install/{lib,include,bin,deps}"

    # Remove temporary build directories so third_party/openusd retains zero stale build artifacts
    rm -rf "$DEPS_BUILD_DIR" "$OPENUSD_DIR/build"
    log_info "Cleaned temporary build directories ($DEPS_BUILD_DIR, $OPENUSD_DIR/build)"
}

#==============================================================================
# Main
#==============================================================================

main() {
    echo "=========================================="
    echo "USD Vulkan Engine - Native Stack Setup"
    echo "=========================================="
    configure_proxy
    log_info "Proxy mode:   ${PROXY_MODE}"
    log_info "Project root: ${PROJECT_ROOT}"
    log_info "Stack pins:   oneTBB ${ONETBB_VERSION} | MaterialX ${MATERIALX_VERSION} | OpenUSD ${USD_VERSION}"
    verify_toolchain
    echo ""

    mkdir -p "$DEPS_SRC_DIR" "$DEPS_BUILD_DIR" "$OPENUSD_DIR/src" "$OPENUSD_DIR/build" "$OPENUSD_DIR/install"

    build_onetbb
    echo ""
    build_materialx
    echo ""
    build_openusd
    echo ""
    verify_and_link
    echo ""

    log_success "OpenUSD ${USD_VERSION} + MaterialX ${MATERIALX_VERSION} + oneTBB ${ONETBB_VERSION} setup complete!"
    log_info "Next step: /usr/bin/cmake --preset gcc15-release && /usr/bin/cmake --build --preset gcc15-release"
}

main "$@"
