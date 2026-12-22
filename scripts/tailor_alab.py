#!/usr/bin/env python3
"""
Reproducible ASWF ALab Asset Tailoring Pipeline for usd_vulkan_engine.

Tailors pristine ASWF ALab datasets (Stage A `alab_techvars` 1K EXR or Stage B
`alab_full` 4K Texture Pack + 18 GiB `baked_procedurals` fur/cloth) into a
VRAM-safe, color-accurate, non-destructive USD assembly targeting real-time
Vulkan rendering on 10 GiB GPUs (e.g. NVIDIA RTX 3080, <= 2.5 GiB texture VRAM).

Key capabilities:
  - Never modifies source directories (`alab_techvars/` or `alab_full/`).
  - Hardlinks untouched geometry/animation/preview assets (0 extra disk bytes
    on same filesystem; falls back to copy cross-device) with real directory
    inodes so OpenUSD relative path resolution stays strictly inside `--output`.
  - Hardware block-compressed DDS (DX10) output directly consumed by
    `TextureManager::loadCompressedFile` with zero CPU decompression:
      * `surfaceColor` -> ACEScg (AP1) -> Linear Rec.709 -> sRGB, flipped V,
        linear-space mipchain, BC7_UNORM_SRGB (DXGI 99, 1 byte/px).
      * `ntu` (normal) -> ringing clamped, unit-renormalized per mip, flipped V,
        BC7_UNORM (DXGI 98, 1 byte/px).
      * `roughness`, `metallic`, `opacity`, `ao` -> clamped [0,1], flipped V,
        linear mipchain, BC4_UNORM (DXGI 80, 0.5 byte/px).
      * `DomeLight` HDRI (`nuke_texture_export.exr`, 8000x4000) -> ACEScg ->
        Linear Rec.709, 2048x1024, unflipped equirectangular, full mipchain,
        BC6H_UF16 (DXGI 95, 2.67 MiB VRAM total).
      * `ior` -> clean 128x128 scanline FP16 scalar EXR (clamped >= 1.0).
  - Hero-aware resolution tiering (`--tier realtime` vs `--tier hero`) that
    never upscales beyond source dimensions.
  - Density-calibrated `UsdGeomBasisCurves` tailoring for Stage B
    `baked_procedurals/` (`Alfro` fur & `Weave` cloth) across frames 1004..1057
    with `width * sqrt(stride)` volume compensation.
  - Emits two clean entry stages (`entry_tailored_realtime.usda` and
    `entry_tailored_no_fur.usda`), excludes all 3DGS splat files, and runs
    built-in OpenUSD + OpenImageIO DDS + `usdchecker` verification.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import ctypes
import glob
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

HYTHON_DEFAULT = "/opt/hfs22.0.508/bin/hython"
USDCHECKER_DEFAULT = "/opt/hfs22.0.508/bin/usdchecker"
GCC15_DEFAULT = "/opt/rh/gcc-toolset-15/root/usr/bin/g++"


def ensure_hython_runtime() -> None:
    """Re-exec under Houdini's hython (OpenUSD + OIIO + numpy) if needed."""
    try:
        import numpy  # noqa: F401
        import OpenImageIO  # noqa: F401
        from pxr import Sdf, Usd  # noqa: F401
        return
    except ImportError:
        if os.path.exists(HYTHON_DEFAULT) and os.path.realpath(sys.executable) != os.path.realpath(HYTHON_DEFAULT):
            os.execv(HYTHON_DEFAULT, [HYTHON_DEFAULT] + sys.argv)
        raise


ensure_hython_runtime()

import numpy as np  # noqa: E402
import OpenImageIO as oiio  # noqa: E402
from pxr import Gf, Sdf, Tf, Usd, UsdGeom, UsdLux, UsdShade, Vt  # noqa: E402


# ============================================================================
# Native C++20 BC7 / BC4 / BC6H DDS DX10 Encoder Loader
# ============================================================================

def compile_and_load_bc_encoder() -> ctypes.CDLL:
    """Compile scripts/bc_encode.cpp once into /tmp cache and load via ctypes."""
    script_dir = Path(__file__).resolve().parent
    cpp_path = script_dir / "bc_encode.cpp"
    if not cpp_path.is_file():
        raise FileNotFoundError(f"Missing C++ block encoder source: {cpp_path}")

    src_hash = hashlib.sha256(cpp_path.read_bytes()).hexdigest()[:12]
    so_path = Path(f"/tmp/usd_vk_bc_encode_{src_hash}.so")

    if not so_path.is_file():
        cxx = GCC15_DEFAULT if os.path.isfile(GCC15_DEFAULT) else (shutil.which("g++") or "g++")
        tmp_so = Path(f"/tmp/usd_vk_bc_encode_{src_hash}.{os.getpid()}.so")
        cmd = [
            cxx, "-O3", "-march=native", "-std=c++20",
            "-Wall", "-Wextra", "-shared", "-fPIC",
            str(cpp_path), "-o", str(tmp_so),
        ]
        print(f"[bc_encode] Compiling {cpp_path.name} -> {so_path} ({cxx}) ...")
        subprocess.run(cmd, check=True)
        os.replace(tmp_so, so_path)

    lib = ctypes.CDLL(str(so_path))
    lib.bc_encode_dds_bc7.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p,
        ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    ]
    lib.bc_encode_dds_bc7.restype = ctypes.c_int

    lib.bc_encode_dds_bc4.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p,
        ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int,
        ctypes.c_int,
    ]
    lib.bc_encode_dds_bc4.restype = ctypes.c_int

    lib.bc_encode_dds_bc6h.argtypes = [
        ctypes.c_char_p, ctypes.c_void_p,
        ctypes.c_int, ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int,
        ctypes.c_int, ctypes.c_int,
    ]
    lib.bc_encode_dds_bc6h.restype = ctypes.c_int
    return lib


# ============================================================================
# Hero-Aware Resolution Tiering & VRAM Math
# ============================================================================

HERO_PROP_EXACT_PREFIXES = (
    "structure_",
    "furniture_",
    "decor_choko_experiment",
    "decor_pitch_experiment",
    "electronics_oscilloscope",
    "electronics_tesla_coil",
    "electronics_portable_tv",
    "electronics_turntable",
    "electronics_audio_generator",
    "chemistry_microscope",
    "plant_choko_",
    "decor_blender",
    "decor_hair_dryer_torch",
    "decor_flask_pump",
    "decor_toolbox",
    "decor_medical_screen",
    "tool_oxy_torch",
    "tool_magnifying_lamp",
)

CLUTTER_PREFIXES = (
    "proc_",
    "stationary_",
    "book_",
    "books_",
    "toy_",
    "vegetation_",
    "construction_",
    "test202009demo",
    "decor_plastic_label",
    "tool_bolt",
    "tool_nail",
    "tool_screw",
    "tool_washer",
    "tool_nut",
)


def classify_entity_class(entity_name: str) -> str:
    low = entity_name.lower()
    if low.startswith(("stoat", "hinge", "lab_remi")):
        return "character"
    if low.startswith(CLUTTER_PREFIXES):
        return "clutter"
    if low.startswith(HERO_PROP_EXACT_PREFIXES):
        return "hero_set"
    return "midground"


# Target resolution table: (tier_preset, entity_class) -> {slot: target_dim}
RESOLUTION_POLICY: Dict[Tuple[str, str], Dict[str, int]] = {
    # realtime preset: <= 1.9 GiB active GPU VRAM (crisp 1K characters + 1K architecture/hero props)
    ("realtime", "character"): {
        "surfaceColor": 1024, "ntu": 1024,
        "roughness": 1024, "metallic": 1024, "opacity": 1024, "ao": 512, "ior": 128,
    },
    ("realtime", "hero_set"): {
        "surfaceColor": 1024, "ntu": 1024,
        "roughness": 512, "metallic": 512, "opacity": 512, "ao": 512, "ior": 128,
    },
    ("realtime", "midground"): {
        "surfaceColor": 512, "ntu": 512,
        "roughness": 512, "metallic": 512, "opacity": 512, "ao": 256, "ior": 128,
    },
    ("realtime", "clutter"): {
        "surfaceColor": 256, "ntu": 256,
        "roughness": 256, "metallic": 256, "opacity": 512, "ao": 256, "ior": 128,
    },
    # hero preset: <= 2.40 GiB active GPU VRAM (2K BC7 hero characters sourced from 4K Texture Pack!)
    ("hero", "character"): {
        "surfaceColor": 2048, "ntu": 2048,
        "roughness": 512, "metallic": 512, "opacity": 1024, "ao": 512, "ior": 128,
    },
    ("hero", "hero_set"): {
        "surfaceColor": 1024, "ntu": 1024,
        "roughness": 512, "metallic": 512, "opacity": 512, "ao": 512, "ior": 128,
    },
    ("hero", "midground"): {
        "surfaceColor": 512, "ntu": 512,
        "roughness": 512, "metallic": 512, "opacity": 512, "ao": 256, "ior": 128,
    },
    ("hero", "clutter"): {
        "surfaceColor": 256, "ntu": 256,
        "roughness": 256, "metallic": 256, "opacity": 512, "ao": 256, "ior": 128,
    },
}

ACTIVE_GPU_SLOTS = {"surfaceColor", "ntu", "roughness", "metallic", "opacity", "emissive", "DomeLight"}


def classify_texture_slot(filename: str) -> Optional[str]:
    """Identify ALab texture semantic slot from EXR filename."""
    low = filename.lower()
    if low == "nuke_texture_export.exr":
        return "DomeLight"
    # Match *_<slot>.<UDIM>.exr or *_<slot>.exr (including baked_procedurals BaseColor maps)
    for slot in ("surfaceColor", "ntu", "roughness", "metallic", "opacity", "ao", "ior", "emissive"):
        if re.search(rf"_{slot.lower()}(?:\.\d{{4}}|\.<udim>)?\.exr$", low):
            return slot
    if re.search(r"_basecolor(?:\.\d{4}|\.<udim>)?\.exr$", low):
        return "surfaceColor"
    return None


def compute_compressed_vram_bytes(width: int, height: int, block_bytes: int) -> int:
    """Exact mipmapped Vulkan block-compressed VRAM bytes (matches TextureManager)."""
    total = 0
    w, h = max(1, width), max(1, height)
    while True:
        bx = (w + 3) // 4
        by = (h + 3) // 4
        total += bx * by * block_bytes
        if w == 1 and h == 1:
            break
        w = max(1, w >> 1)
        h = max(1, h >> 1)
    return total


def is_excluded_splat_path(rel_path: str) -> bool:
    """Exclude all 3D Gaussian Splat files (policy: 0 3DGS assets in tailored output)."""
    low = rel_path.lower().replace("\\", "/")
    name = os.path.basename(low)
    if "splat" in name or "gaussiansplat" in low:
        return True
    if name.endswith(".ply") and "extras/" in low:
        return True
    return False


