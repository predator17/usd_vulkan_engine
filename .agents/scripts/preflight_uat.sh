#!/usr/bin/env bash
# Dual Visual Oracle Pre-Flight UAT runner for usd_vulkan_engine.
# Captures deterministic headless PNG/UI/EXR frames, verifies validationErrors=0
# and zero stray ./imgui.ini, evaluates pure-NumPy/PIL pixel metrics against
# gitignored local .agents/baselines/, and optionally launches the live GUI
# detached via setsid -f ONLY when --launch-ui is explicitly requested AND UAT passes.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
VISUAL_DIFF="${SCRIPT_DIR}/visual_diff.py"

SCENE="data/scenes/01_cornell_box_gi.usda"
FRAMES="24"
UAT_DISPLAY="${DISPLAY:-:1}"
UI_PANELS="stats,gi,outliner"
SELECT_PRIM="/World/Geometry/TallBox"
BUILD_DIR=""
BASELINE_DIR=".agents/baselines"
OUT_DIR=""
NO_RT=0
CAMERA=""
UPDATE_BASELINE=0
LAUNCH_UI=0
DRY_RUN=0
STRICT_WARN=0
MIN_SSIM=""
FAIL_SSIM=""
MAX_MAE=""
PID_FILE="/tmp/usd_vk_uat.pid"
LIVE_LOG="/tmp/usd_vk_uat.log"

