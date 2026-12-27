#!/usr/bin/env python3
"""Pure-NumPy + Pillow Visual Oracle for usd_vulkan_engine Dual Visual UAT.

Strictly uses Python 3.9+ stdlib + numpy + PIL (Pillow) ONLY — zero scipy,
skimage, or cv2 imports.

Exit codes:
  0  PASS (sanity passed; if baseline provided, SSIM >= min_ssim and MAE <= max_mae)
  1  FAIL (unreadable/empty/black/flat candidate or baseline image, size mismatch,
           output write error, SSIM < fail_ssim, or WARN when --strict-warn is enabled)
  2  WARN (baseline provided: fail_ssim <= SSIM < min_ssim, or SSIM >= fail_ssim
           with MAE > max_mae; emits amplified diff heatmap for VLM rubric review)
  3  CLI usage / argument validation error (distinct from WARN rc=2)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
import time
from pathlib import Path
from typing import Any, Dict, List, NoReturn, Optional, Tuple

import numpy as np
from PIL import Image

VLM_RUBRIC_CRITERIA: List[Dict[str, str]] = [
    {
        "id": "geometry_integrity",
        "description": "Meshes, curves, volumes, and selection silhouettes are intact without missing faces, NaN holes, or exploded vertices.",
    },
    {
        "id": "lighting_gi_plausibility",
        "description": "Direct lighting, shadows, color bleeding, and indirect GI bounce look physically plausible with no firefly blowouts or black voids.",
    },
    {
        "id": "material_response",
        "description": "OpenPBR / MaterialX albedo, roughness, metalness, glass refraction, and normal details match scene expectations.",
    },
    {
        "id": "ui_layout_legibility",
        "description": "Floating ImGui panels are legible, non-overlapping, crisp, and accurately reflect selection/stats without obscuring key geometry.",
    },
    {
        "id": "artifact_absence",
        "description": "No banding, temporal ghosting, corrupted textures, NaN blocks, or outline contamination in pre-UI clean renders.",
    },
]

_INT16_MODES = frozenset({"I;16", "I;16B", "I;16L", "I;16N", "I"})
_ALPHA_MODES = frozenset({"RGBA", "LA", "PA", "RGBa"})


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def load_image_float(path: Path) -> Tuple[np.ndarray, Optional[np.ndarray], Dict[str, Any]]:
    """Load an image into float64 RGB [0,1] plus optional float64 alpha (H,W,1).

    Properly normalizes 16-bit integer PNGs (I;16 / I) by 65535.0 instead of
    clamping to 255 via PIL .convert('RGB'), and preserves alpha channels on
    RGBA/LA/PA images so alpha regressions are detected.
    """
    if not path.is_file():
        raise FileNotFoundError(f"Image file not found: {path}")
    file_bytes = path.stat().st_size
    if file_bytes == 0:
        raise ValueError(f"Image file is empty (0 bytes): {path}")

    with Image.open(path) as im:
        orig_mode = im.mode
        width, height = im.size
        if width <= 0 or height <= 0:
            raise ValueError(f"Invalid image dimensions {width}x{height}: {path}")

        alpha: Optional[np.ndarray] = None
        if orig_mode in _INT16_MODES:
            raw = np.asarray(im, dtype=np.float64)
            if not np.all(np.isfinite(raw)):
                raise ValueError(f"Non-finite pixel values detected in {path}")
            norm = np.clip(raw / 65535.0, 0.0, 1.0)
            rgb = np.repeat(norm[:, :, None], 3, axis=2)
        elif orig_mode == "F":
            raw = np.asarray(im, dtype=np.float64)
            if not np.all(np.isfinite(raw)):
                raise ValueError(f"Non-finite pixel values detected in {path}")
            norm = np.clip(raw, 0.0, 1.0)
            rgb = np.repeat(norm[:, :, None], 3, axis=2)
        elif orig_mode in _ALPHA_MODES or (orig_mode == "P" and "transparency" in im.info):
            rgba = np.asarray(im.convert("RGBA"), dtype=np.float64) / 255.0
            rgb = rgba[:, :, :3]
            alpha = rgba[:, :, 3:4]
        else:
            rgb = np.asarray(im.convert("RGB"), dtype=np.float64) / 255.0

    if not np.all(np.isfinite(rgb)) or (alpha is not None and not np.all(np.isfinite(alpha))):
        raise ValueError(f"Non-finite pixel values detected in {path}")

    luma = 0.2126 * rgb[:, :, 0] + 0.7152 * rgb[:, :, 1] + 0.0722 * rgb[:, :, 2]
    info: Dict[str, Any] = {
        "path": str(path),
        "mode": orig_mode,
        "has_alpha": alpha is not None,
        "bytes": file_bytes,
        "sha256": sha256_file(path),
        "width": int(width),
        "height": int(height),
        "mean_rgb": float(np.mean(rgb)),
        "std_rgb": float(np.std(rgb)),
        "mean_luma": float(np.mean(luma)),
        "min_val": float(np.min(rgb)),
        "max_val": float(np.max(rgb)),
    }
    if alpha is not None:
        info["alpha_min"] = float(np.min(alpha))
        info["alpha_max"] = float(np.max(alpha))
    return rgb, alpha, info


def _serialize_image_info(info: Dict[str, Any]) -> Dict[str, Any]:
    """Return a copy of image metadata with floating-point summary stats rounded for report output."""
    out = dict(info)
    for key in ("mean_rgb", "std_rgb", "mean_luma", "min_val", "max_val", "alpha_min", "alpha_max"):
        if key in out and isinstance(out[key], float):
            out[key] = round(out[key], 6)
    return out


def box_filter_2d(channel: np.ndarray, kernel_size: int) -> np.ndarray:
    """Exact 2D uniform box filter via integral images (pure NumPy)."""
    if kernel_size <= 1:
        return channel.astype(np.float64, copy=True)

    pad = kernel_size // 2
    padded = np.pad(channel, ((pad, pad), (pad, pad)), mode="reflect")

    cs_v = np.cumsum(padded, axis=0, dtype=np.float64)
    cs_v = np.vstack([np.zeros((1, padded.shape[1]), dtype=np.float64), cs_v])
    vert = cs_v[kernel_size:, :] - cs_v[:-kernel_size, :]

    cs_h = np.cumsum(vert, axis=1, dtype=np.float64)
    cs_h = np.hstack([np.zeros((vert.shape[0], 1), dtype=np.float64), cs_h])
    horiz = cs_h[:, kernel_size:] - cs_h[:, :-kernel_size]

    return horiz / float(kernel_size * kernel_size)


def compute_ssim_map(a: np.ndarray, b: np.ndarray, window: int = 11) -> Tuple[float, np.ndarray]:
    """Compute mean multi-channel SSIM and per-pixel (H, W) SSIM map using an 11x11 pure-NumPy box window."""
    h, w, channels = a.shape
    k = min(window, h, w)
    if k % 2 == 0:
        k = max(1, k - 1)

    c1 = 0.01 ** 2
    c2 = 0.03 ** 2

    channel_maps: List[np.ndarray] = []
    channel_scores: List[float] = []
    for ch in range(channels):
        x = a[:, :, ch]
        y = b[:, :, ch]
        if np.array_equal(x, y):
            channel_maps.append(np.ones((h, w), dtype=np.float64))
            channel_scores.append(1.0)
            continue
        mu_x = box_filter_2d(x, k)
        mu_y = box_filter_2d(y, k)
        mu_x2 = mu_x * mu_x
        mu_y2 = mu_y * mu_y
        mu_xy = mu_x * mu_y

        sig_x2 = np.maximum(box_filter_2d(x * x, k) - mu_x2, 0.0)
        sig_y2 = np.maximum(box_filter_2d(y * y, k) - mu_y2, 0.0)
        sig_xy = box_filter_2d(x * y, k) - mu_xy

        num = (2.0 * mu_xy + c1) * (2.0 * sig_xy + c2)
        den = (mu_x2 + mu_y2 + c1) * (sig_x2 + sig_y2 + c2)
        ssim_map = num / den
        channel_maps.append(ssim_map)
        channel_scores.append(float(np.clip(np.mean(ssim_map), -1.0, 1.0)))

    mean_map = np.mean(np.stack(channel_maps, axis=2), axis=2) if channels > 1 else channel_maps[0]
    return float(sum(channel_scores) / float(channels)), mean_map


def compute_ssim(a: np.ndarray, b: np.ndarray, window: int = 11) -> float:
    """Mean multi-channel structural similarity using an 11x11 pure-NumPy box window."""
    score, _ = compute_ssim_map(a, b, window=window)
    return score


def compute_worst_tile_metrics(
    ssim_map: np.ndarray,
    abs_diff: np.ndarray,
    tile_size: int = 32,
) -> Dict[str, Any]:
    """Find translation-invariant worst tile_size x tile_size SSIM and MAE via pure-NumPy 2D integral images."""
    h, w = ssim_map.shape
    th = max(1, min(tile_size, h))
    tw = max(1, min(tile_size, w))
    area = float(th * tw)

    def _window_means(grid_2d: np.ndarray) -> np.ndarray:
        cs = np.zeros((h + 1, w + 1), dtype=np.float64)
        cs[1:, 1:] = np.cumsum(np.cumsum(grid_2d, axis=0, dtype=np.float64), axis=1, dtype=np.float64)
        return (cs[th:, tw:] - cs[:-th, tw:] - cs[th:, :-tw] + cs[:-th, :-tw]) / area

    tile_ssim_grid = _window_means(ssim_map)
    mae_2d = np.mean(abs_diff, axis=2) if abs_diff.ndim == 3 else abs_diff
    tile_mae_grid = _window_means(mae_2d)

    min_s_idx = np.unravel_index(int(np.argmin(tile_ssim_grid)), tile_ssim_grid.shape)
    max_m_idx = np.unravel_index(int(np.argmax(tile_mae_grid)), tile_mae_grid.shape)

    return {
        "tile_size": int(min(th, tw)),
        "tile_height": int(th),
        "tile_width": int(tw),
        "worst_tile_ssim": float(np.clip(tile_ssim_grid[min_s_idx], -1.0, 1.0)),
        "worst_tile_ssim_xy": [int(min_s_idx[1]), int(min_s_idx[0])],
        "worst_tile_mae": float(max(0.0, tile_mae_grid[max_m_idx])),
        "worst_tile_mae_xy": [int(max_m_idx[1]), int(max_m_idx[0])],
    }


def save_diff_heatmap(
    candidate_rgb: np.ndarray,
    candidate_cmp: np.ndarray,
    baseline_cmp: np.ndarray,
    out_path: Path,
    gain: float = 5.0,
) -> None:
    """Save a gain-amplified difference heatmap overlaid on dimmed candidate RGB."""
    diff = np.abs(candidate_cmp - baseline_cmp)
    mag = np.clip(np.max(diff, axis=2) * gain, 0.0, 1.0)
    # Hot colormap: black -> red -> yellow -> white
    r = np.clip(mag * 2.0, 0.0, 1.0)
    g = np.clip(mag * 2.0 - 0.8, 0.0, 1.0)
    b = np.clip(mag * 3.0 - 2.0, 0.0, 1.0)
    heat = np.stack([r, g, b], axis=2)
    blended = np.clip(candidate_rgb * 0.35 + heat * 0.65, 0.0, 1.0)
    if out_path.is_dir():
        raise IsADirectoryError(f"Heatmap output path is a directory: {out_path}")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    save_kwargs = {"format": "PNG"} if not out_path.suffix else {}
    Image.fromarray(np.rint(blended * 255.0).astype(np.uint8), mode="RGB").save(out_path, **save_kwargs)


def _fmt_metric_against_threshold(value: float, threshold: float) -> str:
    """Format value to 6 decimals, widening precision if rounding masks a boundary miss."""
    s6 = f"{value:.6f}"
    t6 = f"{threshold:.6f}"
    if s6 == t6 and value != threshold:
        s9 = f"{value:.9f}"
        t9 = f"{threshold:.9f}"
        if s9 == t9:
            return f"{value:.12g}"
        return s9
    return s6


def check_sanity(
    info: Dict[str, Any],
    min_mean: float,
    min_std: float,
    label: str,
) -> List[str]:
    reasons: List[str] = []
    mean_rgb = float(info["mean_rgb"])
    std_rgb = float(info["std_rgb"])
    if mean_rgb < min_mean:
        reasons.append(
            f"{label} appears black/underexposed "
            f"(mean_rgb={_fmt_metric_against_threshold(mean_rgb, min_mean)} < {min_mean:.6f})"
        )
    if std_rgb < min_std:
        reasons.append(
            f"{label} appears flat/constant "
            f"(std_rgb={_fmt_metric_against_threshold(std_rgb, min_std)} < {min_std:.6f})"
        )
    return reasons


class _UsageErrorArgumentParser(argparse.ArgumentParser):
    """ArgumentParser whose CLI usage errors exit 3 (distinct from WARN rc=2)."""

    def error(self, message: str) -> NoReturn:
        self.print_usage(sys.stderr)
        self.exit(3, f"{self.prog}: error: {message}\n")


def parse_args(argv: Optional[List[str]] = None) -> argparse.Namespace:
    parser = _UsageErrorArgumentParser(
        description="Pure-NumPy/Pillow Visual Oracle (sanity gate + SSIM/MSE/MAE/PSNR + diff heatmap)."
    )
    parser.add_argument("candidate", type=Path, help="Candidate PNG/image path to evaluate.")
    parser.add_argument("--baseline", type=Path, default=None, help="Optional golden baseline PNG path.")
    parser.add_argument("--heatmap-out", type=Path, default=None, help="Optional path to write amplified diff heatmap PNG.")
    parser.add_argument("--json-out", type=Path, default=None, help="Optional path to write structured JSON report.")
    parser.add_argument("--json-stdout", action="store_true", help="Emit full JSON report on stdout instead of summary text.")
    parser.add_argument("--min-ssim", type=float, default=0.985, help="PASS threshold for SSIM (default: 0.985).")
    parser.add_argument("--fail-ssim", type=float, default=0.95, help="FAIL threshold for SSIM (default: 0.95).")
    parser.add_argument("--max-mae", type=float, default=0.015, help="PASS threshold for MAE in [0,1] (default: 0.015).")
    parser.add_argument("--tile-size", type=int, default=32, help="Localized artifact tile size in pixels (default: 32).")
    parser.add_argument(
        "--min-tile-ssim",
        type=float,
        default=0.50,
        help="PASS threshold for worst tile_size x tile_size RGB SSIM (default: 0.50).",
    )
    parser.add_argument(
        "--max-tile-mae",
        type=float,
        default=0.10,
        help="PASS threshold for worst tile_size x tile_size RGB MAE in [0,1] (default: 0.10).",
    )
    parser.add_argument("--min-mean", type=float, default=0.01, help="Sanity minimum mean RGB in [0,1] (default: 0.01).")
    parser.add_argument("--min-std", type=float, default=0.005, help="Sanity minimum RGB std-dev in [0,1] (default: 0.005).")
    parser.add_argument("--heatmap-gain", type=float, default=5.0, help="Diff amplification gain for heatmap (default: 5.0).")
    parser.add_argument("--strict-warn", action="store_true", help="Treat WARN (rc=2) as FAIL (rc=1).")
    args = parser.parse_args(argv)

    for flag_name, val in (
        ("--min-ssim", args.min_ssim),
        ("--fail-ssim", args.fail_ssim),
        ("--max-mae", args.max_mae),
        ("--min-tile-ssim", args.min_tile_ssim),
        ("--max-tile-mae", args.max_tile_mae),
        ("--min-mean", args.min_mean),
        ("--min-std", args.min_std),
        ("--heatmap-gain", args.heatmap_gain),
    ):
        if not math.isfinite(val):
            parser.error(f"{flag_name} must be a finite number (got {val!r})")

    if not (0.0 <= args.fail_ssim <= args.min_ssim <= 1.0):
        parser.error("Require 0.0 <= --fail-ssim <= --min-ssim <= 1.0")
    if not (0.0 <= args.min_tile_ssim <= 1.0):
        parser.error("Require 0.0 <= --min-tile-ssim <= 1.0")
    if args.tile_size < 1:
        parser.error("--tile-size must be >= 1")
    if args.max_mae < 0.0 or args.max_tile_mae < 0.0 or args.min_mean < 0.0 or args.min_std < 0.0 or args.heatmap_gain <= 0.0:
        parser.error("Thresholds must be non-negative and --heatmap-gain must be > 0")
    return args


def main(argv: Optional[List[str]] = None) -> int:
    t0 = time.monotonic()
    args = parse_args(argv)

    report: Dict[str, Any] = {
        "schema_version": 1,
        "status": "FAIL",
        "exit_code": 1,
        "candidate": None,
        "baseline": None,
        "metrics": None,
        "thresholds": {
            "min_ssim": args.min_ssim,
            "fail_ssim": args.fail_ssim,
            "max_mae": args.max_mae,
            "tile_size": args.tile_size,
            "min_tile_ssim": args.min_tile_ssim,
            "max_tile_mae": args.max_tile_mae,
            "min_mean": args.min_mean,
            "min_std": args.min_std,
            "strict_warn": bool(args.strict_warn),
        },
        "heatmap_path": None,
        "reasons": [],
        "vlm_rubric": {
            "required": False,
            "criteria": VLM_RUBRIC_CRITERIA,
        },
        "elapsed_sec": 0.0,
    }

    reasons: List[str] = []

    cand_info: Optional[Dict[str, Any]] = None
    try:
        cand_rgb, cand_alpha, cand_info = load_image_float(args.candidate)
        report["candidate"] = _serialize_image_info(cand_info)
    except Exception as exc:
        reasons.append(f"Candidate load error: {exc}")
        cand_rgb = None
        cand_alpha = None

    if cand_rgb is not None and cand_info is not None:
        reasons.extend(check_sanity(cand_info, args.min_mean, args.min_std, "Candidate"))

    status = "PASS"
    exit_code = 0

    if reasons:
        status = "FAIL"
        exit_code = 1
    elif args.baseline is not None:
        base_info: Optional[Dict[str, Any]] = None
        try:
            base_rgb, base_alpha, base_info = load_image_float(args.baseline)
            report["baseline"] = _serialize_image_info(base_info)
        except Exception as exc:
            reasons.append(f"Baseline load error: {exc}")
            base_rgb = None
            base_alpha = None
            status = "FAIL"
            exit_code = 1

        if base_rgb is not None and base_info is not None:
            base_sanity = check_sanity(base_info, args.min_mean, args.min_std, "Baseline")
            if base_sanity:
                reasons.extend(base_sanity)
                status = "FAIL"
                exit_code = 1
            elif cand_rgb.shape != base_rgb.shape:
                reasons.append(
                    f"Dimension mismatch: candidate={cand_rgb.shape[1]}x{cand_rgb.shape[0]} "
                    f"vs baseline={base_rgb.shape[1]}x{base_rgb.shape[0]}"
                )
                status = "FAIL"
                exit_code = 1
            else:
                # Primary image metrics are computed strictly on 3-channel RGB so opaque RGBA
                # captures (alpha=255 everywhere) suffer 0% threshold dilution.
                rgb_diff = np.abs(cand_rgb - base_rgb)
                rgb_mse = float(np.mean((cand_rgb - base_rgb) ** 2))
                rgb_mae = float(np.mean(rgb_diff))
                rgb_max_abs = float(np.max(rgb_diff))
                rgb_psnr_db: Optional[float] = (
                    None if rgb_mse == 0.0 else round(10.0 * math.log10(1.0 / rgb_mse), 4)
                )
                rgb_ssim, rgb_ssim_map = compute_ssim_map(cand_rgb, base_rgb, window=11)
                tile_stats = compute_worst_tile_metrics(rgb_ssim_map, rgb_diff, tile_size=args.tile_size)
                worst_tile_ssim = float(tile_stats["worst_tile_ssim"])
                worst_tile_mae = float(tile_stats["worst_tile_mae"])

                compare_alpha = (cand_alpha is not None) or (base_alpha is not None)
                alpha_ssim: Optional[float] = None
                alpha_mae: Optional[float] = None
                alpha_max_abs: Optional[float] = None
                if compare_alpha:
                    h, w, _ = cand_rgb.shape
                    c_a = cand_alpha if cand_alpha is not None else np.ones((h, w, 1), dtype=np.float64)
                    b_a = base_alpha if base_alpha is not None else np.ones((h, w, 1), dtype=np.float64)
                    cand_cmp = np.concatenate([cand_rgb, c_a], axis=2)
                    base_cmp = np.concatenate([base_rgb, b_a], axis=2)
                    alpha_diff = np.abs(c_a - b_a)
                    alpha_mse = float(np.mean((c_a - b_a) ** 2))
                    alpha_mae = float(np.mean(alpha_diff))
                    alpha_max_abs = float(np.max(alpha_diff))
                    alpha_ssim = compute_ssim(c_a, b_a, window=11)
                    effective_ssim = min(rgb_ssim, alpha_ssim)
                    effective_mae = max(rgb_mae, alpha_mae)
                    exact_match = (rgb_mse == 0.0) and (alpha_mse == 0.0)
                else:
                    cand_cmp = cand_rgb
                    base_cmp = base_rgb
                    effective_ssim = rgb_ssim
                    effective_mae = rgb_mae
                    exact_match = rgb_mse == 0.0

                metrics_dict: Dict[str, Any] = {
                    "channels_compared": int(cand_cmp.shape[2]),
                    "mse": round(rgb_mse, 8),
                    "mae": round(rgb_mae, 6),
                    "max_abs_diff": round(rgb_max_abs, 6),
                    "psnr_db": rgb_psnr_db,
                    "exact_match": exact_match,
                    "ssim": round(rgb_ssim, 6),
                    "effective_ssim": round(effective_ssim, 6),
                    "effective_mae": round(effective_mae, 6),
                    "tile_size": int(tile_stats["tile_size"]),
                    "worst_tile_ssim": round(worst_tile_ssim, 6),
                    "worst_tile_ssim_xy": tile_stats["worst_tile_ssim_xy"],
                    "worst_tile_mae": round(worst_tile_mae, 6),
                    "worst_tile_mae_xy": tile_stats["worst_tile_mae_xy"],
                }
                if compare_alpha and alpha_ssim is not None and alpha_mae is not None and alpha_max_abs is not None:
                    metrics_dict["alpha_ssim"] = round(alpha_ssim, 6)
                    metrics_dict["alpha_mae"] = round(alpha_mae, 6)
                    metrics_dict["alpha_max_abs_diff"] = round(alpha_max_abs, 6)
                report["metrics"] = metrics_dict

                if args.heatmap_out is not None:
                    try:
                        save_diff_heatmap(
                            cand_rgb, cand_cmp, base_cmp, args.heatmap_out, gain=args.heatmap_gain
                        )
                        report["heatmap_path"] = str(args.heatmap_out)
                    except (OSError, ValueError) as exc:
                        reasons.append(f"Failed to write heatmap '{args.heatmap_out}': {exc}")
                        status = "FAIL"
                        exit_code = 1

                if exit_code == 0:
                    tile_pass = (worst_tile_ssim >= args.min_tile_ssim) and (worst_tile_mae <= args.max_tile_mae)
                    if effective_ssim < args.fail_ssim:
                        status = "FAIL"
                        exit_code = 1
                        if rgb_ssim < args.fail_ssim:
                            reasons.append(
                                f"SSIM {_fmt_metric_against_threshold(rgb_ssim, args.fail_ssim)} "
                                f"< fail threshold {args.fail_ssim:.4f}"
                            )
                        if alpha_ssim is not None and alpha_ssim < args.fail_ssim:
                            reasons.append(
                                f"Alpha SSIM {_fmt_metric_against_threshold(alpha_ssim, args.fail_ssim)} "
                                f"< fail threshold {args.fail_ssim:.4f}"
                            )
                    elif effective_ssim >= args.min_ssim and effective_mae <= args.max_mae and tile_pass:
                        status = "PASS"
                        exit_code = 0
                    else:
                        status = "WARN"
                        exit_code = 1 if args.strict_warn else 2
                        if rgb_ssim < args.min_ssim:
                            reasons.append(
                                f"SSIM {_fmt_metric_against_threshold(rgb_ssim, args.min_ssim)} "
                                f"in WARN band [{args.fail_ssim:.4f}, {args.min_ssim:.4f})"
                            )
                        if alpha_ssim is not None and alpha_ssim < args.min_ssim:
                            reasons.append(
                                f"Alpha SSIM {_fmt_metric_against_threshold(alpha_ssim, args.min_ssim)} "
                                f"in WARN band [{args.fail_ssim:.4f}, {args.min_ssim:.4f})"
                            )
                        if rgb_mae > args.max_mae:
                            reasons.append(
                                f"MAE {_fmt_metric_against_threshold(rgb_mae, args.max_mae)} "
                                f"> pass threshold {args.max_mae:.4f}"
                            )
                        if alpha_mae is not None and alpha_mae > args.max_mae:
                            reasons.append(
                                f"Alpha MAE {_fmt_metric_against_threshold(alpha_mae, args.max_mae)} "
                                f"> pass threshold {args.max_mae:.4f}"
                            )
                        if worst_tile_ssim < args.min_tile_ssim:
                            sx, sy = tile_stats["worst_tile_ssim_xy"]
                            reasons.append(
                                f"Localized {tile_stats['tile_width']}x{tile_stats['tile_height']} tile SSIM "
                                f"{_fmt_metric_against_threshold(worst_tile_ssim, args.min_tile_ssim)} "
                                f"< threshold {args.min_tile_ssim:.4f} at ({sx},{sy})"
                            )
                        if worst_tile_mae > args.max_tile_mae:
                            mx, my = tile_stats["worst_tile_mae_xy"]
                            reasons.append(
                                f"Localized {tile_stats['tile_width']}x{tile_stats['tile_height']} tile MAE "
                                f"{_fmt_metric_against_threshold(worst_tile_mae, args.max_tile_mae)} "
                                f"> threshold {args.max_tile_mae:.4f} at ({mx},{my})"
                            )
                        report["vlm_rubric"]["required"] = True

    if status == "FAIL":
        report["vlm_rubric"]["required"] = True

    report["status"] = status
    report["exit_code"] = exit_code
    report["reasons"] = reasons
    report["elapsed_sec"] = round(time.monotonic() - t0, 4)

    serialized = json.dumps(report, indent=2, allow_nan=False) + "\n"
    if args.json_out is not None:
        try:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            args.json_out.write_text(serialized, encoding="utf-8")
        except OSError as exc:
            err_msg = f"Failed to write JSON report '{args.json_out}': {exc}"
            reasons.append(err_msg)
            status = "FAIL"
            exit_code = 1
            report["status"] = status
            report["exit_code"] = exit_code
            report["reasons"] = reasons
            report["vlm_rubric"]["required"] = True
            serialized = json.dumps(report, indent=2, allow_nan=False) + "\n"

    if args.json_stdout:
        sys.stdout.write(serialized)
    else:
        m = report["metrics"]
        if m is not None:
            psnr_str = "inf" if m["psnr_db"] is None else f"{m['psnr_db']:.2f}dB"
            alpha_str = ""
            if "alpha_ssim" in m and (m.get("alpha_mae", 0.0) > 0.0 or m["alpha_ssim"] < 1.0):
                alpha_str = f" alphaSSIM={m['alpha_ssim']:.6f} alphaMAE={m['alpha_mae']:.6f}"
            summary = (
                f"[visual_diff] {status} (rc={exit_code}) {args.candidate} vs {args.baseline} | "
                f"SSIM={m['ssim']:.6f} MAE={m['mae']:.6f} MSE={m['mse']:.8f} PSNR={psnr_str} "
                f"tileSSIM={m['worst_tile_ssim']:.6f} tileMAE={m['worst_tile_mae']:.6f}{alpha_str} "
                f"({report['elapsed_sec']:.3f}s)"
            )
        elif report["candidate"] is not None:
            c = report["candidate"]
            summary = (
                f"[visual_diff] {status} (rc={exit_code}) {args.candidate} (sanity-only) | "
                f"{c['width']}x{c['height']} mean={c['mean_rgb']:.4f} std={c['std_rgb']:.4f} "
                f"({report['elapsed_sec']:.3f}s)"
            )
        else:
            summary = f"[visual_diff] {status} (rc={exit_code}) {args.candidate}"
        print(summary)
        for r in reasons:
            print(f"  - {r}", file=sys.stderr if exit_code != 0 else sys.stdout)

    return exit_code


if __name__ == "__main__":
    sys.exit(main())
