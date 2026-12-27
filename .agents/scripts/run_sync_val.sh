#!/usr/bin/env bash
# Vulkan Synchronization Validation (Sync-Val) & opt-in GPU-AV / GDB oracle for usd_vulkan_engine.
# Defaults to fast Sync-Val (VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true, ~1s on RTX 3080),
# prefers Debug builds with live validation layers, fails closed if validation=OFF or any
# Khronos hazard/VUID error occurs, and guarantees zero stray ./imgui.ini.
set -euo pipefail

CALLER_PWD="$(pwd)"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"

DEFAULT_SCENE="data/scenes/01_cornell_box_gi.usda"
DEFAULT_FRAMES="4"

SCENE="${DEFAULT_SCENE}"
SCENE_EXPLICIT=0
FRAMES="${DEFAULT_FRAMES}"
RUN_DISPLAY="${DISPLAY:-:1}"
BUILD_DIR=""
OUT_DIR=""
NO_RT=0
SYNC_HEURISTIC=0
GPU_AV=0
USE_GDB=0
DRY_RUN=0

usage() {
    cat <<'EOF'
Usage: .agents/scripts/run_sync_val.sh [options]

Options:
  --scene <path>        USD scene path (default: data/scenes/01_cornell_box_gi.usda)
  --frames <N>          Headless frames to render (default: 4)
  --display <display>   X11 DISPLAY value (default: ${DISPLAY:-:1})
  --build-dir <dir>     Debug build directory (auto: build/local-debug -> build/gcc15-debug)
  --out-dir <dir>       Output log directory (default: ${XDG_RUNTIME_DIR:-/tmp/usd_vk_syncval_<uid>}/syncval_<slug>)
  --no-rt               Run in non-RT fallback mode
  --sync-heuristic      Enable VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=true (+ extra properties)
  --gpu-av              Enable Vulkan SDK 1.4.370.0 native GPU-AV (VK_KHRONOS_VALIDATION_GPUAV_ENABLE=true, ~135s)
  --gdb                 Wrap execution under /usr/bin/gdb -batch for automatic crash backtraces
  --dry-run             Print planned environment and command without executing
  -h, --help            Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --scene)          [[ $# -ge 2 ]] || { echo "[run_sync_val] ERROR: --scene requires a value" >&2; exit 2; }; SCENE="$2"; SCENE_EXPLICIT=1; shift 2 ;;
        --scene=*)        SCENE="${1#*=}"; SCENE_EXPLICIT=1; shift ;;
        --frames)         [[ $# -ge 2 ]] || { echo "[run_sync_val] ERROR: --frames requires a value" >&2; exit 2; }; FRAMES="$2"; shift 2 ;;
        --frames=*)       FRAMES="${1#*=}"; shift ;;
        --display)        [[ $# -ge 2 ]] || { echo "[run_sync_val] ERROR: --display requires a value" >&2; exit 2; }; RUN_DISPLAY="$2"; shift 2 ;;
        --display=*)      RUN_DISPLAY="${1#*=}"; shift ;;
        --build-dir)      [[ $# -ge 2 ]] || { echo "[run_sync_val] ERROR: --build-dir requires a value" >&2; exit 2; }; BUILD_DIR="$2"; shift 2 ;;
        --build-dir=*)    BUILD_DIR="${1#*=}"; shift ;;
        --out-dir)        [[ $# -ge 2 ]] || { echo "[run_sync_val] ERROR: --out-dir requires a value" >&2; exit 2; }; OUT_DIR="$2"; shift 2 ;;
        --out-dir=*)      OUT_DIR="${1#*=}"; shift ;;
        --no-rt)          NO_RT=1; shift ;;
        --sync-heuristic) SYNC_HEURISTIC=1; shift ;;
        --gpu-av)         GPU_AV=1; shift ;;
        --gdb)            USE_GDB=1; shift ;;
        --dry-run)        DRY_RUN=1; shift ;;
        -h|--help)        usage; exit 0 ;;
        *)                echo "[run_sync_val] ERROR: Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if ! [[ "${FRAMES}" =~ ^[1-9][0-9]*$ ]]; then
    echo "[run_sync_val] ERROR: --frames must be a positive integer (got '${FRAMES}')" >&2
    exit 2
fi

