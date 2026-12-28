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
import struct
import subprocess
import sys
import tempfile
import time
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any, Dict, List, Optional, Set, Tuple

HYTHON_DEFAULT = "/opt/hfs22.0.508/bin/hython"
USDCHECKER_DEFAULT = "/opt/hfs22.0.508/bin/usdchecker"
GCC15_DEFAULT = "/opt/rh/gcc-toolset-15/root/usr/bin/g++"


def _find_hython_executable() -> Optional[str]:
    """Locate Houdini's hython executable across Linux and Windows."""
    hfs = os.environ.get("HFS")
    if hfs:
        cand = Path(hfs) / "bin" / ("hython.exe" if os.name == "nt" else "hython")
        if cand.is_file():
            return str(cand)
    on_path = shutil.which("hython")
    if on_path:
        return on_path
    if os.name == "nt":
        sidefx_root = Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "Side Effects Software"
        if sidefx_root.is_dir():
            cands = sorted(sidefx_root.glob("Houdini */bin/hython.exe"), reverse=True)
            if cands:
                return str(cands[0])
    else:
        if os.path.isfile(HYTHON_DEFAULT):
            return HYTHON_DEFAULT
        cands = sorted(Path("/opt").glob("hfs*/bin/hython"), reverse=True)
        if cands:
            return str(cands[0])
    return None


def _find_usdchecker_executable() -> Optional[str]:
    """Locate usdchecker across project-local OpenUSD, Houdini, and PATH."""
    exe_name = "usdchecker.exe" if os.name == "nt" else "usdchecker"
    repo_root = Path(__file__).resolve().parents[2]
    local_uc = repo_root / "third_party" / "openusd" / "install" / "26.11.1" / "bin" / exe_name
    if local_uc.is_file():
        return str(local_uc)
    hython = _find_hython_executable()
    if hython:
        sibling = Path(hython).parent / exe_name
        if sibling.is_file():
            return str(sibling)
    if os.name != "nt" and os.path.isfile(USDCHECKER_DEFAULT):
        return USDCHECKER_DEFAULT
    return shutil.which("usdchecker")


def ensure_hython_runtime() -> None:
    """Re-exec under Houdini's hython (OpenUSD + OIIO + numpy) if needed."""
    try:
        import numpy  # noqa: F401
        import OpenImageIO  # noqa: F401
        from pxr import Sdf, Usd  # noqa: F401
        return
    except ImportError:
        if os.environ.get("_USD_VK_HYTHON_REEXEC") == "1":
            raise
        hython = _find_hython_executable()
        if hython and os.path.normcase(os.path.realpath(sys.executable)) != os.path.normcase(os.path.realpath(hython)):
            reexec_env = dict(os.environ)
            reexec_env["_USD_VK_HYTHON_REEXEC"] = "1"
            if os.name == "nt":
                raise SystemExit(subprocess.call([hython] + sys.argv, env=reexec_env))
            os.execve(hython, [hython] + sys.argv, reexec_env)
        raise


ensure_hython_runtime()

import numpy as np  # noqa: E402
import OpenImageIO as oiio  # noqa: E402
from pxr import Gf, Sdf, Tf, Usd, UsdGeom, UsdLux, UsdShade, Vt  # noqa: E402


# ============================================================================
# Native C++20 BC7 / BC4 / BC6H DDS DX10 Encoder Loader
# ============================================================================