# ============================================================================
# EXR Reading Helpers (All 4 ALab Channel Conventions + Mip-Aware Fast Read)
# ============================================================================

def extract_channels_for_slot(arr: np.ndarray, channel_names: Tuple[str, ...], want_rgb: bool) -> np.ndarray:
    """
    Map ALab's EXR channel conventions cleanly to contiguous float32:
      - ('rgb.R',)                      -> scalar (H, W)
      - ('rgb.R', 'rgb.G', 'rgb.B')     -> RGB (H, W, 3)
      - ('R', 'G', 'B', 'A')            -> RGB/RGBA or scalar R
      - ('R', 'G', 'B')                 -> RGB (H, W, 3)
    """
    if arr.ndim == 2:
        arr = arr[:, :, np.newaxis]

    def find_idx(targets: Tuple[str, ...]) -> int:
        # Pass 1: unlayered exact match
        for i, ch in enumerate(channel_names):
            if "." not in ch and ch.lower() in targets:
                return i
        # Pass 2: layered suffix match (e.g. rgb.R -> r)
        for i, ch in enumerate(channel_names):
            leaf = ch.rsplit(".", 1)[-1].lower()
            if leaf in targets:
                return i
        return -1

    idx_r = find_idx(("r", "red"))
    idx_g = find_idx(("g", "green"))
    idx_b = find_idx(("b", "blue"))
    idx_y = find_idx(("y", "luma", "luminance"))

    if not want_rgb:
        c = idx_r if idx_r >= 0 else (idx_y if idx_y >= 0 else 0)
        return np.ascontiguousarray(arr[:, :, c], dtype=np.float32)

    if idx_r >= 0 and idx_g >= 0 and idx_b >= 0:
        if idx_r == 0 and idx_g == 1 and idx_b == 2 and arr.shape[2] == 3:
            return np.ascontiguousarray(arr, dtype=np.float32)
        out = np.empty((arr.shape[0], arr.shape[1], 3), dtype=np.float32)
        out[:, :, 0] = arr[:, :, idx_r]
        out[:, :, 1] = arr[:, :, idx_g]
        out[:, :, 2] = arr[:, :, idx_b]
        return out

    if arr.shape[2] >= 3:
        return np.ascontiguousarray(arr[:, :, :3], dtype=np.float32)

    # Grayscale expanded to RGB fallback
    c = idx_r if idx_r >= 0 else (idx_y if idx_y >= 0 else 0)
    gray = arr[:, :, c]
    return np.ascontiguousarray(np.stack([gray, gray, gray], axis=-1), dtype=np.float32)


def read_exr_smart_mip(exr_path: Path, target_w: int, target_h: int) -> Tuple[np.ndarray, Tuple[str, ...], int, int]:
    """
    Read EXR using 2x supersampled mip level when available (dramatically speeds up
    4K Texture Pack downsampling while eliminating Lanczos aliasing).
    Returns: (pixels_float32, channel_names, orig_w, orig_h)
    """
    inp = oiio.ImageInput.open(str(exr_path))
    if not inp:
        raise RuntimeError(f"OIIO failed to open {exr_path}: {oiio.geterror()}")
    try:
        spec0 = inp.spec()
        orig_w, orig_h = spec0.width, spec0.height
        ch_names = tuple(spec0.channelnames)

        # Select finest mip >= min(orig, 2 * target) for crisp 2x supersampled area filtering
        want_w = min(orig_w, target_w * 2)
        want_h = min(orig_h, target_h * 2)
        best_mip = 0
        mip = 1
        while inp.seek_subimage(0, mip):
            ms = inp.spec()
            if ms.width >= want_w and ms.height >= want_h:
                best_mip = mip
                mip += 1
            else:
                break

        inp.seek_subimage(0, best_mip)
        arr = inp.read_image("float")
        if arr is None:
            # Fallback to mip 0 if a partial mip failed
            inp.seek_subimage(0, 0)
            arr = inp.read_image("float")
        if arr is None:
            raise RuntimeError(f"OIIO read_image returned None for {exr_path}: {inp.geterror()}")
        return arr, ch_names, orig_w, orig_h
    finally:
        inp.close()


def write_clean_ior_exr(dst_path: Path, scalar: np.ndarray, dst_w: int, dst_h: int) -> None:
    """Write a compact 128x128 scanline FP16 single-channel IOR EXR clamped >= 1.0."""
    # Area-downsample via simple reshape or block average when power-of-two, else OIIO resize
    clean = np.where(np.isfinite(scalar), scalar, 1.45).astype(np.float32)
    clean = np.clip(clean, 1.0, 8.0)

    src_h, src_w = clean.shape[:2]
    if src_w != dst_w or src_h != dst_h:
        if src_w % dst_w == 0 and src_h % dst_h == 0:
            fy, fx = src_h // dst_h, src_w // dst_w
            clean = clean.reshape(dst_h, fy, dst_w, fx).mean(axis=(1, 3)).astype(np.float32)
        else:
            buf_in = oiio.ImageBuf(oiio.ImageSpec(src_w, src_h, 1, oiio.FLOAT))
            buf_in.set_pixels(oiio.ROI(0, src_w, 0, src_h, 0, 1, 0, 1), clean)
            buf_out = oiio.ImageBufAlgo.resize(buf_in, roi=oiio.ROI(0, dst_w, 0, dst_h, 0, 1, 0, 1))
            clean = buf_out.get_pixels(oiio.FLOAT)[:, :, 0].astype(np.float32)

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    if dst_path.exists() or dst_path.is_symlink():
        dst_path.unlink()

    spec = oiio.ImageSpec(dst_w, dst_h, 1, oiio.HALF)
    spec.channelnames = ("R",)
    spec.attribute("compression", "zips")
    out = oiio.ImageOutput.create(str(dst_path))
    if not out:
        raise RuntimeError(f"OIIO failed to create {dst_path}: {oiio.geterror()}")
    try:
        if not out.open(str(dst_path), spec):
            raise RuntimeError(f"OIIO open failed for {dst_path}: {out.geterror()}")
        out.write_image(clean.astype(np.float16))
    finally:
        out.close()


# ============================================================================
# Texture Job Discovery & Parallel Execution
# ============================================================================

class TextureJob:
    __slots__ = (
        "src_path", "dst_path", "rel_src", "rel_dst",
        "entity", "entity_class", "slot",
        "target_w", "target_h", "fmt_name", "block_bytes",
    )

    def __init__(
        self, src_path: Path, dst_path: Path, rel_src: str, rel_dst: str,
        entity: str, entity_class: str, slot: str,
        target_w: int, target_h: int, fmt_name: str, block_bytes: int,
    ) -> None:
        self.src_path = src_path
        self.dst_path = dst_path
        self.rel_src = rel_src
        self.rel_dst = rel_dst
        self.entity = entity
        self.entity_class = entity_class
        self.slot = slot
        self.target_w = target_w
        self.target_h = target_h
        self.fmt_name = fmt_name
        self.block_bytes = block_bytes


def discover_texture_jobs(src_alab: Path, dst_alab: Path, tier: str) -> Tuple[List[TextureJob], Set[str]]:
    """
    Scan source ALab EXR textures and construct tailoring jobs.
    Returns (jobs, skipped_raw_exr_relpaths).
    """
    jobs: List[TextureJob] = []
    replaced_exrs: Set[str] = set()

    # 1. All surfacing look textures under fragment/look/surfacing/<entity>/render_high/texture/...
    surf_root = src_alab / "fragment" / "look" / "surfacing"
    if surf_root.is_dir():
        for dirpath, _, filenames in os.walk(surf_root):
            for fname in sorted(filenames):
                if not fname.lower().endswith(".exr"):
                    continue
                slot = classify_texture_slot(fname)
                if slot is None:
                    continue
                src_fp = Path(dirpath) / fname
                rel_src = src_fp.relative_to(src_alab).as_posix()
                parts = rel_src.split("/")
                entity = parts[3] if len(parts) >= 4 else "unknown"
                eclass = classify_entity_class(entity)
                target_dim = RESOLUTION_POLICY[(tier, eclass)].get(slot, 512)

                replaced_exrs.add(rel_src)
                if slot == "ior":
                    rel_dst = rel_src  # stays .exr (compact 128px FP16)
                    fmt_name = "R16F_EXR"
                    block_bytes = 0
                elif slot == "surfaceColor":
                    rel_dst = rel_src[:-4] + ".dds"
                    fmt_name = "BC7_UNORM_SRGB"
                    block_bytes = 16
                elif slot == "ntu":
                    rel_dst = rel_src[:-4] + ".dds"
                    fmt_name = "BC7_UNORM"
                    block_bytes = 16
                elif slot == "emissive":
                    rel_dst = rel_src[:-4] + ".dds"
                    fmt_name = "BC7_UNORM_SRGB"
                    block_bytes = 16
                else:
                    # roughness, metallic, opacity, ao -> BC4_UNORM
                    rel_dst = rel_src[:-4] + ".dds"
                    fmt_name = "BC4_UNORM"
                    block_bytes = 8

                jobs.append(TextureJob(
                    src_path=src_fp,
                    dst_path=dst_alab / rel_dst,
                    rel_src=rel_src,
                    rel_dst=rel_dst,
                    entity=entity,
                    entity_class=eclass,
                    slot=slot,
                    target_w=target_dim,
                    target_h=target_dim,
                    fmt_name=fmt_name,
                    block_bytes=block_bytes,
                ))

    # 2. DomeLight HDRI under fragment/lightrig/lighting/.../nuke_texture_export.exr
    lightrig_root = src_alab / "fragment" / "lightrig"
    if lightrig_root.is_dir():
        for dirpath, _, filenames in os.walk(lightrig_root):
            for fname in sorted(filenames):
                if not fname.lower().endswith(".exr"):
                    continue
                src_fp = Path(dirpath) / fname
                rel_src = src_fp.relative_to(src_alab).as_posix()
                if fname.lower() == "nuke_texture_export.exr":
                    replaced_exrs.add(rel_src)
                    rel_dst = rel_src[:-4] + ".dds"
                    jobs.append(TextureJob(
                        src_path=src_fp,
                        dst_path=dst_alab / rel_dst,
                        rel_src=rel_src,
                        rel_dst=rel_dst,
                        entity="lightrig_dome",
                        entity_class="hdri",
                        slot="DomeLight",
                        target_w=2048,
                        target_h=1024,
                        fmt_name="BC6H_UF16",
                        block_bytes=16,
                    ))
                else:
                    # Unreferenced extra 16K backdrop EXRs (nuke_texture_export_back.exr etc.): exclude from tailored output
                    replaced_exrs.add(rel_src)

    # 3. Baked procedurals character fur/hair/cloth textures under baked_procedurals/textures/
    bp_tex_root = src_alab / "baked_procedurals" / "textures"
    if bp_tex_root.is_dir():
        for dirpath, _, filenames in os.walk(bp_tex_root):
            for fname in sorted(filenames):
                if not fname.lower().endswith(".exr"):
                    continue
                slot = classify_texture_slot(fname) or "surfaceColor"
                src_fp = Path(dirpath) / fname
                rel_src = src_fp.relative_to(src_alab).as_posix()
                replaced_exrs.add(rel_src)
                target_dim = 2048 if tier == "hero" else 1024
                rel_dst = rel_src[:-4] + ".dds"
                jobs.append(TextureJob(
                    src_path=src_fp,
                    dst_path=dst_alab / rel_dst,
                    rel_src=rel_src,
                    rel_dst=rel_dst,
                    entity="baked_procedurals_char",
                    entity_class="character",
                    slot="surfaceColor",
                    target_w=target_dim,
                    target_h=target_dim,
                    fmt_name="BC7_UNORM_SRGB",
                    block_bytes=16,
                ))

    return jobs, replaced_exrs


