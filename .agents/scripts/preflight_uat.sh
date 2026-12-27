#!/usr/bin/env bash
# Dual Visual Oracle Pre-Flight UAT runner for usd_vulkan_engine.
# Captures deterministic headless PNG/UI/EXR frames, verifies validationErrors=0
# (with visible warning when validation=OFF and strict --require-validation mode)
# and zero stray ./imgui.ini, evaluates pure-NumPy/PIL pixel metrics against
# gitignored local .agents/baselines/, and optionally launches the live GUI
# detached via setsid -f ONLY when --launch-ui is explicitly requested AND UAT passes.
set -euo pipefail

CALLER_PWD="$(pwd)"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
VISUAL_DIFF="${SCRIPT_DIR}/visual_diff.py"

DEFAULT_SCENE="data/scenes/01_cornell_box_gi.usda"
DEFAULT_FRAMES="24"
DEFAULT_UI_PANELS="stats,gi,outliner"
DEFAULT_SELECT_PRIM="/World/Geometry/TallBox"
DEFAULT_BASELINE_DIR=".agents/baselines"

SCENE="${DEFAULT_SCENE}"
SCENE_EXPLICIT=0
FRAMES="${DEFAULT_FRAMES}"
UAT_DISPLAY="${DISPLAY:-:1}"
UI_PANELS="${DEFAULT_UI_PANELS}"
SELECT_PRIM="${DEFAULT_SELECT_PRIM}"
BUILD_DIR=""
BASELINE_DIR="${DEFAULT_BASELINE_DIR}"
BASELINE_DIR_EXPLICIT=0
OUT_DIR=""
NO_RT=0
CAMERA=""
REQUIRE_VALIDATION=0
UPDATE_BASELINE=0
LAUNCH_UI=0
DRY_RUN=0
STRICT_WARN=0
MIN_SSIM=""
FAIL_SSIM=""
MAX_MAE=""
PID_FILE=""
LIVE_LOG=""