def _find_vcvars64_windows() -> Optional[Path]:
    vswhere = (
        Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"))
        / "Microsoft Visual Studio"
        / "Installer"
        / "vswhere.exe"
    )
    if vswhere.is_file():
        for extra_flags in ([], ["-prerelease"]):
            proc = subprocess.run(
                [
                    str(vswhere),
                    "-latest",
                    "-products",
                    "*",
                    *extra_flags,
                    "-requires",
                    "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-property",
                    "installationPath",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            vs_path = proc.stdout.strip()
            if proc.returncode == 0 and vs_path:
                cand = Path(vs_path) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
                if cand.is_file():
                    return cand
    return None


def compile_and_load_bc_encoder() -> ctypes.CDLL:
    """Compile tools/alab_tailor/bc_encode.cpp once into temp cache and load via ctypes."""
    script_dir = Path(__file__).resolve().parent
    cpp_path = script_dir / "bc_encode.cpp"
    if not cpp_path.is_file():
        raise FileNotFoundError(f"Missing C++ block encoder source: {cpp_path}")

    src_hash = hashlib.sha256(cpp_path.read_bytes()).hexdigest()[:12]
    cache_dir = Path(tempfile.gettempdir())
    ext = ".dll" if os.name == "nt" else ".so"
    lib_path = cache_dir / f"usd_vk_bc_encode_{src_hash}{ext}"

    if not lib_path.is_file():
        tmp_lib = cache_dir / f"usd_vk_bc_encode_{src_hash}.{os.getpid()}{ext}"
        if os.name == "nt":
            tmp_obj = cache_dir / f"usd_vk_bc_encode_{src_hash}.{os.getpid()}.obj"
            vcvars = _find_vcvars64_windows()
            cl_cmd = (
                f'cl /nologo /O2 /std:c++20 /EHsc /W3 /LD '
                f'/Fo"{tmp_obj}" "{cpp_path}" /Fe"{tmp_lib}"'
            )
            if vcvars is not None:
                print(f"[bc_encode] Compiling {cpp_path.name} -> {lib_path} (MSVC via {vcvars.name}) ...")
                full_cmd = f'cmd.exe /d /s /c "call "{vcvars}" >nul && {cl_cmd}"'
                subprocess.run(full_cmd, check=True)
            else:
                print(f"[bc_encode] Compiling {cpp_path.name} -> {lib_path} (cl.exe) ...")
                subprocess.run(cl_cmd, check=True)
            for sidecar in (tmp_obj, tmp_lib.with_suffix(".lib"), tmp_lib.with_suffix(".exp")):
                try:
                    sidecar.unlink(missing_ok=True)
                except OSError:
                    pass
        else:
            cxx = GCC15_DEFAULT if os.path.isfile(GCC15_DEFAULT) else (shutil.which("g++") or "g++")
            cmd = [
                cxx, "-O3", "-march=native", "-std=c++20",
                "-Wall", "-Wextra", "-shared", "-fPIC",
                str(cpp_path), "-o", str(tmp_lib),
            ]
            print(f"[bc_encode] Compiling {cpp_path.name} -> {lib_path} ({cxx}) ...")
            subprocess.run(cmd, check=True)
        try:
            os.replace(tmp_lib, lib_path)
        except PermissionError:
            if not lib_path.is_file():
                raise
            try:
                tmp_lib.unlink(missing_ok=True)
            except OSError:
                pass

    lib = ctypes.CDLL(str(lib_path))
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

# Foreground renderCam story props promoted to crisp 1024px-2048px BC7
# (checked BEFORE CLUTTER_PREFIXES so hero toy boxes / surgery board are never demoted)
HERO_FOREGROUND_PREFIXES = (
    "decor_foam_hand",
    "decor_helmet_head01",
    "toy_box02",
    "toy_box03",
    "toy_curly_surgery",
    "electronics_oscilloscope01",
    "furniture_workbench01",
    "furniture_blackboard01",
    "furniture_chalkboard01",
)

HERO_PROP_EXACT_PREFIXES = (
    "structure_",
    "furniture_",
    "chemistry_beaker01",
    "chemistry_beaker02",
    "chemistry_beaker03",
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
    if low.startswith(HERO_FOREGROUND_PREFIXES):
        return "hero_foreground"
    if low.startswith(CLUTTER_PREFIXES):
        return "clutter"
    if low.startswith(HERO_PROP_EXACT_PREFIXES):
        return "hero_set"
    return "midground"


# Target resolution table: (tier_preset, entity_class) -> {slot: target_dim}
RESOLUTION_POLICY: Dict[Tuple[str, str], Dict[str, int]] = {
    # realtime preset: <= 2.0 GiB active GPU VRAM (crisp 1K characters + 1K foreground/hero props)
    ("realtime", "character"): {
        "surfaceColor": 1024, "ntu": 1024,
        "roughness": 1024, "metallic": 1024, "opacity": 1024, "ao": 512, "ior": 128,
    },
    ("realtime", "hero_foreground"): {
        "surfaceColor": 1024, "ntu": 1024,
        "roughness": 512, "metallic": 512, "opacity": 1024, "ao": 512, "ior": 128,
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
    # hero preset: <= 2.75 GiB active GPU VRAM (2K BC7 hero characters & foreground renderCam story props!)
    ("hero", "character"): {
        "surfaceColor": 2048, "ntu": 2048,
        "roughness": 512, "metallic": 512, "opacity": 1024, "ao": 512, "ior": 128,
    },
    ("hero", "hero_foreground"): {
        "surfaceColor": 2048, "ntu": 1024,
        "roughness": 512, "metallic": 512, "opacity": 512, "ao": 512, "ior": 128,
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

DXGI_FORMAT_BY_NAME: Dict[str, int] = {
    "BC4_UNORM": 80,
    "BC6H_UF16": 95,
    "BC7_UNORM": 98,
    "BC7_UNORM_SRGB": 99,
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


def compute_mip_count(width: int, height: int) -> int:
    m = max(1, width, height)
    levels = 1
    while m > 1:
        m >>= 1
        levels += 1
    return levels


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


def validate_dds_file(
    path: Path,
    expected_dxgi: Optional[int] = None,
    expected_block_bytes: Optional[int] = None,
    max_w: Optional[int] = None,
    max_h: Optional[int] = None,
) -> Optional[Tuple[int, int, int]]:
    """
    Validate a DDS DX10 file's 148-byte header AND exact mipchain payload byte size.
    Rejects truncated, corrupted, or mismatched-format cached files.
    Returns (width, height, dxgi_format) on success, else None.
    """
    if not path.is_file():
        return None
    try:
        file_size = path.stat().st_size
        if file_size < 148:
            return None
        with path.open("rb") as f:
            hdr = f.read(148)
        if len(hdr) != 148:
            return None
        magic, dw_size = struct.unpack_from("<II", hdr, 0)
        if magic != 0x20534444 or dw_size != 124:
            return None
        height, width = struct.unpack_from("<II", hdr, 12)
        mip_levels = struct.unpack_from("<I", hdr, 28)[0]
        pf_size, pf_flags, pf_fourcc = struct.unpack_from("<III", hdr, 76)
        if pf_size != 32 or (pf_flags & 0x4) == 0 or pf_fourcc != 0x30315844:
            return None
        dxgi_fmt, res_dim, _misc, array_size = struct.unpack_from("<IIII", hdr, 128)
        if width == 0 or height == 0 or res_dim != 3 or array_size != 1:
            return None
        if expected_dxgi is not None and dxgi_fmt != expected_dxgi:
            return None
        if max_w is not None and width > max_w:
            return None
        if max_h is not None and height > max_h:
            return None
        if mip_levels != compute_mip_count(width, height):
            return None
        blk = expected_block_bytes
        if blk is None:
            if dxgi_fmt == 80:
                blk = 8
            elif dxgi_fmt in (95, 98, 99):
                blk = 16
            else:
                return None
        expected_size = 148 + compute_compressed_vram_bytes(width, height, blk)
        if file_size != expected_size:
            return None
        return (width, height, dxgi_fmt)
    except OSError:
        return None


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


def write_clean_ior_exr(dst_path: Path, scalar: np.ndarray, dst_w: int, dst_h: int) -> float:
    """
    Write a compact 128x128 scanline FP16 single-channel IOR EXR with ZERO NaN/Inf
    and UV gutter padding cleanly filled with the tile's representative surface IOR
    (dielectric fallback 1.5), returning the representative IOR scalar.
    """
    valid_mask = np.isfinite(scalar) & (scalar > 1.001) & (scalar <= 8.0)
    if np.any(valid_mask):
        rep_ior = float(np.clip(np.median(scalar[valid_mask]), 1.01, 8.0))
    else:
        rep_ior = 1.5

    # Replace UV gutter zeros / non-finite padding with representative surface IOR
    # BEFORE downsampling so seams/gutters never bleed 0.0 or 1.0 into UV islands.
    clean = np.where(valid_mask, scalar, rep_ior).astype(np.float32)
    clean = np.clip(clean, 1.0, 8.0)

    src_h, src_w = clean.shape[:2]
    if src_w != dst_w or src_h != dst_h:
        if src_w % dst_w == 0 and src_h % dst_h == 0:
            fy, fx = src_h // dst_h, src_w // dst_w
            clean = clean.reshape(dst_h, fy, dst_w, fx).mean(axis=(1, 3)).astype(np.float32)
        else:
            buf_in = oiio.ImageBuf(oiio.ImageSpec(src_w, src_h, 1, oiio.FLOAT))
            buf_in.set_pixels(
                oiio.ROI(0, src_w, 0, src_h, 0, 1, 0, 1),
                np.ascontiguousarray(clean[:, :, np.newaxis], dtype=np.float32),
            )
            buf_out = oiio.ImageBufAlgo.resize(buf_in, roi=oiio.ROI(0, dst_w, 0, dst_h, 0, 1, 0, 1))
            clean = buf_out.get_pixels(oiio.FLOAT)[:, :, 0].astype(np.float32)

    clean = np.where(np.isfinite(clean), np.clip(clean, 1.0, 8.0), rep_ior).astype(np.float32)

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    if dst_path.exists() or dst_path.is_symlink():
        dst_path.unlink()

    # OIIO Python ImageOutput.write_image requires a 3D (H, W, C) float32 buffer;
    # OIIO converts float32 -> HALF cleanly (passing 2D or float16 writes corrupt NaN/Inf).
    spec = oiio.ImageSpec(dst_w, dst_h, 1, oiio.HALF)
    spec.channelnames = ("R",)
    spec.attribute("compression", "zips")
    out = oiio.ImageOutput.create(str(dst_path))
    if not out:
        raise RuntimeError(f"OIIO failed to create {dst_path}: {oiio.geterror()}")
    try:
        if not out.open(str(dst_path), spec):
            raise RuntimeError(f"OIIO open failed for {dst_path}: {out.geterror()}")
        if not out.write_image(np.ascontiguousarray(clean[:, :, np.newaxis], dtype=np.float32)):
            raise RuntimeError(f"OIIO write_image failed for {dst_path}: {out.geterror()}")
    finally:
        out.close()
    return rep_ior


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


def _slot_output_spec(slot: str, rel_src: str) -> Tuple[str, str, int]:
    """Return (rel_dst, fmt_name, block_bytes) for a semantic ALab texture slot."""
    if slot == "ior":
        return rel_src, "R16F_EXR", 0
    if slot in ("surfaceColor", "emissive"):
        return rel_src[:-4] + ".dds", "BC7_UNORM_SRGB", 16
    if slot == "ntu":
        return rel_src[:-4] + ".dds", "BC7_UNORM", 16
    if slot == "DomeLight":
        return rel_src[:-4] + ".dds", "BC6H_UF16", 16
    # roughness, metallic, opacity, ao -> BC4_UNORM
    return rel_src[:-4] + ".dds", "BC4_UNORM", 8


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
                # Keep structure_roof opacity & workbench roughness at 1024px in hero tier
                if tier == "hero" and entity.lower().startswith("structure_roof") and slot == "opacity":
                    target_dim = 1024
                elif tier == "hero" and entity.lower().startswith("furniture_workbench01") and slot == "roughness":
                    target_dim = 1024

                replaced_exrs.add(rel_src)
                rel_dst, fmt_name, block_bytes = _slot_output_spec(slot, rel_src)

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
                target_dim = RESOLUTION_POLICY[(tier, "character")].get(slot, 1024)
                rel_dst, fmt_name, block_bytes = _slot_output_spec(slot, rel_src)
                jobs.append(TextureJob(
                    src_path=src_fp,
                    dst_path=dst_alab / rel_dst,
                    rel_src=rel_src,
                    rel_dst=rel_dst,
                    entity="baked_procedurals_char",
                    entity_class="character",
                    slot=slot,
                    target_w=target_dim,
                    target_h=target_dim,
                    fmt_name=fmt_name,
                    block_bytes=block_bytes,
                ))

    return jobs, replaced_exrs


def process_single_texture(job: TextureJob, bc_lib: ctypes.CDLL, skip_existing: bool = False) -> Dict[str, Any]:
    """Read EXR, convert color space & clamp ringing, compress to DDS DX10 (or compact IOR EXR)."""
    if skip_existing and job.dst_path.is_file():
        if job.slot == "ior":
            inp = oiio.ImageInput.open(str(job.dst_path))
            if inp:
                spec = inp.spec()
                arr_cached = inp.read_image("float")
                inp.close()
                if (
                    arr_cached is not None
                    and spec.width == job.target_w
                    and spec.height == job.target_h
                    and np.all(np.isfinite(arr_cached))
                    and float(arr_cached.min()) >= 1.0
                ):
                    rep_ior = float(np.median(arr_cached))
                    return {
                        "rel_dst": job.rel_dst, "entity": job.entity, "slot": job.slot,
                        "entity_class": job.entity_class, "fmt": job.fmt_name,
                        "orig_w": spec.width, "orig_h": spec.height,
                        "dst_w": spec.width, "dst_h": spec.height,
                        "disk_bytes": job.dst_path.stat().st_size, "vram_bytes": 0,
                        "active_gpu": False, "rep_ior": round(rep_ior, 4),
                    }
        else:
            expected_dxgi = DXGI_FORMAT_BY_NAME.get(job.fmt_name)
            valid_dds = validate_dds_file(
                job.dst_path,
                expected_dxgi=expected_dxgi,
                expected_block_bytes=job.block_bytes,
                max_w=job.target_w,
                max_h=job.target_h,
            )
            if valid_dds is not None:
                dst_w, dst_h, _ = valid_dds
                out_bytes = job.dst_path.stat().st_size
                vram_bytes = compute_compressed_vram_bytes(dst_w, dst_h, job.block_bytes)
                return {
                    "rel_dst": job.rel_dst, "entity": job.entity, "slot": job.slot,
                    "entity_class": job.entity_class, "fmt": job.fmt_name,
                    "orig_w": dst_w, "orig_h": dst_h, "dst_w": dst_w, "dst_h": dst_h,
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
        rep_ior = write_clean_ior_exr(job.dst_path, scalar, dst_w, dst_h)
        out_bytes = job.dst_path.stat().st_size
        return {
            "rel_dst": job.rel_dst, "entity": job.entity, "slot": job.slot,
            "entity_class": job.entity_class, "fmt": job.fmt_name,
            "orig_w": orig_w, "orig_h": orig_h, "dst_w": dst_w, "dst_h": dst_h,
            "disk_bytes": out_bytes, "vram_bytes": 0, "active_gpu": False,
            "rep_ior": round(rep_ior, 4),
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
        "rel_dst": job.rel_dst, "entity": job.entity, "slot": job.slot,
        "entity_class": job.entity_class, "fmt": job.fmt_name,
        "orig_w": orig_w, "orig_h": orig_h, "dst_w": dst_w, "dst_h": dst_h,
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

    stats = {
        "layers_rewritten": 0,
        "layers_unchanged": 0,
        "paths_rewritten": 0,
        "udim_paths_rewritten": 0,
        "variant_paths_rewritten": 0,
        "timesample_paths_rewritten": 0,
    }

    def has_matching_tailored_dds(abs_dir_rel: str, raw_asset_path: str) -> bool:
        norm = os.path.normpath(os.path.join(abs_dir_rel, raw_asset_path)).replace("\\", "/")
        if not norm.lower().endswith(".exr"):
            return False
        cand_dds = norm[:-4] + ".dds"
        if "<udim>" in cand_dds.lower():
            parent_dir = dst_alab / os.path.dirname(cand_dds)
            if not parent_dir.is_dir():
                return False
            fname_pat = re.compile(
                "^" + re.sub(r"<udim>", r"\\d{4}", re.escape(os.path.basename(cand_dds)), flags=re.IGNORECASE) + "$",
                re.IGNORECASE,
            )
            return any(fname_pat.match(f) for f in os.listdir(parent_dir))
        return cand_dds in tailored_rel_set

    def rewrite_asset_path_value(val: Any, layer_rel_dir: str) -> Optional[Tuple[Sdf.AssetPath, str]]:
        if not isinstance(val, Sdf.AssetPath) or not val.path:
            return None
        raw_path = val.path
        if not raw_path.lower().endswith(".exr"):
            return None
        # Keep IOR as clean compact EXR
        slot = classify_texture_slot(os.path.basename(raw_path))
        if slot == "ior":
            return None
        if not has_matching_tailored_dds(layer_rel_dir, raw_path):
            return None
        return Sdf.AssetPath(raw_path[:-4] + ".dds"), (slot or "surfaceColor")

    def walk_prim_specs(
        layer: Sdf.Layer,
        prim_spec: Sdf.PrimSpec,
        layer_rel_dir: str,
        modified: List[bool],
        in_variant: bool = False,
    ) -> None:
        # Check inputs:file (UsdUVTexture) and inputs:texture:file (DomeLight)
        for attr_name in ("inputs:file", "inputs:texture:file"):
            attr_spec = prim_spec.attributes.get(attr_name)
            if attr_spec is None:
                continue

            rewritten_slot: Optional[str] = None

            # 1. Default value
            if attr_spec.HasDefaultValue():
                res = rewrite_asset_path_value(attr_spec.default, layer_rel_dir)
                if res is not None:
                    new_ap, slot = res
                    attr_spec.default = new_ap
                    modified[0] = True
                    rewritten_slot = slot
                    stats["paths_rewritten"] += 1
                    if in_variant:
                        stats["variant_paths_rewritten"] += 1
                    if "<udim>" in new_ap.path.lower():
                        stats["udim_paths_rewritten"] += 1

            # 2. Time-sampled asset paths (animated texture sequences)
            for t in list(layer.ListTimeSamplesForPath(attr_spec.path)):
                ts_val = layer.QueryTimeSample(attr_spec.path, t)
                res = rewrite_asset_path_value(ts_val, layer_rel_dir)
                if res is not None:
                    new_ap, slot = res
                    layer.SetTimeSample(attr_spec.path, t, new_ap)
                    modified[0] = True
                    rewritten_slot = slot
                    stats["paths_rewritten"] += 1
                    stats["timesample_paths_rewritten"] += 1
                    if in_variant:
                        stats["variant_paths_rewritten"] += 1
                    if "<udim>" in new_ap.path.lower():
                        stats["udim_paths_rewritten"] += 1

            # Author explicit inputs:sourceColorSpace on UsdUVTexture shaders
            if rewritten_slot is not None and attr_name == "inputs:file":
                cs_token = "sRGB" if rewritten_slot in ("surfaceColor", "emissive") else "raw"
                cs_spec = prim_spec.attributes.get("inputs:sourceColorSpace")
                if cs_spec is None:
                    cs_spec = Sdf.AttributeSpec(prim_spec, "inputs:sourceColorSpace", Sdf.ValueTypeNames.Token)
                cs_spec.default = cs_token

        # Recurse into variantSets so variant switches also resolve tailored DDS cleanly!
        for vs in prim_spec.variantSets.values():
            for variant in vs.variants.values():
                walk_prim_specs(layer, variant.primSpec, layer_rel_dir, modified, in_variant=True)

        for child in prim_spec.nameChildren:
            walk_prim_specs(layer, child, layer_rel_dir, modified, in_variant=in_variant)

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
            walk_prim_specs(anon, root_prim, rel_dir, modified, in_variant=False)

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


def _get_curve_max_width_cap(prim_path_str: str, stride: int) -> Optional[float]:
    """Return physical max ribbon width cap (in ALab cm units) for decimated fibers."""
    if stride <= 1:
        return None
    low = prim_path_str.lower()
    if "weave_sweater" in low and "fuzz" in low:
        return 0.032
    if "weave_sweater" in low and "weaveorknit" in low:
        return 0.095
    if "alfro_body_main" in low:
        return 0.055
    if "alfro_body_short" in low:
        return 0.035
    return None


def _get_curve_min_width_floor(prim_path_str: str) -> Optional[float]:
    """
    Return physical minimum ribbon width floor (in ALab cm units) for sub-pixel hero fluff
    so delicate fibers like Stoat's tail don't alias into 1/22-pixel static dots.
    """
    low = prim_path_str.lower()
    if "alfro_tail_main" in low:
        return 0.025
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
    <= total_budget while keeping Stoat's knit sweater (`weave_Sweater/WeaveOrKnit`)
    and feathery tail (`alfro_tail_main`) 100% intact (stride=1, zero knit gaps!)
    and devoting generous density (~350K-450K segs at 850K budget) to plush fur.
    """
    strides: Dict[str, int] = {}
    small_thresh = 40_000
    med_thresh = 200_000

    used_segs = 0
    large_prims: List[Dict[str, Any]] = []

    for info in prim_infos:
        segs = info["n_segs"]
        p = info["path"]
        low = p.lower()

        # Hero silhouette protection: keep knit sweater yarn (zero vertical knit gaps!),
        # Stoat tail puff, and small hero prims at stride=1 whenever budget allows.
        is_protected_knit = ("weave_sweater" in low and "weaveorknit" in low and total_budget >= 550_000)
        is_protected_tail = ("alfro_tail_main" in low)
        if is_protected_knit or is_protected_tail or segs <= small_thresh:
            strides[p] = 1
            used_segs += segs
        elif segs <= med_thresh:
            # Gentle stride on Remi's small wing hair (3) & Stoat head_A (2) so the bulk
            # of the hero curve budget enriches Stoat's plush white body coat & sweater fuzz.
            if "alfro_wing_" in low:
                st = 3 if total_budget <= 950_000 else 2
            elif "alfro_head_a" in low:
                st = 2 if total_budget <= 950_000 else 1
            else:
                target = max(20_000, min(segs, int(total_budget * 0.12)))
                st = min(4, max(1, int(math.ceil(segs / max(1, target)))))
            strides[p] = st
            used_segs += int(math.ceil(segs / st))
        else:
            large_prims.append(info)

    if large_prims:
        rem_budget = max(50_000, total_budget - used_segs)
        # Weight by segs^0.72 so 14.9M alfro_body_main gets ~76% (~350K-450K segs at 850K budget)
        # while alfro_body_short & weave_Sweater/Fuzz also receive 2x-3x richer plush density.
        weights = [float(max(1, info["n_segs"])) ** 0.72 for info in large_prims]
        w_sum = sum(weights) or 1.0
        for info, w in zip(large_prims, weights):
            share = max(18_000, int(rem_budget * (w / w_sum)))
            st = max(1, int(math.ceil(info["n_segs"] / share)))
            strides[info["path"]] = st

    # Final safety pass: if sum still slightly exceeds budget, bump largest non-protected prim's stride
    def est_total() -> int:
        return sum(int(math.ceil(info["n_segs"] / strides[info["path"]])) for info in prim_infos)

    while est_total() > total_budget and prim_infos:
        candidates = [
            inf for inf in prim_infos
            if not (
                ("weave_sweater" in inf["path"].lower() and "weaveorknit" in inf["path"].lower() and total_budget >= 550_000)
                or "alfro_tail_main" in inf["path"].lower()
            )
        ] or prim_infos
        biggest = max(candidates, key=lambda inf: inf["n_segs"] / strides[inf["path"]])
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

    def resolve_proc_dds(raw_path: str) -> Optional[Tuple[str, str]]:
        if not raw_path or not raw_path.lower().endswith(".exr"):
            return None
        slot = classify_texture_slot(os.path.basename(raw_path)) or "surfaceColor"
        if slot == "ior":
            return None
        new_path = raw_path[:-4] + ".dds"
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
        if not ok:
            return None
        authored_rel = new_path.replace("\\", "/")
        if not authored_rel.startswith(("./", "../", "/")):
            authored_rel = "./" + authored_rel
        return authored_rel, slot

    def walk(spec: Sdf.PrimSpec) -> None:
        attr_spec = spec.attributes.get("inputs:file")
        if attr_spec is not None:
            rewritten_slot: Optional[str] = None
            if attr_spec.HasDefaultValue():
                val = attr_spec.default
                if isinstance(val, Sdf.AssetPath):
                    res = resolve_proc_dds(val.path)
                    if res is not None:
                        authored_rel, slot = res
                        attr_spec.default = Sdf.AssetPath(authored_rel)
                        rewritten_slot = slot
                        rewritten[0] += 1
            for t in list(anon.ListTimeSamplesForPath(attr_spec.path)):
                ts_val = anon.QueryTimeSample(attr_spec.path, t)
                if isinstance(ts_val, Sdf.AssetPath):
                    res = resolve_proc_dds(ts_val.path)
                    if res is not None:
                        authored_rel, slot = res
                        anon.SetTimeSample(attr_spec.path, t, Sdf.AssetPath(authored_rel))
                        rewritten_slot = slot
                        rewritten[0] += 1
            if rewritten_slot is not None:
                cs_token = "sRGB" if rewritten_slot in ("surfaceColor", "emissive") else "raw"
                cs_spec = spec.attributes.get("inputs:sourceColorSpace")
                if cs_spec is None:
                    cs_spec = Sdf.AttributeSpec(spec, "inputs:sourceColorSpace", Sdf.ValueTypeNames.Token)
                cs_spec.default = cs_token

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

    src_bp_real = os.path.normcase(os.path.realpath(str(src_bp_dir)))
    ref_time = Usd.TimeCode(1004.0)

    def _is_under_src_bp(layer_path: str) -> bool:
        norm_layer = os.path.normcase(os.path.realpath(layer_path))
        try:
            return os.path.commonpath([norm_layer, src_bp_real]) == src_bp_real
        except ValueError:
            return False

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
        if not _is_under_src_bp(stack[0].layer.realPath):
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

            max_width_cap = _get_curve_max_width_cap(info["path"], stride)
            min_width_floor = _get_curve_min_width_floor(info["path"])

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

                # Widths with width * sqrt(stride) visual volume compensation + organic fiber bounds
                if f_idx == 0 or w_has_ts:
                    raw_w = w_attr.Get(tc)
                    if raw_w is not None and len(raw_w) > 0:
                        sw = _slice_primvar_value(raw_w, w_interp, kept_c, kept_v, num_curves_src, num_verts_src)
                        if sw is not None:
                            w_np = np.asarray(sw, dtype=np.float32) * float(width_scale)
                            if min_width_floor is not None:
                                w_np = np.maximum(w_np, float(min_width_floor))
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
# Non-Destructive Look-Dev Screen Fidelity Overrides (--lookdev-screens)
# ============================================================================

def _srgb_u8_to_linear_f32(img_u8: np.ndarray) -> np.ndarray:
    """Convert sRGB uint8 (H, W, 3) image to exact Linear Rec.709 float32."""
    s = img_u8.astype(np.float32) * (1.0 / 255.0)
    return np.where(s <= 0.04045, s / 12.92, np.power((s + 0.055) / 1.055, 2.4)).astype(np.float32)


def _find_bold_sans_font(size: int) -> Any:
    """Locate a crisp sans-serif TrueType font for the TV test-card caption."""
    from PIL import ImageFont

    candidates: List[str] = []
    if os.name == "nt":
        win_fonts = Path(os.environ.get("WINDIR", r"C:\Windows")) / "Fonts"
        candidates.extend(
            str(win_fonts / name)
            for name in ("arialbd.ttf", "segoeuib.ttf", "calibrib.ttf", "verdanab.ttf")
        )
    elif sys.platform == "darwin":
        candidates.extend(
            (
                "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
                "/Library/Fonts/Arial Bold.ttf",
                "/System/Library/Fonts/Helvetica.ttc",
            )
        )
    candidates.extend(
        (
            "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
            "/usr/share/fonts/liberation-sans/LiberationSans-Bold.ttf",
            "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf",
            "/usr/share/fonts/gnu-free/FreeSansBold.ttf",
        )
    )
    for fp in candidates:
        if os.path.isfile(fp):
            return ImageFont.truetype(fp, size)
    try:
        return ImageFont.load_default(size=size)
    except TypeError:
        return ImageFont.load_default()


def _gaussian_blur_f32(arr: np.ndarray, radius: float) -> np.ndarray:
    """Fast smooth Gaussian blur for single-channel float32 [0,1] phosphor masks."""
    from PIL import Image, ImageFilter

    u8 = np.clip(arr * 255.0 + 0.5, 0.0, 255.0).astype(np.uint8)
    im = Image.fromarray(u8, mode="L").filter(ImageFilter.GaussianBlur(radius=radius))
    return np.asarray(im, dtype=np.float32) * (1.0 / 255.0)


def _generate_oscilloscope_screen_textures(
    src_alab: Path,
    dst_alab: Path,
    bc_lib: ctypes.CDLL,
    res: int = 1024,
) -> Dict[str, Any]:
    """
    Derive glowing green phosphor CRT diffuse + emissive DDS textures directly from
    ALab's own `electronics_oscilloscope01_surfaceColor.1001.exr` wireframe hypercube mask.
    """
    rel_tex_dir = (
        "fragment/look/surfacing/electronics_oscilloscope01/render_high/texture/"
        "look_surfacing_electronics_oscilloscope01_render_high_texture"
    )
    src_exr = src_alab / rel_tex_dir / "electronics_oscilloscope01_surfaceColor.1001.exr"
    if not src_exr.is_file():
        raise FileNotFoundError(f"Missing source oscilloscope screen EXR: {src_exr}")

    arr, ch_names, _, _ = read_exr_smart_mip(src_exr, res, res)
    rgb_src = extract_channels_for_slot(arr, ch_names, want_rgb=True)
    # Resize to exact `res x res` if needed
    sh, sw = rgb_src.shape[:2]
    if sw != res or sh != res:
        buf_in = oiio.ImageBuf(oiio.ImageSpec(sw, sh, 3, oiio.FLOAT))
        buf_in.set_pixels(oiio.ROI(0, sw, 0, sh, 0, 1, 0, 3), np.ascontiguousarray(rgb_src, dtype=np.float32))
        buf_out = oiio.ImageBufAlgo.resize(buf_in, roi=oiio.ROI(0, res, 0, res, 0, 1, 0, 3))
        rgb_src = np.ascontiguousarray(buf_out.get_pixels(oiio.FLOAT)[:, :, :3], dtype=np.float32)

    luma = 0.2126 * rgb_src[:, :, 0] + 0.7152 * rgb_src[:, :, 1] + 0.0722 * rgb_src[:, :, 2]

    # Isolate the circular CRT interior (measured center=(0.5029, 0.4014), outer ring r=0.3660)
    # Exclude the black bezel ring (r > 0.340) so ONLY ALab's wireframe hypercube emits phosphor!
    yy, xx = np.mgrid[0:res, 0:res].astype(np.float32)
    nx = (xx + 0.5) / float(res) - 0.5029
    ny = (yy + 0.5) / float(res) - 0.4014
    rr = np.sqrt(nx * nx + ny * ny)

    inner_cube_mask = np.clip((0.342 - rr) / 0.014, 0.0, 1.0)
    screen_circle_mask = np.clip((0.368 - rr) / 0.012, 0.0, 1.0)
    crt_vignette = np.clip(1.0 - 0.48 * ((rr / 0.365) ** 2), 0.35, 1.0)

    # Extract ALab's dark wireframe cube lines on bright white (~1.36) background
    line_raw = np.clip((1.28 - luma) / 1.02, 0.0, 1.0) * inner_cube_mask
    line_core = np.clip(np.power(line_raw, 0.72) * 1.20, 0.0, 1.0)

    # Soft phosphor bloom halo around wireframe lines
    halo_tight = _gaussian_blur_f32(line_core, radius=max(1.5, res / 300.0)) * screen_circle_mask
    halo_wide = _gaussian_blur_f32(line_core, radius=max(4.0, res / 95.0)) * screen_circle_mask

    # Subtle CRT phosphor dot/scanline micro-texture
    scan = 0.965 + 0.035 * np.sin(yy * (math.pi * 0.5))

    # 1. Dark olive-sage CRT screen diffuse face (linear Rec.709)
    crt_face = np.zeros((res, res, 3), dtype=np.float32)
    crt_face[:, :, 0] = (0.036 * crt_vignette + 0.14 * line_core) * screen_circle_mask
    crt_face[:, :, 1] = (0.056 * crt_vignette + 0.30 * line_core) * screen_circle_mask
    crt_face[:, :, 2] = (0.040 * crt_vignette + 0.13 * line_core) * screen_circle_mask

    # 2. Glowing green phosphor emissive map (color=(0.45, 1.0, 0.42), linear Rec.709)
    phosphor_strength = np.clip(
        (line_core * 0.92 + halo_tight * 0.34 + halo_wide * 0.12) * scan,
        0.0,
        1.0,
    )
    crt_emit = np.zeros((res, res, 3), dtype=np.float32)
    base_glow = 0.032 * crt_vignette * screen_circle_mask
    crt_emit[:, :, 0] = np.clip(base_glow * 0.65 + 0.45 * phosphor_strength, 0.0, 1.0)
    crt_emit[:, :, 1] = np.clip(base_glow * 1.15 + 1.00 * phosphor_strength, 0.0, 1.0)
    crt_emit[:, :, 2] = np.clip(base_glow * 0.72 + 0.42 * phosphor_strength, 0.0, 1.0)

    dst_tex_dir = dst_alab / rel_tex_dir
    dst_tex_dir.mkdir(parents=True, exist_ok=True)
    color_dds = dst_tex_dir / "electronics_oscilloscope01_lookdev_screen_color.dds"
    emit_dds = dst_tex_dir / "electronics_oscilloscope01_lookdev_screen_emissive.dds"

    for out_dds, img_f32 in ((color_dds, crt_face), (emit_dds, crt_emit)):
        buf = np.ascontiguousarray(img_f32, dtype=np.float32)
        rc = bc_lib.bc_encode_dds_bc7(
            str(out_dds).encode("utf-8"),
            buf.ctypes.data,
            res, res, 3, res, res,
            0,  # already Linear Rec.709
            1,  # encode sRGB (DXGI_FORMAT_BC7_UNORM_SRGB = 99)
            0,  # not normal map
            1,  # flip vertically for OpenUSD bottom-left UV origin
        )
        if rc != 0 or validate_dds_file(out_dds, expected_dxgi=99, expected_block_bytes=16) is None:
            raise RuntimeError(f"Failed to encode/validate oscilloscope lookdev DDS: {out_dds}")

    # Patch tailored oscilloscope render_high.usda (strictly inside dst_alab!)
    layer_rel = (
        "fragment/look/surfacing/electronics_oscilloscope01/render_high/binding/"
        "look_surfacing_electronics_oscilloscope01_render_high_binding/render_high.usda"
    )
    dst_layer_path = dst_alab / layer_rel
    stage = Usd.Stage.Open(str(dst_layer_path))
    if not stage:
        raise RuntimeError(f"Failed to open tailored oscilloscope layer: {dst_layer_path}")

    tex_prefix = "../../texture/look_surfacing_electronics_oscilloscope01_render_high_texture"

    # Dedicated phosphor CRT screen material for /root/GEO/screen_M_geo
    mat_scr = UsdShade.Material.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_screen")
    sh_scr = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_screen/screen_surface")
    sh_scr.CreateIdAttr("UsdPreviewSurface")
    sh_scr.CreateInput("metallic", Sdf.ValueTypeNames.Float).Set(0.0)
    sh_scr.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(0.32)
    sh_scr.CreateInput("ior", Sdf.ValueTypeNames.Float).Set(1.45)
    sh_scr.CreateInput("opacity", Sdf.ValueTypeNames.Float).Set(1.0)
    sh_scr.CreateOutput("surface", Sdf.ValueTypeNames.Token)
    mat_scr.CreateSurfaceOutput().ConnectToSource(sh_scr.ConnectableAPI(), "surface")

    pv_scr = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_screen/st_reader")
    pv_scr.CreateIdAttr("UsdPrimvarReader_float2")
    pv_scr.CreateInput("varname", Sdf.ValueTypeNames.String).Set("st")
    pv_scr.CreateOutput("result", Sdf.ValueTypeNames.Float2)

    tx_col = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_screen/screen_color_tex")
    tx_col.CreateIdAttr("UsdUVTexture")
    tx_col.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(f"{tex_prefix}/{color_dds.name}")
    tx_col.CreateInput("sourceColorSpace", Sdf.ValueTypeNames.Token).Set("sRGB")
    tx_col.CreateInput("wrapS", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_col.CreateInput("wrapT", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_col.CreateInput("st", Sdf.ValueTypeNames.Float2).ConnectToSource(pv_scr.ConnectableAPI(), "result")
    tx_col.CreateOutput("rgb", Sdf.ValueTypeNames.Float3)
    sh_scr.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).ConnectToSource(tx_col.ConnectableAPI(), "rgb")

    tx_emit = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_screen/screen_emissive_tex")
    tx_emit.CreateIdAttr("UsdUVTexture")
    tx_emit.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(f"{tex_prefix}/{emit_dds.name}")
    tx_emit.CreateInput("sourceColorSpace", Sdf.ValueTypeNames.Token).Set("sRGB")
    tx_emit.CreateInput("wrapS", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_emit.CreateInput("wrapT", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_emit.CreateInput("st", Sdf.ValueTypeNames.Float2).ConnectToSource(pv_scr.ConnectableAPI(), "result")
    tx_emit.CreateOutput("rgb", Sdf.ValueTypeNames.Float3)
    sh_scr.CreateInput("emissiveColor", Sdf.ValueTypeNames.Color3f).ConnectToSource(tx_emit.ConnectableAPI(), "rgb")

    # Dedicated clear reflective CRT glass material for /root/GEO/screenGlass_M_geo
    mat_gl = UsdShade.Material.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_glass")
    sh_gl = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_oscilloscope_glass/glass_surface")
    sh_gl.CreateIdAttr("UsdPreviewSurface")
    sh_gl.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(0.88, 0.96, 0.90))
    sh_gl.CreateInput("metallic", Sdf.ValueTypeNames.Float).Set(0.0)
    sh_gl.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(0.04)
    sh_gl.CreateInput("ior", Sdf.ValueTypeNames.Float).Set(1.5)
    sh_gl.CreateInput("opacity", Sdf.ValueTypeNames.Float).Set(0.06)
    sh_gl.CreateOutput("surface", Sdf.ValueTypeNames.Token)
    mat_gl.CreateSurfaceOutput().ConnectToSource(sh_gl.ConnectableAPI(), "surface")

    scr_prim = stage.OverridePrim("/root/GEO/screen_M_geo")
    UsdShade.MaterialBindingAPI.Apply(scr_prim).Bind(mat_scr, materialPurpose=UsdShade.Tokens.full)
    gl_prim = stage.OverridePrim("/root/GEO/screenGlass_M_geo")
    UsdShade.MaterialBindingAPI.Apply(gl_prim).Bind(mat_gl, materialPurpose=UsdShade.Tokens.full)
    stage.GetRootLayer().Save()

    return {
        "asset": "electronics_oscilloscope01",
        "layer": layer_rel,
        "dds_files": [
            f"{rel_tex_dir}/{color_dds.name}",
            f"{rel_tex_dir}/{emit_dds.name}",
        ],
        "disk_bytes": color_dds.stat().st_size + emit_dds.stat().st_size,
        "vram_bytes": 2 * compute_compressed_vram_bytes(res, res, 16),
    }


def _render_tv_testcard_srgb_u8(res: int = 1024) -> np.ndarray:
    """
    Generate a crisp SMPTE / BBC Test Card F style 'ANIMAL LOGIC COLOUR' test card
    aligned to `electronics_portable_tv01/GEO/screen01_M_geo` visible UVs
    (u in [0.015, 0.985], v in [0.015, 0.910] -> top-down y in [0.090, 0.985]).
    """
    from PIL import Image, ImageDraw, ImageFilter

    ss = res * 2  # 2x supersampled for razor-sharp anti-aliased lines, circles, and text
    img = Image.new("RGB", (ss, ss), (16, 18, 20))
    draw = ImageDraw.Draw(img)

    # Active CRT screen rectangle matching screen01_M_geo UV bounds (u: 0.007..0.993, v: 0.007..0.916)
    x0 = int(round(ss * 0.020))
    x1 = int(round(ss * 0.980))
    y0 = int(round(ss * 0.095))
    y1 = int(round(ss * 0.975))
    w = x1 - x0
    h = y1 - y0

    # Base medium-gray Test Card F field
    draw.rectangle([x0, y0, x1, y1], fill=(116, 118, 120))

    # 12x10 grid cells
    cols, rows = 12, 10
    cw = w / float(cols)
    ch = h / float(rows)

    # Top blue castellation border (row 0) & bottom dark-green castellation border (row 9)
    top_h = int(round(ch * 0.72))
    bot_h = int(round(ch * 0.70))
    for c in range(cols):
        bx0 = int(round(x0 + c * cw))
        bx1 = int(round(x0 + (c + 1) * cw))
        top_col = (28, 86, 214) if (c % 2 == 0) else (16, 28, 62)
        draw.rectangle([bx0, y0, bx1, y0 + top_h], fill=top_col)
        bot_col = (26, 98, 48) if (c % 2 == 0) else (14, 34, 24)
        draw.rectangle([bx0, y1 - bot_h, bx1, y1], fill=bot_col)

    # Centered white-and-black calibration pointer triangle at top border
    tcx = x0 + w // 2
    tri_r = int(round(cw * 0.34))
    draw.polygon([(tcx - tri_r, y0), (tcx + tri_r, y0), (tcx, y0 + top_h)], fill=(238, 238, 236))
    draw.polygon([(tcx - tri_r // 2, y0), (tcx + tri_r // 2, y0), (tcx, y0 + int(top_h * 0.55))], fill=(26, 28, 30))

    # Inner grid area (between top and bottom castellation strips)
    gy0 = y0 + top_h
    gy1 = y1 - bot_h
    gh = gy1 - gy0

    # Left vertical grayscale wedge (column 1) + subtle vertical reference strip (column 2)
    gx_l0 = int(round(x0 + 1.0 * cw))
    gx_l1 = int(round(x0 + 2.0 * cw))
    gray_steps = [232, 198, 160, 118, 76, 36]
    step_h = gh / float(len(gray_steps))
    for i, gv in enumerate(gray_steps):
        sy0 = int(round(gy0 + i * step_h))
        sy1 = int(round(gy0 + (i + 1) * step_h))
        draw.rectangle([gx_l0, sy0, gx_l1, sy1], fill=(gv, gv, gv))

    # Thin vertical dark contrast strip immediately right of grayscale wedge
    gx_l2a = int(round(x0 + 2.18 * cw))
    gx_l2b = int(round(x0 + 2.48 * cw))
    draw.rectangle([gx_l2a, gy0 + int(gh * 0.08), gx_l2b, gy1 - int(gh * 0.14)], fill=(54, 56, 58))

    # Right inner alignment column (column 9: red/maroon top -> neutral grays)
    gx_r0 = int(round(x0 + 9.0 * cw))
    gx_r1 = int(round(x0 + 9.95 * cw))
    r_bands = [
        (0.00, 0.30, (198, 42, 46)),
        (0.30, 0.55, (118, 48, 52)),
        (0.55, 0.78, (88, 86, 88)),
        (0.78, 1.00, (156, 158, 160)),
    ]
    for f0, f1, col in r_bands:
        draw.rectangle([gx_r0, int(round(gy0 + f0 * gh)), gx_r1, int(round(gy0 + f1 * gh))], fill=col)

    # Rightmost PAL/Test Card F chromatic color blocks (column 10: Blue, Red, Magenta, Green, Cyan, Yellow)
    gx_c0 = int(round(x0 + 10.0 * cw))
    gx_c1 = int(round(x0 + 11.0 * cw))
    pal_colors = [
        (36, 78, 220),   # Blue
        (216, 44, 46),   # Red
        (206, 48, 198),  # Magenta
        (42, 196, 62),   # Green
        (36, 196, 214),  # Cyan
        (232, 198, 42),  # Yellow
    ]
    p_step_h = (gh * 0.86) / float(len(pal_colors))
    for i, col in enumerate(pal_colors):
        sy0 = int(round(gy0 + i * p_step_h))
        sy1 = int(round(gy0 + (i + 1) * p_step_h))
        draw.rectangle([gx_c0, sy0, gx_c1, sy1], fill=col)
    draw.rectangle([gx_c0, int(round(gy0 + gh * 0.86)), gx_c1, gy1], fill=(168, 170, 172))

    # Crisp white square Test Card F grid lines
    grid_lw = max(3, ss // 340)
    for c in range(1, cols):
        gx = int(round(x0 + c * cw))
        draw.line([(gx, gy0), (gx, gy1)], fill=(228, 230, 228), width=grid_lw)
    for r in range(1, rows - 1):
        gy = int(round(y0 + r * ch))
        draw.line([(x0, gy), (x1, gy)], fill=(228, 230, 228), width=grid_lw)

    # Diagonal corner calibration triangles (classic Test Card F corners)
    cdx = int(round(cw * 1.05))
    cdy = int(round(ch * 1.15))
    draw.polygon([(x0, gy0), (x0 + cdx, gy0), (x0, gy0 + cdy)], fill=(214, 216, 214))
    draw.polygon([(x1, gy0), (x1 - cdx, gy0), (x1, gy0 + cdy)], fill=(214, 216, 214))
    draw.polygon([(x0, gy1), (x0 + cdx, gy1), (x0, gy1 - cdy)], fill=(214, 216, 214))
    draw.polygon([(x1, gy1), (x1 - cdx, gy1), (x1, gy1 - cdy)], fill=(214, 216, 214))

    # Upper horizontal white pulse box (above center target circle)
    pb_x0 = int(round(x0 + 3.05 * cw))
    pb_x1 = int(round(x0 + 8.95 * cw))
    pb_y0 = int(round(gy0 + 0.35 * ch))
    pb_y1 = int(round(gy0 + 1.25 * ch))
    draw.rectangle([pb_x0, pb_y0, pb_x1, pb_y1], fill=(236, 238, 234))
    pad_x = int(round((pb_x1 - pb_x0) * 0.14))
    pad_y = int(round((pb_y1 - pb_y0) * 0.32))
    draw.rectangle([pb_x0 + pad_x, pb_y0 + pad_y, pb_x1 - pad_x, pb_y1 - pad_y], fill=(24, 26, 28))

    # Center Target Medallion Circle (Stoat & Lab badge matching GT reference!)
    mcx = int(round(x0 + 5.95 * cw))
    mcy = int(round(gy0 + 4.05 * ch))
    mr = int(round(min(w, h) * 0.255))

    # Render medallion scene on its own RGBA layer and composite cleanly inside circular mask
    med = Image.new("RGB", (ss, ss), (108, 134, 124))
    md = ImageDraw.Draw(med)
    # Studio wall gradient + warm wooden workbench strip at bottom of circle
    md.rectangle([mcx - mr, mcy - mr, mcx + mr, mcy + mr], fill=(116, 142, 132))
    md.rectangle([mcx - mr, mcy + int(mr * 0.56), mcx + mr, mcy + mr], fill=(178, 132, 74))
    md.rectangle([mcx - mr, mcy + int(mr * 0.48), mcx + mr, mcy + int(mr * 0.58)], fill=(154, 62, 42))

    # Right-side mini workbench oscilloscope/Remi silhouette inside medallion
    md.rectangle(
        [mcx + int(mr * 0.08), mcy - int(mr * 0.24), mcx + int(mr * 0.86), mcy + int(mr * 0.50)],
        fill=(56, 62, 64),
    )
    md.rectangle(
        [mcx + int(mr * 0.16), mcy - int(mr * 0.12), mcx + int(mr * 0.54), mcy + int(mr * 0.26)],
        fill=(40, 74, 52),
    )
    # Mini glowing green cube hint inside medallion oscilloscope
    md.rectangle(
        [mcx + int(mr * 0.24), mcy - int(mr * 0.04), mcx + int(mr * 0.46), mcy + int(mr * 0.18)],
        outline=(128, 224, 128),
        width=max(2, ss // 512),
    )
    # Mini golden-cream Remi faceplate silhouette on upper right
    md.rounded_rectangle(
        [mcx + int(mr * 0.26), mcy - int(mr * 0.54), mcx + int(mr * 0.68), mcy - int(mr * 0.24)],
        radius=int(mr * 0.08),
        fill=(210, 198, 174),
    )
    md.ellipse(
        [mcx + int(mr * 0.34), mcy - int(mr * 0.44), mcx + int(mr * 0.46), mcy - int(mr * 0.32)],
        fill=(38, 42, 44),
    )
    md.ellipse(
        [mcx + int(mr * 0.50), mcy - int(mr * 0.44), mcx + int(mr * 0.62), mcy - int(mr * 0.32)],
        fill=(38, 42, 44),
    )

    # Stylized Stoat mascot on left half of medallion (crimson sweater, cream fur, goggles, raised paw)
    scx = mcx - int(mr * 0.30)
    scy = mcy + int(mr * 0.08)
    # Crimson knitted sweater torso
    md.rounded_rectangle(
        [scx - int(mr * 0.30), scy - int(mr * 0.18), scx + int(mr * 0.26), scy + int(mr * 0.58)],
        radius=int(mr * 0.14),
        fill=(182, 34, 42),
    )
    # Sweater collar & gold belt trim
    md.rounded_rectangle(
        [scx - int(mr * 0.20), scy - int(mr * 0.28), scx + int(mr * 0.16), scy - int(mr * 0.12)],
        radius=int(mr * 0.06),
        fill=(146, 22, 28),
    )
    md.rectangle(
        [scx - int(mr * 0.28), scy + int(mr * 0.36), scx + int(mr * 0.24), scy + int(mr * 0.48)],
        fill=(186, 134, 64),
    )
    # Waving Stoat left/right arms
    md.polygon(
        [
            (scx - int(mr * 0.26), scy - int(mr * 0.10)),
            (scx - int(mr * 0.58), scy - int(mr * 0.38)),
            (scx - int(mr * 0.46), scy - int(mr * 0.50)),
            (scx - int(mr * 0.16), scy - int(mr * 0.20)),
        ],
        fill=(182, 34, 42),
    )
    md.ellipse(
        [scx - int(mr * 0.64), scy - int(mr * 0.56), scx - int(mr * 0.44), scy - int(mr * 0.36)],
        fill=(238, 228, 212),
    )
    md.polygon(
        [
            (scx + int(mr * 0.20), scy - int(mr * 0.08)),
            (scx + int(mr * 0.46), scy - int(mr * 0.02)),
            (scx + int(mr * 0.44), scy + int(mr * 0.14)),
            (scx + int(mr * 0.18), scy + int(mr * 0.10)),
        ],
        fill=(182, 34, 42),
    )
    # Stoat head & ears
    md.ellipse(
        [scx - int(mr * 0.28), scy - int(mr * 0.72), scx - int(mr * 0.10), scy - int(mr * 0.50)],
        fill=(226, 214, 198),
    )
    md.ellipse(
        [scx + int(mr * 0.10), scy - int(mr * 0.72), scx + int(mr * 0.28), scy - int(mr * 0.50)],
        fill=(226, 214, 198),
    )
    md.ellipse(
        [scx - int(mr * 0.28), scy - int(mr * 0.66), scx + int(mr * 0.26), scy - int(mr * 0.20)],
        fill=(242, 236, 226),
    )
    # Brown aviator cap + goggles
    md.pieslice(
        [scx - int(mr * 0.28), scy - int(mr * 0.72), scx + int(mr * 0.26), scy - int(mr * 0.36)],
        180, 360,
        fill=(94, 68, 52),
    )
    md.ellipse(
        [scx - int(mr * 0.20), scy - int(mr * 0.66), scx - int(mr * 0.02), scy - int(mr * 0.48)],
        fill=(146, 152, 156), outline=(56, 42, 34), width=max(2, ss // 420),
    )
    md.ellipse(
        [scx + int(mr * 0.02), scy - int(mr * 0.66), scx + int(mr * 0.20), scy - int(mr * 0.48)],
        fill=(146, 152, 156), outline=(56, 42, 34), width=max(2, ss // 420),
    )
    # Nose & smiling open mouth
    md.ellipse(
        [scx - int(mr * 0.06), scy - int(mr * 0.46), scx + int(mr * 0.06), scy - int(mr * 0.38)],
        fill=(176, 98, 94),
    )
    md.pieslice(
        [scx - int(mr * 0.14), scy - int(mr * 0.40), scx + int(mr * 0.14), scy - int(mr * 0.22)],
        0, 180,
        fill=(142, 32, 42),
    )

    # Slight vintage broadcast softness on medallion photo
    med = med.filter(ImageFilter.GaussianBlur(radius=max(1.0, ss / 650.0)))
    cmask = Image.new("L", (ss, ss), 0)
    cd = ImageDraw.Draw(cmask)
    cd.ellipse([mcx - mr, mcy - mr, mcx + mr, mcy + mr], fill=255)
    img.paste(med, (0, 0), cmask)

    # Crisp white Test Card F medallion border ring
    draw.ellipse(
        [mcx - mr, mcy - mr, mcx + mr, mcy + mr],
        outline=(236, 238, 236),
        width=max(4, ss // 240),
    )

    # Bottom Caption Banner: "ANIMAL LOGIC" (dark text on light bar) | "COLOUR" (white text on dark bar)
    cap_x0 = int(round(x0 + 1.05 * cw))
    cap_x1 = int(round(x0 + 10.95 * cw))
    cap_y0 = int(round(gy1 - 1.15 * ch))
    cap_y1 = int(round(gy1 - 0.10 * ch))
    cap_split = int(round(cap_x0 + (cap_x1 - cap_x0) * 0.635))
    draw.rectangle([cap_x0, cap_y0, cap_split, cap_y1], fill=(226, 228, 224))
    draw.rectangle([cap_split, cap_y0, cap_x1, cap_y1], fill=(82, 84, 86))
    draw.rectangle([cap_x0, cap_y0, cap_x1, cap_y1], outline=(238, 240, 238), width=max(2, ss // 480))

    font_size = max(18, int(round((cap_y1 - cap_y0) * 0.54)))
    font = _find_bold_sans_font(font_size)

    def draw_centered_text(text: str, bx0: int, by0: int, bx1: int, by1: int, fill: Tuple[int, int, int]) -> None:
        bbox = draw.textbbox((0, 0), text, font=font)
        tw = bbox[2] - bbox[0]
        th = bbox[3] - bbox[1]
        tx = bx0 + (bx1 - bx0 - tw) // 2 - bbox[0]
        ty = by0 + (by1 - by0 - th) // 2 - bbox[1]
        draw.text((tx, ty), text, font=font, fill=fill)

    draw_centered_text("ANIMAL LOGIC", cap_x0, cap_y0, cap_split, cap_y1, (32, 34, 36))
    draw_centered_text("COLOUR", cap_split, cap_y0, cap_x1, cap_y1, (240, 242, 240))

    # Downsample 2x -> target resolution with Lanczos
    img_out = img.resize((res, res), Image.Resampling.LANCZOS)
    arr = np.asarray(img_out, dtype=np.float32)

    # Apply subtle CRT scanlines & curved corner vignette
    yy, xx = np.mgrid[0:res, 0:res].astype(np.float32)
    scan = 0.96 + 0.04 * np.sin(yy * (math.pi * 0.5))
    ux = ((xx + 0.5) / float(res) - 0.50) / 0.48
    uy = ((yy + 0.5) / float(res) - 0.535) / 0.44
    vig = np.clip(1.0 - 0.16 * (ux * ux + uy * uy) ** 2, 0.72, 1.0)
    arr = np.clip(arr * (scan * vig)[:, :, np.newaxis], 0.0, 255.0).astype(np.uint8)
    return arr


def _generate_portable_tv_screen_textures(
    dst_alab: Path,
    bc_lib: ctypes.CDLL,
    res: int = 1024,
) -> Dict[str, Any]:
    """
    Generate the 'ANIMAL LOGIC COLOUR' Test Card F diffuse + emissive DDS textures
    for `electronics_portable_tv01/GEO/screen01_M_geo` and set `screenGlass01_M_geo`
    to glossy transparent glass (`opacity=0.06, roughness=0.04`) strictly inside dst_alab.
    """
    rel_tex_dir = (
        "fragment/look/surfacing/electronics_portable_tv01/render_high/texture/"
        "look_surfacing_electronics_portable_tv01_render_high_texture"
    )
    srgb_u8 = _render_tv_testcard_srgb_u8(res=res)
    lin_rgb = _srgb_u8_to_linear_f32(srgb_u8)

    # Diffuse albedo + calibrated CRT self-emission (keeps color bars saturated under ACES)
    tv_color = np.ascontiguousarray(np.clip(lin_rgb, 0.0, 1.0), dtype=np.float32)
    tv_emit = np.ascontiguousarray(np.clip(lin_rgb * 0.82, 0.0, 1.0), dtype=np.float32)

    dst_tex_dir = dst_alab / rel_tex_dir
    dst_tex_dir.mkdir(parents=True, exist_ok=True)
    color_dds = dst_tex_dir / "electronics_portable_tv01_lookdev_testcard_color.dds"
    emit_dds = dst_tex_dir / "electronics_portable_tv01_lookdev_testcard_emissive.dds"

    for out_dds, img_f32 in ((color_dds, tv_color), (emit_dds, tv_emit)):
        rc = bc_lib.bc_encode_dds_bc7(
            str(out_dds).encode("utf-8"),
            img_f32.ctypes.data,
            res, res, 3, res, res,
            0,  # already Linear Rec.709
            1,  # encode sRGB (DXGI_FORMAT_BC7_UNORM_SRGB = 99)
            0,  # not normal map
            1,  # flip vertically for OpenUSD bottom-left UV origin
        )
        if rc != 0 or validate_dds_file(out_dds, expected_dxgi=99, expected_block_bytes=16) is None:
            raise RuntimeError(f"Failed to encode/validate TV test-card lookdev DDS: {out_dds}")

    # Patch tailored portable TV render_high.usda (strictly inside dst_alab!)
    layer_rel = (
        "fragment/look/surfacing/electronics_portable_tv01/render_high/binding/"
        "look_surfacing_electronics_portable_tv01_render_high_binding/render_high.usda"
    )
    dst_layer_path = dst_alab / layer_rel
    stage = Usd.Stage.Open(str(dst_layer_path))
    if not stage:
        raise RuntimeError(f"Failed to open tailored portable TV layer: {dst_layer_path}")

    tex_prefix = "../../texture/look_surfacing_electronics_portable_tv01_render_high_texture"

    mat_tv = UsdShade.Material.Define(stage, "/root/MATERIAL/usd_full_tv_screen")
    sh_tv = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_tv_screen/tv_screen_surface")
    sh_tv.CreateIdAttr("UsdPreviewSurface")
    sh_tv.CreateInput("metallic", Sdf.ValueTypeNames.Float).Set(0.0)
    sh_tv.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(0.25)
    sh_tv.CreateInput("ior", Sdf.ValueTypeNames.Float).Set(1.45)
    sh_tv.CreateInput("opacity", Sdf.ValueTypeNames.Float).Set(1.0)
    sh_tv.CreateOutput("surface", Sdf.ValueTypeNames.Token)
    mat_tv.CreateSurfaceOutput().ConnectToSource(sh_tv.ConnectableAPI(), "surface")

    pv_tv = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_tv_screen/st_reader")
    pv_tv.CreateIdAttr("UsdPrimvarReader_float2")
    pv_tv.CreateInput("varname", Sdf.ValueTypeNames.String).Set("st")
    pv_tv.CreateOutput("result", Sdf.ValueTypeNames.Float2)

    tx_col = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_tv_screen/testcard_color_tex")
    tx_col.CreateIdAttr("UsdUVTexture")
    tx_col.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(f"{tex_prefix}/{color_dds.name}")
    tx_col.CreateInput("sourceColorSpace", Sdf.ValueTypeNames.Token).Set("sRGB")
    tx_col.CreateInput("wrapS", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_col.CreateInput("wrapT", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_col.CreateInput("st", Sdf.ValueTypeNames.Float2).ConnectToSource(pv_tv.ConnectableAPI(), "result")
    tx_col.CreateOutput("rgb", Sdf.ValueTypeNames.Float3)
    sh_tv.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).ConnectToSource(tx_col.ConnectableAPI(), "rgb")

    tx_emit = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_tv_screen/testcard_emissive_tex")
    tx_emit.CreateIdAttr("UsdUVTexture")
    tx_emit.CreateInput("file", Sdf.ValueTypeNames.Asset).Set(f"{tex_prefix}/{emit_dds.name}")
    tx_emit.CreateInput("sourceColorSpace", Sdf.ValueTypeNames.Token).Set("sRGB")
    tx_emit.CreateInput("wrapS", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_emit.CreateInput("wrapT", Sdf.ValueTypeNames.Token).Set("clamp")
    tx_emit.CreateInput("st", Sdf.ValueTypeNames.Float2).ConnectToSource(pv_tv.ConnectableAPI(), "result")
    tx_emit.CreateOutput("rgb", Sdf.ValueTypeNames.Float3)
    sh_tv.CreateInput("emissiveColor", Sdf.ValueTypeNames.Color3f).ConnectToSource(tx_emit.ConnectableAPI(), "rgb")

    # Clear reflective CRT cover glass for /root/GEO/screenGlass01_M_geo (was opacity=0.94 in public ALab!)
    mat_gl = UsdShade.Material.Define(stage, "/root/MATERIAL/usd_full_tv_glass")
    sh_gl = UsdShade.Shader.Define(stage, "/root/MATERIAL/usd_full_tv_glass/tv_glass_surface")
    sh_gl.CreateIdAttr("UsdPreviewSurface")
    sh_gl.CreateInput("diffuseColor", Sdf.ValueTypeNames.Color3f).Set(Gf.Vec3f(0.94, 0.97, 0.96))
    sh_gl.CreateInput("metallic", Sdf.ValueTypeNames.Float).Set(0.0)
    sh_gl.CreateInput("roughness", Sdf.ValueTypeNames.Float).Set(0.04)
    sh_gl.CreateInput("ior", Sdf.ValueTypeNames.Float).Set(1.5)
    sh_gl.CreateInput("opacity", Sdf.ValueTypeNames.Float).Set(0.06)
    sh_gl.CreateOutput("surface", Sdf.ValueTypeNames.Token)
    mat_gl.CreateSurfaceOutput().ConnectToSource(sh_gl.ConnectableAPI(), "surface")

    scr_prim = stage.OverridePrim("/root/GEO/screen01_M_geo")
    UsdShade.MaterialBindingAPI.Apply(scr_prim).Bind(mat_tv, materialPurpose=UsdShade.Tokens.full)
    gl_prim = stage.OverridePrim("/root/GEO/screenGlass01_M_geo")
    UsdShade.MaterialBindingAPI.Apply(gl_prim).Bind(mat_gl, materialPurpose=UsdShade.Tokens.full)
    stage.GetRootLayer().Save()

    return {
        "asset": "electronics_portable_tv01",
        "layer": layer_rel,
        "dds_files": [
            f"{rel_tex_dir}/{color_dds.name}",
            f"{rel_tex_dir}/{emit_dds.name}",
        ],
        "disk_bytes": color_dds.stat().st_size + emit_dds.stat().st_size,
        "vram_bytes": 2 * compute_compressed_vram_bytes(res, res, 16),
    }


def apply_lookdev_screen_overrides(
    src_alab: Path,
    dst_alab: Path,
    bc_lib: ctypes.CDLL,
) -> Dict[str, Any]:
    """
    Apply optional non-destructive look-dev screen overrides strictly inside dst_alab:
      - electronics_oscilloscope01: glowing green phosphor wireframe cube + clear CRT glass
      - electronics_portable_tv01:  'ANIMAL LOGIC COLOUR' Test Card F + clear CRT glass
    """
    osc_info = _generate_oscilloscope_screen_textures(src_alab, dst_alab, bc_lib, res=1024)
    tv_info = _generate_portable_tv_screen_textures(dst_alab, bc_lib, res=1024)
    all_dds = osc_info["dds_files"] + tv_info["dds_files"]
    return {
        "enabled": True,
        "assets": [osc_info, tv_info],
        "dds_files": all_dds,
        "disk_bytes": osc_info["disk_bytes"] + tv_info["disk_bytes"],
        "vram_bytes": osc_info["vram_bytes"] + tv_info["vram_bytes"],
    }


# ============================================================================
# Entry Layer Generation & Verification
# ============================================================================

def write_entry_layers(
    dst_alab: Path,
    tier: str,
    has_procedurals: bool,
    lookdev_screens: bool = True,
) -> None:
    """Emit entry_tailored_realtime.usda, entry_tailored_no_fur.usda, and entry.usda."""
    realtime_usda = (
        '#usda 1.0\n'
        '(\n'
        f'    doc = "Tailored ASWF ALab entry ({tier} tier, hardware BC7/BC4/BC6H DDS, '
        f'baked_procedurals={str(has_procedurals).lower()}, '
        f'lookdev_screens={str(lookdev_screens).lower()})"\n'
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
        f'hardware BC7/BC4/BC6H DDS, lookdev_screens={str(lookdev_screens).lower()})"\n'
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
    src_alab: Path,
    dst_alab: Path,
    jobs: List[TextureJob],
    verify_dds_count: int,
    run_usdchecker: bool,
    lookdev_dds_relpaths: Optional[List[str]] = None,
    threads: int = 16,
) -> Dict[str, Any]:
    """
    Validate both tailored entry stages via OpenUSD, verify 0 3DGS splats,
    validate 100% of DDS headers + exact mipchain sizes, validate 100% of IOR EXRs
    have 0 NaN/Inf texels, spot-check DDS decode via OIIO, and fail non-zero if
    any required tailored texture is missing.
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

    # 2. Validate 100% of tailored DDS headers + exact mipchain byte sizes
    dds_invalid: List[str] = []
    dds_validated = 0
    for j in jobs:
        if j.slot == "ior":
            continue
        expected_dxgi = DXGI_FORMAT_BY_NAME.get(j.fmt_name)
        if validate_dds_file(j.dst_path, expected_dxgi=expected_dxgi, expected_block_bytes=j.block_bytes) is None:
            dds_invalid.append(j.rel_dst)
        else:
            dds_validated += 1
    for rel_ld in (lookdev_dds_relpaths or []):
        if validate_dds_file(dst_alab / rel_ld, expected_dxgi=99, expected_block_bytes=16) is None:
            dds_invalid.append(rel_ld)
        else:
            dds_validated += 1

    ver["dds_header_validated_count"] = dds_validated
    ver["truncated_or_invalid_dds_count"] = len(dds_invalid)
    if dds_invalid:
        raise RuntimeError(f"Found {len(dds_invalid)} missing/truncated/invalid DDS files: {dds_invalid[:5]}")

    # 3. Validate 100% of tailored IOR EXR files have ZERO NaN/Inf and valid [1.0, 8.0] values
    ior_jobs = [j for j in jobs if j.slot == "ior"]
    ior_bad: List[str] = []

    def check_ior(job: TextureJob) -> Optional[str]:
        if not job.dst_path.is_file():
            return f"{job.rel_dst} (missing)"
        inp = oiio.ImageInput.open(str(job.dst_path))
        if not inp:
            return f"{job.rel_dst} (open failed)"
        arr = inp.read_image("float")
        inp.close()
        if arr is None or not np.all(np.isfinite(arr)):
            return f"{job.rel_dst} (NaN/Inf)"
        mn, mx = float(arr.min()), float(arr.max())
        if mn < 0.999 or mx > 8.001:
            return f"{job.rel_dst} (out-of-range [{mn:.3f}, {mx:.3f}])"
        return None

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, threads)) as ex:
        for res in ex.map(check_ior, ior_jobs):
            if res is not None:
                ior_bad.append(res)

    ver["ior_files_validated_count"] = len(ior_jobs)
    ver["ior_nan_or_invalid_files"] = len(ior_bad)
    if ior_bad:
        raise RuntimeError(f"Found {len(ior_bad)} invalid/NaN IOR EXR files: {ior_bad[:5]}")

    # 4. Verify both entry stages load cleanly via OpenUSD & require ZERO missing tailored textures
    def source_has_pattern(abs_dst_path: str) -> bool:
        try:
            rel_p = Path(abs_dst_path).resolve(strict=False).relative_to(dst_alab.resolve()).as_posix()
        except ValueError:
            return False
        cand_src = str(src_alab / rel_p)
        if "<udim>" in cand_src.lower():
            g = re.sub(r"<udim>", "????", cand_src, flags=re.IGNORECASE)
            return bool(glob.glob(g))
        return os.path.isfile(cand_src)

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
        required_missing: List[str] = []
        upstream_missing_source: List[str] = []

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
                            required_missing.append(abs_dome)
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
                        exists = False
                        if "<udim>" in low:
                            g = re.sub(r"<udim>", "????", abs_p, flags=re.IGNORECASE)
                            exists = bool(glob.glob(g))
                        else:
                            exists = os.path.isfile(abs_p)
                        if not exists:
                            # Missing .dds or missing file that exists in src_alab is ALWAYS a hard failure!
                            if low.endswith(".dds") or source_has_pattern(abs_p):
                                required_missing.append(os.path.basename(abs_p))
                            else:
                                upstream_missing_source.append(os.path.basename(abs_p))

        # Verify look-dev screen bindings resolve when enabled
        screen_bindings: Dict[str, str] = {}
        if lookdev_dds_relpaths:
            for check_path in (
                "/root/alab_set01/lab_workbench01_0001/workbench01/benchtop03/electronics_oscilloscope01_0001/GEO/screen_M_geo",
                "/root/alab_set01/lab_workbench01_0001/workbench01/benchtop03/electronics_oscilloscope01_0001/GEO/screenGlass_M_geo",
                "/root/alab_set01/lab_workbench01_0001/workbench01/benchtop03/electronics_portable_tv01_0001/GEO/screen01_M_geo",
                "/root/alab_set01/lab_workbench01_0001/workbench01/benchtop03/electronics_portable_tv01_0001/GEO/screenGlass01_M_geo",
            ):
                sp = stage.GetPrimAtPath(check_path)
                if sp and sp.IsValid():
                    bmat, _ = UsdShade.MaterialBindingAPI(sp).ComputeBoundMaterial(UsdShade.Tokens.full)
                    screen_bindings[check_path.split("/")[-1]] = str(bmat.GetPath()) if bmat else "<none>"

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
            "dome_texture": os.path.relpath(dome_path, dst_alab).replace("\\", "/") if dome_path else "",
            "dome_exists": bool(dome_path and os.path.isfile(dome_path)),
            "dds_shader_refs": dds_refs,
            "non_ior_exr_refs": exr_active_refs,
            "required_missing_patterns": sorted(set(required_missing)),
            "upstream_missing_source_patterns": sorted(set(upstream_missing_source)),
            "lookdev_screen_bindings": screen_bindings,
        }
        if dds_refs == 0:
            raise RuntimeError(f"Verification failed: {entry_name} resolved 0 .dds UsdUVTexture shaders!")
        if not (dome_path and os.path.isfile(dome_path)):
            raise RuntimeError(f"Verification failed: {entry_name} DomeLight texture missing: {dome_path}")
        if required_missing:
            raise RuntimeError(
                f"Verification failed: {entry_name} has {len(set(required_missing))} missing required tailored "
                f"texture(s): {sorted(set(required_missing))[:10]}"
            )

    # 5. Independent OpenImageIO DDS decode spot-check (color, normal, scalar, DomeLight HDRI, lookdev)
    dds_jobs = [j for j in jobs if j.slot != "ior" and j.dst_path.is_file()]
    samples: List[Tuple[Path, str, str, str]] = []
    for slot_pick in ("DomeLight", "surfaceColor", "ntu", "roughness", "metallic", "opacity", "ao"):
        cands = [j for j in dds_jobs if j.slot == slot_pick]
        if cands:
            step = max(1, len(cands) // max(1, verify_dds_count // 6))
            for cand in cands[::step][: max(1, verify_dds_count // 6)]:
                samples.append((cand.dst_path, cand.rel_dst, cand.slot, cand.fmt_name))
    samples = samples[: max(verify_dds_count, 7)]
    for rel_ld in (lookdev_dds_relpaths or []):
        samples.append((dst_alab / rel_ld, rel_ld, "lookdev_screen", "BC7_UNORM_SRGB"))

    dds_checks = []
    for fp, rel_dst, slot, fmt_name in samples:
        inp = oiio.ImageInput.open(str(fp))
        if not inp:
            raise RuntimeError(f"OIIO DDS verify failed to open {fp}: {oiio.geterror()}")
        spec = inp.spec()
        arr = inp.read_image("float")
        inp.close()
        if arr is None or not np.all(np.isfinite(arr)):
            raise RuntimeError(f"OIIO DDS verify found NaN/Inf in {fp}")
        dds_checks.append({
            "file": rel_dst,
            "slot": slot,
            "fmt": fmt_name,
            "res": f"{spec.width}x{spec.height}",
            "min": round(float(arr.min()), 4),
            "max": round(float(arr.max()), 4),
            "mean": round(float(arr.mean()), 4),
        })
    ver["oiio_dds_spot_checks"] = dds_checks

    # 6. Optional usdchecker on entry stages (with --skipVariants so combinatorial variants don't explode)
    usdchecker_bin = _find_usdchecker_executable()
    if run_usdchecker and usdchecker_bin:
        uc_results = {}
        for entry_name in ("entry_tailored_realtime.usda", "entry_tailored_no_fur.usda"):
            try:
                proc = subprocess.run(
                    [usdchecker_bin, "--skipVariants", "--noAssetChecks", str(dst_alab / entry_name)],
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
                        help="Resolution tier preset (realtime: <=2.0 GiB VRAM, hero: 2K chars & foreground props <=2.75 GiB VRAM)")
    parser.add_argument("--threads", type=int, default=os.cpu_count() or 16, help="Worker thread count (default: CPU count)")
    parser.add_argument("--curve-budget", type=int, default=None,
                        help="Max UsdGeomBasisCurves segments/frame (default: 450000 realtime, 850000 hero)")
    parser.add_argument("--lookdev-screens", action=argparse.BooleanOptionalAction, default=True,
                        help="Author non-destructive oscilloscope green phosphor + portable TV test-card overrides inside --output (default: ON)")
    parser.add_argument("--verify-dds", type=int, default=18, help="Number of encoded DDS files to spot-check via OIIO")
    parser.add_argument("--skip-existing", action="store_true", help="Reuse validated already-encoded textures in output dir")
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

    curve_budget = args.curve_budget if args.curve_budget is not None else (450_000 if args.tier == "realtime" else 850_000)

    print(f"=== ASWF ALab Tailoring Pipeline ===")
    print(f"  Source          : {src_alab}")
    print(f"  Output          : {dst_alab}")
    print(f"  Tier            : {args.tier}")
    print(f"  Threads         : {args.threads}")
    print(f"  Curve budget    : {curve_budget:,} segments/frame")
    print(f"  Look-dev screens: {args.lookdev_screens}")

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
    if args.lookdev_screens:
        lookdev_vram_est = 4 * compute_compressed_vram_bytes(1024, 1024, 16)
        est_active_vram += lookdev_vram_est
        est_all_dds_vram += lookdev_vram_est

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

    # 4. Tailor all textures in parallel!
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
    ior_by_entity_samples: Dict[str, List[float]] = defaultdict(list)
    res_hist = Counter((r["slot"], f"{r['dst_w']}x{r['dst_h']}", r["fmt"]) for r in results)
    for r in results:
        vram_by_slot[r["slot"]] += r["vram_bytes"] / (1024 ** 2)
        if r["active_gpu"]:
            vram_by_class[r["entity_class"]] += r["vram_bytes"] / (1024 ** 2)
        if r["slot"] == "ior" and "rep_ior" in r:
            ior_by_entity_samples[r["entity"]].append(float(r["rep_ior"]))

    representative_ior_by_entity = {
        ent: round(float(np.median(vals)), 4)
        for ent, vals in sorted(ior_by_entity_samples.items())
        if vals
    }

    # 5. Rewrite look & lightrig USD layers to point cleanly to tailored .dds files
    print("\n[usd] Rewriting look & lightrig USD layers cleanly via pxr.Sdf...")
    t_usd = time.perf_counter()
    tailored_rel_set = {r["rel_dst"] for r in results}
    usd_stats = rewrite_usd_texture_layers(src_alab, dst_alab, tailored_rel_set)
    print(f"  USD rewrite done in {time.perf_counter() - t_usd:.1f}s: {usd_stats}")

    # 5b. Apply optional non-destructive look-dev screen overrides strictly inside dst_alab
    lookdev_report: Dict[str, Any] = {"enabled": False, "assets": [], "dds_files": [], "disk_bytes": 0, "vram_bytes": 0}
    if args.lookdev_screens:
        print("\n[lookdev] Applying non-destructive oscilloscope + portable TV screen fidelity overrides...")
        t_ld = time.perf_counter()
        lookdev_report = apply_lookdev_screen_overrides(src_alab, dst_alab, bc_lib)
        actual_active_vram += lookdev_report["vram_bytes"]
        actual_all_dds_vram += lookdev_report["vram_bytes"]
        actual_tex_disk += lookdev_report["disk_bytes"]
        vram_by_slot["lookdev_screen"] += lookdev_report["vram_bytes"] / (1024 ** 2)
        vram_by_class["hero_foreground"] += lookdev_report["vram_bytes"] / (1024 ** 2)
        print(
            f"  Look-dev screen overrides done in {time.perf_counter() - t_ld:.1f}s: "
            f"{len(lookdev_report['dds_files'])} BC7 DDS files "
            f"({lookdev_report['vram_bytes'] / (1024**2):.2f} MiB VRAM)"
        )

    print(
        f"\n[textures-summary] Encoded {len(results):,} (+{len(lookdev_report['dds_files'])} lookdev) textures "
        f"in {tex_elapsed:.1f}s ({len(results)/max(tex_elapsed,1e-3):.1f} tex/s):\n"
        f"    Tailored texture disk size : {actual_tex_disk / (1024**3):.2f} GiB\n"
        f"    Active GPU texture VRAM    : {actual_active_vram / (1024**3):.2f} GiB "
        f"(incl. AO: {actual_all_dds_vram / (1024**3):.2f} GiB)\n"
        f"    VRAM by slot (MiB)         : { {k: round(v, 1) for k, v in sorted(vram_by_slot.items())} }\n"
        f"    Active VRAM by class (MiB) : { {k: round(v, 1) for k, v in sorted(vram_by_class.items())} }"
    )

    vram_target_gib = 2.75 if args.tier == "hero" else 2.10
    if actual_active_vram > vram_target_gib * (1024 ** 3):
        print(
            f"WARNING: Active GPU VRAM {actual_active_vram / (1024**3):.2f} GiB exceeds {vram_target_gib:.2f} GiB target!",
            file=sys.stderr,
        )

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
    write_entry_layers(dst_alab, args.tier, proc_report["has_procedurals"], lookdev_screens=args.lookdev_screens)

    # 8. End-to-end verification (OpenUSD stage load + 100% DDS header/size + 100% finite IOR + OIIO decode + usdchecker)
    print("\n[verify] Verifying tailored USD stages, DDS headers/sizes, finite IOR EXRs & OIIO decode...")
    t_ver = time.perf_counter()
    try:
        verify_report = verify_tailored_output(
            src_alab, dst_alab, jobs,
            verify_dds_count=args.verify_dds,
            run_usdchecker=not args.skip_usdchecker,
            lookdev_dds_relpaths=lookdev_report["dds_files"],
            threads=args.threads,
        )
    except Exception as exc:
        print(f"ERROR: Tailoring verification FAILED: {exc}", file=sys.stderr)
        return 1

    print(
        f"  Verification PASSED in {time.perf_counter() - t_ver:.1f}s: "
        f"ddsValidated={verify_report['dds_header_validated_count']:,} (0 truncated), "
        f"iorValidated={verify_report['ior_files_validated_count']:,} (0 NaN/Inf), "
        f"splats={verify_report['splat_files_found']}"
    )
    for ename in ("entry_tailored_realtime.usda", "entry_tailored_no_fur.usda"):
        ev = verify_report[ename]
        print(f"    {ename}: cams={ev['cameras']}, visLights={ev['visible_lights']}, "
              f"curves={ev['basis_curves_prims']}, segs={ev['render_curves_segs_1004']:,}, "
              f"ddsRefs={ev['dds_shader_refs']}, nonIorExrRefs={ev['non_ior_exr_refs']}, "
              f"domeOK={ev['dome_exists']}, requiredMissing={ev['required_missing_patterns']}, "
              f"upstreamMissingSrc={ev['upstream_missing_source_patterns']}")

    # 9. Write manifest JSON
    total_elapsed = time.perf_counter() - t_start
    manifest = {
        "source": str(src_alab),
        "output": str(dst_alab),
        "tier": args.tier,
        "curve_budget": curve_budget,
        "lookdev_screen_overrides": bool(args.lookdev_screens),
        "lookdev_screens_detail": lookdev_report,
        "elapsed_seconds": round(total_elapsed, 2),
        "mirror": mirror_stats,
        "textures": {
            "count": len(results),
            "lookdev_count": len(lookdev_report["dds_files"]),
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
            "representative_ior_by_entity": representative_ior_by_entity,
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