resolve_caller_path() {
    local p="$1"
    local prefer_existing="${2:-1}"
    if [[ -z "${p}" || "${p}" == /* ]]; then
        printf '%s\n' "${p}"
        return
    fi
    if [[ "${prefer_existing}" -eq 1 ]]; then
        if [[ -e "${CALLER_PWD}/${p}" ]]; then
            python3 -c 'import os, sys; print(os.path.abspath(os.path.join(sys.argv[1], sys.argv[2])))' "${CALLER_PWD}" "${p}"
            return
        fi
        printf '%s\n' "${p}"
    else
        python3 -c 'import os, sys; print(os.path.abspath(os.path.join(sys.argv[1], sys.argv[2])))' "${CALLER_PWD}" "${p}"
    fi
}

if [[ "${SCENE_EXPLICIT}" -eq 1 ]]; then
    SCENE="$(resolve_caller_path "${SCENE}" 1)"
fi
if [[ -n "${BUILD_DIR}" ]]; then
    BUILD_DIR="$(resolve_caller_path "${BUILD_DIR}" 1)"
fi
if [[ -n "${OUT_DIR}" ]]; then
    OUT_DIR="$(resolve_caller_path "${OUT_DIR}" 0)"
fi

cd "${REPO_ROOT}"

if [[ ! -f "${SCENE}" ]]; then
    echo "[run_sync_val] ERROR: Scene not found: ${SCENE}" >&2
    exit 1
fi

# Auto-select Debug binary (Sync-Val/GPU-AV require active validation layers)
if [[ -n "${BUILD_DIR}" ]]; then
    ENGINE_BIN="${BUILD_DIR}/src/app/usd_vulkan_engine"
    if [[ ! -x "${ENGINE_BIN}" ]]; then
        echo "[run_sync_val] ERROR: Engine binary not executable at '${ENGINE_BIN}'." >&2
        exit 1
    fi
else
    for candidate in build/local-debug build/gcc15-debug; do
        if [[ -x "${candidate}/src/app/usd_vulkan_engine" ]]; then
            BUILD_DIR="${candidate}"
            ENGINE_BIN="${candidate}/src/app/usd_vulkan_engine"
            break
        fi
    done
    if [[ -z "${BUILD_DIR}" ]]; then
        echo "[run_sync_val] ERROR: No Debug build found in build/{local-debug,gcc15-debug}." >&2
        echo "[run_sync_val] Build one first: .toolchain/cmake/3.31.8/bin/cmake --preset local-debug && .toolchain/cmake/3.31.8/bin/cmake --build --preset local-debug --parallel" >&2
        exit 1
    fi
fi

# Auto-export hermetic Khronos validation layer path (highest SDK version first) when VK_ADD_LAYER_PATH is unset
if [[ -z "${VK_ADD_LAYER_PATH:-}" ]]; then
    layer_dir="$(python3 - "${REPO_ROOT}" <<'PY'
import pathlib, sys
root = pathlib.Path(sys.argv[1]) / ".toolchain/vulkan"
dirs = [p for p in root.glob("*/x86_64/share/vulkan/explicit_layer.d") if p.is_dir()]
def ver_key(p: pathlib.Path):
    ver = p.relative_to(root).parts[0]
    return tuple((1, int(tok)) if tok.isdigit() else (0, tok) for tok in ver.split("."))
dirs.sort(key=ver_key, reverse=True)
print(dirs[0] if dirs else "")
PY
)"
    if [[ -n "${layer_dir}" && -d "${layer_dir}" ]]; then
        export VK_ADD_LAYER_PATH="${layer_dir}"
    fi
fi

MODE_TAG="syncval"
if [[ "${SYNC_HEURISTIC}" -eq 1 ]]; then
    MODE_TAG="${MODE_TAG}_heur"
fi
if [[ "${GPU_AV}" -eq 1 ]]; then
    MODE_TAG="${MODE_TAG}_gpuav"
fi
if [[ "${NO_RT}" -eq 1 ]]; then
    MODE_TAG="${MODE_TAG}_nort"
fi

SLUG="$(python3 - "${REPO_ROOT}" "${SCENE}" "${MODE_TAG}" <<'PY'
import hashlib, os, re, sys
repo_root, scene, mode_tag = sys.argv[1], sys.argv[2], sys.argv[3]
abs_scene = os.path.abspath(scene)
try:
    rel_scene = os.path.relpath(abs_scene, repo_root).replace("\\", "/")
except ValueError:
    rel_scene = abs_scene.replace("\\", "/")
stem = os.path.splitext(os.path.basename(scene))[0]
clean = re.sub(r"[^A-Za-z0-9._-]+", "_", stem).strip("_") or "scene"
h = hashlib.sha256(rel_scene.encode("utf-8")).hexdigest()[:8]
print(f"{clean}_{mode_tag}_{h}")
PY
)"

RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/usd_vk_syncval_$(id -u)}"
ensure_private_runtime_dir() {
    local d="$1"
    if [[ -L "${d}" ]]; then
        echo "[run_sync_val] FAIL: Refusing to use symlink runtime directory: ${d}" >&2
        exit 1
    fi
    if [[ ! -d "${d}" ]]; then
        mkdir -m 0700 -p "${d}"
    fi
    local owner_uid
    owner_uid="$(stat -c '%u' "${d}" 2>/dev/null || stat -f '%u' "${d}" 2>/dev/null || echo "")"
    if [[ -n "${owner_uid}" && "${owner_uid}" != "$(id -u)" ]]; then
        echo "[run_sync_val] FAIL: Runtime directory '${d}' is not owned by current user ($(id -u))." >&2
        exit 1
    fi
}