usage() {
    cat <<'EOF'
Usage: .agents/scripts/preflight_uat.sh [options]

Options:
  --scene <path>          USD scene path (default: data/scenes/01_cornell_box_gi.usda)
  --frames <N>            Headless convergence frames (default: 24)
  --display <display>     X11 DISPLAY value (default: ${DISPLAY:-:1})
  --ui-panels <csv>       Initial UI panels (default: stats,gi,outliner)
  --select-prim <path>    Initial selected prim (default: /World/Geometry/TallBox)
  --build-dir <dir>       Build directory (auto: local-release -> gcc15-release -> local-debug -> gcc15-debug;
                          with --require-validation: local-debug -> gcc15-debug -> local-release -> gcc15-release)
  --baseline-dir <dir>    Local gitignored baseline root (default: .agents/baselines)
  --out-dir <dir>         Capture output dir (default: ${XDG_RUNTIME_DIR:-/tmp/usd_vk_uat_<uid>}/uat_<slug>)
  --camera <spec>         Optional authored camera index/name/path
  --no-rt                 Run headless capture in non-RT fallback mode
  --require-validation    Prefer Debug builds (local-debug/gcc15-debug) and FAIL CLOSED if capture logs validation=OFF
  --min-ssim <float>      Override visual_diff.py PASS SSIM threshold (default: 0.985)
  --fail-ssim <float>     Override visual_diff.py FAIL SSIM threshold (default: 0.95)
  --max-mae <float>       Override visual_diff.py PASS MAE threshold (default: 0.015)
  --strict-warn           Treat visual_diff.py WARN (rc=2) as FAIL (rc=1)
  --update-baseline       Record validated clean.png & ui.png into local .agents/baselines/
  --launch-ui             Explicit opt-in: launch live interactive app detached via setsid -f
                          ONLY after headless capture + visual diff PASS, with post-launch liveness check
  --pid-file <path>       Override detached GUI PID file (default: <runtime_dir>/uat_<slug>.pid)
  --live-log <path>       Override detached GUI log file (default: <runtime_dir>/uat_<slug>.log)
  --dry-run               Print planned commands without executing capture or spawning GUI
  -h, --help              Show this help message and exit
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --scene)         [[ $# -ge 2 ]] || { echo "ERROR: --scene requires a value" >&2; exit 2; }; SCENE="$2"; SCENE_EXPLICIT=1; shift 2 ;;
        --scene=*)       SCENE="${1#*=}"; SCENE_EXPLICIT=1; shift ;;
        --frames)        [[ $# -ge 2 ]] || { echo "ERROR: --frames requires a value" >&2; exit 2; }; FRAMES="$2"; shift 2 ;;
        --frames=*)      FRAMES="${1#*=}"; shift ;;
        --display)       [[ $# -ge 2 ]] || { echo "ERROR: --display requires a value" >&2; exit 2; }; UAT_DISPLAY="$2"; shift 2 ;;
        --display=*)     UAT_DISPLAY="${1#*=}"; shift ;;
        --ui-panels)     [[ $# -ge 2 ]] || { echo "ERROR: --ui-panels requires a value" >&2; exit 2; }; UI_PANELS="$2"; shift 2 ;;
        --ui-panels=*)   UI_PANELS="${1#*=}"; shift ;;
        --select-prim)   [[ $# -ge 2 ]] || { echo "ERROR: --select-prim requires a value" >&2; exit 2; }; SELECT_PRIM="$2"; shift 2 ;;
        --select-prim=*) SELECT_PRIM="${1#*=}"; shift ;;
        --build-dir)     [[ $# -ge 2 ]] || { echo "ERROR: --build-dir requires a value" >&2; exit 2; }; BUILD_DIR="$2"; shift 2 ;;
        --build-dir=*)   BUILD_DIR="${1#*=}"; shift ;;
        --baseline-dir)  [[ $# -ge 2 ]] || { echo "ERROR: --baseline-dir requires a value" >&2; exit 2; }; BASELINE_DIR="$2"; BASELINE_DIR_EXPLICIT=1; shift 2 ;;
        --baseline-dir=*) BASELINE_DIR="${1#*=}"; BASELINE_DIR_EXPLICIT=1; shift ;;
        --out-dir)       [[ $# -ge 2 ]] || { echo "ERROR: --out-dir requires a value" >&2; exit 2; }; OUT_DIR="$2"; shift 2 ;;
        --out-dir=*)     OUT_DIR="${1#*=}"; shift ;;
        --camera)        [[ $# -ge 2 ]] || { echo "ERROR: --camera requires a value" >&2; exit 2; }; CAMERA="$2"; shift 2 ;;
        --camera=*)      CAMERA="${1#*=}"; shift ;;
        --min-ssim)      [[ $# -ge 2 ]] || { echo "ERROR: --min-ssim requires a value" >&2; exit 2; }; MIN_SSIM="$2"; shift 2 ;;
        --min-ssim=*)    MIN_SSIM="${1#*=}"; shift ;;
        --fail-ssim)     [[ $# -ge 2 ]] || { echo "ERROR: --fail-ssim requires a value" >&2; exit 2; }; FAIL_SSIM="$2"; shift 2 ;;
        --fail-ssim=*)   FAIL_SSIM="${1#*=}"; shift ;;
        --max-mae)       [[ $# -ge 2 ]] || { echo "ERROR: --max-mae requires a value" >&2; exit 2; }; MAX_MAE="$2"; shift 2 ;;
        --max-mae=*)     MAX_MAE="${1#*=}"; shift ;;
        --pid-file)      [[ $# -ge 2 ]] || { echo "ERROR: --pid-file requires a value" >&2; exit 2; }; PID_FILE="$2"; shift 2 ;;
        --pid-file=*)    PID_FILE="${1#*=}"; shift ;;
        --live-log)      [[ $# -ge 2 ]] || { echo "ERROR: --live-log requires a value" >&2; exit 2; }; LIVE_LOG="$2"; shift 2 ;;
        --live-log=*)    LIVE_LOG="${1#*=}"; shift ;;
        --no-rt)         NO_RT=1; shift ;;
        --require-validation) REQUIRE_VALIDATION=1; shift ;;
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

# Resolve caller-relative paths BEFORE `cd "${REPO_ROOT}"`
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
if [[ "${BASELINE_DIR_EXPLICIT}" -eq 1 ]]; then
    BASELINE_DIR="$(resolve_caller_path "${BASELINE_DIR}" 0)"
