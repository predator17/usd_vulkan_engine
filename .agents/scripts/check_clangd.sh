#!/usr/bin/env bash
# Pre-compile clangd static diagnostics check using compile_commands.json.
# Fails closed on any C++ error/diagnostic or missing toolchain/CDB.
set -euo pipefail

CALLER_PWD="$(pwd)"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

BUILD_DIR=""
MODE="explicit"
declare -a RAW_FILES=()

usage() {
    cat <<'EOF'
Usage: .agents/scripts/check_clangd.sh [options] [file ...]

Pre-compile C++ static check via clangd --check using compile_commands.json.

Options:
  --build-dir <dir>   Explicit build directory containing compile_commands.json
                      (also accepts --build-dir=<dir>; default auto-order:
                       build/local-release -> build/gcc15-release -> build/local-debug -> build/gcc15-debug)
  --staged            Check staged C/C++ files under src/, tests/, tools/
  --changed           Check modified, staged, and untracked C/C++ files under src/, tests/, tools/
  -h, --help          Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --build-dir)
            [[ $# -ge 2 ]] || { echo "[check_clangd] ERROR: --build-dir requires a value" >&2; exit 2; }
            BUILD_DIR="$2"
            shift 2
            ;;
        --build-dir=*)
            BUILD_DIR="${1#*=}"
            [[ -n "${BUILD_DIR}" ]] || { echo "[check_clangd] ERROR: --build-dir requires a non-empty value" >&2; exit 2; }
            shift
            ;;
        --staged)
            MODE="staged"
            shift
            ;;
        --changed)
            MODE="changed"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        --)
            shift
            while [[ $# -gt 0 ]]; do
                RAW_FILES+=("$1")
                shift
            done
            ;;
        -*)
            echo "[check_clangd] ERROR: Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
        *)
            RAW_FILES+=("$1")
            shift
            ;;
    esac
done

if ! command -v clangd >/dev/null 2>&1; then
    echo "[check_clangd] ERROR: clangd not found on PATH." >&2
    exit 1
fi

# Portable monotonic millisecond clock (avoids GNU-only `date +%s%3N` on macOS/BSD)
now_ms() {
    if command -v python3 >/dev/null 2>&1; then
        python3 -c 'import time; print(int(time.monotonic() * 1000))'
    else
        printf '%s000\n' "$(date +%s)"
    fi
}