if [[ -z "${OUT_DIR}" ]]; then
    OUT_DIR="${RUNTIME_DIR}/syncval_${SLUG}"
fi
LOG_FILE="${OUT_DIR}/syncval.log"

declare -a ENGINE_CMD=(
    "${ENGINE_BIN}"
    --headless
    --frames "${FRAMES}"
)
if [[ "${NO_RT}" -eq 1 ]]; then
    ENGINE_CMD+=(--no-rt)
fi
ENGINE_CMD+=("${SCENE}")

declare -a RUN_CMD=()
if [[ "${USE_GDB}" -eq 1 ]]; then
    GDB_BIN=""
    if [[ -x "/usr/bin/gdb" ]]; then
        GDB_BIN="/usr/bin/gdb"
    elif command -v gdb >/dev/null 2>&1; then
        GDB_BIN="$(command -v gdb)"
    else
        echo "[run_sync_val] ERROR: --gdb requested, but gdb was not found." >&2
        exit 1
    fi
    RUN_CMD=(
        "${GDB_BIN}"
        -batch
        -return-child-result
        -ex "set pagination off"
        -ex run
        -ex "thread apply all bt"
        --args
        "${ENGINE_CMD[@]}"
    )
else
    RUN_CMD=("${ENGINE_CMD[@]}")
fi

declare -a VAL_ENV=(
    "DISPLAY=${RUN_DISPLAY}"
    "VK_KHRONOS_VALIDATION_VALIDATE_SYNC=true"
    "VK_KHRONOS_VALIDATION_SYNCVAL_MESSAGE_EXTRA_PROPERTIES=true"
)
if [[ -n "${VK_ADD_LAYER_PATH:-}" ]]; then
    VAL_ENV+=("VK_ADD_LAYER_PATH=${VK_ADD_LAYER_PATH}")
fi
if [[ "${SYNC_HEURISTIC}" -eq 1 ]]; then
    VAL_ENV+=("VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=true")
fi
if [[ "${GPU_AV}" -eq 1 ]]; then
    # Vulkan SDK 1.4.370.0 native GPU-AV key (VALIDATE_GPU_BASED is a silent no-op on SDK 1.4.370.0)
    VAL_ENV+=("VK_KHRONOS_VALIDATION_GPUAV_ENABLE=true")
fi

if [[ "${DRY_RUN}" -eq 1 ]]; then
    echo "[run_sync_val] DRY-RUN:"
    echo "  repo_root:      ${REPO_ROOT}"
    echo "  engine_bin:     ${ENGINE_BIN}"
    echo "  mode:           ${MODE_TAG}"
    echo "  out_dir:        ${OUT_DIR}"
    echo "  env:            -u LD_LIBRARY_PATH ${VAL_ENV[*]}"
    echo "  cmd:            ${RUN_CMD[*]}"
    exit 0
fi

