#!/usr/bin/env bash
#==============================================================================
# USD Vulkan Engine - CPM Dependencies Pre-Fetch Script
#==============================================================================
#
# Updates cmake/CPM.cmake to v0.43.2 and populates CPM's native source cache
# (.cpm-cache/) directly from the pinned versions declared in CMakeLists.txt
# (single source of truth; no duplicate .cpm-cache/<pkg>/<pkg> git clones).
#
# Usage:
#   ./scripts/download_dependencies.sh [OPTIONS]
#
# Options:
#   --no-proxy             Disable all proxy usage (direct connection)
#   --clean-cache          Remove existing .cpm-cache/ before populating
#   --with-shaderc-source  Also pre-fetch shaderc/glslang/SPIRV CPM fallback repos
#   --help, -h             Show this help message
#
# Environment Overrides:
#   HTTP_PROXY / HTTPS_PROXY  Honored if set (including empty "" to bypass)
#   CMAKE_BIN                 CMake executable (default: /usr/bin/cmake)
#   CC / CXX                  C/C++ compilers (default: gcc-toolset-15)
#   NINJA_BIN                 Ninja executable (default: /usr/bin/ninja)
#
#==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(dirname "$SCRIPT_DIR")"
CPM_CACHE_DIR="$PROJECT_ROOT/.cpm-cache"
CPM_VERSION="v0.43.2"
CPM_FILE="$PROJECT_ROOT/cmake/CPM.cmake"

CMAKE_BIN="${CMAKE_BIN:-/usr/bin/cmake}"
NINJA_BIN="${NINJA_BIN:-/usr/bin/ninja}"
CC="${CC:-/opt/rh/gcc-toolset-15/root/usr/bin/gcc}"
CXX="${CXX:-/opt/rh/gcc-toolset-15/root/usr/bin/g++}"

NO_PROXY_FLAG=0
CLEAN_CACHE=0
WITH_SHADERC_SOURCE=0

DOWNLOAD_TIMEOUT=300
MAX_RETRIES=3
RETRY_DELAY=5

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
    sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-proxy)
            NO_PROXY_FLAG=1
            shift
            ;;
        --clean-cache)
            CLEAN_CACHE=1
            shift
            ;;
        --with-shaderc-source)
            WITH_SHADERC_SOURCE=1
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            log_error "Unknown option: $1"
            usage
            exit 1
            ;;
    esac
done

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

    if curl --noproxy '*' --silent --head --max-time 5 https://github.com >/dev/null 2>&1; then
        ACTIVE_PROXY=""
        PROXY_MODE="direct (verified)"
        CURL_PROXY_ARGS=()
        return 0
    fi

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

download_cpm() {
    mkdir -p "$PROJECT_ROOT/cmake"
    local expected_ver="${CPM_VERSION#v}"
    if [[ -f "$CPM_FILE" ]] && grep -q "CURRENT_CPM_VERSION ${expected_ver}" "$CPM_FILE"; then
        log_success "cmake/CPM.cmake is already at ${CPM_VERSION}"
        return 0
    fi

    log_info "Downloading CPM.cmake ${CPM_VERSION}..."
    local tmp_file="${CPM_FILE}.part"
    local attempt=1
    while [[ $attempt -le $MAX_RETRIES ]]; do
        if curl ${CURL_PROXY_ARGS[@]+"${CURL_PROXY_ARGS[@]}"} \
                --fail \
                --location \
                --retry 2 \
                --retry-delay "$RETRY_DELAY" \
                --max-time "$DOWNLOAD_TIMEOUT" \
                --show-error \
                -o "$tmp_file" \
                "https://github.com/cpm-cmake/CPM.cmake/releases/download/${CPM_VERSION}/CPM.cmake"; then
            mv -f "$tmp_file" "$CPM_FILE"
            log_success "Updated cmake/CPM.cmake -> ${CPM_VERSION}"
            return 0
        fi
        rm -f "$tmp_file"
        log_warning "Attempt ${attempt}/${MAX_RETRIES} failed for CPM.cmake"
        if [[ $attempt -lt $MAX_RETRIES ]]; then
            sleep "$RETRY_DELAY"
        fi
        attempt=$((attempt + 1))
    done

    log_error "Failed to download CPM.cmake ${CPM_VERSION}"
    return 1
}

PREFETCH_DIR=""
cleanup_prefetch() {
    if [[ -n "${PREFETCH_DIR:-}" && -d "$PREFETCH_DIR" ]]; then
        rm -rf "$PREFETCH_DIR"
    fi
}
trap cleanup_prefetch EXIT

main() {
    echo "=========================================="
    echo "USD Vulkan Engine - CPM Dependencies Sync"
    echo "=========================================="
    configure_proxy
    log_info "Proxy mode:   ${PROXY_MODE}"
    log_info "Project root: ${PROJECT_ROOT}"
    log_info "CPM cache:    ${CPM_CACHE_DIR}"

    if [[ ! -x "$CMAKE_BIN" ]]; then
        CMAKE_BIN="$(command -v cmake || true)"
    fi
    if [[ -z "$CMAKE_BIN" || ! -x "$CMAKE_BIN" ]]; then
        log_error "CMake not found (expected /usr/bin/cmake >= 3.27 or cmake in PATH)."
        exit 1
    fi

    if [[ ! -x "$NINJA_BIN" ]]; then
        NINJA_BIN="$(command -v ninja || command -v ninja-build || true)"
    fi
    if [[ -z "$NINJA_BIN" || ! -x "$NINJA_BIN" ]]; then
        log_error "Ninja not found (expected /usr/bin/ninja or ninja/ninja-build in PATH)."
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
        log_error "C/C++ compiler not found (CC=${CC}, CXX=${CXX}). Install gcc-toolset-15 or set CC/CXX."
        exit 1
    fi

    download_cpm

    if [[ "$CLEAN_CACHE" -eq 1 ]]; then
        log_info "Cleaning existing CPM cache at ${CPM_CACHE_DIR}..."
        rm -rf "$CPM_CACHE_DIR"
    fi
    mkdir -p "$CPM_CACHE_DIR"

    PREFETCH_DIR="$(mktemp -d)"

    local shaderc_flag="OFF"
    if [[ "$WITH_SHADERC_SOURCE" -eq 1 ]]; then
        shaderc_flag="ON"
    fi

    log_info "Populating native CPM cache via CMake (${CMAKE_BIN})..."
    "$CMAKE_BIN" -G Ninja \
        -S "$PROJECT_ROOT" \
        -B "$PREFETCH_DIR" \
        -DCMAKE_MAKE_PROGRAM="$NINJA_BIN" \
        -DCMAKE_C_COMPILER="$CC" \
        -DCMAKE_CXX_COMPILER="$CXX" \
        -DCPM_SOURCE_CACHE="$CPM_CACHE_DIR" \
        -DUSD_VK_PREFETCH_DEPS_ONLY=ON \
        -DUSD_VK_BUILD_SHADERC_FROM_SOURCE="$shaderc_flag"

    echo ""
    log_success "CPM cache populated cleanly in ${CPM_CACHE_DIR}!"
    ls -1 "$CPM_CACHE_DIR" | sed 's/^/  /'
    echo ""
    log_info "Next steps:"
    log_info "  1. ./scripts/setup_usd.sh"
    log_info "  2. /usr/bin/cmake --preset gcc15-release"
    log_info "  3. /usr/bin/cmake --build --preset gcc15-release"
}

main "$@"