# Resolve caller-relative paths BEFORE `cd "${REPO_ROOT}"` so invocations from subdirectories work
resolve_path_from_caller() {
    local p="$1"
    if [[ "${p}" == /* ]]; then
        printf '%s\n' "${p}"
        return
    fi
    if [[ -e "${CALLER_PWD}/${p}" ]]; then
        if command -v python3 >/dev/null 2>&1; then
            python3 -c '
import os, sys
abs_p = os.path.abspath(os.path.join(sys.argv[1], sys.argv[2]))
repo = os.path.abspath(sys.argv[3])
try:
    rel = os.path.relpath(abs_p, repo)
    if not rel.startswith("..") and not os.path.isabs(rel):
        print(rel)
    else:
        print(abs_p)
except ValueError:
    print(abs_p)
' "${CALLER_PWD}" "${p}" "${REPO_ROOT}"
        else
            printf '%s/%s\n' "${CALLER_PWD}" "${p}"
        fi
        return
    fi
    printf '%s\n' "${p}"
}

if [[ -n "${BUILD_DIR}" ]]; then
    BUILD_DIR="$(resolve_path_from_caller "${BUILD_DIR}")"
fi

declare -a RESOLVED_RAW_FILES=()
for f in ${RAW_FILES[@]+"${RAW_FILES[@]}"}; do
    RESOLVED_RAW_FILES+=("$(resolve_path_from_caller "${f}")")
done

cd "${REPO_ROOT}"

# Resolve build directory containing compile_commands.json
if [[ -n "${BUILD_DIR}" ]]; then
    if [[ ! -f "${BUILD_DIR}/compile_commands.json" ]]; then
        echo "[check_clangd] ERROR: compile_commands.json not found in '${BUILD_DIR}'." >&2
        exit 1
    fi
else
    for candidate in build/local-release build/gcc15-release build/local-debug build/gcc15-debug; do
        if [[ -f "${candidate}/compile_commands.json" ]]; then
            BUILD_DIR="${candidate}"
            break
        fi
    done
    if [[ -z "${BUILD_DIR}" ]]; then
        echo "[check_clangd] ERROR: No compile_commands.json found in build/{local-release,gcc15-release,local-debug,gcc15-debug}." >&2
        echo "[check_clangd] Run '.toolchain/cmake/3.31.8/bin/cmake --preset local-release' or '/usr/bin/cmake --preset gcc15-release' first." >&2
        exit 1
    fi
fi

is_cpp_target() {
    local p="$1"
    case "${p}" in
        src/*.c|src/*.cc|src/*.cpp|src/*.cxx|src/*.h|src/*.hh|src/*.hpp|src/*.hxx|\
        tests/*.c|tests/*.cc|tests/*.cpp|tests/*.cxx|tests/*.h|tests/*.hh|tests/*.hpp|tests/*.hxx|\
        tools/*.c|tools/*.cc|tools/*.cpp|tools/*.cxx|tools/*.h|tools/*.hh|tools/*.hpp|tools/*.hxx)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

declare -a TARGETS=()
declare -A SEEN=()

add_target() {
    local f="$1"
    f="${f#./}"
    if [[ -z "${f}" ]]; then
        return
    fi
    if [[ -z "${SEEN[${f}]+x}" ]]; then
        SEEN["${f}"]=1
        TARGETS+=("${f}")
    fi
}

if [[ "${MODE}" == "staged" ]]; then
    while IFS= read -r -d '' f; do
        if is_cpp_target "${f}" && [[ -f "${f}" ]]; then
            add_target "${f}"
        fi
    done < <(git diff --cached --name-only --diff-filter=ACMR -z)
elif [[ "${MODE}" == "changed" ]]; then
    if git rev-parse --verify HEAD >/dev/null 2>&1; then
        while IFS= read -r -d '' f; do
            if is_cpp_target "${f}" && [[ -f "${f}" ]]; then
                add_target "${f}"
            fi
        done < <(git diff --name-only --diff-filter=ACMR -z HEAD)
    else
        while IFS= read -r -d '' f; do
            if is_cpp_target "${f}" && [[ -f "${f}" ]]; then
                add_target "${f}"
            fi
        done < <(git diff --cached --name-only --diff-filter=ACMR -z)
    fi
    while IFS= read -r -d '' f; do
        if is_cpp_target "${f}" && [[ -f "${f}" ]]; then
            add_target "${f}"
        fi
    done < <(git ls-files --others --exclude-standard -z)
fi

for f in ${RESOLVED_RAW_FILES[@]+"${RESOLVED_RAW_FILES[@]}"}; do
    if [[ ! -f "${f}" ]]; then
        echo "[check_clangd] ERROR: File not found: ${f}" >&2
        exit 1
    fi
    add_target "${f}"
done

if [[ "${#TARGETS[@]}" -eq 0 ]]; then
    if [[ "${MODE}" == "explicit" ]]; then
        echo "[check_clangd] ERROR: No files specified. Pass file paths, --staged, or --changed." >&2
        usage >&2
        exit 2
    fi
    echo "[check_clangd] No ${MODE} C/C++ files under src/, tests/, or tools/ to check (build-dir=${BUILD_DIR})."
    exit 0
fi

TMP_LOG="$(mktemp "${TMPDIR:-/tmp}/usd_vk_clangd_XXXXXX.log")"
trap 'rm -f "${TMP_LOG}"' EXIT

CLANGD_VER="$(clangd --version | awk 'NR==1 { print }')"
echo "[check_clangd] Using ${CLANGD_VER} with CDB=${BUILD_DIR}/compile_commands.json (${#TARGETS[@]} file(s))"

PASSED=0
FAILED=0
TOTAL_START_MS="$(now_ms)"

for target in "${TARGETS[@]}"; do
    START_MS="$(now_ms)"
    set +e
    clangd \
        --compile-commands-dir="${BUILD_DIR}" \
        --check="${target}" \
        --check-lines=1 \
        --enable-config=false >"${TMP_LOG}" 2>&1
    RC=$?
    set -e
    END_MS="$(now_ms)"
    ELAPSED_MS=$((END_MS - START_MS))

    ZERO_ERRORS=0
    if grep -q "All checks completed, 0 errors" "${TMP_LOG}"; then
        ZERO_ERRORS=1
    fi

    if [[ "${RC}" -eq 0 && "${ZERO_ERRORS}" -eq 1 ]]; then
        PASSED=$((PASSED + 1))
        printf "  [PASS] %s (%d.%03ds)\n" "${target}" $((ELAPSED_MS / 1000)) $((ELAPSED_MS % 1000))
    else
        FAILED=$((FAILED + 1))
        printf "  [FAIL] %s (rc=%d, %d.%03ds)\n" "${target}" "${RC}" $((ELAPSED_MS / 1000)) $((ELAPSED_MS % 1000)) >&2
        grep -m 40 -E '^E\[|error:|warning:' "${TMP_LOG}" >&2 || tail -n 20 "${TMP_LOG}" >&2 || true
    fi
done

TOTAL_END_MS="$(now_ms)"
TOTAL_MS=$((TOTAL_END_MS - TOTAL_START_MS))
printf "[check_clangd] Summary: %d checked, %d passed, %d failed (%d.%03ds)\n" \
    "${#TARGETS[@]}" "${PASSED}" "${FAILED}" $((TOTAL_MS / 1000)) $((TOTAL_MS % 1000))

if [[ "${FAILED}" -gt 0 ]]; then
    exit 1
fi
exit 0