fi
if [[ -n "${OUT_DIR}" ]]; then
    OUT_DIR="$(resolve_caller_path "${OUT_DIR}" 0)"
fi
if [[ -n "${PID_FILE}" ]]; then
    PID_FILE="$(resolve_caller_path "${PID_FILE}" 0)"
fi
if [[ -n "${LIVE_LOG}" ]]; then
    LIVE_LOG="$(resolve_caller_path "${LIVE_LOG}" 0)"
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

# Auto-select engine binary (prefer Debug presets when --require-validation is set)
if [[ -n "${BUILD_DIR}" ]]; then
    ENGINE_BIN="${BUILD_DIR}/src/app/usd_vulkan_engine"
    if [[ ! -x "${ENGINE_BIN}" ]]; then
        echo "[preflight_uat] ERROR: Engine binary not executable at '${ENGINE_BIN}'." >&2
        exit 1
    fi
else
    if [[ "${REQUIRE_VALIDATION}" -eq 1 ]]; then
        CANDIDATE_BUILDS=(build/local-debug build/gcc15-debug build/local-release build/gcc15-release)
    else
        CANDIDATE_BUILDS=(build/local-release build/gcc15-release build/local-debug build/gcc15-debug)
    fi
    for candidate in "${CANDIDATE_BUILDS[@]}"; do
        if [[ -x "${candidate}/src/app/usd_vulkan_engine" ]]; then
            BUILD_DIR="${candidate}"
            ENGINE_BIN="${candidate}/src/app/usd_vulkan_engine"
            break
        fi
    done
    if [[ -z "${BUILD_DIR}" ]]; then
        echo "[preflight_uat] ERROR: No built usd_vulkan_engine found in build/{local-release,gcc15-release,local-debug,gcc15-debug}." >&2
        exit 1
    fi
fi

# Ensure local hermetic Vulkan validation layers are discoverable (highest SDK version first) when VK_ADD_LAYER_PATH is unset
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

# Derive collision-free baseline SLUG incorporating relative scene path, RT mode,
# camera, UI panels, and selected prim (default Cornell Box config keeps clean '01_cornell_box_gi')
SLUG="$(python3 - "${REPO_ROOT}" "${SCENE}" "${NO_RT}" "${CAMERA}" "${UI_PANELS}" "${SELECT_PRIM}" \
    "${DEFAULT_UI_PANELS}" "${DEFAULT_SELECT_PRIM}" <<'PY'
import hashlib, os, re, sys

repo_root, scene, no_rt, camera, ui_panels, select_prim, def_panels, def_prim = sys.argv[1:9]
abs_scene = os.path.abspath(scene)
abs_repo = os.path.abspath(repo_root)
try:
    rel = os.path.relpath(abs_scene, abs_repo).replace("\\", "/")
except ValueError:
    rel = abs_scene.replace("\\", "/")

is_top_level_scene = rel.startswith("data/scenes/") and ("/" not in rel[len("data/scenes/"):])
if rel.startswith("data/scenes/"):
    display_rel = rel[len("data/scenes/"):]
else:
    display_rel = rel

stem = os.path.splitext(display_rel)[0]
clean = lambda s: re.sub(r"[^A-Za-z0-9._-]+", "_", s).strip("_") or "scene"
parts = [clean(stem.replace("/", "__"))]
if no_rt == "1":
    parts.append("no_rt")
if camera:
    parts.append("cam_" + clean(camera))

needs_cfg_hash = (
    not is_top_level_scene
    or ui_panels != def_panels
    or select_prim != def_prim
)
if ui_panels != def_panels:
    parts.append("ui_" + clean(ui_panels or "none"))
if select_prim != def_prim:
    parts.append("sel_" + (clean(os.path.basename(select_prim)) if select_prim else "none"))
if needs_cfg_hash:
    digest = hashlib.sha256(
        f"{rel}|{no_rt}|{camera}|{ui_panels}|{select_prim}".encode("utf-8")
    ).hexdigest()[:8]
    parts.append(digest)

print("_".join(parts))
PY
)"