def process_single_texture(job: TextureJob, bc_lib: ctypes.CDLL, skip_existing: bool = False) -> Dict[str, Any]:
    """Read EXR, convert color space & clamp ringing, compress to DDS DX10 (or compact IOR EXR)."""
    if skip_existing and job.dst_path.is_file() and job.dst_path.stat().st_size > 148:
        inp = oiio.ImageInput.open(str(job.dst_path))
        if inp:
            spec = inp.spec()
            dst_w, dst_h = spec.width, spec.height
            inp.close()
            out_bytes = job.dst_path.stat().st_size
            vram_bytes = 0 if job.slot == "ior" else compute_compressed_vram_bytes(dst_w, dst_h, job.block_bytes)
            return {
                "rel_dst": job.rel_dst, "slot": job.slot, "entity_class": job.entity_class,
                "fmt": job.fmt_name, "orig_w": dst_w, "orig_h": dst_h, "dst_w": dst_w, "dst_h": dst_h,
                "disk_bytes": out_bytes, "vram_bytes": vram_bytes,
                "active_gpu": job.slot in ACTIVE_GPU_SLOTS,
            }
    arr, ch_names, orig_w, orig_h = read_exr_smart_mip(job.src_path, job.target_w, job.target_h)

    # Never upscale above original source resolution!
    dst_w = min(orig_w, job.target_w)
    dst_h = min(orig_h, job.target_h)
    # Snap non-power-of-two rare cases to multiples of 4 for clean BC blocks
    if job.slot != "ior":
        dst_w = max(4, (dst_w // 4) * 4)
        dst_h = max(4, (dst_h // 4) * 4)

    job.dst_path.parent.mkdir(parents=True, exist_ok=True)
    if job.dst_path.exists() or job.dst_path.is_symlink():
        job.dst_path.unlink()

    if job.slot == "ior":
        scalar = extract_channels_for_slot(arr, ch_names, want_rgb=False)
        write_clean_ior_exr(job.dst_path, scalar, dst_w, dst_h)
        out_bytes = job.dst_path.stat().st_size
        return {
            "rel_dst": job.rel_dst, "slot": job.slot, "entity_class": job.entity_class,
            "fmt": job.fmt_name, "orig_w": orig_w, "orig_h": orig_h, "dst_w": dst_w, "dst_h": dst_h,
            "disk_bytes": out_bytes, "vram_bytes": 0, "active_gpu": False,
        }

    out_cstr = str(job.dst_path).encode("utf-8")
    if job.slot == "DomeLight":
        rgb = extract_channels_for_slot(arr, ch_names, want_rgb=True)
        sh, sw = rgb.shape[0], rgb.shape[1]
        rc = bc_lib.bc_encode_dds_bc6h(
            out_cstr, rgb.ctypes.data, sw, sh, 3, dst_w, dst_h,
            1,  # convert ACEScg -> Linear Rec.709
            0,  # DO NOT flip equirectangular HDRI (matches loadEnvironmentHDR flipVertically=false)
        )
        if rc != 0:
            raise RuntimeError(f"bc_encode_dds_bc6h failed (rc={rc}) for {job.src_path}")
    elif job.slot in ("surfaceColor", "emissive"):
        rgb = extract_channels_for_slot(arr, ch_names, want_rgb=True)
        sh, sw = rgb.shape[0], rgb.shape[1]
        rc = bc_lib.bc_encode_dds_bc7(
            out_cstr, rgb.ctypes.data, sw, sh, 3, dst_w, dst_h,
            1,  # convert ACEScg -> Linear Rec.709
            1,  # encode sRGB (DXGI_FORMAT_BC7_UNORM_SRGB = 99)
            0,  # not normal map
            1,  # flip vertically (OpenUSD UsdUVTexture bottom-left UV origin)
        )
        if rc != 0:
            raise RuntimeError(f"bc_encode_dds_bc7(color) failed (rc={rc}) for {job.src_path}")
    elif job.slot == "ntu":
        rgb = extract_channels_for_slot(arr, ch_names, want_rgb=True)
        sh, sw = rgb.shape[0], rgb.shape[1]
        rc = bc_lib.bc_encode_dds_bc7(
            out_cstr, rgb.ctypes.data, sw, sh, 3, dst_w, dst_h,
            0,  # NEVER apply ACEScg matrix to tangent-space normals
            0,  # Linear UNORM (DXGI_FORMAT_BC7_UNORM = 98)
            1,  # unit-renormalize normals on clamp & every mip level!
            1,  # flip vertically
        )
        if rc != 0:
            raise RuntimeError(f"bc_encode_dds_bc7(normal) failed (rc={rc}) for {job.src_path}")
    else:
        # roughness, metallic, opacity, ao -> BC4_UNORM (0.5 byte/px, sampled via .r)
        scalar = extract_channels_for_slot(arr, ch_names, want_rgb=False)
        sh, sw = scalar.shape[0], scalar.shape[1]
        rc = bc_lib.bc_encode_dds_bc4(
            out_cstr, scalar.ctypes.data, sw, sh, dst_w, dst_h,
            1,  # flip vertically
        )
        if rc != 0:
            raise RuntimeError(f"bc_encode_dds_bc4 failed (rc={rc}) for {job.src_path}")

    out_bytes = job.dst_path.stat().st_size
    vram_bytes = compute_compressed_vram_bytes(dst_w, dst_h, job.block_bytes)
    return {
        "rel_dst": job.rel_dst, "slot": job.slot, "entity_class": job.entity_class,
        "fmt": job.fmt_name, "orig_w": orig_w, "orig_h": orig_h, "dst_w": dst_w, "dst_h": dst_h,
        "disk_bytes": out_bytes, "vram_bytes": vram_bytes,
        "active_gpu": job.slot in ACTIVE_GPU_SLOTS,
    }


# ============================================================================
# Non-Destructive Directory Mirroring & USD Texture Path Rewriting
# ============================================================================

def safe_hardlink_or_copy(src: Path, dst: Path) -> bool:
    """Link src -> dst without ever modifying src; returns True if hardlinked, False if copied."""
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        dst.unlink()
    try:
        os.link(src, dst)
        return True
    except OSError:
        shutil.copy2(src, dst)
        return False


def mirror_pristine_tree(
    src_alab: Path,
    dst_alab: Path,
    skip_rel_files: Set[str],
    skip_rel_dirs: Set[str],
) -> Dict[str, int]:
    """
    Mirror all untouched files from src_alab -> dst_alab using real directories
    and hardlinks (0 extra bytes, real path inside dst_alab for OpenUSD relative
    asset resolution). Excludes 3DGS splat files and any replaced files/dirs.
    """
    stats = {"hardlinked": 0, "copied": 0, "skipped_splat": 0, "skipped_replaced": 0}
    dst_alab.mkdir(parents=True, exist_ok=True)

    for dirpath, dirnames, filenames in os.walk(src_alab):
        rel_dir = Path(dirpath).relative_to(src_alab).as_posix()
        if rel_dir == ".":
            rel_dir = ""

        # Prune skipped top-level directories (e.g. baked_procedurals when tailoring)
        kept_dirs = []
        for d in sorted(dirnames):
            child_rel = f"{rel_dir}/{d}" if rel_dir else d
            if child_rel in skip_rel_dirs:
                continue
            if "splat" in d.lower():
                stats["skipped_splat"] += 1
                continue
            kept_dirs.append(d)
        dirnames[:] = kept_dirs

        for fname in sorted(filenames):
            rel_file = f"{rel_dir}/{fname}" if rel_dir else fname
            if is_excluded_splat_path(rel_file):
                stats["skipped_splat"] += 1
                continue
            if rel_file in skip_rel_files:
                stats["skipped_replaced"] += 1
                continue
            src_fp = Path(dirpath) / fname
            dst_fp = dst_alab / rel_file
            if safe_hardlink_or_copy(src_fp, dst_fp):
                stats["hardlinked"] += 1
            else:
                stats["copied"] += 1

    return stats


def rewrite_usd_texture_layers(
    src_alab: Path,
    dst_alab: Path,
    tailored_rel_set: Set[str],
) -> Dict[str, int]:
    """
    Rewrite all look/lightrig .usda layers cleanly via pxr.Sdf.Layer so active
    EXR texture paths point to our tailored .dds files (preserving <UDIM> tokens!)
    and author explicit inputs:sourceColorSpace metadata.
    Never modifies source layers.
    """
    layer_files: List[Path] = []
    surf_root = src_alab / "fragment" / "look" / "surfacing"
    if surf_root.is_dir():
        for dp, _, fns in os.walk(surf_root):
            for fn in sorted(fns):
                if fn.endswith(".usda"):
                    layer_files.append(Path(dp) / fn)
    light_placement = (
        src_alab / "fragment" / "lightrig" / "lighting" / "mk020_0281_export" /
        "base" / "placement" / "mk020_0281_export_base_placement.usda"
    )
    if light_placement.is_file():
        layer_files.append(light_placement)

    stats = {"layers_rewritten": 0, "layers_unchanged": 0, "paths_rewritten": 0, "udim_paths_rewritten": 0}

    def has_matching_tailored_dds(abs_dir_rel: str, raw_asset_path: str) -> bool:
        norm = os.path.normpath(os.path.join(abs_dir_rel, raw_asset_path)).replace("\\", "/")
        if not norm.lower().endswith(".exr"):
            return False
        cand_dds = norm[:-4] + ".dds"
        if "<udim>" in cand_dds.lower():
            # Check if at least one tile exists in tailored_rel_set
            pat = re.compile("^" + re.escape(cand_dds).replace(re.escape("<UDIM>"), r"\d{4}").replace(re.escape("<udim>"), r"\d{4}") + "$", re.IGNORECASE)
            # Fast prefix check on directory
            parent_dir = dst_alab / os.path.dirname(cand_dds)
            if not parent_dir.is_dir():
                return False
            fname_pat = re.compile(
                "^" + re.sub(r"<udim>", r"\\d{4}", re.escape(os.path.basename(cand_dds)), flags=re.IGNORECASE) + "$",
                re.IGNORECASE,
            )
            return any(fname_pat.match(f) for f in os.listdir(parent_dir))
        return cand_dds in tailored_rel_set

    def walk_prim_specs(prim_spec: Sdf.PrimSpec, layer_rel_dir: str, modified: List[bool]) -> None:
        # Check inputs:file (UsdUVTexture) and inputs:texture:file (DomeLight)
        for attr_name in ("inputs:file", "inputs:texture:file"):
            attr_spec = prim_spec.attributes.get(attr_name)
            if attr_spec is None or not attr_spec.HasDefaultValue():
                continue
            val = attr_spec.default
            if not isinstance(val, Sdf.AssetPath) or not val.path:
                continue
            raw_path = val.path
            if not raw_path.lower().endswith(".exr"):
                continue
            # Keep IOR as clean compact EXR
            slot = classify_texture_slot(os.path.basename(raw_path))
            if slot == "ior":
                continue

            if has_matching_tailored_dds(layer_rel_dir, raw_path):
                new_path = raw_path[:-4] + ".dds"
                attr_spec.default = Sdf.AssetPath(new_path)
                modified[0] = True
                stats["paths_rewritten"] += 1
                if "<udim>" in new_path.lower():
                    stats["udim_paths_rewritten"] += 1

                # Author explicit inputs:sourceColorSpace on UsdUVTexture shaders
                if attr_name == "inputs:file":
                    cs_token = "sRGB" if slot in ("surfaceColor", "emissive") else "raw"
                    cs_spec = prim_spec.attributes.get("inputs:sourceColorSpace")
                    if cs_spec is None:
                        cs_spec = Sdf.AttributeSpec(prim_spec, "inputs:sourceColorSpace", Sdf.ValueTypeNames.Token)
                    cs_spec.default = cs_token

        for child in prim_spec.nameChildren:
            walk_prim_specs(child, layer_rel_dir, modified)

    for src_layer_path in layer_files:
        rel_layer = src_layer_path.relative_to(src_alab).as_posix()
        rel_dir = os.path.dirname(rel_layer)

        # Quick text pre-filter: hardlink layers with no .exr references cleanly
        raw_txt = src_layer_path.read_text(encoding="utf-8", errors="ignore")
        if ".exr" not in raw_txt.lower():
            safe_hardlink_or_copy(src_layer_path, dst_alab / rel_layer)
            stats["layers_unchanged"] += 1
            continue

        # Load into an anonymous copy so source layer is NEVER dirtied
        anon = Sdf.Layer.CreateAnonymous(src_layer_path.name)
        anon.ImportFromString(raw_txt)

        modified = [False]
        for root_prim in anon.rootPrims:
            walk_prim_specs(root_prim, rel_dir, modified)

        dst_layer_path = dst_alab / rel_layer
        dst_layer_path.parent.mkdir(parents=True, exist_ok=True)
        if dst_layer_path.exists() or dst_layer_path.is_symlink():
            dst_layer_path.unlink()

        if modified[0]:
            anon.Export(str(dst_layer_path))
            stats["layers_rewritten"] += 1
        else:
            safe_hardlink_or_copy(src_layer_path, dst_layer_path)
            stats["layers_unchanged"] += 1

    return stats


# ============================================================================
# Baked Procedurals Tailoring (Stage B: UsdGeomBasisCurves Alfro Fur & Weave)
# ============================================================================

# Strip Houdini viewport groom-debug `displayColor` (neon cyan/RGB ramps) from textured fur/cloth curves!
RENDER_CURVE_PRIMVARS = {"st", "displayOpacity", "normal", "normals"}


def _get_curve_max_width_cap(prim_path_str: str) -> Optional[float]:
    """Return physical max ribbon width cap (in ALab cm units) to keep decimated fibers organic."""
    low = prim_path_str.lower()
    if "weave_sweater" in low and "fuzz" in low:
        return 0.035
    if "weave_sweater" in low and "weaveorknit" in low:
        return 0.075
    if "alfro_body_main" in low:
        return 0.055
    return None


def _slice_primvar_value(
    val: Any,
    interp: str,
    kept_curve_indices: np.ndarray,
    kept_vert_indices: np.ndarray,
    num_curves_src: int,
    num_verts_src: int,
) -> Any:
    """Slice a USD array attribute/primvar according to its geometric interpolation."""
    if val is None or interp == UsdGeom.Tokens.constant:
        return val
    try:
        n = len(val)
    except TypeError:
        return val
    if n == 0:
        return val

    arr = np.asarray(val)
    if interp == UsdGeom.Tokens.uniform:
        idx = kept_curve_indices
        if n > num_curves_src and num_curves_src > 0 and n % num_curves_src == 0:
            arr = arr[:num_curves_src]
            n = num_curves_src
    elif interp in (UsdGeom.Tokens.vertex, UsdGeom.Tokens.varying):
        idx = kept_vert_indices
        # Handle upstream ALab uvs.usd quirk (alfro_body_main st has 6x concatenated verts)
        if n > num_verts_src and num_verts_src > 0 and n % num_verts_src == 0:
            arr = arr[:num_verts_src]
            n = num_verts_src
    else:
        return val

    if len(idx) == 0 or int(idx[-1]) >= n:
        return None

    sliced = np.ascontiguousarray(arr[idx])
    vt_cls = type(val)
    try:
        return vt_cls.FromNumpy(sliced)
    except Exception:
        return vt_cls(sliced.tolist())


def _compute_kept_indices(counts_np: np.ndarray, stride: int) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """
    Fast vectorized curve decimation by `stride`.
    Returns (kept_curve_ids, kept_counts, kept_vertex_indices).
    """
    num_curves = len(counts_np)
    if num_curves == 0:
        empty = np.empty(0, dtype=np.int64)
        return empty, empty.astype(np.int32), empty

    kept_curves = np.arange(0, num_curves, stride, dtype=np.int64)
    offsets = np.empty(num_curves, dtype=np.int64)
    offsets[0] = 0
    if num_curves > 1:
        np.cumsum(counts_np[:-1], out=offsets[1:])

    kept_counts = counts_np[kept_curves].astype(np.int32)
    kept_offsets = offsets[kept_curves]

    # Fast vectorized path when all kept curves have identical CV count (common in Alfro!)
    if len(kept_counts) > 0 and np.all(kept_counts == kept_counts[0]):
        c0 = int(kept_counts[0])
        kept_verts = (kept_offsets[:, None] + np.arange(c0, dtype=np.int64)[None, :]).ravel()
        return kept_curves, kept_counts, kept_verts

    total_verts = int(kept_counts.sum())
    kept_verts = np.empty(total_verts, dtype=np.int64)
    pos = 0
    for start, cnt in zip(kept_offsets.tolist(), kept_counts.tolist()):
        kept_verts[pos:pos + cnt] = np.arange(start, start + cnt, dtype=np.int64)
        pos += cnt
    return kept_curves, kept_counts, kept_verts


def _allocate_adaptive_strides(prim_infos: List[Dict[str, Any]], total_budget: int) -> Dict[str, int]:
    """
    Allocate density-calibrated per-prim decimation strides so total segments/frame
    <= total_budget while protecting hero silhouette prims (face fur, tail, knitted
    sweater yarns, Remi's hair, flag) from being starved by multi-million-strand caches.
    """
    strides: Dict[str, int] = {}
    small_thresh = 25_000
    med_thresh = 200_000

    used_segs = 0
    large_prims: List[Dict[str, Any]] = []

    for info in prim_infos:
        segs = info["n_segs"]
        p = info["path"]
        if segs <= small_thresh:
            strides[p] = 1
            used_segs += segs
        elif segs <= med_thresh:
            # Gentle stride (2..4) preserves crisp knit/hair/face silhouette
            target = max(18_000, min(segs, int(total_budget * 0.14)))
            st = min(4, max(1, int(math.ceil(segs / max(1, target)))))
            strides[p] = st
            used_segs += int(math.ceil(segs / st))
        else:
            large_prims.append(info)

    if large_prims:
        rem_budget = max(50_000, total_budget - used_segs)
        # Weight by sqrt(segs) so 14.9M body fur gets the lion's share without starving body_short/Fuzz
        weights = [math.sqrt(float(max(1, info["n_segs"]))) for info in large_prims]
        w_sum = sum(weights) or 1.0
        for info, w in zip(large_prims, weights):
            share = max(12_000, int(rem_budget * (w / w_sum)))
            st = max(1, int(math.ceil(info["n_segs"] / share)))
            strides[info["path"]] = st

    # Final safety pass: if sum still slightly exceeds budget, bump largest prim's stride
    def est_total() -> int:
        return sum(int(math.ceil(info["n_segs"] / strides[info["path"]])) for info in prim_infos)

    while est_total() > total_budget and prim_infos:
        biggest = max(prim_infos, key=lambda inf: inf["n_segs"] / strides[inf["path"]])
        strides[biggest["path"]] += 1

    return strides


def _find_curve_variant_anchor(prim: Usd.Prim) -> Optional[Tuple[Sdf.Path, str, str]]:
    """
    Find the nearest ancestor holding an active 'alfro' or 'weave' variantSet selection
    so tailored curves are authored inside the exact same variant block as ALab.
    """
    cur = prim.GetParent()
    while cur and cur.GetPath() != Sdf.Path.absoluteRootPath:
        vsets = cur.GetVariantSets()
        for vname in ("alfro", "weave"):
            if vsets.HasVariantSet(vname):
                sel = vsets.GetVariantSet(vname).GetVariantSelection()
                if sel:
                    return (cur.GetPath(), vname, sel)
        cur = cur.GetParent()
    return None


def _rewrite_procedural_materials_usda(src_mat: Path, dst_mat: Path, dst_alab: Path) -> int:
    """Copy baked_procedurals/materials.usda non-destructively and rewrite .exr texture refs -> .dds."""
    raw_txt = src_mat.read_text(encoding="utf-8", errors="ignore")
    anon = Sdf.Layer.CreateAnonymous(src_mat.name)
    anon.ImportFromString(raw_txt)
    rewritten = [0]

    def walk(spec: Sdf.PrimSpec) -> None:
        attr_spec = spec.attributes.get("inputs:file")
        if attr_spec is not None and attr_spec.HasDefaultValue():
            val = attr_spec.default
            if isinstance(val, Sdf.AssetPath) and val.path and val.path.lower().endswith(".exr"):
                new_path = val.path[:-4] + ".dds"
                # Verify at least one matching tailored DDS exists under dst_alab/baked_procedurals/
                cand_abs = dst_alab / "baked_procedurals" / new_path
                ok = False
                if "<udim>" in new_path.lower():
                    pdir = cand_abs.parent
                    if pdir.is_dir():
                        pat = re.compile(
                            "^" + re.sub(r"<udim>", r"\\d{4}", re.escape(cand_abs.name), flags=re.IGNORECASE) + "$",
                            re.IGNORECASE,
                        )
                        ok = any(pat.match(f) for f in os.listdir(pdir))
                else:
                    ok = cand_abs.is_file()
                if ok:
                    authored_rel = new_path
                    if not authored_rel.startswith(("./", "../", "/")):
                        authored_rel = "./" + authored_rel
                    attr_spec.default = Sdf.AssetPath(authored_rel)
                    cs_spec = spec.attributes.get("inputs:sourceColorSpace")
                    if cs_spec is None:
                        cs_spec = Sdf.AttributeSpec(spec, "inputs:sourceColorSpace", Sdf.ValueTypeNames.Token)
                    cs_spec.default = "sRGB"
                    rewritten[0] += 1

        for vs in spec.variantSets.values():
            for v in vs.variants.values():
                walk(v.primSpec)
        for ch in spec.nameChildren:
            walk(ch)

    for rp in anon.rootPrims:
        walk(rp)

    dst_mat.parent.mkdir(parents=True, exist_ok=True)
    if dst_mat.exists() or dst_mat.is_symlink():
        dst_mat.unlink()
    anon.Export(str(dst_mat))
    return rewritten[0]


def tailor_baked_procedurals(
    src_alab: Path,
    dst_alab: Path,
    curve_segment_budget: int,
) -> Dict[str, Any]:
    """
    Inspect `src_alab/baked_procedurals/` (via the composed `src_alab/entry.usda` stage so
    `alfro=render` / `weave=render` variants & ValueClips evaluate cleanly) and generate a
    density-calibrated, width-compensated (`width * sqrt(stride)`) UsdGeomBasisCurves cache
    under `dst_alab/baked_procedurals/`.
    """
    src_bp_dir = src_alab / "baked_procedurals"
    dst_bp_dir = dst_alab / "baked_procedurals"
    src_main = src_bp_dir / "main.usda"

    report: Dict[str, Any] = {
        "has_procedurals": False,
        "curve_prims": 0,
        "source_curves_frame0": 0,
        "source_segments_frame0": 0,
        "tailored_curves_frame0": 0,
        "tailored_segments_frame0": 0,
        "materials_paths_rewritten": 0,
        "disk_bytes": 0,
        "prims_detail": [],
    }

    dst_bp_dir.mkdir(parents=True, exist_ok=True)
    if not src_main.is_file():
        (dst_bp_dir / "main.usda").write_text(
            '#usda 1.0\n(\n    doc = "No baked_procedurals present in source."\n)\n',
            encoding="utf-8",
        )
        return report

    # Quick check: Stage A placeholder has no stoat.usd / remi.usd / materials.usda / clip.usd
    has_real_bp = any(
        (src_bp_dir / fn).is_file()
        for fn in ("stoat.usd", "remi.usd", "clip.usd", "materials.usda")
    )
    if not has_real_bp:
        safe_hardlink_or_copy(src_main, dst_bp_dir / "main.usda")
        return report

    # Open full composed source stage READ-ONLY so variants & ValueClips resolve identically to runtime
    src_entry = src_alab / "entry.usda"
    stage = Usd.Stage.Open(str(src_entry))
    if not stage:
        raise RuntimeError(f"Failed to open source entry stage for procedurals inspection: {src_entry}")

    src_bp_real = os.path.realpath(str(src_bp_dir))
    ref_time = Usd.TimeCode(1004.0)

    prim_infos: List[Dict[str, Any]] = []
    for prim in stage.TraverseAll():
        if not prim.IsA(UsdGeom.BasisCurves):
            continue
        if UsdGeom.Imageable(prim).ComputePurpose() == UsdGeom.Tokens.guide:
            continue
        bc = UsdGeom.BasisCurves(prim)
        pts_attr = bc.GetPointsAttr()
        stack = pts_attr.GetPropertyStack(ref_time)
        if not stack or not stack[0].layer.realPath:
            continue
        if not os.path.realpath(stack[0].layer.realPath).startswith(src_bp_real):
            continue

        vc = bc.GetCurveVertexCountsAttr().Get(ref_time)
        c_np = np.asarray(vc, dtype=np.int64) if vc is not None else np.empty(0, dtype=np.int64)
        n_curves = int(len(c_np))
        n_segs = int(np.maximum(c_np - 1, 0).sum()) if n_curves else 0
        if n_curves == 0 or n_segs == 0:
            continue

        prim_infos.append({
            "prim": prim,
            "path": str(prim.GetPath()),
            "n_curves": n_curves,
            "n_segs": n_segs,
            "variant_anchor": _find_curve_variant_anchor(prim),
        })

    if not prim_infos:
        safe_hardlink_or_copy(src_main, dst_bp_dir / "main.usda")
        return report

    report["has_procedurals"] = True
    report["curve_prims"] = len(prim_infos)
    total_src_curves = sum(inf["n_curves"] for inf in prim_infos)
    total_src_segs = sum(inf["n_segs"] for inf in prim_infos)
    report["source_curves_frame0"] = total_src_curves
    report["source_segments_frame0"] = total_src_segs

    # Rewrite baked_procedurals/materials.usda non-destructively (rewrites .exr -> .dds)
    src_mat = src_bp_dir / "materials.usda"
    dst_mat = dst_bp_dir / "materials.usda"
    if src_mat.is_file():
        report["materials_paths_rewritten"] = _rewrite_procedural_materials_usda(src_mat, dst_mat, dst_alab)

    # Compute density-calibrated per-prim adaptive strides
    strides = _allocate_adaptive_strides(prim_infos, curve_segment_budget)
    print(
        f"[procedurals] Tailoring {len(prim_infos)} BasisCurves prims "
        f"({total_src_curves:,} curves, {total_src_segs:,} segs/frame -> budget {curve_segment_budget:,} segs/frame):"
    )

    tailored_cache_path = dst_bp_dir / "tailored_curves.usdc"
    if tailored_cache_path.exists() or tailored_cache_path.is_symlink():
        tailored_cache_path.unlink()

    out_stage = Usd.Stage.CreateNew(str(tailored_cache_path))
    out_stage.SetStartTimeCode(1004.0)
    out_stage.SetEndTimeCode(1057.0)
    out_stage.SetFramesPerSecond(24.0)
    out_stage.SetTimeCodesPerSecond(24.0)
    UsdGeom.SetStageUpAxis(out_stage, UsdGeom.Tokens.y)
    UsdGeom.SetStageMetersPerUnit(out_stage, 0.01)

    shot_frames = [float(f) for f in range(1004, 1058)]
    total_dst_curves = 0
    total_dst_segs = 0

    for info in prim_infos:
        src_prim: Usd.Prim = info["prim"]
        prim_path: Sdf.Path = src_prim.GetPath()
        stride = strides[info["path"]]
        width_scale = math.sqrt(float(stride))
        vanchor = info["variant_anchor"]

        def author_prim_body() -> Tuple[int, int, int]:
            # Define intermediate Xforms inside variant block (preserving any local xformOps)
            parent_chain = []
            cur_p = prim_path.GetParentPath()
            stop_p = vanchor[0] if vanchor else Sdf.Path.absoluteRootPath
            while cur_p and cur_p != stop_p and cur_p != Sdf.Path.absoluteRootPath:
                parent_chain.append(cur_p)
                cur_p = cur_p.GetParentPath()
            for ap in reversed(parent_chain):
                if not out_stage.GetPrimAtPath(ap):
                    sp = stage.GetPrimAtPath(ap)
                    if sp and sp.IsA(UsdGeom.Xform):
                        dp = UsdGeom.Xform.Define(out_stage, ap).GetPrim()
                        for op in UsdGeom.Xformable(sp).GetOrderedXformOps():
                            a = op.GetAttr()
                            da = dp.CreateAttribute(a.GetName(), a.GetTypeName())
                            ts_a = a.GetTimeSamples()
                            if ts_a:
                                for f in shot_frames:
                                    da.Set(a.Get(f), f)
                            elif a.HasAuthoredValue():
                                da.Set(a.Get())
                        xo = sp.GetAttribute("xformOpOrder")
                        if xo and xo.HasAuthoredValue():
                            dp.CreateAttribute("xformOpOrder", xo.GetTypeName()).Set(xo.Get())
                    else:
                        out_stage.OverridePrim(ap)

            src_bc = UsdGeom.BasisCurves(src_prim)
            dst_bc = UsdGeom.BasisCurves.Define(out_stage, prim_path)
            dst_prim = dst_bc.GetPrim()

            ctype = src_bc.GetTypeAttr().Get() or UsdGeom.Tokens.cubic
            basis = src_bc.GetBasisAttr().Get() or UsdGeom.Tokens.bspline
            wrap = src_bc.GetWrapAttr().Get() or UsdGeom.Tokens.nonperiodic
            dst_bc.CreateTypeAttr().Set(ctype)
            dst_bc.CreateBasisAttr().Set(basis)
            dst_bc.CreateWrapAttr().Set(wrap)
            dst_bc.CreatePurposeAttr().Set(UsdGeom.Tokens.render)

            # Copy local xformOps on curve prim if authored
            for op in src_bc.GetOrderedXformOps():
                a = op.GetAttr()
                da = dst_prim.CreateAttribute(a.GetName(), a.GetTypeName())
                ts_a = a.GetTimeSamples()
                if ts_a:
                    for f in shot_frames:
                        da.Set(a.Get(f), f)
                elif a.HasAuthoredValue():
                    da.Set(a.Get())
            xo = src_prim.GetAttribute("xformOpOrder")
            if xo and xo.HasAuthoredValue():
                dst_prim.CreateAttribute("xformOpOrder", xo.GetTypeName()).Set(xo.Get())

            vc_attr = src_bc.GetCurveVertexCountsAttr()
            pts_attr = src_bc.GetPointsAttr()
            w_attr = src_bc.GetWidthsAttr()
            w_interp = src_bc.GetWidthsInterpolation()
            ext_attr = src_bc.GetExtentAttr()

            pts_ts = pts_attr.GetTimeSamples()
            eval_frames = shot_frames if pts_ts else [None]

            dst_vc = dst_bc.CreateCurveVertexCountsAttr()
            dst_pts = dst_bc.CreatePointsAttr()
            dst_w = dst_bc.CreateWidthsAttr()
            dst_bc.SetWidthsInterpolation(w_interp)
            dst_ext = dst_bc.CreateExtentAttr()

            # Keep ONLY render-relevant primvars (st, displayOpacity, normal/normals);
            # drop Houdini groom-debug displayColor & bloat arrays.
            pv_api_src = UsdGeom.PrimvarsAPI(src_prim)
            pv_api_dst = UsdGeom.PrimvarsAPI(dst_prim)
            render_pvs = []
            has_authored_st = False
            for pv in pv_api_src.GetAuthoredPrimvars():
                pname = pv.GetPrimvarName()
                if pname in RENDER_CURVE_PRIMVARS and pv.GetAttr().HasAuthoredValue():
                    if pname == "st":
                        has_authored_st = True
                    dpv = pv_api_dst.CreatePrimvar(pname, pv.GetTypeName(), pv.GetInterpolation(), pv.GetElementSize())
                    render_pvs.append((pv, dpv, pv.GetInterpolation(), len(pv.GetAttr().GetTimeSamples()) > 0))

            # Synthesize vertex-interpolated primvars:st from (surfaceU, surfaceV) when st is absent
            # (fixes alfro_tail_main, alfro_body_short, weave_Sweater/Fuzz, weave_flag/Fuzz UDIM lookup!)
            synth_st_info = None
            if not has_authored_st:
                su_pv = pv_api_src.GetPrimvar("surfaceU")
                sv_pv = pv_api_src.GetPrimvar("surfaceV")
                if (su_pv and su_pv.HasAuthoredValue() and sv_pv and sv_pv.HasAuthoredValue()):
                    dst_st_pv = pv_api_dst.CreatePrimvar("st", Sdf.ValueTypeNames.TexCoord2fArray, UsdGeom.Tokens.vertex)
                    su_ts = len(su_pv.GetAttr().GetTimeSamples()) > 0 or len(sv_pv.GetAttr().GetTimeSamples()) > 0
                    synth_st_info = (su_pv, sv_pv, dst_st_pv, su_pv.GetInterpolation(), su_ts)

            max_width_cap = _get_curve_max_width_cap(info["path"])

            vc_has_ts = len(vc_attr.GetTimeSamples()) > 0
            w_has_ts = len(w_attr.GetTimeSamples()) > 0
            ext_has_ts = len(ext_attr.GetTimeSamples()) > 0

            # Precompute frame-0 topology (and reuse whenever curveVertexCounts stays unchanged across frames!)
            prev_c_bytes: Optional[bytes] = None
            kept_c = kept_counts = kept_v = None
            num_curves_src = 0
            num_verts_src = 0
            dst_curves_0 = 0
            dst_segs_0 = 0

            for f_idx, fval in enumerate(eval_frames):
                tc = Usd.TimeCode(fval) if fval is not None else Usd.TimeCode.Default()

                if f_idx == 0 or vc_has_ts:
                    raw_c = vc_attr.Get(tc)
                    c_np = np.asarray(raw_c, dtype=np.int64) if raw_c is not None else np.empty(0, dtype=np.int64)
                    c_bytes = c_np.tobytes()
                    if prev_c_bytes is None or c_bytes != prev_c_bytes:
                        prev_c_bytes = c_bytes
                        num_curves_src = len(c_np)
                        num_verts_src = int(c_np.sum()) if num_curves_src else 0
                        kept_c, kept_counts, kept_v = _compute_kept_indices(c_np, stride)
                        if f_idx == 0:
                            dst_vc.Set(Vt.IntArray.FromNumpy(kept_counts))
                        if vc_has_ts:
                            dst_vc.Set(Vt.IntArray.FromNumpy(kept_counts), tc)
                    elif vc_has_ts and f_idx == 0:
                        dst_vc.Set(Vt.IntArray.FromNumpy(kept_counts))
                        dst_vc.Set(Vt.IntArray.FromNumpy(kept_counts), tc)

                if f_idx == 0:
                    dst_curves_0 = int(len(kept_counts))
                    dst_segs_0 = int(np.maximum(kept_counts.astype(np.int64) - 1, 0).sum()) if len(kept_counts) else 0

                # Points
                raw_pts = pts_attr.Get(tc)
                if raw_pts is not None and len(kept_v) > 0:
                    pts_np = np.asarray(raw_pts, dtype=np.float32)
                    if int(kept_v[-1]) < len(pts_np):
                        sliced_pts = np.ascontiguousarray(pts_np[kept_v])
                        if fval is None:
                            dst_pts.Set(Vt.Vec3fArray.FromNumpy(sliced_pts))
                        else:
                            dst_pts.Set(Vt.Vec3fArray.FromNumpy(sliced_pts), tc)

                # Widths with width * sqrt(stride) visual volume compensation + organic fiber cap
                if f_idx == 0 or w_has_ts:
                    raw_w = w_attr.Get(tc)
                    if raw_w is not None and len(raw_w) > 0:
                        sw = _slice_primvar_value(raw_w, w_interp, kept_c, kept_v, num_curves_src, num_verts_src)
                        if sw is not None:
                            w_np = np.asarray(sw, dtype=np.float32) * float(width_scale)
                            if max_width_cap is not None:
                                w_np = np.minimum(w_np, float(max_width_cap))
                            if w_has_ts and fval is not None:
                                dst_w.Set(Vt.FloatArray.FromNumpy(w_np), tc)
                            else:
                                dst_w.Set(Vt.FloatArray.FromNumpy(w_np))

                # Extent
                if f_idx == 0 or ext_has_ts:
                    ext_val = ext_attr.Get(tc)
                    if ext_val is not None:
                        if ext_has_ts and fval is not None:
                            dst_ext.Set(ext_val, tc)
                        else:
                            dst_ext.Set(ext_val)

                # Render primvars (st, displayOpacity, normals)
                for spv, dpv, interp, has_ts in render_pvs:
                    if f_idx > 0 and not has_ts:
                        continue
                    val = spv.Get(tc)
                    if val is None:
                        continue
                    sval = _slice_primvar_value(val, interp, kept_c, kept_v, num_curves_src, num_verts_src)
                    if sval is None:
                        continue
                    if has_ts and fval is not None:
                        dpv.Set(sval, tc)
                    else:
                        dpv.Set(sval)

                # Synthesized primvars:st from (surfaceU, surfaceV)
                if synth_st_info is not None:
                    su_pv, sv_pv, dst_st_pv, su_interp, su_has_ts = synth_st_info
                    if f_idx == 0 or su_has_ts:
                        u_val = su_pv.Get(tc)
                        v_val = sv_pv.Get(tc)
                        if u_val is not None and v_val is not None:
                            su_s = _slice_primvar_value(u_val, su_interp, kept_c, kept_v, num_curves_src, num_verts_src)
                            sv_s = _slice_primvar_value(v_val, su_interp, kept_c, kept_v, num_curves_src, num_verts_src)
                            if su_s is not None and sv_s is not None:
                                u_np = np.asarray(su_s, dtype=np.float32)
                                v_np = np.asarray(sv_s, dtype=np.float32)
                                uv_np = np.ascontiguousarray(np.stack([u_np, v_np], axis=-1), dtype=np.float32)
                                if su_interp == UsdGeom.Tokens.uniform and len(uv_np) == len(kept_counts):
                                    uv_np = np.ascontiguousarray(np.repeat(uv_np, kept_counts, axis=0), dtype=np.float32)
                                vt_uv = Vt.Vec2fArray.FromNumpy(uv_np)
                                if su_has_ts and fval is not None:
                                    dst_st_pv.Set(vt_uv, tc)
                                else:
                                    dst_st_pv.Set(vt_uv)

            return dst_curves_0, dst_segs_0, len(eval_frames)

        t_prim = time.perf_counter()
        if vanchor is not None:
            anc_path, vset_name, vsel = vanchor
            anc_prim = out_stage.OverridePrim(anc_path)
            vset = anc_prim.GetVariantSets().AddVariantSet(vset_name)
            vset.AddVariant(vsel)
            vset.SetVariantSelection(vsel)
            with vset.GetVariantEditContext():
                dc0, ds0, nframes = author_prim_body()
            # Clear local selection so parent stage's authored variant selection controls it cleanly
            vset.ClearVariantSelection()
        else:
            dc0, ds0, nframes = author_prim_body()

        total_dst_curves += dc0
        total_dst_segs += ds0
        print(
            f"  - {info['path']}: {info['n_curves']:,}->{dc0:,} curves, "
            f"{info['n_segs']:,}->{ds0:,} segs (stride={stride}, w*{width_scale:.2f}, "
            f"{nframes}f, {time.perf_counter() - t_prim:.1f}s)"
        )
        report["prims_detail"].append({
            "path": info["path"],
            "src_curves": info["n_curves"],
            "src_segments": info["n_segs"],
            "dst_curves": dc0,
            "dst_segments": ds0,
            "stride": stride,
            "width_scale": round(width_scale, 4),
            "frames": nframes,
        })

    out_stage.GetRootLayer().Save()

    # Sublayer materials.usda (strongest: binds hair/fur/sweater mats + hides proxy hair) + tailored_curves.usdc
    sublayers = []
    if dst_mat.is_file():
        sublayers.append("        @./materials.usda@")
    sublayers.append("        @./tailored_curves.usdc@")
    sublayers_block = ",\n".join(sublayers)

    main_usda = (
        '#usda 1.0\n'
        '(\n'
        f'    doc = "Tailored ALab baked_procedurals ({total_dst_segs:,} segs/frame from {total_src_segs:,}, '
        f'width*sqrt(stride) compensated, frames 1004..1057)"\n'
        '    endTimeCode = 1057\n'
        '    framesPerSecond = 24\n'
        '    startTimeCode = 1004\n'
        '    subLayers = [\n'
        f'{sublayers_block}\n'
        '    ]\n'
        '    timeCodesPerSecond = 24\n'
        '    upAxis = "Y"\n'
        ')\n'
    )
    main_out = dst_bp_dir / "main.usda"
    if main_out.exists() or main_out.is_symlink():
        main_out.unlink()
    main_out.write_text(main_usda, encoding="utf-8")

    report["tailored_curves_frame0"] = total_dst_curves
    report["tailored_segments_frame0"] = total_dst_segs
    report["disk_bytes"] = (
        tailored_cache_path.stat().st_size
        + main_out.stat().st_size
        + (dst_mat.stat().st_size if dst_mat.is_file() else 0)
    )
    return report


# ============================================================================
# Entry Layer Generation & Verification
# ============================================================================

def write_entry_layers(dst_alab: Path, tier: str, has_procedurals: bool) -> None:
    """Emit entry_tailored_realtime.usda, entry_tailored_no_fur.usda, and entry.usda."""
    realtime_usda = (
        '#usda 1.0\n'
        '(\n'
        f'    doc = "Tailored ASWF ALab entry ({tier} tier, hardware BC7/BC4/BC6H DDS, '
        f'baked_procedurals={str(has_procedurals).lower()})"\n'
        '    endTimeCode = 1057\n'
        '    startTimeCode = 1004\n'
        '    framesPerSecond = 24\n'
        '    metersPerUnit = 0.01\n'
        '    timeCodesPerSecond = 24\n'
        '    subLayers = [\n'
        '        @baked_procedurals/main.usda@,\n'
        '        @trailer_cameras/main.usda@,\n'
        '        @entity/mk020_0281/mk020_0281_light_pre_input.usda@\n'
        '    ]\n'
        '    upAxis = "Y"\n'
        ')\n'
    )
    no_fur_usda = (
        '#usda 1.0\n'
        '(\n'
        f'    doc = "Tailored ASWF ALab baseline entry WITHOUT baked_procedurals ({tier} tier, '
        'hardware BC7/BC4/BC6H DDS)"\n'
        '    endTimeCode = 1057\n'
        '    startTimeCode = 1004\n'
        '    framesPerSecond = 24\n'
        '    metersPerUnit = 0.01\n'
        '    timeCodesPerSecond = 24\n'
        '    subLayers = [\n'
        '        @trailer_cameras/main.usda@,\n'
        '        @entity/mk020_0281/mk020_0281_light_pre_input.usda@\n'
        '    ]\n'
        '    upAxis = "Y"\n'
        ')\n'
    )

    for fname, content in (
        ("entry_tailored_realtime.usda", realtime_usda),
        ("entry_tailored_no_fur.usda", no_fur_usda),
        ("entry.usda", realtime_usda),
    ):
        p = dst_alab / fname
        if p.exists() or p.is_symlink():
            p.unlink()
        p.write_text(content, encoding="utf-8")


def verify_tailored_output(
    dst_alab: Path,
    jobs: List[TextureJob],
    verify_dds_count: int,
    run_usdchecker: bool,
) -> Dict[str, Any]:
    """
    Validate both tailored entry stages via OpenUSD, verify 0 3DGS splats,
    spot-check DDS files via OpenImageIO independent decoder, and run usdchecker.
    """
    ver: Dict[str, Any] = {}

    # 1. Verify zero 3DGS splat files anywhere under dst_alab
    splat_hits = []
    for dp, _, fns in os.walk(dst_alab):
        for fn in fns:
            rel = (Path(dp) / fn).relative_to(dst_alab).as_posix()
            if is_excluded_splat_path(rel):
                splat_hits.append(rel)
    ver["splat_files_found"] = len(splat_hits)
    if splat_hits:
        raise RuntimeError(f"3DGS splat files leaked into tailored output: {splat_hits[:5]}")

    # 2. Verify both entry stages load cleanly via OpenUSD
    for entry_name in ("entry_tailored_realtime.usda", "entry_tailored_no_fur.usda"):
        entry_path = dst_alab / entry_name
        stage = Usd.Stage.Open(str(entry_path))
        if not stage:
            raise RuntimeError(f"Failed to open tailored stage: {entry_path}")

        def iter_all(st: Usd.Stage):
            for p in st.TraverseAll():
                yield p
            for proto in st.GetPrototypes():
                for p in Usd.PrimRange.AllPrims(proto):
                    yield p

        cams = 0
        vis_lights = 0
        basis_curves = 0
        render_curves_prims = 0
        render_curves_segs_1004 = 0
        render_curves_segs_1057 = 0
        dome_path = ""
        dds_refs = 0
        exr_active_refs = 0
        missing_patterns: List[str] = []

        for prim in iter_all(stage):
            if prim.IsA(UsdGeom.Camera):
                cams += 1
            elif prim.IsA(UsdGeom.BasisCurves):
                basis_curves += 1
                if UsdGeom.Imageable(prim).ComputePurpose() != UsdGeom.Tokens.guide:
                    render_curves_prims += 1
                    bc = UsdGeom.BasisCurves(prim)
                    c0 = bc.GetCurveVertexCountsAttr().Get(1004.0)
                    c1 = bc.GetCurveVertexCountsAttr().Get(1057.0)
                    p0 = bc.GetPointsAttr().Get(1004.0)
                    p1 = bc.GetPointsAttr().Get(1057.0)
                    if c0 is not None and p0 is not None and len(p0) > 0:
                        render_curves_segs_1004 += int(np.maximum(np.asarray(c0, dtype=np.int64) - 1, 0).sum())
                    if c1 is not None and p1 is not None and len(p1) > 0:
                        render_curves_segs_1057 += int(np.maximum(np.asarray(c1, dtype=np.int64) - 1, 0).sum())
            elif prim.HasAPI(UsdLux.LightAPI):
                img = UsdGeom.Imageable(prim)
                if img.ComputeVisibility() != UsdGeom.Tokens.invisible:
                    vis_lights += 1
                if prim.IsA(UsdLux.DomeLight):
                    tattr = UsdLux.DomeLight(prim).GetTextureFileAttr()
                    val = tattr.Get() if tattr else None
                    if val and val.path:
                        stack = tattr.GetPropertyStack()
                        ldir = os.path.dirname(stack[0].layer.realPath) if stack else str(dst_alab)
                        abs_dome = os.path.normpath(os.path.join(ldir, val.path))
                        dome_path = abs_dome
                        if not os.path.isfile(abs_dome):
                            missing_patterns.append(abs_dome)
            elif prim.IsA(UsdShade.Shader):
                sh = UsdShade.Shader(prim)
                if sh.GetIdAttr().Get() == "UsdUVTexture":
                    fattr = sh.GetInput("file")
                    val = fattr.Get() if fattr else None
                    if val and val.path:
                        raw = val.path
                        stack = fattr.GetAttr().GetPropertyStack()
                        ldir = os.path.dirname(stack[0].layer.realPath) if stack else str(dst_alab)
                        abs_p = os.path.normpath(os.path.join(ldir, raw))
                        low = abs_p.lower()
                        if low.endswith(".dds"):
                            dds_refs += 1
                        elif low.endswith(".exr") and "_ior." not in low:
                            exr_active_refs += 1
                        # Check pattern resolves on disk
                        if "<udim>" in low:
                            g = re.sub(r"<udim>", "????", abs_p, flags=re.IGNORECASE)
                            if not glob.glob(g):
                                missing_patterns.append(os.path.basename(abs_p))
                        elif not os.path.isfile(abs_p):
                            missing_patterns.append(os.path.basename(abs_p))

        ver[entry_name] = {
            "startTimeCode": stage.GetStartTimeCode(),
            "endTimeCode": stage.GetEndTimeCode(),
            "metersPerUnit": UsdGeom.GetStageMetersPerUnit(stage),
            "upAxis": str(UsdGeom.GetStageUpAxis(stage)),
            "used_layers": len(stage.GetUsedLayers()),
            "cameras": cams,
            "visible_lights": vis_lights,
            "basis_curves_prims": basis_curves,
            "render_curves_prims": render_curves_prims,
            "render_curves_segs_1004": render_curves_segs_1004,
            "render_curves_segs_1057": render_curves_segs_1057,
            "dome_texture": os.path.relpath(dome_path, dst_alab) if dome_path else "",
            "dome_exists": bool(dome_path and os.path.isfile(dome_path)),
            "dds_shader_refs": dds_refs,
            "non_ior_exr_refs": exr_active_refs,
            "missing_patterns_unique": sorted(set(missing_patterns)),
        }
        if dds_refs == 0:
            raise RuntimeError(f"Verification failed: {entry_name} resolved 0 .dds UsdUVTexture shaders!")
        if not (dome_path and os.path.isfile(dome_path)):
            raise RuntimeError(f"Verification failed: {entry_name} DomeLight texture missing: {dome_path}")

    # 3. Independent OpenImageIO DDS decode spot-check (color, normal, scalar, DomeLight HDRI)
    dds_jobs = [j for j in jobs if j.slot != "ior" and j.dst_path.is_file()]
    samples: List[TextureJob] = []
    # Always include DomeLight + characters + normals + scalars
    for slot_pick in ("DomeLight", "surfaceColor", "ntu", "roughness", "metallic", "opacity", "ao"):
        cands = [j for j in dds_jobs if j.slot == slot_pick]
        if cands:
            step = max(1, len(cands) // max(1, verify_dds_count // 6))
            samples.extend(cands[::step][: max(1, verify_dds_count // 6)])
    samples = samples[: max(verify_dds_count, 7)]

    dds_checks = []
    for j in samples:
        inp = oiio.ImageInput.open(str(j.dst_path))
        if not inp:
            raise RuntimeError(f"OIIO DDS verify failed to open {j.dst_path}: {oiio.geterror()}")
        spec = inp.spec()
        arr = inp.read_image("float")
        inp.close()
        if arr is None or not np.all(np.isfinite(arr)):
            raise RuntimeError(f"OIIO DDS verify found NaN/Inf in {j.dst_path}")
        dds_checks.append({
            "file": j.rel_dst,
            "slot": j.slot,
            "fmt": j.fmt_name,
            "res": f"{spec.width}x{spec.height}",
            "min": round(float(arr.min()), 4),
            "max": round(float(arr.max()), 4),
            "mean": round(float(arr.mean()), 4),
        })
    ver["oiio_dds_spot_checks"] = dds_checks

    # 4. Optional usdchecker on entry stages (with --skipVariants so combinatorial variants don't explode)
    if run_usdchecker and os.path.isfile(USDCHECKER_DEFAULT):
        uc_results = {}
        for entry_name in ("entry_tailored_realtime.usda", "entry_tailored_no_fur.usda"):
            try:
                proc = subprocess.run(
                    [USDCHECKER_DEFAULT, "--skipVariants", "--noAssetChecks", str(dst_alab / entry_name)],
                    capture_output=True, text=True, check=False, timeout=90,
                )
                uc_results[entry_name] = {
                    "returncode": proc.returncode,
                    "stdout": proc.stdout.strip()[:600],
                    "stderr": proc.stderr.strip()[:600],
                }
            except subprocess.TimeoutExpired:
                uc_results[entry_name] = {
                    "returncode": -1,
                    "stdout": "",
                    "stderr": "usdchecker timed out after 90s (OpenUSD stage load & texture verification passed)",
                }
        ver["usdchecker"] = uc_results

    return ver


# ============================================================================
# Main Entrypoint
# ============================================================================

def resolve_source_alab(source_arg: str) -> Path:
    p = Path(source_arg).resolve()
    if (p / "ALab" / "entry.usda").is_file():
        return p / "ALab"
    if (p / "entry.usda").is_file():
        return p
    raise FileNotFoundError(f"Could not find ALab/entry.usda under {source_arg}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Reproducible ASWF ALab asset tailoring pipeline (BC7/BC4/BC6H DDS + curve decimation)."
    )
    parser.add_argument("--source", required=True, help="Pristine source ALab dir (alab_techvars or alab_full)")
    parser.add_argument("--output", required=True, help="Output tailored directory (writes <output>/ALab/)")
    parser.add_argument("--tier", choices=("realtime", "hero"), default="realtime",
                        help="Resolution tier preset (realtime: <=1.9 GiB VRAM, hero: 2K chars <=2.4 GiB VRAM)")
    parser.add_argument("--threads", type=int, default=os.cpu_count() or 16, help="Worker thread count (default: CPU count)")
    parser.add_argument("--curve-budget", type=int, default=None,
                        help="Max UsdGeomBasisCurves segments/frame (default: 400000 realtime, 500000 hero)")
    parser.add_argument("--verify-dds", type=int, default=18, help="Number of encoded DDS files to spot-check via OIIO")
    parser.add_argument("--skip-existing", action="store_true", help="Reuse already-encoded textures in output dir")
    parser.add_argument("--skip-usdchecker", action="store_true", help="Skip usdchecker CLI step")
    parser.add_argument("--dry-run", action="store_true", help="Print planned tiering & VRAM budget without writing")
    args = parser.parse_args()

    t_start = time.perf_counter()
    src_alab = resolve_source_alab(args.source)
    dst_root = Path(args.output).resolve()
    dst_alab = dst_root / "ALab"

    # Guard against accidentally overwriting pristine source!
    if dst_alab == src_alab or src_alab in dst_alab.parents:
        raise ValueError(f"Refusing to write inside pristine source directory: {src_alab}")

    curve_budget = args.curve_budget if args.curve_budget is not None else (400_000 if args.tier == "realtime" else 500_000)

    print(f"=== ASWF ALab Tailoring Pipeline ===")
    print(f"  Source       : {src_alab}")
    print(f"  Output       : {dst_alab}")
    print(f"  Tier         : {args.tier}")
    print(f"  Threads      : {args.threads}")
    print(f"  Curve budget : {curve_budget:,} segments/frame")

    # 1. Discover all texture jobs
    jobs, replaced_exrs = discover_texture_jobs(src_alab, dst_alab, args.tier)
    slot_counts = Counter(j.slot for j in jobs)
    class_counts = Counter(j.entity_class for j in jobs if j.slot == "surfaceColor")

    est_active_vram = sum(
        compute_compressed_vram_bytes(j.target_w, j.target_h, j.block_bytes)
        for j in jobs if j.slot in ACTIVE_GPU_SLOTS and j.block_bytes > 0
    )
    est_all_dds_vram = sum(
        compute_compressed_vram_bytes(j.target_w, j.target_h, j.block_bytes)
        for j in jobs if j.block_bytes > 0
    )
    print(f"\n[discover] Found {len(jobs):,} EXR textures to tailor ({len(replaced_exrs):,} raw EXRs replaced/excluded)")
    print(f"  Slots           : {dict(slot_counts)}")
    print(f"  UDIM tiles/class: {dict(class_counts)}")
    print(f"  Est upper-bound active GPU VRAM : {est_active_vram / (1024**3):.2f} GiB "
          f"(incl. AO: {est_all_dds_vram / (1024**3):.2f} GiB)")

    if args.dry_run:
        print("\n[dry-run] Complete. No files written.")
        return 0

    # 2. Compile / load native C++20 BC7/BC4/BC6H encoder
    bc_lib = compile_and_load_bc_encoder()

    # 3. Mirror untouched source tree (hardlinks -> 0 extra disk bytes, real paths inside dst_alab!)
    print("\n[mirror] Mirroring pristine USD/geometry/preview/camera tree (excluding 3DGS & replaced EXRs)...")
    t_mir = time.perf_counter()
    # Collect look/lightrig .usda paths to skip during mirror so rewrite writes fresh inodes
    skip_files = set(replaced_exrs)
    skip_files.update({"entry.usda", "entry_tailored_realtime.usda", "entry_tailored_no_fur.usda"})
    surf_root = src_alab / "fragment" / "look" / "surfacing"
    if surf_root.is_dir():
        for dp, _, fns in os.walk(surf_root):
            for fn in fns:
                if fn.endswith(".usda"):
                    skip_files.add((Path(dp) / fn).relative_to(src_alab).as_posix())
    light_pl = "fragment/lightrig/lighting/mk020_0281_export/base/placement/mk020_0281_export_base_placement.usda"
    if (src_alab / light_pl).is_file():
        skip_files.add(light_pl)

    mirror_stats = mirror_pristine_tree(
        src_alab, dst_alab,
        skip_rel_files=skip_files,
        skip_rel_dirs={"baked_procedurals"},
    )
    print(f"  Mirror done in {time.perf_counter() - t_mir:.1f}s: {mirror_stats}")

    # 4. Tailor all textures in parallel across 16 threads!
    print(f"\n[textures] Encoding {len(jobs):,} textures across {args.threads} threads (BC7/BC4/BC6H DDS DX10 + compact IOR)...")
    t_tex = time.perf_counter()
    results: List[Dict[str, Any]] = []
    errors: List[str] = []

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.threads) as ex:
        futs = {ex.submit(process_single_texture, j, bc_lib, args.skip_existing): j for j in jobs}
        done_n = 0
        for fut in concurrent.futures.as_completed(futs):
            j = futs[fut]
            try:
                results.append(fut.result())
            except Exception as exc:
                errors.append(f"{j.rel_src}: {exc}")
            done_n += 1
            if done_n % 1000 == 0 or done_n == len(jobs):
                elapsed = time.perf_counter() - t_tex
                rate = done_n / max(elapsed, 1e-3)
                print(f"  Progress: {done_n:,}/{len(jobs):,} ({rate:.1f} tex/s, {elapsed:.1f}s)")

    if errors:
        print(f"ERROR: {len(errors)} texture failures! First 5:\n  " + "\n  ".join(errors[:5]), file=sys.stderr)
        return 1

    tex_elapsed = time.perf_counter() - t_tex
    actual_active_vram = sum(r["vram_bytes"] for r in results if r["active_gpu"])
    actual_all_dds_vram = sum(r["vram_bytes"] for r in results)
    actual_tex_disk = sum(r["disk_bytes"] for r in results)
    vram_by_slot: Dict[str, float] = defaultdict(float)
    vram_by_class: Dict[str, float] = defaultdict(float)
    res_hist = Counter((r["slot"], f"{r['dst_w']}x{r['dst_h']}", r["fmt"]) for r in results)
    for r in results:
        vram_by_slot[r["slot"]] += r["vram_bytes"] / (1024 ** 2)
        if r["active_gpu"]:
            vram_by_class[r["entity_class"]] += r["vram_bytes"] / (1024 ** 2)

    print(
        f"  Encoded {len(results):,} textures in {tex_elapsed:.1f}s ({len(results)/max(tex_elapsed,1e-3):.1f} tex/s):\n"
        f"    Tailored texture disk size : {actual_tex_disk / (1024**3):.2f} GiB\n"
        f"    Active GPU texture VRAM    : {actual_active_vram / (1024**3):.2f} GiB "
        f"(incl. AO: {actual_all_dds_vram / (1024**3):.2f} GiB)\n"
        f"    VRAM by slot (MiB)         : { {k: round(v, 1) for k, v in sorted(vram_by_slot.items())} }\n"
        f"    Active VRAM by class (MiB) : { {k: round(v, 1) for k, v in sorted(vram_by_class.items())} }"
    )

    if actual_active_vram > 2.5 * (1024 ** 3):
        print(f"WARNING: Active GPU VRAM {actual_active_vram / (1024**3):.2f} GiB exceeds 2.50 GiB target!", file=sys.stderr)

    # 5. Rewrite look & lightrig USD layers to point cleanly to tailored .dds files
    print("\n[usd] Rewriting look & lightrig USD layers cleanly via pxr.Sdf...")
    t_usd = time.perf_counter()
    tailored_rel_set = {r["rel_dst"] for r in results}
    usd_stats = rewrite_usd_texture_layers(src_alab, dst_alab, tailored_rel_set)
    print(f"  USD rewrite done in {time.perf_counter() - t_usd:.1f}s: {usd_stats}")

    # 6. Tailor baked_procedurals (Stage B fur & cloth) if present
    print("\n[procedurals] Inspecting & tailoring baked_procedurals/...")
    t_bp = time.perf_counter()
    proc_report = tailor_baked_procedurals(src_alab, dst_alab, curve_budget)
    print(f"  Procedurals step done in {time.perf_counter() - t_bp:.1f}s: "
          f"has_procedurals={proc_report['has_procedurals']}, "
          f"prims={proc_report['curve_prims']}, "
          f"segs={proc_report['source_segments_frame0']:,} -> {proc_report['tailored_segments_frame0']:,}, "
          f"cache={proc_report['disk_bytes'] / (1024**2):.1f} MiB")

    # 7. Write dual clean entry layers
    write_entry_layers(dst_alab, args.tier, proc_report["has_procedurals"])

    # 8. End-to-end verification (OpenUSD stage load + OIIO DDS decode + usdchecker)
    print("\n[verify] Verifying tailored USD stages & encoded DDS textures...")
    t_ver = time.perf_counter()
    verify_report = verify_tailored_output(
        dst_alab, jobs,
        verify_dds_count=args.verify_dds,
        run_usdchecker=not args.skip_usdchecker,
    )
    print(f"  Verification done in {time.perf_counter() - t_ver:.1f}s")
    for ename in ("entry_tailored_realtime.usda", "entry_tailored_no_fur.usda"):
        ev = verify_report[ename]
        print(f"    {ename}: cams={ev['cameras']}, visLights={ev['visible_lights']}, "
              f"curves={ev['basis_curves_prims']}, ddsRefs={ev['dds_shader_refs']}, "
              f"nonIorExrRefs={ev['non_ior_exr_refs']}, domeOK={ev['dome_exists']}, "
              f"missing={ev['missing_patterns_unique']}")

    # 9. Write manifest JSON
    total_elapsed = time.perf_counter() - t_start
    manifest = {
        "source": str(src_alab),
        "output": str(dst_alab),
        "tier": args.tier,
        "elapsed_seconds": round(total_elapsed, 2),
        "mirror": mirror_stats,
        "textures": {
            "count": len(results),
            "elapsed_seconds": round(tex_elapsed, 2),
            "tailored_disk_bytes": actual_tex_disk,
            "tailored_disk_gib": round(actual_tex_disk / (1024 ** 3), 3),
            "active_gpu_vram_bytes": actual_active_vram,
            "active_gpu_vram_gib": round(actual_active_vram / (1024 ** 3), 3),
            "all_dds_vram_bytes": actual_all_dds_vram,
            "all_dds_vram_gib": round(actual_all_dds_vram / (1024 ** 3), 3),
            "vram_by_slot_mib": {k: round(v, 2) for k, v in sorted(vram_by_slot.items())},
            "active_vram_by_class_mib": {k: round(v, 2) for k, v in sorted(vram_by_class.items())},
            "resolution_histogram": {f"{s}|{r}|{f}": c for (s, r, f), c in sorted(res_hist.items())},
        },
        "usd_rewrite": usd_stats,
        "baked_procedurals": proc_report,
        "verification": verify_report,
    }
    manifest_path = dst_root / "tailor_manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")

    print(f"\n=== DONE in {total_elapsed:.1f}s -> {manifest_path} ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