if [[ "${OUT_DIR}" == "${RUNTIME_DIR}"/* ]]; then
    ensure_private_runtime_dir "${RUNTIME_DIR}"
fi
if [[ -L "${OUT_DIR}" || -L "${LOG_FILE}" ]]; then
    echo "[run_sync_val] FAIL: Refusing to write through symlink output path." >&2
    exit 1
fi
mkdir -p "${OUT_DIR}"
rm -f "${LOG_FILE}"

HAD_IMGUI_INI=0
if [[ -e "${REPO_ROOT}/imgui.ini" ]]; then
    HAD_IMGUI_INI=1
fi

echo "[run_sync_val] Running mode=${MODE_TAG} (${FRAMES} frames, DISPLAY=${RUN_DISPLAY}, scene=${SCENE})..."
START_TS="$(python3 -c 'import time; print(f"{time.monotonic():.6f}")')"
set +e
env -u LD_LIBRARY_PATH "${VAL_ENV[@]}" "${RUN_CMD[@]}" >"${LOG_FILE}" 2>&1
RUN_RC=$?
set -e
ELAPSED="$(python3 - "${START_TS}" <<'PY'
import sys, time
print(f"{time.monotonic() - float(sys.argv[1]):.2f}s")
PY
)"

if [[ "${HAD_IMGUI_INI}" -eq 0 && -e "${REPO_ROOT}/imgui.ini" ]]; then
    echo "[run_sync_val] FAIL: Stray ./imgui.ini created in repository root!" >&2
    exit 1
fi

if [[ "${RUN_RC}" -ne 0 ]]; then
    echo "[run_sync_val] FAIL: Engine exited with rc=${RUN_RC} in ${ELAPSED} (log: ${LOG_FILE})." >&2
    tail -n 50 "${LOG_FILE}" >&2 || true
    exit 1
fi

# Verify Vulkan validation layers were genuinely active (fail closed on validation=OFF)
if ! grep -qE "VulkanContext:.*\(validation=ON\)|Application initialized:.*\(validation=on," "${LOG_FILE}"; then
    echo "[run_sync_val] FAIL: Vulkan validation layers were NOT active (validation=OFF)!" >&2
    echo "[run_sync_val] Ensure a Debug preset (-DUSD_VULKAN_ENGINE_VALIDATION=ON) and VK_ADD_LAYER_PATH are configured." >&2
    tail -n 30 "${LOG_FILE}" >&2 || true
    exit 1
fi

# Fail closed if any validation error or Sync-Val / GPU-AV hazard occurred
if ! grep -q "validationErrors=0" "${LOG_FILE}"; then
    echo "[run_sync_val] FAIL: Log did not report validationErrors=0 (${ELAPSED}, log: ${LOG_FILE})!" >&2
    grep -iE "Vulkan Validation|hazard detected|VUID-|SYNC-HAZARD-|UNASSIGNED-|GPUAV-|Diagnostics|\[error\]" "${LOG_FILE}" | tail -n 40 >&2 || tail -n 40 "${LOG_FILE}" >&2
    exit 1
fi
set +e
python3 - "${LOG_FILE}" <<'PY'
import re, sys

count_err_re = re.compile(r"validationErrors=[1-9]", re.IGNORECASE)
warn_re = re.compile(r"\[warning\].*\[Vulkan Validation\]|Validation Warning:|\[ WARNING-", re.IGNORECASE)
err_re = re.compile(
    r"\[error\].*\[Vulkan Validation\]|"
    r"\[Vulkan Validation\].*(Validation Error|VUID-|SYNC-HAZARD-|UNASSIGNED-|GPUAV-|ERROR|hazard detected)",
    re.IGNORECASE,
)
with open(sys.argv[1], "r", encoding="utf-8", errors="replace") as fh:
    for line in fh:
        if count_err_re.search(line):
            sys.exit(10)
        if warn_re.search(line):
            continue
        if err_re.search(line):
            sys.exit(10)
sys.exit(0)
PY
SCAN_RC=$?
set -e
if [[ "${SCAN_RC}" -ne 0 ]]; then
    if [[ "${SCAN_RC}" -eq 10 ]]; then
        echo "[run_sync_val] FAIL: Vulkan Sync-Val/GPU-AV error(s) detected (${ELAPSED}, log: ${LOG_FILE})!" >&2
    else
        echo "[run_sync_val] FAIL: Validation log scanner failed unexpectedly (rc=${SCAN_RC}, log: ${LOG_FILE})!" >&2
    fi
    grep -iE "Vulkan Validation|hazard detected|VUID-|SYNC-HAZARD-|UNASSIGNED-|GPUAV-|Diagnostics|\[error\]" "${LOG_FILE}" | tail -n 40 >&2 || tail -n 40 "${LOG_FILE}" >&2
    exit 1
fi

DIAG_LINE="$(grep '\[Diagnostics\]' "${LOG_FILE}" | tail -n 1 || true)"
echo "[run_sync_val] PASS (${MODE_TAG}, ${ELAPSED}, validation=ON, validationErrors=0): ${DIAG_LINE}"
echo "[run_sync_val] Log: ${LOG_FILE}"
exit 0