# Private per-user runtime directory (avoids predictable world-writable /tmp collisions/symlinks)
UAT_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/usd_vk_uat_$(id -u)}"
ensure_private_runtime_dir() {
    local d="$1"
    if [[ -L "${d}" ]]; then
        echo "[preflight_uat] FAIL: Refusing to use symlink runtime directory: ${d}" >&2
        exit 1
    fi
    if [[ ! -d "${d}" ]]; then
        mkdir -m 0700 -p "${d}"
    fi
    local owner_uid
    owner_uid="$(stat -c '%u' "${d}" 2>/dev/null || stat -f '%u' "${d}" 2>/dev/null || echo "")"
    if [[ -n "${owner_uid}" && "${owner_uid}" != "$(id -u)" ]]; then
        echo "[preflight_uat] FAIL: Runtime directory '${d}' is not owned by current user ($(id -u))." >&2
        exit 1
    fi
}

if [[ -z "${OUT_DIR}" ]]; then
    OUT_DIR="${UAT_RUNTIME_DIR}/uat_${SLUG}"
fi
if [[ -z "${PID_FILE}" ]]; then
    PID_FILE="${UAT_RUNTIME_DIR}/uat_${SLUG}.pid"
fi
if [[ -z "${LIVE_LOG}" ]]; then
    LIVE_LOG="${UAT_RUNTIME_DIR}/uat_${SLUG}.log"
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
    echo "  repo_root:          ${REPO_ROOT}"
    echo "  engine_bin:         ${ENGINE_BIN}"
    echo "  require_validation: ${REQUIRE_VALIDATION}"
    echo "  display:            ${UAT_DISPLAY}"
    echo "  slug:               ${SLUG}"
    echo "  out_dir:            ${OUT_DIR}"
    echo "  baseline_dir:       ${SCENE_BASELINE_DIR}"
    echo "  capture_cmd:        env -u LD_LIBRARY_PATH DISPLAY=${UAT_DISPLAY} ${CAPTURE_CMD[*]}"
    echo "  exr_validate:       pure-Python OpenEXR magic/header/dimensions/ZIP-scanline NaN/Inf & luminance check on ${HDR_EXR}"
    echo "  visual_diff:        python3 ${VISUAL_DIFF} ${CLEAN_PNG} [--baseline ${SCENE_BASELINE_DIR}/clean.png] ${DIFF_EXTRA_ARGS[*]:-}"
    if [[ "${UPDATE_BASELINE}" -eq 1 ]]; then
        echo "  update_base:        copy ${CLEAN_PNG} & ${UI_PNG} -> ${SCENE_BASELINE_DIR}/"
    fi
    if [[ "${LAUNCH_UI}" -eq 1 ]]; then
        echo "  launch_ui:          env -u LD_LIBRARY_PATH DISPLAY=${UAT_DISPLAY} setsid -f ${LIVE_CMD[*]} (pid -> ${PID_FILE}, log -> ${LIVE_LOG})"
    fi
    exit 0
fi

