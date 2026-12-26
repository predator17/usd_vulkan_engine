#!/usr/bin/env bash
#==============================================================================
# USD Vulkan Engine - Source Dependencies Compatibility Shim
#==============================================================================
#
# Thin compatibility wrapper forwarding to the cross-platform Python
# bootstrapper (`scripts/bootstrap.py deps`), which fetches SHA-256 verified
# release tarballs into `third_party/src/` and generates `cmake/LocalDeps.cmake`.
#
# Usage:
#   ./scripts/download_dependencies.sh [OPTIONS]
#
# Options:
#   --no-proxy             Disable proxy usage (direct connection)
#   --clean-cache          Force re-extracting all source packages (--force all)
#   --with-shaderc-source  Also fetch optional shaderc/glslang/SPIRV source repos
#   --dry-run              Preview planned operations without modifying files
#   --help, -h             Show this help message
#==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOOTSTRAP_PY="${SCRIPT_DIR}/bootstrap.py"

usage() {
    sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'
}

BOOTSTRAP_ARGS=(deps)
PROFILE="full"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --no-proxy)
            BOOTSTRAP_ARGS+=(--no-proxy)
            shift
            ;;
        --clean-cache)
            BOOTSTRAP_ARGS+=(--force all)
            shift
            ;;
        --with-shaderc-source)
            PROFILE="full,shaderc-source"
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
        *)
            echo "[download_dependencies.sh] Unknown option: $1" >&2
            usage >&2
            exit 1
            ;;
    esac
done

BOOTSTRAP_ARGS+=(--profile "$PROFILE")

echo "[download_dependencies.sh] Forwarding to: python3 scripts/bootstrap.py ${BOOTSTRAP_ARGS[*]}"
exec python3 "$BOOTSTRAP_PY" "${BOOTSTRAP_ARGS[@]}"
