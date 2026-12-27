#!/usr/bin/env bash
#==============================================================================
# USD Vulkan Engine - Native OpenUSD Stack Compatibility Shim
#==============================================================================
#
# Thin compatibility wrapper forwarding to the cross-platform Python
# bootstrapper (`scripts/bootstrap.py native-stack`), which builds and installs
# oneTBB v2023.2.0 -> MaterialX v1.39.6 -> OpenUSD v26.11.1 into
# `third_party/openusd/` with relocatable `$ORIGIN` RPATHs and relative
# `pxrConfig.cmake` paths.
#
# Usage:
#   ./scripts/setup_usd.sh [OPTIONS]
#
# Options:
#   --no-proxy                      Disable proxy usage (direct connection)
#   --clean                         Force clean rebuild of native stack (--force all)
#   --jobs N, --jobs=N, -j N, -jN   Parallel build jobs (>= 1)
#   --dry-run                       Preview planned operations without building
#   --help, -h                      Show this help message
#
# Environment Overrides (honored by scripts/bootstrap.py):
#   CMAKE_BIN, NINJA_BIN, CC, CXX, HTTP_PROXY, HTTPS_PROXY
#==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOOTSTRAP_PY="${SCRIPT_DIR}/bootstrap.py"

usage() {
    sed -n '2,23p' "$0" | sed 's/^# \{0,1\}//'
}

BOOTSTRAP_ARGS=(native-stack)

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-proxy)
            BOOTSTRAP_ARGS+=(--no-proxy)
            shift
            ;;
        --clean)
            BOOTSTRAP_ARGS+=(--force all)
            shift
            ;;
        --jobs=*)
            JOBS_VAL="${1#--jobs=}"
            if [[ -z "${JOBS_VAL}" ]]; then
                echo "[setup_usd.sh] ERROR: --jobs= requires a numeric argument" >&2
                exit 1
            fi
            BOOTSTRAP_ARGS+=("--jobs=${JOBS_VAL}")
            shift
            ;;
        --jobs|-j)
            if [[ $# -lt 2 || -z "$2" ]]; then
                echo "[setup_usd.sh] ERROR: $1 requires a numeric argument" >&2
                exit 1
            fi
            BOOTSTRAP_ARGS+=("--jobs=$2")
            shift 2
            ;;
        -j?*)
            BOOTSTRAP_ARGS+=("--jobs=${1#-j}")
            shift
            ;;
        --dry-run)
            BOOTSTRAP_ARGS+=(--dry-run)
            shift
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        -*)
            echo "[setup_usd.sh] Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
        *)
            echo "[setup_usd.sh] WARNING: Positional version '$1' ignored; stack versions are pinned in deps.manifest.json." >&2
            shift
            ;;
    esac
done

# In CI (PR 2A-1), keep LocalDeps.cmake untouched so cache-hit and cache-miss
# runs behave identically and prune temporary build trees automatically.
if [[ "${CI:-}" == "true" ]]; then
    BOOTSTRAP_ARGS+=(--no-generate-configs --prune-sources)
fi

echo "[setup_usd.sh] Forwarding to: python3 scripts/bootstrap.py ${BOOTSTRAP_ARGS[*]}"
exec python3 "$BOOTSTRAP_PY" "${BOOTSTRAP_ARGS[@]}"