if [[ "${OUT_DIR}" == "${UAT_RUNTIME_DIR}"/* || "${PID_FILE}" == "${UAT_RUNTIME_DIR}"/* || "${LIVE_LOG}" == "${UAT_RUNTIME_DIR}"/* ]]; then
    ensure_private_runtime_dir "${UAT_RUNTIME_DIR}"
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
env -u LD_LIBRARY_PATH DISPLAY="${UAT_DISPLAY}" "${CAPTURE_CMD[@]}" >"${CAPTURE_LOG}" 2>&1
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

# Validate OpenEXR HDR artifact (magic bytes, header/version/flags, dataWindow vs clean.png,
# RGB/RGBA HALF/FLOAT channels, full scanline decompression for NONE/ZIPS/ZIP, 0 NaN/Inf, non-black HDR)
set +e
EXR_CHECK_OUT="$(python3 - "${HDR_EXR}" "${CLEAN_PNG}" <<'PY' 2>&1
import math
import pathlib
import struct
import sys
import zlib

import numpy as np
from PIL import Image

EXR_MAGIC = b"\x76\x2f\x31\x01"
COMP_NAMES = {
    0: "NONE",
    1: "RLE",
    2: "ZIPS",
    3: "ZIP",
    4: "PIZ",
    5: "PXR24",
    6: "B44",
    7: "B44A",
    8: "DWAA",
    9: "DWAB",
}
PTYPE_NAMES = {0: "UINT", 1: "HALF", 2: "FLOAT"}
PTYPE_DTYPES = {0: np.dtype("<u4"), 1: np.dtype("<f2"), 2: np.dtype("<f4")}


def fail(msg: str) -> None:
    print(f"[preflight_uat] FAIL: OpenEXR validation failed ({msg})", file=sys.stderr)
    sys.exit(1)


exr_path = pathlib.Path(sys.argv[1])
png_path = pathlib.Path(sys.argv[2])

try:
    with Image.open(png_path) as im:
        exp_w, exp_h = im.size
except Exception as exc:
    fail(f"cannot read clean PNG dimensions from {png_path}: {exc}")

try:
    data = exr_path.read_bytes()
except OSError as exc:
    fail(f"cannot read EXR file {exr_path}: {exc}")

if len(data) < 8:
    fail(f"file too small ({len(data)} bytes)")
if data[:4] != EXR_MAGIC:
    fail(f"invalid OpenEXR magic {data[:4].hex()} (expected 762f3101)")

ver_flags = struct.unpack_from("<I", data, 4)[0]
version = ver_flags & 0xFF
flags = ver_flags & ~0xFF
if version != 2:
    fail(f"unsupported OpenEXR version {version} (expected 2)")
if flags & ~0x400:
    fail(f"unsupported OpenEXR flags 0x{flags:06x} (expected single-part scanline image)")

# Parse OpenEXR header attributes
off = 8
attrs = {}
header_done = False
while off < len(data):
    end_n = data.find(b"\x00", off)
    if end_n == -1:
        fail("unterminated attribute name in EXR header")
    name = data[off:end_n].decode("ascii", errors="replace")
    off = end_n + 1
    if not name:
        header_done = True
        break
    end_t = data.find(b"\x00", off)
    if end_t == -1:
        fail(f"unterminated attribute type for '{name}'")
    atype = data[off:end_t].decode("ascii", errors="replace")
    off = end_t + 1
    if off + 4 > len(data):
        fail(f"truncated attribute size for '{name}'")
    asize = struct.unpack_from("<I", data, off)[0]
    off += 4
    if off + asize > len(data):
        fail(f"truncated attribute payload for '{name}' (need {asize}B)")
    attrs[name] = (atype, data[off : off + asize])
    off += asize

if not header_done:
    fail("missing EXR header null terminator")

# Validate dataWindow dimensions
dw = attrs.get("dataWindow")
if not dw or dw[0] != "box2i" or len(dw[1]) != 16:
    fail("missing or malformed 'dataWindow' attribute")
x0, y0, x1, y1 = struct.unpack("<iiii", dw[1])
width = x1 - x0 + 1
height = y1 - y0 + 1
if width <= 0 or height <= 0:
    fail(f"non-positive dataWindow dimensions {width}x{height}")
if width != exp_w or height != exp_h:
    fail(f"dataWindow {width}x{height} does not match clean.png {exp_w}x{exp_h}")

# Validate channels (require R, G, B in HALF or FLOAT; optional A)
ch_attr = attrs.get("channels")
if not ch_attr or ch_attr[0] != "chlist":
    fail("missing or malformed 'channels' attribute")
ch_raw = ch_attr[1]
channels = []
p = 0
while p < len(ch_raw):
    end_c = ch_raw.find(b"\x00", p)
    if end_c == -1:
        fail("unterminated channel name in 'channels' chlist")
    cname = ch_raw[p:end_c].decode("ascii", errors="replace")
    p = end_c + 1
    if not cname:
        break
    if p + 16 > len(ch_raw):
        fail(f"truncated channel descriptor for '{cname}'")
    ptype, plin, _r0, _r1, _r2, xs, ys = struct.unpack_from("<iBBBBii", ch_raw, p)
    p += 16
    if ptype not in PTYPE_DTYPES:
        fail(f"unknown pixel type {ptype} on channel '{cname}'")
    if xs != 1 or ys != 1:
        fail(f"unsupported subsampling ({xs},{ys}) on channel '{cname}'")
    channels.append((cname, ptype))

ch_map = {c[0]: c[1] for c in channels}
for req_ch in ("R", "G", "B"):
    if req_ch not in ch_map:
        fail(f"missing required RGB channel '{req_ch}' (found {sorted(ch_map.keys())})")
    if ch_map[req_ch] not in (1, 2):
        fail(f"channel '{req_ch}' has non-floating pixel type {PTYPE_NAMES.get(ch_map[req_ch], ch_map[req_ch])}")
if "A" in ch_map and ch_map["A"] not in (1, 2):
    fail(f"channel 'A' has non-floating pixel type {PTYPE_NAMES.get(ch_map['A'], ch_map['A'])}")

# Validate compression
comp_attr = attrs.get("compression")
if not comp_attr or comp_attr[0] != "compression" or len(comp_attr[1]) != 1:
    fail("missing or malformed 'compression' attribute")
comp = comp_attr[1][0]
if comp not in (0, 2, 3):
    fail(f"unsupported OpenEXR compression {COMP_NAMES.get(comp, comp)} for scanline pixel verification")

lines_per_block = 16 if comp == 3 else 1
num_chunks = (height + lines_per_block - 1) // lines_per_block
offset_table_bytes = num_chunks * 8
if off + offset_table_bytes > len(data):
    fail(f"truncated scanline offset table (need {offset_table_bytes}B)")
offsets = struct.unpack_from(f"<{num_chunks}Q", data, off)

bytes_per_pixel = sum(PTYPE_DTYPES[pt].itemsize for _, pt in channels)
seen_rows = np.zeros(height, dtype=bool)

non_finite_count = 0
luma_sum = 0.0
luma_sq_sum = 0.0
min_rgb = math.inf
max_rgb = -math.inf

for chunk_idx, chunk_off in enumerate(offsets):
    if chunk_off + 8 > len(data):
        fail(f"chunk {chunk_idx} offset {chunk_off} out of bounds")
    cy, packed_size = struct.unpack_from("<ii", data, chunk_off)
    if packed_size < 0 or chunk_off + 8 + packed_size > len(data):
        fail(f"chunk {chunk_idx} packed_size={packed_size} out of bounds")
    if cy < y0 or cy > y1:
        fail(f"chunk {chunk_idx} scanline y={cy} outside dataWindow [{y0}, {y1}]")

    lines_in_block = min(lines_per_block, (y1 + 1) - cy)
    expected_raw = lines_in_block * width * bytes_per_pixel
    payload = data[chunk_off + 8 : chunk_off + 8 + packed_size]

    if comp == 0:
        if packed_size != expected_raw:
            fail(f"chunk {chunk_idx} uncompressed size {packed_size} != expected {expected_raw}")
        raw = payload
    else:
        if packed_size > expected_raw:
            fail(f"chunk {chunk_idx} compressed size {packed_size} > raw size {expected_raw}")
        if packed_size < expected_raw:
            try:
                dec = zlib.decompress(payload)
            except zlib.error as exc:
                fail(f"chunk {chunk_idx} zlib decompress error: {exc}")
            if len(dec) != expected_raw:
                fail(f"chunk {chunk_idx} decompressed size {len(dec)} != expected {expected_raw}")
            # Inverse OpenEXR ZIP predictor + byte-deinterleave
            arr = np.frombuffer(dec, dtype=np.uint8).astype(np.int32)
            deltas = np.empty_like(arr)
            deltas[0] = arr[0]
            deltas[1:] = arr[1:] - 128
            pred = (np.cumsum(deltas) & 0xFF).astype(np.uint8)
            half = (len(pred) + 1) // 2
            reordered = np.empty_like(pred)
            reordered[0::2] = pred[:half]
            reordered[1::2] = pred[half:]
            raw = reordered.tobytes()
        else:
            raw = payload

    pos = 0
    for row_i in range(lines_in_block):
        row_idx = (cy - y0) + row_i
        if seen_rows[row_idx]:
            fail(f"duplicate scanline y={cy + row_i}")
        seen_rows[row_idx] = True

        row_ch = {}
        for cname, ptype in channels:
            dt = PTYPE_DTYPES[ptype]
            nbytes = width * dt.itemsize
            vals = np.frombuffer(raw, dtype=dt, count=width, offset=pos)
            pos += nbytes
            if ptype in (1, 2):
                fvals = vals.astype(np.float64, copy=False)
                non_finite_count += int(np.count_nonzero(~np.isfinite(fvals)))
                if cname in ("R", "G", "B"):
                    row_ch[cname] = fvals

        r_row, g_row, b_row = row_ch["R"], row_ch["G"], row_ch["B"]
        if non_finite_count == 0:
            luma_row = 0.2126 * r_row + 0.7152 * g_row + 0.0722 * b_row
            luma_sum += float(np.sum(luma_row))
            luma_sq_sum += float(np.sum(luma_row * luma_row))
            min_rgb = min(min_rgb, float(np.min(r_row)), float(np.min(g_row)), float(np.min(b_row)))
            max_rgb = max(max_rgb, float(np.max(r_row)), float(np.max(g_row)), float(np.max(b_row)))

if not bool(np.all(seen_rows)):
    missing = int(np.count_nonzero(~seen_rows))
    fail(f"missing {missing} scanline(s) out of {height}")

if non_finite_count > 0:
    fail(f"detected {non_finite_count} non-finite (NaN/Inf) pixel value(s) in linear HDR EXR")

px_count = float(width * height)
mean_luma = luma_sum / px_count
var_luma = max(0.0, (luma_sq_sum / px_count) - (mean_luma * mean_luma))
std_luma = math.sqrt(var_luma)

if mean_luma <= 1e-4:
    fail(f"HDR EXR appears black/zeroed (mean_luma={mean_luma:.6f} <= 0.0001)")
if std_luma <= 1e-5:
    fail(f"HDR EXR appears flat/constant (std_luma={std_luma:.6f} <= 0.00001)")

ch_label = "".join(c[0] for c in channels)
rgb_types = sorted({PTYPE_NAMES[ch_map[c]] for c in ("R", "G", "B")})
print(
    f"[preflight_uat] HDR EXR OK: {width}x{height} channels={ch_label} "
    f"type={'/'.join(rgb_types)} comp={COMP_NAMES[comp]} nonFinite=0 "
    f"meanLum={mean_luma:.6f} stdLum={std_luma:.6f} range=[{min_rgb:.4f}, {max_rgb:.4f}]"
)
PY
)"
EXR_RC=$?
set -e
if [[ "${EXR_RC}" -ne 0 ]]; then
    echo "${EXR_CHECK_OUT}" >&2
    exit 1
fi
echo "${EXR_CHECK_OUT}"

# Fail closed if Vulkan validation errors occurred (including Khronos teardown VUIDs after [Diagnostics])
if ! grep -q "validationErrors=0" "${CAPTURE_LOG}"; then
    echo "[preflight_uat] FAIL: Capture log did not report validationErrors=0!" >&2
    grep -iE "validation|Diagnostics|VUID-|\[error\]" "${CAPTURE_LOG}" | tail -n 30 >&2 || tail -n 30 "${CAPTURE_LOG}" >&2
    exit 1
fi
set +e
python3 - "${CAPTURE_LOG}" <<'PY'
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
        echo "[preflight_uat] FAIL: Vulkan validation error(s) detected in capture log!" >&2
    else
        echo "[preflight_uat] FAIL: Validation log scanner failed unexpectedly (rc=${SCAN_RC})!" >&2
    fi
    grep -iE "validation|Diagnostics|VUID-|SYNC-HAZARD-|UNASSIGNED-|GPUAV-|hazard detected|\[error\]" "${CAPTURE_LOG}" | tail -n 30 >&2 || tail -n 30 "${CAPTURE_LOG}" >&2
    exit 1
fi

# Detect whether Vulkan validation layers were actually active (validation=ON vs validation=OFF)
VALIDATION_ACTIVE=0
if grep -qE "VulkanContext:.*\(validation=ON\)|Application initialized:.*\(validation=on," "${CAPTURE_LOG}"; then
    VALIDATION_ACTIVE=1
fi
if [[ "${VALIDATION_ACTIVE}" -eq 0 ]]; then
    if [[ "${REQUIRE_VALIDATION}" -eq 1 ]]; then
        echo "[preflight_uat] FAIL: --require-validation set, but capture ran with Vulkan validation inactive (validation=OFF)." >&2
        echo "[preflight_uat] Build/use a Debug preset (local-debug / gcc15-debug) or pass -DUSD_VULKAN_ENGINE_VALIDATION=ON." >&2
        exit 1
    fi
    echo "[preflight_uat] WARN: Capture ran without active Vulkan validation layers (validation=OFF); pass --require-validation with a Debug build to verify live validation layers." >&2
else
    echo "[preflight_uat] Vulkan validation layers: ACTIVE (validation=ON, validationErrors=0)"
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
        [[ "${FRAMES}" != "${DEFAULT_FRAMES}" ]] && HINT_CMD="${HINT_CMD} --frames ${FRAMES}"
        [[ "${UI_PANELS}" != "${DEFAULT_UI_PANELS}" ]] && HINT_CMD="${HINT_CMD} --ui-panels \"${UI_PANELS}\""
        [[ "${SELECT_PRIM}" != "${DEFAULT_SELECT_PRIM}" ]] && HINT_CMD="${HINT_CMD} --select-prim \"${SELECT_PRIM}\""
        [[ "${NO_RT}" -eq 1 ]] && HINT_CMD="${HINT_CMD} --no-rt"
        [[ -n "${CAMERA}" ]] && HINT_CMD="${HINT_CMD} --camera \"${CAMERA}\""
        [[ "${REQUIRE_VALIDATION}" -eq 1 ]] && HINT_CMD="${HINT_CMD} --require-validation"
        [[ "${BASELINE_DIR}" != "${DEFAULT_BASELINE_DIR}" ]] && HINT_CMD="${HINT_CMD} --baseline-dir \"${BASELINE_DIR}\""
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
    for guarded_path in "${PID_FILE}" "${LIVE_LOG}"; do
        if [[ -L "${guarded_path}" ]]; then
            echo "[preflight_uat] FAIL: Refusing to clobber symlink path: ${guarded_path}" >&2
            exit 1
        fi
        mkdir -p "$(dirname "${guarded_path}")"
    done

    if [[ -f "${PID_FILE}" ]]; then
        OLD_PID="$(cat "${PID_FILE}" 2>/dev/null || true)"
        if [[ -n "${OLD_PID}" && "${OLD_PID}" =~ ^[0-9]+$ ]] && kill -0 "${OLD_PID}" 2>/dev/null; then
            echo "[preflight_uat] NOTE: Previous UAT process PID ${OLD_PID} is still running (from ${PID_FILE})."
        fi
    fi
    rm -f "${PID_FILE}" "${LIVE_LOG}"
    (umask 077; : > "${LIVE_LOG}")

    env -u LD_LIBRARY_PATH DISPLAY="${UAT_DISPLAY}" setsid -f bash -c \
        'umask 077; echo "$$" > "$1"; shift; exec "$@"' _ "${PID_FILE}" "${LIVE_CMD[@]}" \
        </dev/null >"${LIVE_LOG}" 2>&1

    # Wait briefly for PID file population
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if [[ -s "${PID_FILE}" ]]; then
            break
        fi
        sleep 0.05
    done
    if [[ ! -s "${PID_FILE}" ]]; then
        echo "[preflight_uat] FAIL: Detached GUI did not write PID file (${PID_FILE})." >&2
        tail -n 30 "${LIVE_LOG}" >&2 || true
        exit 1
    fi

    NEW_PID="$(cat "${PID_FILE}")"
    # Post-launch liveness verification: catch immediate crash/segfault/bad-arg exit
    sleep 0.35
    IS_ALIVE=0
    if [[ "${NEW_PID}" =~ ^[0-9]+$ ]] && kill -0 "${NEW_PID}" 2>/dev/null; then
        PROC_STATE=""
        if [[ -r "/proc/${NEW_PID}/stat" ]]; then
            PROC_STATE="$(sed 's/.*) //' "/proc/${NEW_PID}/stat" 2>/dev/null | awk '{print $1}' || true)"
        fi
        if [[ "${PROC_STATE}" != "Z" ]]; then
            IS_ALIVE=1
        fi
    fi
    if [[ "${IS_ALIVE}" -ne 1 ]]; then
        echo "[preflight_uat] FAIL: Detached GUI process PID=${NEW_PID} exited immediately after launch!" >&2
        tail -n 40 "${LIVE_LOG}" >&2 || true
        rm -f "${PID_FILE}"
        exit 1
    fi

    echo "[preflight_uat] Launched detached live GUI (PID=${NEW_PID}, alive=OK, DISPLAY=${UAT_DISPLAY}, log=${LIVE_LOG}, pidfile=${PID_FILE})."
fi

exit 0