usage() {
    cat <<'EOF'
Usage: .agents/scripts/preflight_uat.sh [options]

Options:
  --scene <path>          USD scene path (default: data/scenes/01_cornell_box_gi.usda)
  --frames <N>            Headless convergence frames (default: 24)
  --display <display>     X11 DISPLAY value (default: ${DISPLAY:-:1})
  --ui-panels <csv>       Initial UI panels (default: stats,gi,outliner)
  --select-prim <path>    Initial selected prim (default: /World/Geometry/TallBox)
  --build-dir <dir>       Build directory (auto: build/local-release -> build/gcc15-release -> build/gcc15-debug)
  --baseline-dir <dir>    Local gitignored baseline root (default: .agents/baselines)
  --out-dir <dir>         Capture output dir (default: /tmp/usd_vk_uat_<slug>)
  --camera <spec>         Optional authored camera index/name/path
  --no-rt                 Run headless capture in non-RT fallback mode
  --min-ssim <float>      Override visual_diff.py PASS SSIM threshold (default: 0.985)
  --fail-ssim <float>     Override visual_diff.py FAIL SSIM threshold (default: 0.95)
  --max-mae <float>       Override visual_diff.py PASS MAE threshold (default: 0.015)
  --strict-warn           Treat visual_diff.py WARN (rc=2) as FAIL (rc=1)
  --update-baseline       Record validated clean.png & ui.png into local .agents/baselines/
  --launch-ui             Explicit opt-in: launch live interactive app detached via setsid -f
                          ONLY after headless capture + visual diff PASS (PID -> /tmp/usd_vk_uat.pid)
  --dry-run               Print planned commands without executing capture or spawning GUI
  -h, --help              Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --scene)         [[ $# -ge 2 ]] || { echo "ERROR: --scene requires a value" >&2; exit 2; }; SCENE="$2"; shift 2 ;;
        --frames)        [[ $# -ge 2 ]] || { echo "ERROR: --frames requires a value" >&2; exit 2; }; FRAMES="$2"; shift 2 ;;
        --display)       [[ $# -ge 2 ]] || { echo "ERROR: --display requires a value" >&2; exit 2; }; UAT_DISPLAY="$2"; shift 2 ;;
        --ui-panels)     [[ $# -ge 2 ]] || { echo "ERROR: --ui-panels requires a value" >&2; exit 2; }; UI_PANELS="$2"; shift 2 ;;
        --select-prim)   [[ $# -ge 2 ]] || { echo "ERROR: --select-prim requires a value" >&2; exit 2; }; SELECT_PRIM="$2"; shift 2 ;;
        --build-dir)     [[ $# -ge 2 ]] || { echo "ERROR: --build-dir requires a value" >&2; exit 2; }; BUILD_DIR="$2"; shift 2 ;;
        --baseline-dir)  [[ $# -ge 2 ]] || { echo "ERROR: --baseline-dir requires a value" >&2; exit 2; }; BASELINE_DIR="$2"; shift 2 ;;
        --out-dir)       [[ $# -ge 2 ]] || { echo "ERROR: --out-dir requires a value" >&2; exit 2; }; OUT_DIR="$2"; shift 2 ;;
        --camera)        [[ $# -ge 2 ]] || { echo "ERROR: --camera requires a value" >&2; exit 2; }; CAMERA="$2"; shift 2 ;;
        --min-ssim)      [[ $# -ge 2 ]] || { echo "ERROR: --min-ssim requires a value" >&2; exit 2; }; MIN_SSIM="$2"; shift 2 ;;
        --fail-ssim)     [[ $# -ge 2 ]] || { echo "ERROR: --fail-ssim requires a value" >&2; exit 2; }; FAIL_SSIM="$2"; shift 2 ;;
        --max-mae)       [[ $# -ge 2 ]] || { echo "ERROR: --max-mae requires a value" >&2; exit 2; }; MAX_MAE="$2"; shift 2 ;;
        --no-rt)         NO_RT=1; shift ;;
        --strict-warn)   STRICT_WARN=1; shift ;;
        --update-baseline) UPDATE_BASELINE=1; shift ;;
        --launch-ui)     LAUNCH_UI=1; shift ;;
        --dry-run)       DRY_RUN=1; shift ;;
        -h|--help)       usage; exit 0 ;;
        *)               echo "[preflight_uat] ERROR: Unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if ! [[ "${FRAMES}" =~ ^[1-9][0-9]*$ ]]; then
    echo "[preflight_uat] ERROR: --frames must be a positive integer (got '${FRAMES}')" >&2
    exit 2
fi

cd "${REPO_ROOT}"

if [[ ! -f "${SCENE}" ]]; then
    echo "[preflight_uat] ERROR: Scene not found: ${SCENE}" >&2
    exit 1
fi
if [[ ! -f "${VISUAL_DIFF}" ]]; then
    echo "[preflight_uat] ERROR: Missing visual oracle script: ${VISUAL_DIFF}" >&2
    exit 1
fi

# Auto-select engine binary
if [[ -n "${BUILD_DIR}" ]]; then
    ENGINE_BIN="${BUILD_DIR}/src/app/usd_vulkan_engine"
    if [[ ! -x "${ENGINE_BIN}" ]]; then
        echo "[preflight_uat] ERROR: Engine binary not executable at '${ENGINE_BIN}'." >&2
        exit 1
    fi
else
    for candidate in build/local-release build/gcc15-release build/gcc15-debug; do
        if [[ -x "${candidate}/src/app/usd_vulkan_engine" ]]; then
            BUILD_DIR="${candidate}"
            ENGINE_BIN="${candidate}/src/app/usd_vulkan_engine"
            break
        fi
    done
    if [[ -z "${BUILD_DIR}" ]]; then
        echo "[preflight_uat] ERROR: No built usd_vulkan_engine found in build/{local-release,gcc15-release,gcc15-debug}." >&2
        exit 1
    fi
fi

# Derive deterministic scene slug (keep RT vs non-RT baselines distinct)
SCENE_BASE="$(basename "${SCENE}")"
SLUG="$(printf '%s' "${SCENE_BASE%.*}" | tr -cs 'A-Za-z0-9._-' '_')"
if [[ "${NO_RT}" -eq 1 ]]; then
    SLUG="${SLUG}_no_rt"
fi
if [[ -n "${CAMERA}" ]]; then
    CAM_SLUG="$(printf '%s' "${CAMERA}" | tr -cs 'A-Za-z0-9._-' '_')"
    SLUG="${SLUG}_cam_${CAM_SLUG}"
fi

if [[ -z "${OUT_DIR}" ]]; then
    OUT_DIR="/tmp/usd_vk_uat_${SLUG}"
fi

CLEAN_PNG="${OUT_DIR}/clean.png"
UI_PNG="${OUT_DIR}/ui.png"
HDR_EXR="${OUT_DIR}/hdr.exr"
CAPTURE_LOG="${OUT_DIR}/capture.log"
SCENE_BASELINE_DIR="${BASELINE_DIR}/${SLUG}"

declare -a CAPTURE_CMD=(
    "${ENGINE_BIN}"
    --headless
    --frames "${FRAMES}"
    --screenshot "${CLEAN_PNG}"
    --screenshot-ui "${UI_PNG}"
    --exr-out "${HDR_EXR}"
)
declare -a LIVE_CMD=(
    "${ENGINE_BIN}"
)
if [[ -n "${UI_PANELS}" ]]; then
    CAPTURE_CMD+=(--ui-panels "${UI_PANELS}")
    LIVE_CMD+=(--ui-panels "${UI_PANELS}")
fi
if [[ -n "${SELECT_PRIM}" ]]; then
    CAPTURE_CMD+=(--select-prim "${SELECT_PRIM}")
    LIVE_CMD+=(--select-prim "${SELECT_PRIM}")
fi
if [[ "${NO_RT}" -eq 1 ]]; then
    CAPTURE_CMD+=(--no-rt)
    LIVE_CMD+=(--no-rt)
fi
if [[ -n "${CAMERA}" ]]; then
    CAPTURE_CMD+=(--camera "${CAMERA}")
    LIVE_CMD+=(--camera "${CAMERA}")
fi
CAPTURE_CMD+=("${SCENE}")
LIVE_CMD+=("${SCENE}")

declare -a DIFF_EXTRA_ARGS=()
[[ -n "${MIN_SSIM}" ]] && DIFF_EXTRA_ARGS+=(--min-ssim "${MIN_SSIM}")
[[ -n "${FAIL_SSIM}" ]] && DIFF_EXTRA_ARGS+=(--fail-ssim "${FAIL_SSIM}")
[[ -n "${MAX_MAE}" ]] && DIFF_EXTRA_ARGS+=(--max-mae "${MAX_MAE}")
[[ "${STRICT_WARN}" -eq 1 ]] && DIFF_EXTRA_ARGS+=(--strict-warn)

if [[ "${DRY_RUN}" -eq 1 ]]; then
    echo "[preflight_uat] DRY-RUN:"
    echo "  repo_root:    ${REPO_ROOT}"
    echo "  engine_bin:   ${ENGINE_BIN}"
    echo "  display:      ${UAT_DISPLAY}"
    echo "  out_dir:      ${OUT_DIR}"
    echo "  baseline_dir: ${SCENE_BASELINE_DIR}"
    echo "  capture_cmd:  DISPLAY=${UAT_DISPLAY} ${CAPTURE_CMD[*]}"
    echo "  visual_diff:  python3 ${VISUAL_DIFF} ${CLEAN_PNG} [--baseline ${SCENE_BASELINE_DIR}/clean.png] ${DIFF_EXTRA_ARGS[*]:-}"
    if [[ "${UPDATE_BASELINE}" -eq 1 ]]; then
        echo "  update_base:  copy ${CLEAN_PNG} & ${UI_PNG} -> ${SCENE_BASELINE_DIR}/"
    fi
    if [[ "${LAUNCH_UI}" -eq 1 ]]; then
        echo "  launch_ui:    DISPLAY=${UAT_DISPLAY} setsid -f ${LIVE_CMD[*]} (pid -> ${PID_FILE}, log -> ${LIVE_LOG})"
    fi
    exit 0
fi

HAD_IMGUI_INI=0
if [[ -e "${REPO_ROOT}/imgui.ini" ]]; then
    HAD_IMGUI_INI=1
fi

mkdir -p "${OUT_DIR}"
rm -f "${CLEAN_PNG}" "${UI_PNG}" "${HDR_EXR}" "${CAPTURE_LOG}" \
      "${OUT_DIR}/clean_diff.json" "${OUT_DIR}/ui_diff.json" \
      "${OUT_DIR}/clean_sanity.json" "${OUT_DIR}/ui_sanity.json" \
      "${OUT_DIR}/clean_heatmap.png" "${OUT_DIR}/ui_heatmap.png"

echo "[preflight_uat] Running headless ${FRAMES}-frame capture on DISPLAY=${UAT_DISPLAY} (${SCENE})..."
set +e
DISPLAY="${UAT_DISPLAY}" "${CAPTURE_CMD[@]}" >"${CAPTURE_LOG}" 2>&1
CAP_RC=$?
set -e

if [[ "${CAP_RC}" -ne 0 ]]; then
    echo "[preflight_uat] FAIL: Headless capture exited with rc=${CAP_RC}." >&2
    tail -n 40 "${CAPTURE_LOG}" >&2 || true
    exit 1
fi

# Verify zero stray ./imgui.ini created
if [[ "${HAD_IMGUI_INI}" -eq 0 && -e "${REPO_ROOT}/imgui.ini" ]]; then
    echo "[preflight_uat] FAIL: Stray ./imgui.ini created in repository root!" >&2
    exit 1
fi

# Verify all 3 capture artifacts exist and are non-empty
for art in "${CLEAN_PNG}" "${UI_PNG}" "${HDR_EXR}"; do
    if [[ ! -s "${art}" ]]; then
        echo "[preflight_uat] FAIL: Missing or empty capture artifact: ${art}" >&2
        tail -n 30 "${CAPTURE_LOG}" >&2 || true
        exit 1
    fi
done

# Fail closed if Vulkan validation errors occurred or [Diagnostics] line is missing
if ! grep -q "validationErrors=0" "${CAPTURE_LOG}"; then
    echo "[preflight_uat] FAIL: Capture log did not report validationErrors=0!" >&2
    grep -iE "validation|Diagnostics|ERROR" "${CAPTURE_LOG}" | tail -n 30 >&2 || tail -n 30 "${CAPTURE_LOG}" >&2
    exit 1
fi
if grep -qE 'validationErrors=[1-9]|\[Vulkan Validation\].*ERROR' "${CAPTURE_LOG}"; then
    echo "[preflight_uat] FAIL: Vulkan validation error(s) detected in capture log!" >&2
    grep -iE "validation|Diagnostics|ERROR" "${CAPTURE_LOG}" | tail -n 30 >&2
    exit 1
fi

DIAG_LINE="$(grep '\[Diagnostics\]' "${CAPTURE_LOG}" | tail -n 1 || true)"
echo "[preflight_uat] Capture OK: ${DIAG_LINE}"

OVERALL_RC=0
merge_rc() {
    local rc="$1"
    local expected_json="${2:-}"
    if [[ "${rc}" -eq 0 ]]; then
        if [[ -n "${expected_json}" && ! -s "${expected_json}" ]]; then
            OVERALL_RC=1
        fi
    elif [[ "${rc}" -eq 2 ]]; then
        if [[ -n "${expected_json}" && ! -s "${expected_json}" ]]; then
            OVERALL_RC=1
        elif [[ "${OVERALL_RC}" -eq 0 ]]; then
            OVERALL_RC=2
        fi
    else
        # Fail closed on rc=1, rc=3 (CLI usage error), rc=127, signals, etc.
        OVERALL_RC=1
    fi
}

if [[ "${UPDATE_BASELINE}" -eq 1 ]]; then
    for kind in clean ui; do
        cand="${OUT_DIR}/${kind}.png"
        json_out="${OUT_DIR}/${kind}_sanity.json"
        set +e
        python3 "${VISUAL_DIFF}" "${cand}" \
            --json-out "${json_out}" \
            ${DIFF_EXTRA_ARGS[@]+"${DIFF_EXTRA_ARGS[@]}"}
        RC=$?
        set -e
        merge_rc "${RC}" "${json_out}"
    done
    if [[ "${OVERALL_RC}" -ne 0 ]]; then
        echo "[preflight_uat] FAIL: Refusing to update baselines because sanity gate failed (rc=${OVERALL_RC})." >&2
        exit "${OVERALL_RC}"
    fi
    mkdir -p "${SCENE_BASELINE_DIR}"
    cp -f "${CLEAN_PNG}" "${SCENE_BASELINE_DIR}/clean.png"
    cp -f "${UI_PNG}" "${SCENE_BASELINE_DIR}/ui.png"
    echo "[preflight_uat] Updated local gitignored baselines in ${SCENE_BASELINE_DIR}/{clean,ui}.png"
else
    MISSING_BASELINES=0
    for kind in clean ui; do
        cand="${OUT_DIR}/${kind}.png"
        base="${SCENE_BASELINE_DIR}/${kind}.png"
        if [[ -f "${base}" ]]; then
            json_out="${OUT_DIR}/${kind}_diff.json"
            set +e
            python3 "${VISUAL_DIFF}" "${cand}" \
                --baseline "${base}" \
                --heatmap-out "${OUT_DIR}/${kind}_heatmap.png" \
                --json-out "${json_out}" \
                ${DIFF_EXTRA_ARGS[@]+"${DIFF_EXTRA_ARGS[@]}"}
            RC=$?
            set -e
            merge_rc "${RC}" "${json_out}"
        else
            MISSING_BASELINES=$((MISSING_BASELINES + 1))
            json_out="${OUT_DIR}/${kind}_sanity.json"
            set +e
            python3 "${VISUAL_DIFF}" "${cand}" \
                --json-out "${json_out}" \
                ${DIFF_EXTRA_ARGS[@]+"${DIFF_EXTRA_ARGS[@]}"}
            RC=$?
            set -e
            merge_rc "${RC}" "${json_out}"
        fi
    done

    if [[ "${MISSING_BASELINES}" -gt 0 ]]; then
        HINT_CMD=".agents/scripts/preflight_uat.sh --scene \"${SCENE}\""
        [[ "${NO_RT}" -eq 1 ]] && HINT_CMD="${HINT_CMD} --no-rt"
        [[ -n "${CAMERA}" ]] && HINT_CMD="${HINT_CMD} --camera \"${CAMERA}\""
        [[ "${BASELINE_DIR}" != ".agents/baselines" ]] && HINT_CMD="${HINT_CMD} --baseline-dir \"${BASELINE_DIR}\""
        HINT_CMD="${HINT_CMD} --update-baseline"
        echo "[preflight_uat] NOTE: ${MISSING_BASELINES} baseline(s) missing under ${SCENE_BASELINE_DIR}/ (sanity check ran)."
        echo "[preflight_uat] To record golden baselines: ${HINT_CMD}"
    fi
fi

echo "[preflight_uat] Artifacts in ${OUT_DIR}/ (clean.png, ui.png, hdr.exr, capture.log)"

if [[ "${OVERALL_RC}" -eq 1 ]]; then
    echo "[preflight_uat] RESULT: FAIL (rc=1) — interactive GUI launch suppressed." >&2
    exit 1
elif [[ "${OVERALL_RC}" -eq 2 ]]; then
    echo "[preflight_uat] RESULT: WARN (rc=2) — inspect diff heatmaps in ${OUT_DIR}/ and run VLM rubric." >&2
    exit 2
fi

echo "[preflight_uat] RESULT: PASS (rc=0)"

if [[ "${LAUNCH_UI}" -eq 1 ]]; then
    if ! command -v setsid >/dev/null 2>&1; then
        echo "[preflight_uat] FAIL: --launch-ui requires 'setsid' on PATH." >&2
        exit 1
    fi
    if [[ -f "${PID_FILE}" ]]; then
        OLD_PID="$(cat "${PID_FILE}" 2>/dev/null || true)"
        if [[ -n "${OLD_PID}" && "${OLD_PID}" =~ ^[0-9]+$ ]] && kill -0 "${OLD_PID}" 2>/dev/null; then
            echo "[preflight_uat] NOTE: Previous UAT process PID ${OLD_PID} is still running (from ${PID_FILE})."
        fi
    fi
    rm -f "${PID_FILE}"
    DISPLAY="${UAT_DISPLAY}" setsid -f bash -c \
        'echo "$$" > "$1"; shift; exec "$@"' _ "${PID_FILE}" "${LIVE_CMD[@]}" \
        </dev/null >"${LIVE_LOG}" 2>&1

    # Wait briefly for PID file write
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if [[ -s "${PID_FILE}" ]]; then
            break
        fi
        sleep 0.05
    done
    if [[ -s "${PID_FILE}" ]]; then
        NEW_PID="$(cat "${PID_FILE}")"
        echo "[preflight_uat] Launched detached live GUI (PID=${NEW_PID}, DISPLAY=${UAT_DISPLAY}, log=${LIVE_LOG}, pidfile=${PID_FILE})."
    else
        echo "[preflight_uat] WARN: Detached GUI launched, but ${PID_FILE} not populated yet (check ${LIVE_LOG})." >&2
    fi
fi

exit 0
