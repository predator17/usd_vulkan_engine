#!/usr/bin/env python3
"""Deterministic SPIR-V <-> C++ ABI contract oracle using spirv-cross + spirv-reflect.

Validates every compiled .spv under <build-dir>/shaders/ against:
  1. 1:1 completeness with GLSL entrypoints under src/shaders/ + valid SPIR-V magic/alignment
  2. File-first `spirv-cross <file.spv> --reflect` JSON (stage, entrypoint, workgroup_size, bindings)
  3. `spirv-reflect <file.spv>` (VK_DESCRIPTOR_TYPE_*, descriptorCount, push-constant byte size <= 128B,
     UBO/SSBO/push-constant struct sizes, member offsets, array strides, and size==0 SSBO wrapper blocks)
  4. Live-parsed C++ `static_assert(sizeof/offsetof)`, C++ struct layouts (with `alignas` & std140/std430
     member offset/stride/scalar-lane parity), and `PushConstantRange` / `makeCompute` sizes in src/
  5. Full C++ `VkDescriptorSetLayout` verification across ALL 19/19 binding-bearing shaders
     (binding numbers, descriptor types, `stageFlags`, and `descriptorCount`)
  6. Cross-shader global Set 0 descriptor-type consistency across all Lumen GI shaders

Python 3.9+ standard library ONLY. Exits 0 on PASS, 1 on mismatch/error, 2 on CLI usage error.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

SPIRV_MAGIC = 0x07230203
MAX_VULKAN_MIN_PUSH_CONSTANT_BYTES = 128

EXT_TO_STAGE = {
    ".vert": "vert",
    ".frag": "frag",
    ".comp": "comp",
    ".geom": "geom",
    ".tesc": "tesc",
    ".tese": "tese",
    ".rgen": "rgen",
    ".rmiss": "rmiss",
    ".rchit": "rchit",
    ".rahit": "rahit",
    ".rint": "rint",
}

ALL_SHADER_STAGES = frozenset(EXT_TO_STAGE.values())

VK_STAGE_FLAG_TO_STAGE: Dict[str, Set[str]] = {
    "eVertex": {"vert"},
    "eFragment": {"frag"},
    "eCompute": {"comp"},
    "eGeometry": {"geom"},
    "eTessellationControl": {"tesc"},
    "eTessellationEvaluation": {"tese"},
    "eRaygenKHR": {"rgen"},
    "eMissKHR": {"rmiss"},
    "eClosestHitKHR": {"rchit"},
    "eAnyHitKHR": {"rahit"},
    "eIntersectionKHR": {"rint"},
    "eAllGraphics": {"vert", "frag", "geom", "tesc", "tese"},
    "eAll": set(ALL_SHADER_STAGES),
}

# Explicit mapping from GLSL block/struct names (where different from C++ struct name)
# to live-parsed C++ structs / static_assert(sizeof(<CppStruct>) == N) symbols.
GLSL_STRUCT_TO_CPP_ALIAS: Dict[str, str] = {
    "FrameUBO": "GpuFrameUniforms",
    "PushConstants": "DrawPushConstants",
    "FrustumCullPush": "FrustumCullPushConstants",
    "SkinningPush": "SkinningPushConstants",
    "UpscalePush": "UpscalePushConstants",
    "RcasPush": "RcasPushConstants",
    "VolumetricUniforms": "VolumetricUniformData",
    "RayTracerPush": "RayTracerPushConstants",
    "PathTracerPush": "PathTracerPushConstants",
    "PtAccumPush": "PtAccumPushConstants",
}

# Shader-specific UBO block aliases (basic.{vert,frag} uses FrameUniforms=144B, Lumen shaders use GpuFrameUniforms=512B)
SHADER_STRUCT_TO_CPP_ALIAS: Dict[Tuple[str, str], str] = {
    ("basic.vert", "FrameUBO"): "FrameUniforms",
    ("basic.frag", "FrameUBO"): "FrameUniforms",
}

# Vulkan spec struct definitions (exact layout, no custom C++ static_assert required in src/)
VULKAN_SPEC_STRUCTS: Dict[str, Dict[str, Any]] = {
    "DrawIndexedIndirectCommand": {
        "cpp_struct": "VkDrawIndexedIndirectCommand",
        "loc": "Vulkan spec",
        "size": 20,
        "members": [
            {"name": "indexCount", "offset": 0, "size": 4, "array_count": None, "array_stride": None, "scalar_kind": "u", "scalar_size": 4, "scalar_count": 1},
            {"name": "instanceCount", "offset": 4, "size": 4, "array_count": None, "array_stride": None, "scalar_kind": "u", "scalar_size": 4, "scalar_count": 1},
            {"name": "firstIndex", "offset": 8, "size": 4, "array_count": None, "array_stride": None, "scalar_kind": "u", "scalar_size": 4, "scalar_count": 1},
            {"name": "vertexOffset", "offset": 12, "size": 4, "array_count": None, "array_stride": None, "scalar_kind": "i", "scalar_size": 4, "scalar_count": 1},
            {"name": "firstInstance", "offset": 16, "size": 4, "array_count": None, "array_stride": None, "scalar_kind": "u", "scalar_size": 4, "scalar_count": 1},
        ],
    },
}

# Verified contracts for `size == 0` SSBO wrapper blocks containing direct primitive/vector/matrix members
# (either a single scalar/vector or a runtime unsized array in std430).
SSBO_PRIMITIVE_BUFFER_CONTRACTS: Dict[str, List[Dict[str, Any]]] = {
    "RayPickResultBuffer": [
        {"name": "pickResult", "rel_offset": 0, "glsl_type": "uint4", "elem_bytes": 16, "runtime_array": False, "cpp_note": "glm::uvec4 / 4*uint32_t readback"},
    ],
    "DrawCountBuffer": [
        {"name": "drawCount", "rel_offset": 0, "glsl_type": "uint", "elem_bytes": 4, "runtime_array": False, "cpp_note": "sizeof(uint32_t) atomic draw count"},
    ],
    "JointMatrixBuffer": [
        {"name": "jointMatrices", "rel_offset": 0, "glsl_type": "float4x4", "elem_bytes": 64, "runtime_array": True, "cpp_note": "std::vector<glm::mat4> skinning matrices"},
    ],
    "HitBitsetBuffer": [
        {"name": "hitBits", "rel_offset": 0, "glsl_type": "uint", "elem_bytes": 4, "runtime_array": True, "cpp_note": "uint32_t[] marquee hit bitset"},
    ],
    "SelectionMaskBuffer": [
        {"name": "selectionMaskWords", "rel_offset": 0, "glsl_type": "uint", "elem_bytes": 4, "runtime_array": True, "cpp_note": "uint32_t[] 2-bit selection mask words"},
    ],
    "CacheTotalCurr": [
        {"name": "cacheTotalCurr", "rel_offset": 0, "glsl_type": "float4", "elem_bytes": 16, "runtime_array": True, "cpp_note": "vec4[] surface cache total radiance"},
    ],
    "CacheTotalPrev": [
        {"name": "cacheTotalPrev", "rel_offset": 0, "glsl_type": "float4", "elem_bytes": 16, "runtime_array": True, "cpp_note": "vec4[] surface cache prev total radiance"},
    ],
    "CacheIndCurr": [
        {"name": "cacheIndirectCurr", "rel_offset": 0, "glsl_type": "float4", "elem_bytes": 16, "runtime_array": True, "cpp_note": "vec4[] surface cache indirect radiance"},
    ],
    "CacheIndPrev": [
        {"name": "cacheIndirectPrev", "rel_offset": 0, "glsl_type": "float4", "elem_bytes": 16, "runtime_array": True, "cpp_note": "vec4[] surface cache prev indirect radiance"},
    ],
    "EnvMarginalCdfBuffer": [
        {"name": "envMarginalCdf", "rel_offset": 0, "glsl_type": "float", "elem_bytes": 4, "runtime_array": True, "cpp_note": "float[] 2D HDRI marginal row CDF"},
    ],
    "EnvCondCdfBuffer": [
        {"name": "envCondCdf", "rel_offset": 0, "glsl_type": "float", "elem_bytes": 4, "runtime_array": True, "cpp_note": "float[] 2D HDRI conditional column CDF"},
    ],
    "EnvPdfTableBuffer": [
        {"name": "envPdfTable", "rel_offset": 0, "glsl_type": "float", "elem_bytes": 4, "runtime_array": True, "cpp_note": "float[] 2D HDRI texel solid-angle PDF table"},
    ],
}

# Auditable allowlist for GPU-internal UBO/SSBO structs never shared with CPU code.
# Currently empty: every UBO/SSBO struct reflected in Descriptor bindings maps 1:1 to a C++ struct,
# Vulkan spec struct, or SSBO_PRIMITIVE_BUFFER_CONTRACTS entry.
GPU_INTERNAL_STRUCT_ALLOWLIST: Dict[str, str] = {}

# C++ scalar/GLM type descriptors: (byte_size, byte_align, scalar_kind, scalar_size, scalar_count)
CPP_TYPE_INFO: Dict[str, Tuple[int, int, str, int, int]] = {
    "float": (4, 4, "f", 4, 1),
    "double": (8, 8, "f", 8, 1),
    "int": (4, 4, "i", 4, 1),
    "int32_t": (4, 4, "i", 4, 1),
    "std::int32_t": (4, 4, "i", 4, 1),
    "unsigned": (4, 4, "u", 4, 1),
    "unsigned int": (4, 4, "u", 4, 1),
    "uint32_t": (4, 4, "u", 4, 1),
    "std::uint32_t": (4, 4, "u", 4, 1),
    "int64_t": (8, 8, "i", 8, 1),
    "std::int64_t": (8, 8, "i", 8, 1),
    "uint64_t": (8, 8, "u", 8, 1),
    "std::uint64_t": (8, 8, "u", 8, 1),
    "glm::vec2": (8, 4, "f", 4, 2),
    "glm::vec3": (12, 4, "f", 4, 3),
    "glm::vec4": (16, 4, "f", 4, 4),
    "glm::ivec2": (8, 4, "i", 4, 2),
    "glm::ivec3": (12, 4, "i", 4, 3),
    "glm::ivec4": (16, 4, "i", 4, 4),
    "glm::uvec2": (8, 4, "u", 4, 2),
    "glm::uvec3": (12, 4, "u", 4, 3),
    "glm::uvec4": (16, 4, "u", 4, 4),
    "glm::mat2": (16, 4, "f", 4, 4),
    "glm::mat3": (36, 4, "f", 4, 9),
    "glm::mat4": (64, 4, "f", 4, 16),
}

# spirv-reflect GLSL type descriptors: (byte_size, scalar_kind, scalar_size, scalar_count)
GLSL_TYPE_INFO: Dict[str, Tuple[int, str, int, int]] = {
    "float": (4, "f", 4, 1),
    "float2": (8, "f", 4, 2),
    "float3": (12, "f", 4, 3),
    "float4": (16, "f", 4, 4),
    "float2x2": (16, "f", 4, 4),
    "float3x3": (36, "f", 4, 9),
    "float4x4": (64, "f", 4, 16),
    "double": (8, "f", 8, 1),
    "int": (4, "i", 4, 1),
    "int2": (8, "i", 4, 2),
    "int3": (12, "i", 4, 3),
    "int4": (16, "i", 4, 4),
    "uint": (4, "u", 4, 1),
    "uint2": (8, "u", 4, 2),
    "uint3": (12, "u", 4, 3),
    "uint4": (16, "u", 4, 4),
    "uint64_t": (8, "u", 8, 1),
    "int64_t": (8, "i", 8, 1),
}

VK_HPP_TO_C_DESCRIPTOR_TYPE: Dict[str, str] = {
    "eUniformBuffer": "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER",
    "eStorageBuffer": "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER",
    "eCombinedImageSampler": "VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER",
    "eStorageImage": "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE",
    "eSampledImage": "VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE",
    "eSampler": "VK_DESCRIPTOR_TYPE_SAMPLER",
    "eUniformTexelBuffer": "VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER",
    "eStorageTexelBuffer": "VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER",
    "eUniformBufferDynamic": "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC",
    "eStorageBufferDynamic": "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC",
    "eInputAttachment": "VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT",
    "eAccelerationStructureKHR": "VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR",
}

# Shaders sharing RenderBackbone::m_sceneSetLayout at Descriptor Set 0
LUMEN_SET0_SHADERS = frozenset(
    {
        "gbuffer.vert",
        "gbuffer.frag",
        "gi/lumen_gather.comp",
        "gi/lumen_gather_fallback.comp",
        "gi/lumen_denoise.comp",
        "gi/lumen_atrous.comp",
        "gi/surface_cache_update.comp",
        "gi/selection_ray_pick.comp",
        "rt/ray_tracer.comp",
        "rt/path_tracer.comp",
        "rt/path_tracer.rgen",
        "rt/pt_accumulate.comp",
    }
)


def parse_glsl_extensions_from_cmake(cmake_path: pathlib.Path) -> List[str]:
    text = cmake_path.read_text(encoding="utf-8")
    m = re.search(r"file\s*\(\s*GLOB_RECURSE\s+GLSL_SHADERS\b([^)]+)\)", text, re.S)
    if not m:
        return []
    return sorted(set(re.findall(r"\*\.[a-z0-9]+", m.group(1))))


def _vulkan_sdk_version_key(sdk_dir: pathlib.Path, vulkan_root: pathlib.Path) -> Tuple[Tuple[int, Any], ...]:
    try:
        ver = sdk_dir.relative_to(vulkan_root).parts[0]
    except (ValueError, IndexError):
        ver = sdk_dir.name
    return tuple((1, int(tok)) if tok.isdigit() else (0, tok) for tok in ver.split("."))


def find_vulkan_tool(tool_name: str, repo_root: pathlib.Path, explicit_bin_dir: Optional[pathlib.Path]) -> Optional[pathlib.Path]:
    tool_names = [f"{tool_name}.exe", tool_name] if os.name == "nt" and not tool_name.endswith(".exe") else [tool_name]
    candidates: List[pathlib.Path] = []
    if explicit_bin_dir is not None:
        for tn in tool_names:
            candidates.append(explicit_bin_dir / tn)
    vulkan_root = repo_root / ".toolchain/vulkan"
    for pattern in ("*/x86_64/bin", "*/macOS/bin", "*/Bin", "*/bin"):
        for sdk_bin in sorted(
            vulkan_root.glob(pattern),
            key=lambda p: _vulkan_sdk_version_key(p, vulkan_root),
            reverse=True,
        ):
            for tn in tool_names:
                candidates.append(sdk_bin / tn)
    env_sdk = (os.environ.get("VULKAN_SDK") or "").strip()
    if env_sdk:
        for sub in ("bin", "Bin"):
            for tn in tool_names:
                candidates.append(pathlib.Path(env_sdk) / sub / tn)
    for cand in candidates:
        if cand.is_file() and os.access(cand, os.X_OK):
            return cand
    found = shutil.which(tool_name)
    return pathlib.Path(found) if found else None


def resolve_build_dir(repo_root: pathlib.Path, caller_cwd: pathlib.Path, arg_build_dir: Optional[str]) -> Optional[pathlib.Path]:
    if arg_build_dir:
        p = pathlib.Path(arg_build_dir)
        if not p.is_absolute():
            cand_caller = (caller_cwd / p).resolve()
            cand_repo = (repo_root / p).resolve()
            return cand_caller if cand_caller.exists() else cand_repo
        return p.resolve()
    for rel in (
        "build/local-release",
        "build/gcc15-release",
        "build/linux-gcc-release",
        "build/local-debug",
        "build/gcc15-debug",
    ):
        cand = repo_root / rel
        if (cand / "shaders").is_dir():
            return cand
    return None


def _is_cpp14_digit_separator(text: str, quote_idx: int) -> bool:
    """Return True iff `'` at quote_idx is a C++14 numeric digit separator (e.g. 10'000, 0xFF'AA)."""
    n = len(text)
    if quote_idx <= 0 or quote_idx + 1 >= n:
        return False
    if text[quote_idx - 1] not in "0123456789abcdefABCDEF":
        return False
    if text[quote_idx + 1] not in "0123456789abcdefABCDEF":
        return False
    j = quote_idx - 1
    while j > 0 and (text[j - 1].isalnum() or text[j - 1] in ("_", "'")):
        j -= 1
    return text[j].isdigit()


def _strip_cpp_comments(text: str) -> str:
    """Strip C++ // and /* */ comments while preserving newlines, raw strings, and C++14 digit separators."""
    out: List[str] = []
    n = len(text)
    i = 0
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            out.append("  ")
            i += 2
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue
        if ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    out.append("  ")
                    i += 2
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            continue
        if ch == "R" and nxt == '"':
            prev_is_ident = i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")
            valid_raw_prefix = (not prev_is_ident) or (
                (i >= 1 and text[i - 1] in ("L", "u", "U") and (i == 1 or not (text[i - 2].isalnum() or text[i - 2] == "_")))
                or (i >= 2 and text[i - 2 : i] == "u8" and (i == 2 or not (text[i - 3].isalnum() or text[i - 3] == "_")))
            )
            if valid_raw_prefix:
                delim_end = text.find("(", i + 2)
                if delim_end != -1 and delim_end - (i + 2) <= 16:
                    delim = text[i + 2 : delim_end]
                    if not any(c in delim for c in " \t\r\n()\\"):
                        close_seq = f"){delim}\""
                        close_pos = text.find(close_seq, delim_end + 1)
                        end_idx = (close_pos + len(close_seq)) if close_pos != -1 else n
                        out.append(text[i:end_idx])
                        i = end_idx
                        continue
        if ch == "'" and _is_cpp14_digit_separator(text, i):
            out.append(ch)
            i += 1
            continue
        if ch in ('"', "'"):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out.append(c)
                if c == "\\" and i + 1 < n:
                    out.append(text[i + 1])
                    i += 2
                    continue
                i += 1
                if c == quote or c == "\n":
                    break
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _find_matching_brace(text: str, open_idx: int) -> int:
    """Return index of matching `}` for `{` at open_idx, or -1 if unbalanced."""
    depth = 0
    for idx in range(open_idx, len(text)):
        ch = text[idx]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return idx
    return -1


def _parse_int_expr(expr: str, consts: Dict[str, int]) -> Optional[int]:
    expr = expr.strip()
    if re.fullmatch(r"\d+[uUlL]*", expr):
        return int(re.sub(r"[uUlL]+$", "", expr))
    if re.fullmatch(r"0[xX][0-9a-fA-F]+[uUlL]*", expr):
        return int(re.sub(r"[uUlL]+$", "", expr), 16)
    ident = expr.split("::")[-1]
    if ident in consts:
        return consts[ident]
    return None


def parse_cpp_constexpr_ints(repo_root: pathlib.Path) -> Dict[str, int]:
    """Parse simple integer `constexpr` constants across src/{material,render}/."""
    consts: Dict[str, int] = {}
    rx = re.compile(
        r"\b(?:inline\s+)?(?:static\s+)?constexpr\s+(?:u?int(?:8|16|32|64)_t|size_t|unsigned(?:\s+int)?|int)\s+"
        r"([A-Za-z_]\w*)\s*=\s*(0[xX][0-9a-fA-F]+|\d+)[uUlL]*\s*;"
    )
    for sub in ("src/material", "src/render"):
        root = repo_root / sub
        if not root.is_dir():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".hpp", ".cpp", ".h"):
                continue
            txt = _strip_cpp_comments(p.read_text(encoding="utf-8", errors="replace"))
            for m in rx.finditer(txt):
                raw_val = m.group(2)
                consts[m.group(1)] = int(raw_val, 16) if raw_val.lower().startswith("0x") else int(raw_val)
    return consts


def parse_cpp_static_assert_sizes(repo_root: pathlib.Path) -> Dict[str, Tuple[int, str]]:
    """Parse all active `static_assert(sizeof(Name) == N)` across src/{material,render}/."""
    sizes: Dict[str, Tuple[int, str]] = {}
    rx = re.compile(r"static_assert\s*\(\s*sizeof\s*\(\s*([A-Za-z0-9_:]+)\s*\)\s*==\s*(\d+)[uUlL]*\b")
    for sub in ("src/material", "src/render"):
        root = repo_root / sub
        if not root.is_dir():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".hpp", ".cpp", ".h"):
                continue
            txt = _strip_cpp_comments(p.read_text(encoding="utf-8", errors="replace"))
            rel = p.relative_to(repo_root).as_posix()
            for m in rx.finditer(txt):
                name = m.group(1).split("::")[-1]
                val = int(m.group(2))
                ln = txt[: m.start()].count("\n") + 1
                sizes[name] = (val, f"{rel}:{ln}")
    return sizes


def parse_cpp_offsetof_asserts(repo_root: pathlib.Path) -> Dict[str, Dict[str, Tuple[int, str]]]:
    """Parse all active `static_assert(offsetof(Struct, field) == N)` across src/{material,render}/."""
    offsets: Dict[str, Dict[str, Tuple[int, str]]] = {}
    rx = re.compile(
        r"static_assert\s*\(\s*offsetof\s*\(\s*([A-Za-z0-9_:]+)\s*,\s*([A-Za-z_]\w*)\s*\)\s*==\s*(\d+)[uUlL]*\b"
    )
    for sub in ("src/material", "src/render"):
        root = repo_root / sub
        if not root.is_dir():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".hpp", ".cpp", ".h"):
                continue
            txt = _strip_cpp_comments(p.read_text(encoding="utf-8", errors="replace"))
            rel = p.relative_to(repo_root).as_posix()
            for m in rx.finditer(txt):
                sname = m.group(1).split("::")[-1]
                fname = m.group(2)
                off_val = int(m.group(3))
                ln = txt[: m.start()].count("\n") + 1
                offsets.setdefault(sname, {})[fname] = (off_val, f"{rel}:{ln}")
    return offsets


def _split_cpp_struct_top_statements(body: str) -> List[str]:
    """Split a C++ struct body into top-level statements, skipping brace bodies of inline methods/ctors."""
    stmts: List[str] = []
    buf: List[str] = []
    brace_depth = 0
    paren_depth = 0
    angle_depth = 0
    i = 0
    n = len(body)
    while i < n:
        ch = body[i]
        if ch == "{":
            brace_depth += 1
            buf.append(ch)
        elif ch == "}":
            brace_depth = max(0, brace_depth - 1)
            buf.append(ch)
            if brace_depth == 0 and paren_depth == 0:
                # If this closing brace finished a method/constructor (contains `(` before `{`), end statement
                cur = "".join(buf)
                first_brace = cur.find("{")
                if first_brace != -1 and "(" in cur[:first_brace] and "=" not in cur[:first_brace]:
                    stmts.append(cur.strip())
                    buf = []
        elif ch == "(":
            paren_depth += 1
            buf.append(ch)
        elif ch == ")":
            paren_depth = max(0, paren_depth - 1)
            buf.append(ch)
        elif ch == "<" and brace_depth == 0:
            angle_depth += 1
            buf.append(ch)
        elif ch == ">" and brace_depth == 0 and angle_depth > 0:
            angle_depth -= 1
            buf.append(ch)
        elif ch == ";" and brace_depth == 0 and paren_depth == 0:
            stmts.append("".join(buf).strip())
            buf = []
        else:
            buf.append(ch)
        i += 1
    tail = "".join(buf).strip()
    if tail:
        stmts.append(tail)
    return stmts


def _parse_single_cpp_struct_layout(
    sname: str,
    struct_alignas: int,
    body: str,
    loc: str,
    consts: Dict[str, int],
) -> Optional[Dict[str, Any]]:
    """Compute exact C++ standard-layout member offsets, sizes, and strides for a POD/GPU struct."""
    members: List[Dict[str, Any]] = []
    cur_offset = 0
    max_align = max(1, struct_alignas)

    for raw_stmt in _split_cpp_struct_top_statements(body):
        stmt = raw_stmt.strip()
        if not stmt:
            continue
        # Strip leading access specifiers (`public:`, `private:`, `protected:`)
        stmt = re.sub(r"^(?:public|private|protected)\s*:\s*", "", stmt).strip()
        if not stmt:
            continue
        # Skip preprocessor lines, static/constexpr/type declarations, methods, constructors
        if stmt.startswith("#"):
            continue
        if re.match(r"^(?:static|constexpr|using|typedef|enum|struct|class|friend|template|virtual|inline)\b", stmt):
            continue
        # Strip trailing member initializer (`= ...` or `{ ... }` after declarator)
        # First detect function/ctor declarations: `(` before `=` or `{` (excluding `alignas(...)`)
        stmt_no_alignas = re.sub(r"\balignas\s*\([^)]*\)", "", stmt)
        eq_pos = stmt_no_alignas.find("=")
        br_pos = stmt_no_alignas.find("{")
        init_pos_candidates = [pos for pos in (eq_pos, br_pos) if pos != -1]
        init_pos = min(init_pos_candidates) if init_pos_candidates else len(stmt_no_alignas)
        decl_prefix = stmt_no_alignas[:init_pos]
        if "(" in decl_prefix:
            # Method or constructor declaration
            continue

        member_alignas = 1
        am = re.search(r"\balignas\s*\(\s*([^)]+)\s*\)", stmt)
        if am:
            av = _parse_int_expr(am.group(1), consts)
            if av is None or av < 1:
                return None
            member_alignas = av

        decl = decl_prefix.strip()
        decl = " ".join(decl.split())
        if not decl:
            continue

        # Parse std::array<ElemType, N> name  OR  Type name[N]  OR  Type name
        array_count: Optional[int] = None
        m_std_arr = re.fullmatch(
            r"std::array\s*<\s*([^,]+?)\s*,\s*([^>]+?)\s*>\s+([A-Za-z_]\w*)",
            decl,
        )
        if m_std_arr:
            cpp_type = " ".join(m_std_arr.group(1).split())
            cnt = _parse_int_expr(m_std_arr.group(2), consts)
            fname = m_std_arr.group(3)
            if cnt is None or cnt <= 0:
                return None
            array_count = cnt
        else:
            m_c_arr = re.fullmatch(r"(.+?)\s+([A-Za-z_]\w*)\s*\[\s*([^\]]+)\s*\]", decl)
            if m_c_arr:
                cpp_type = " ".join(m_c_arr.group(1).split())
                fname = m_c_arr.group(2)
                cnt = _parse_int_expr(m_c_arr.group(3), consts)
                if cnt is None or cnt <= 0:
                    return None
                array_count = cnt
            else:
                m_plain = re.fullmatch(r"(.+?)\s+([A-Za-z_]\w*)", decl)
                if not m_plain:
                    return None
                cpp_type = " ".join(m_plain.group(1).split())
                fname = m_plain.group(2)

        tinfo = CPP_TYPE_INFO.get(cpp_type)
        if tinfo is None:
            # Non-GPU struct (e.g., contains std::vector, vk::Pipeline, etc.) — skip cleanly
            return None

        elem_size, elem_align, scalar_kind, scalar_size, scalar_count = tinfo
        eff_align = max(elem_align, member_alignas)
        cur_offset = ((cur_offset + eff_align - 1) // eff_align) * eff_align
        if array_count is not None:
            member_size = elem_size * array_count
            array_stride: Optional[int] = elem_size
        else:
            member_size = elem_size
            array_stride = None

        members.append(
            {
                "name": fname,
                "cpp_type": cpp_type,
                "offset": cur_offset,
                "size": member_size,
                "align": eff_align,
                "array_count": array_count,
                "array_stride": array_stride,
                "scalar_kind": scalar_kind,
                "scalar_size": scalar_size,
                "scalar_count": scalar_count,
            }
        )
        cur_offset += member_size
        max_align = max(max_align, eff_align)

    if not members:
        return None
    total_size = ((cur_offset + max_align - 1) // max_align) * max_align
    return {
        "name": sname,
        "loc": loc,
        "align": max_align,
        "size": total_size,
        "members": members,
    }


def parse_cpp_struct_layouts(
    repo_root: pathlib.Path,
    consts: Dict[str, int],
) -> Dict[str, Dict[str, Any]]:
    """Parse GPU POD struct definitions and compute exact C++ member offsets across src/{material,render}/."""
    layouts: Dict[str, Dict[str, Any]] = {}
    struct_hdr_re = re.compile(
        r"\bstruct\s+(?:alignas\s*\(\s*([^)]+)\s*\)\s+)?([A-Za-z_]\w*)\s*\{"
    )
    for sub in ("src/material", "src/render"):
        root = repo_root / sub
        if not root.is_dir():
            continue
        for p in sorted(root.rglob("*")):
            if not p.is_file() or p.suffix not in (".hpp", ".cpp", ".h"):
                continue
            txt = _strip_cpp_comments(p.read_text(encoding="utf-8", errors="replace"))
            rel = p.relative_to(repo_root).as_posix()
            for m in struct_hdr_re.finditer(txt):
                align_expr = m.group(1)
                sname = m.group(2)
                struct_align = 1
                if align_expr is not None:
                    av = _parse_int_expr(align_expr, consts)
                    if av is None or av < 1:
                        continue
                    struct_align = av
                open_brace = m.end() - 1
                close_brace = _find_matching_brace(txt, open_brace)
                if close_brace == -1:
                    continue
                body = txt[open_brace + 1 : close_brace]
                ln = txt[: m.start()].count("\n") + 1
                parsed = _parse_single_cpp_struct_layout(sname, struct_align, body, f"{rel}:{ln}", consts)
                if parsed is not None:
                    layouts[sname] = parsed
    return layouts


def _expand_cpp_scalar_lanes(cpp_layout: Dict[str, Any]) -> List[Tuple[int, int, str]]:
    """Flatten a C++ struct layout into exact (byte_offset, scalar_bytes, scalar_kind) lanes."""
    lanes: List[Tuple[int, int, str]] = []
    for m in cpp_layout["members"]:
        base_off = m["offset"]
        skind = m["scalar_kind"]
        ssize = m["scalar_size"]
        scount = m["scalar_count"]
        if m["array_count"] is not None:
            stride = m["array_stride"]
            for idx in range(m["array_count"]):
                elem_off = base_off + idx * stride
                for c in range(scount):
                    lanes.append((elem_off + c * ssize, ssize, skind))
        else:
            for c in range(scount):
                lanes.append((base_off + c * ssize, ssize, skind))
    return lanes


def _glsl_member_scalar_info(member: Dict[str, Any]) -> Optional[Tuple[int, str, int, int]]:
    """Return (elem_bytes, scalar_kind, scalar_size, scalar_count) for a reflected GLSL struct member."""
    gtype = member["glsl_type"]
    info = GLSL_TYPE_INFO.get(gtype)
    if info is None:
        return None
    elem_bytes, skind, ssize, scount = info
    dims = member["array_dims"]
    total_elems = 1
    for d in dims:
        total_elems *= d
    # Handle 64-bit integer / BDA (`uint64_t`) reflected by spirv-reflect as `uint` with size=8
    if gtype in ("uint", "int") and total_elems == 1 and member["size"] == 8:
        return (8, skind, 8, 1)
    if gtype in ("uint", "int") and total_elems > 1 and member["array_stride"] == 8:
        return (8, skind, 8, 1)
    return (elem_bytes, skind, ssize, scount)


def _expand_spv_scalar_lanes(spv_struct: Dict[str, Any]) -> Optional[List[Tuple[int, int, str]]]:
    """Flatten a reflected SPIR-V struct's members into exact (rel_offset, scalar_bytes, scalar_kind) lanes."""
    lanes: List[Tuple[int, int, str]] = []
    for m in spv_struct["members"]:
        info = _glsl_member_scalar_info(m)
        if info is None:
            return None
        elem_bytes, skind, ssize, scount = info
        base_off = m["rel_offset"]
        dims = m["array_dims"]
        if dims:
            total_elems = 1
            for d in dims:
                total_elems *= d
            stride = m["array_stride"] if m["array_stride"] is not None else elem_bytes
            for idx in range(total_elems):
                elem_off = base_off + idx * stride
                for c in range(scount):
                    lanes.append((elem_off + c * ssize, ssize, skind))
        else:
            for c in range(scount):
                lanes.append((base_off + c * ssize, ssize, skind))
    return lanes


def verify_struct_member_layout(
    shader_rel: str,
    glsl_name: str,
    spv_struct: Dict[str, Any],
    cpp_name: str,
    cpp_layout: Dict[str, Any],
    cpp_offsetofs: Dict[str, Tuple[int, str]],
) -> List[Tuple[str, str]]:
    """Cross-check SPIR-V struct member offsets, sizes, strides, and scalar lanes against C++ layout.

    Returns list of (check_id, error_message) violations.
    """
    errs: List[Tuple[str, str]] = []
    cpp_loc = cpp_layout["loc"]
    spv_members = spv_struct["members"]
    cpp_members = cpp_layout["members"]

    spv_by_name = {m["name"]: m for m in spv_members}
    cpp_by_name = {m["name"]: m for m in cpp_members}

    # 1. Cross-check all C++ `static_assert(offsetof(Struct, field) == N)` against BOTH C++ layout and SPIR-V
    for field_name, (assert_off, assert_loc) in sorted(cpp_offsetofs.items()):
        if field_name in cpp_by_name and cpp_by_name[field_name]["offset"] != assert_off:
            errs.append(
                (
                    "cpp_offsetof_layout_mismatch",
                    f"C++ struct '{cpp_name}.{field_name}' parsed offset ({cpp_by_name[field_name]['offset']}B at {cpp_loc}) "
                    f"!= static_assert(offsetof) ({assert_off}B at {assert_loc})",
                )
            )
        if field_name in spv_by_name and spv_by_name[field_name]["rel_offset"] != assert_off:
            errs.append(
                (
                    "cpp_member_offset_mismatch",
                    f"SPIR-V '{glsl_name}.{field_name}' offset ({spv_by_name[field_name]['rel_offset']}B) "
                    f"!= C++ offsetof({cpp_name}, {field_name}) ({assert_off}B at {assert_loc})",
                )
            )

    # 2. Check exact total size parity
    spv_size = spv_struct["padded_size"] if spv_struct["padded_size"] > 0 else spv_struct["size"]
    if spv_size != cpp_layout["size"]:
        errs.append(
            (
                "cpp_struct_layout_size",
                f"SPIR-V struct '{glsl_name}' ({spv_size}B) != parsed C++ layout sizeof({cpp_name}) ({cpp_layout['size']}B at {cpp_loc})",
            )
        )

    # 3. Verify every shared-name member's exact byte offset, size, array stride, and type family
    shared_names = [m["name"] for m in cpp_members if m["name"] in spv_by_name]
    for fname in shared_names:
        cm = cpp_by_name[fname]
        sm = spv_by_name[fname]
        if sm["rel_offset"] != cm["offset"]:
            errs.append(
                (
                    "cpp_member_offset_mismatch",
                    f"SPIR-V '{glsl_name}.{fname}' offset ({sm['rel_offset']}B) "
                    f"!= C++ '{cpp_name}.{fname}' offset ({cm['offset']}B at {cpp_loc})",
                )
            )
        if sm["size"] != cm["size"]:
            errs.append(
                (
                    "cpp_member_size_mismatch",
                    f"SPIR-V '{glsl_name}.{fname}' size ({sm['size']}B) "
                    f"!= C++ '{cpp_name}.{fname}' size ({cm['size']}B at {cpp_loc})",
                )
            )
        if cm["array_count"] is not None or sm["array_dims"]:
            spv_stride = sm["array_stride"]
            cpp_stride = cm["array_stride"]
            if spv_stride != cpp_stride:
                errs.append(
                    (
                        "cpp_member_stride_mismatch",
                        f"SPIR-V '{glsl_name}.{fname}' array stride ({spv_stride}B) "
                        f"!= C++ '{cpp_name}.{fname}' array stride ({cpp_stride}B at {cpp_loc})",
                    )
                )
        ginfo = _glsl_member_scalar_info(sm)
        if ginfo is not None:
            _, g_kind, g_ssize, _ = ginfo
            if g_kind != cm["scalar_kind"] or g_ssize != cm["scalar_size"]:
                errs.append(
                    (
                        "cpp_member_type_mismatch",
                        f"SPIR-V '{glsl_name}.{fname}' type '{sm['glsl_type']}' ({g_kind}{g_ssize * 8}) "
                        f"!= C++ '{cpp_name}.{fname}' type '{cm['cpp_type']}' ({cm['scalar_kind']}{cm['scalar_size'] * 8} at {cpp_loc})",
                    )
                )

    # 4. Verify member ordering of shared-name fields matches between C++ and SPIR-V
    spv_shared_order = [m["name"] for m in spv_members if m["name"] in cpp_by_name]
    if shared_names != spv_shared_order:
        errs.append(
            (
                "cpp_member_order_mismatch",
                f"SPIR-V '{glsl_name}' member order {spv_shared_order} != C++ '{cpp_name}' order {shared_names} ({cpp_loc})",
            )
        )

    # 5. Verify 100% flattened scalar-lane byte-offset & base-type parity across the entire struct
    #    (catches std140/std430 padding shifts, vec3 alignment drift, array stride drift, and type changes,
    #     while cleanly supporting valid scalar<->vec2 packing like UpscalePushConstants & pad[3]<->pad0..2)
    cpp_lanes = _expand_cpp_scalar_lanes(cpp_layout)
    spv_lanes = _expand_spv_scalar_lanes(spv_struct)
    if spv_lanes is None:
        errs.append(
            (
                "spirv_member_type_parse",
                f"Unable to decode GLSL member scalar types for SPIR-V struct '{glsl_name}'",
            )
        )
    elif spv_lanes != cpp_lanes:
        # Report exact first diverging byte offset for fast diagnosis
        first_diff = None
        for idx in range(min(len(spv_lanes), len(cpp_lanes))):
            if spv_lanes[idx] != cpp_lanes[idx]:
                first_diff = (idx, spv_lanes[idx], cpp_lanes[idx])
                break
        if first_diff is not None:
            idx, sl, cl = first_diff
            errs.append(
                (
                    "cpp_member_layout_mismatch",
                    f"SPIR-V '{glsl_name}' scalar lane #{idx} at offset {sl[0]}B ({sl[2]}{sl[1] * 8}) "
                    f"!= C++ '{cpp_name}' at offset {cl[0]}B ({cl[2]}{cl[1] * 8}) ({cpp_loc})",
                )
            )
        else:
            errs.append(
                (
                    "cpp_member_layout_mismatch",
                    f"SPIR-V '{glsl_name}' scalar lane count ({len(spv_lanes)}) "
                    f"!= C++ '{cpp_name}' scalar lane count ({len(cpp_lanes)}) ({cpp_loc})",
                )
            )

    # 6. Check array strides on any non-shared-name array members too (e.g. C++ pad[3] vs GLSL pad0..2 is fine,
    #    but if GLSL has an array with std140 16B stride on int[], scalar-lane check above already catches it!)
    return errs


def parse_cpp_pipeline_push_sizes(
    repo_root: pathlib.Path,
    cpp_struct_sizes: Dict[str, Tuple[int, str]],
) -> Dict[str, Tuple[int, str]]:
    """Parse live C++ push-constant byte sizes per shader from src/render/."""
    result: Dict[str, Tuple[int, str]] = {}

    def eval_size_expr(expr: str) -> Optional[int]:
        expr = expr.strip()
        if re.fullmatch(r"\d+[uUlL]*", expr):
            return int(re.sub(r"[uUlL]+$", "", expr))
        m_sz = re.fullmatch(r"sizeof\s*\(\s*([A-Za-z0-9_:]+)\s*\)", expr)
        if m_sz:
            sname = m_sz.group(1).split("::")[-1]
            if sname in cpp_struct_sizes:
                return cpp_struct_sizes[sname][0]
        return None

    # 1. RenderBackbone & LumenGIIntegrator makeCompute({layouts}, <pushBytes>, "src/shaders/<rel>", ...)
    for comp_rel in ("src/render/gi/render_backbone.cpp", "src/render/gi/lumen_gi_integrator.cpp"):
        comp_cpp = repo_root / comp_rel
        if comp_cpp.is_file():
            txt = _strip_cpp_comments(comp_cpp.read_text(encoding="utf-8"))
            make_re = re.compile(
                r'makeCompute\s*\(\s*\{[^}]*\}\s*,\s*([^,\n]+)\s*,\s*"src/shaders/([^"]+)"',
                re.S,
            )
            for m in make_re.finditer(txt):
                sz = eval_size_expr(m.group(1))
                if sz is not None:
                    ln = txt[: m.start()].count("\n") + 1
                    result[m.group(2)] = (sz, f"{comp_rel}:{ln}")

    backbone_rel = "src/render/gi/render_backbone.cpp"
    backbone_cpp = repo_root / backbone_rel
    if backbone_cpp.is_file():
        txt = _strip_cpp_comments(backbone_cpp.read_text(encoding="utf-8"))
        # Graphics pipelines in render_backbone.cpp (anchored on method definitions)
        gfx_patterns = [
            ("tonemap.frag", r"bool\s+RenderBackbone::createTonemapPipeline\b(.*?)\nbool\s+RenderBackbone::"),
            (
                "selection_highlight.frag",
                r"bool\s+RenderBackbone::createSelectionHighlightPipeline\b(.*?)\n(?:bool|void)\s+RenderBackbone::",
            ),
            ("gbuffer.vert", r"bool\s+RenderBackbone::createSharedPipelines\b(.*?)\n\s*auto\s+makeCompute\b"),
        ]
        for shader_rel, fn_pat in gfx_patterns:
            fm = re.search(fn_pat, txt, re.S)
            if fm:
                pc_m = re.search(r"vk::PushConstantRange\s+\w+\s*\{[^,]+,\s*0\s*,\s*([^}]+)\}", fm.group(1))
                if pc_m:
                    sz = eval_size_expr(pc_m.group(1))
                    if sz is not None:
                        abs_pos = fm.start(1) + pc_m.start()
                        ln = txt[:abs_pos].count("\n") + 1
                        result[shader_rel] = (sz, f"{backbone_rel}:{ln}")

    # 2. Standalone passes: parse ACTUAL vk::PushConstantRange size passed to vkCreatePipelineLayout
    def extract_push_size_near_shader(
        cpp_rel: str,
        shader_rel: str,
        window_before: int = 1200,
        window_after: int = 1200,
    ) -> Optional[Tuple[int, str]]:
        cpp_path = repo_root / cpp_rel
        if not cpp_path.is_file():
            return None
        txt = _strip_cpp_comments(cpp_path.read_text(encoding="utf-8"))
        needle = f'"{shader_rel}"'
        alt_needle = f'"src/shaders/{shader_rel}"'
        pos = txt.find(alt_needle)
        if pos == -1:
            pos = txt.find(needle)
        if pos == -1:
            return None
        seg_start = max(0, pos - window_before)
        seg_end = min(len(txt), pos + window_after)
        segment = txt[seg_start:seg_end]

        candidates: List[Tuple[int, int]] = []
        for pm in re.finditer(
            r"vk::PushConstantRange\s+(\w+)\s*\{[^,]+,\s*0[uUlL]*\s*,\s*([^}]+)\}",
            segment,
        ):
            sz = eval_size_expr(pm.group(2))
            if sz is not None:
                candidates.append((seg_start + pm.start(), sz))
        for pm in re.finditer(r"vk::PushConstantRange\s+(\w+)\s*\{\s*\}\s*;", segment):
            var_name = pm.group(1)
            set_m = re.search(rf"\b{re.escape(var_name)}\.setSize\s*\(\s*([^;]+?)\s*\)\s*;", segment[pm.end() : pm.end() + 400])
            if set_m:
                sz = eval_size_expr(set_m.group(1))
                if sz is not None:
                    candidates.append((seg_start + pm.end() + set_m.start(), sz))

        if not candidates:
            return None
        best_pos, best_sz = min(candidates, key=lambda item: abs(item[0] - pos))
        ln = txt[:best_pos].count("\n") + 1
        return best_sz, f"{cpp_rel}:{ln}"

    standalone_sources = [
        ("basic.vert", "src/render/renderer.cpp", 200, 1200),
        ("gi/frustum_cull.comp", "src/render/gi/gpu_culling.cpp", 1000, 200),
        ("gi/skel_skin.comp", "src/render/gi/gpu_skinning.cpp", 1000, 200),
        ("gi/temporal_upscale.comp", "src/render/gi/temporal_upscaler.cpp", 700, 100),
        ("gi/temporal_rcas.comp", "src/render/gi/temporal_upscaler.cpp", 700, 100),
        ("rt/ray_tracer.comp", "src/render/gi/ray_tracer_integrator.cpp", 700, 100),
        ("rt/path_tracer.comp", "src/render/gi/path_tracer_integrator.cpp", 700, 100),
        ("rt/pt_accumulate.comp", "src/render/gi/path_tracer_integrator.cpp", 700, 100),
        ("rt/path_tracer.rgen", "src/render/gi/path_tracer_integrator.cpp", 700, 100),
    ]
    for shader_rel, cpp_rel, win_b, win_a in standalone_sources:
        parsed = extract_push_size_near_shader(cpp_rel, shader_rel, win_b, win_a)
        if parsed is not None:
            result[shader_rel] = parsed

    return result


def _parse_stage_flags_expr(expr: str, local_stage_vars: Dict[str, Set[str]]) -> Set[str]:
    """Resolve a C++ vk::ShaderStageFlagBits bitwise-OR expression (including local vars) to stage names."""
    stages: Set[str] = set()
    for tok in expr.split("|"):
        t = tok.strip().strip("()")
        if not t:
            continue
        m_flag = re.search(r"vk::ShaderStageFlagBits::(e[A-Za-z0-9_]+)", t)
        if m_flag:
            stages.update(VK_STAGE_FLAG_TO_STAGE.get(m_flag.group(1), set()))
        elif t in local_stage_vars:
            stages.update(local_stage_vars[t])
    return stages


def _parse_descriptor_count_expr(expr: str, consts: Dict[str, int]) -> Any:
    """Resolve a C++ descriptorCount expression to an int or 'DYNAMIC_BINDLESS'."""
    expr = expr.strip()
    iv = _parse_int_expr(expr, consts)
    if iv is not None:
        return iv
    if "Bindless" in expr or "bindless" in expr:
        return "DYNAMIC_BINDLESS"
    return f"UNKNOWN_COUNT({expr})"


def _parse_local_stage_vars(fn_body: str) -> Dict[str, Set[str]]:
    """Extract local stage flag helper variables like `const auto allStages = vk::ShaderStageFlagBits::eVertex | ...;`
    including conditional `|=` additions (e.g. `allStages |= vk::ShaderStageFlagBits::eRaygenKHR;`)."""
    local_vars: Dict[str, Set[str]] = {}
    for m in re.finditer(
        r"\b(?:const\s+)?(?:auto|vk::ShaderStageFlags)\s+([A-Za-z_]\w*)\s*=\s*([^;]+);",
        fn_body,
        re.S,
    ):
        var_name = m.group(1)
        rhs = m.group(2)
        if "vk::ShaderStageFlagBits::" in rhs:
            resolved = _parse_stage_flags_expr(rhs, local_vars)
            if resolved:
                local_vars[var_name] = resolved
    for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\|=\s*([^;]+);", fn_body, re.S):
        var_name = m.group(1)
        rhs = m.group(2)
        if var_name in local_vars and "vk::ShaderStageFlagBits::" in rhs:
            local_vars[var_name] = set(local_vars[var_name]) | _parse_stage_flags_expr(rhs, local_vars)
    return local_vars


def _parse_aggregate_binding_entries(
    body: str,
    local_stage_vars: Dict[str, Set[str]],
    consts: Dict[str, int],
) -> Dict[int, Dict[str, Any]]:
    """Parse `{binding, vk::DescriptorType::eType, count, stageFlags}` initializer list entries."""
    bmap: Dict[int, Dict[str, Any]] = {}
    entry_re = re.compile(
        r"\{\s*(\d+)[uU]?\s*,\s*vk::DescriptorType::(e[A-Za-z0-9_]+)\s*,\s*([^,}]+?)\s*,\s*([^,}]+?)(?:\s*,[^}]*)?\}",
        re.S,
    )
    for em in entry_re.finditer(body):
        b_idx = int(em.group(1))
        vk_enum = em.group(2)
        cnt = _parse_descriptor_count_expr(em.group(3), consts)
        stages = _parse_stage_flags_expr(em.group(4), local_stage_vars)
        bmap[b_idx] = {
            "type": VK_HPP_TO_C_DESCRIPTOR_TYPE.get(vk_enum, f"UNKNOWN_{vk_enum}"),
            "count": cnt,
            "stages": stages,
        }
    return bmap


def parse_cpp_all_descriptor_layouts(
    repo_root: pathlib.Path,
    consts: Dict[str, int],
) -> Tuple[Dict[str, Dict[int, Dict[str, Any]]], Dict[str, Tuple[List[str], str]]]:
    """Parse C++ VkDescriptorSetLayout bindings & per-shader layouts across ALL 6 pipeline files (19/19 shaders).

    Returns:
      - layouts: qualified_layout_name -> {binding_index: {"type": str, "count": int|str, "stages": Set[str]}}
      - shader_layouts: shader_rel -> ([set0_layout_name, ...], "file:line")
    """
    layouts: Dict[str, Dict[int, Dict[str, Any]]] = {}
    shader_layouts: Dict[str, Tuple[List[str], str]] = {}

    # 1. RenderBackbone (`src/render/gi/render_backbone.cpp` -> shared layouts & pipelines)
    backbone_rel = "src/render/gi/render_backbone.cpp"
    backbone_cpp = repo_root / backbone_rel
    if backbone_cpp.is_file():
        txt = _strip_cpp_comments(backbone_cpp.read_text(encoding="utf-8"))
        fn_m = re.search(
            r"bool\s+RenderBackbone::createDescriptorLayoutsAndPool\b(.*?)\nbool\s+RenderBackbone::",
            txt,
            re.S,
        )
        if fn_m:
            fn_body = fn_m.group(1)
            local_stages = _parse_local_stage_vars(fn_body)
            vec_re = re.compile(
                r"std::vector<vk::DescriptorSetLayoutBinding>\s+(\w+)\s*=\s*\{(.*?)\}\s*;",
                re.S,
            )
            vec_matches = list(vec_re.finditer(fn_body))
            for idx, vm in enumerate(vec_matches):
                var_name = vm.group(1)
                vec_body = vm.group(2)
                tail_end = vec_matches[idx + 1].start() if idx + 1 < len(vec_matches) else len(fn_body)
                tail = fn_body[vm.end() : tail_end]

                target_m = re.search(rf"makeLayout\s*\(\s*{re.escape(var_name)}\s*,\s*(m_\w+SetLayout)\s*\)", tail)
                if not target_m:
                    target_m = re.search(
                        r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+SetLayout)\s*\)", tail
                    )
                if not target_m:
                    continue
                layout_name = f"RenderBackbone::{target_m.group(1)}"
                layouts[layout_name] = _parse_aggregate_binding_entries(vec_body, local_stages, consts)

        make_re = re.compile(
            r'makeCompute\s*\(\s*\{([^}]*)\}\s*,\s*[^,\n]+\s*,\s*"src/shaders/([^"]+)"',
            re.S,
        )
        for m in make_re.finditer(txt):
            set_names = [f"RenderBackbone::{tok.strip()}" for tok in m.group(1).split(",") if tok.strip()]
            ln = txt[: m.start()].count("\n") + 1
            shader_layouts[m.group(2)] = (set_names, f"{backbone_rel}:{ln}")

        gfx_layout_patterns = [
            (["gbuffer.vert", "gbuffer.frag"], r"bool\s+RenderBackbone::createSharedPipelines\b(.*?)\n\s*auto\s+makeCompute\b"),
            (["tonemap.frag"], r"bool\s+RenderBackbone::createTonemapPipeline\b(.*?)\nbool\s+RenderBackbone::"),
            (
                ["selection_highlight.frag"],
                r"bool\s+RenderBackbone::createSelectionHighlightPipeline\b(.*?)\n(?:bool|void)\s+RenderBackbone::",
            ),
        ]
        for shader_rels, fn_pat in gfx_layout_patterns:
            fm = re.search(fn_pat, txt, re.S)
            if not fm:
                continue
            sl_m = re.search(r"setPSetLayouts\s*\(\s*&(m_\w+SetLayout)\s*\)", fm.group(1))
            if sl_m:
                abs_pos = fm.start(1) + sl_m.start()
                ln = txt[:abs_pos].count("\n") + 1
                for srel in shader_rels:
                    shader_layouts[srel] = ([f"RenderBackbone::{sl_m.group(1)}"], f"{backbone_rel}:{ln}")

    # 1b. LumenGIIntegrator (`src/render/gi/lumen_gi_integrator.cpp`)
    lumen_int_rel = "src/render/gi/lumen_gi_integrator.cpp"
    lumen_int_cpp = repo_root / lumen_int_rel
    if lumen_int_cpp.is_file():
        txt = _strip_cpp_comments(lumen_int_cpp.read_text(encoding="utf-8"))
        fn_m = re.search(
            r"bool\s+LumenGIIntegrator::createDescriptorLayoutsAndPool\b(.*?)\nbool\s+LumenGIIntegrator::",
            txt,
            re.S,
        )
        if fn_m:
            fn_body = fn_m.group(1)
            local_stages = _parse_local_stage_vars(fn_body)
            vec_re = re.compile(
                r"std::vector<vk::DescriptorSetLayoutBinding>\s+(\w+)\s*=\s*\{(.*?)\}\s*;",
                re.S,
            )
            vec_matches = list(vec_re.finditer(fn_body))
            for idx, vm in enumerate(vec_matches):
                var_name = vm.group(1)
                vec_body = vm.group(2)
                tail_end = vec_matches[idx + 1].start() if idx + 1 < len(vec_matches) else len(fn_body)
                tail = fn_body[vm.end() : tail_end]
                target_m = re.search(rf"makeLayout\s*\(\s*{re.escape(var_name)}\s*,\s*(m_\w+SetLayout)\s*\)", tail)
                if target_m:
                    layouts[f"LumenGIIntegrator::{target_m.group(1)}"] = _parse_aggregate_binding_entries(
                        vec_body, local_stages, consts
                    )

        make_re = re.compile(
            r'makeCompute\s*\(\s*\{([^}]*)\}\s*,\s*[^,\n]+\s*,\s*"src/shaders/([^"]+)"',
            re.S,
        )
        for m in make_re.finditer(txt):
            set_names: List[str] = []
            for raw_tok in m.group(1).split(","):
                tok = raw_tok.strip()
                if not tok:
                    continue
                if tok == "sceneSetLayout":
                    set_names.append("RenderBackbone::m_sceneSetLayout")
                else:
                    set_names.append(f"LumenGIIntegrator::{tok}")
            ln = txt[: m.start()].count("\n") + 1
            shader_layouts[m.group(2)] = (set_names, f"{lumen_int_rel}:{ln}")

    # 1c. RayTracerIntegrator (`src/render/gi/ray_tracer_integrator.cpp` -> rt/ray_tracer.comp)
    rt_int_rel = "src/render/gi/ray_tracer_integrator.cpp"
    rt_int_cpp = repo_root / rt_int_rel
    if rt_int_cpp.is_file():
        txt = _strip_cpp_comments(rt_int_cpp.read_text(encoding="utf-8"))
        fn_m = re.search(
            r"bool\s+RayTracerIntegrator::createDescriptorsAndPipeline\b(.*?)\n(?:bool|void)\s+RayTracerIntegrator::",
            txt,
            re.S,
        )
        if fn_m:
            fn_body = fn_m.group(1)
            local_stages = _parse_local_stage_vars(fn_body)
            for vm in re.finditer(r"std::vector<vk::DescriptorSetLayoutBinding>\s+\w+\s*=\s*\{(.*?)\}\s*;", fn_body, re.S):
                tail = fn_body[vm.end() : vm.end() + 400]
                target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+SetLayout)\s*\)", tail)
                if target_m:
                    layouts[f"RayTracerIntegrator::{target_m.group(1)}"] = _parse_aggregate_binding_entries(
                        vm.group(1), local_stages, consts
                    )
            sl_m = re.search(r"std::array<vk::DescriptorSetLayout\s*,\s*\d+>\s+\w+\s*=\s*\{([^}]+)\}\s*;", fn_body)
            if sl_m and '"src/shaders/rt/ray_tracer.comp"' in fn_body:
                set_names = []
                for tok in (t.strip() for t in sl_m.group(1).split(",") if t.strip()):
                    if "getSceneSetLayout" in tok:
                        set_names.append("RenderBackbone::m_sceneSetLayout")
                    else:
                        set_names.append(f"RayTracerIntegrator::{tok}")
                abs_pos = fn_m.start(1) + sl_m.start()
                ln = txt[:abs_pos].count("\n") + 1
                shader_layouts["rt/ray_tracer.comp"] = (set_names, f"{rt_int_rel}:{ln}")

    # 1d. PathTracerIntegrator (`src/render/gi/path_tracer_integrator.cpp` -> path_tracer.{comp,rgen}, pt_accumulate.comp)
    pt_int_rel = "src/render/gi/path_tracer_integrator.cpp"
    pt_int_cpp = repo_root / pt_int_rel
    if pt_int_cpp.is_file():
        txt = _strip_cpp_comments(pt_int_cpp.read_text(encoding="utf-8"))
        fn_m = re.search(
            r"bool\s+PathTracerIntegrator::createDescriptorsAndPipelines\b(.*?)\n(?:bool|void)\s+PathTracerIntegrator::",
            txt,
            re.S,
        )
        if fn_m:
            fn_body = fn_m.group(1)
            local_stages = _parse_local_stage_vars(fn_body)
            vec_re = re.compile(
                r"std::vector<vk::DescriptorSetLayoutBinding>\s+\w+\s*=\s*\{(.*?)\}\s*;",
                re.S,
            )
            vec_matches = list(vec_re.finditer(fn_body))
            for idx, vm in enumerate(vec_matches):
                tail_end = vec_matches[idx + 1].start() if idx + 1 < len(vec_matches) else len(fn_body)
                tail = fn_body[vm.end() : tail_end]
                target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+SetLayout)\s*\)", tail)
                if target_m:
                    layouts[f"PathTracerIntegrator::{target_m.group(1)}"] = _parse_aggregate_binding_entries(
                        vm.group(1), local_stages, consts
                    )

        for sh in ("rt/path_tracer.comp", "rt/pt_accumulate.comp", "rt/path_tracer.rgen"):
            sh_pos = txt.find(f'"src/shaders/{sh}"')
            if sh_pos == -1:
                continue
            seg_start = max(0, sh_pos - 700)
            seg = txt[seg_start:sh_pos]
            sl_matches = list(
                re.finditer(r"std::array<vk::DescriptorSetLayout\s*,\s*\d+>\s+\w+\s*=\s*\{([^}]+)\}\s*;", seg)
            )
            if sl_matches:
                last_sl = sl_matches[-1]
                set_names = []
                for tok in (t.strip() for t in last_sl.group(1).split(",") if t.strip()):
                    if "getSceneSetLayout" in tok:
                        set_names.append("RenderBackbone::m_sceneSetLayout")
                    else:
                        set_names.append(f"PathTracerIntegrator::{tok}")
                abs_pos = seg_start + last_sl.start()
                ln = txt[:abs_pos].count("\n") + 1
                shader_layouts[sh] = (set_names, f"{pt_int_rel}:{ln}")

    # 2. Renderer (`src/render/renderer.cpp` -> basic.vert, basic.frag)
    renderer_rel = "src/render/renderer.cpp"
    renderer_cpp = repo_root / renderer_rel
    if renderer_cpp.is_file():
        txt = _strip_cpp_comments(renderer_cpp.read_text(encoding="utf-8"))
        fn_m = re.search(
            r"bool\s+Renderer::createDescriptorResources\b(.*?)\nbool\s+Renderer::",
            txt,
            re.S,
        )
        if fn_m:
            fn_body = fn_m.group(1)
            local_stages = _parse_local_stage_vars(fn_body)
            bmap: Dict[int, Dict[str, Any]] = {}
            for bm in re.finditer(r"vk::DescriptorSetLayoutBinding\s+(\w+)\s*\{\s*\}\s*;", fn_body):
                vname = bm.group(1)
                seg = fn_body[bm.end() : bm.end() + 500]
                m_bind = re.search(rf"\b{re.escape(vname)}\.setBinding\s*\(\s*([^)]+)\s*\)", seg)
                m_type = re.search(
                    rf"\b{re.escape(vname)}\.setDescriptorType\s*\(\s*vk::DescriptorType::(e[A-Za-z0-9_]+)\s*\)", seg
                )
                m_cnt = re.search(rf"\b{re.escape(vname)}\.setDescriptorCount\s*\(\s*([^)]+)\s*\)", seg)
                m_stg = re.search(rf"\b{re.escape(vname)}\.setStageFlags\s*\(\s*([^;]+?)\s*\)\s*;", seg)
                if m_bind and m_type and m_cnt and m_stg:
                    b_idx = _parse_int_expr(m_bind.group(1), consts)
                    if b_idx is not None:
                        bmap[b_idx] = {
                            "type": VK_HPP_TO_C_DESCRIPTOR_TYPE.get(m_type.group(1), f"UNKNOWN_{m_type.group(1)}"),
                            "count": _parse_descriptor_count_expr(m_cnt.group(1), consts),
                            "stages": _parse_stage_flags_expr(m_stg.group(1), local_stages),
                        }
            target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+)\s*\)", fn_body)
            if bmap and target_m:
                layout_name = f"Renderer::{target_m.group(1)}"
                layouts[layout_name] = bmap

        pipe_m = re.search(r"bool\s+Renderer::createPipeline\b(.*?)\nbool\s+Renderer::", txt, re.S)
        if pipe_m:
            pbody = pipe_m.group(1)
            sl_m = re.search(
                r"std::vector<vk::DescriptorSetLayout>\s+\w+\s*=\s*\{([^}]+)\}\s*;",
                pbody,
            )
            if sl_m:
                set_names = [f"Renderer::{tok.strip()}" for tok in sl_m.group(1).split(",") if tok.strip()]
                abs_pos = pipe_m.start(1) + sl_m.start()
                ln = txt[:abs_pos].count("\n") + 1
                for sh in ("basic.vert", "basic.frag"):
                    if f'"src/shaders/{sh}"' in pbody or f'"shaders/{sh}.spv"' in pbody:
                        shader_layouts[sh] = (set_names, f"{renderer_rel}:{ln}")

    # 3 & 4. Loop-initialized compute passes (`gpu_culling.cpp` -> gi/frustum_cull.comp, `gpu_skinning.cpp` -> gi/skel_skin.comp)
    loop_pass_specs = [
        ("src/render/gi/gpu_culling.cpp", "GpuFrustumCuller", "createPipeline", "gi/frustum_cull.comp"),
        ("src/render/gi/gpu_skinning.cpp", "GpuSkinner", "createPipeline", "gi/skel_skin.comp"),
    ]
    for cpp_rel, cls_name, fn_name, shader_rel in loop_pass_specs:
        cpp_path = repo_root / cpp_rel
        if not cpp_path.is_file():
            continue
        txt = _strip_cpp_comments(cpp_path.read_text(encoding="utf-8"))
        fn_m = re.search(
            rf"bool\s+{re.escape(cls_name)}::{re.escape(fn_name)}\b(.*?)\n(?:bool|void)\s+{re.escape(cls_name)}::",
            txt,
            re.S,
        )
        if not fn_m:
            continue
        fn_body = fn_m.group(1)
        local_stages = _parse_local_stage_vars(fn_body)
        loop_m = re.search(
            r"for\s*\(\s*uint32_t\s+(\w+)\s*=\s*0[uU]?\s*;\s*\1\s*<\s*(\d+)[uU]?\s*;\s*\+\+\1\s*\)\s*\{(.*?)\}",
            fn_body,
            re.S,
        )
        target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+)\s*\)", fn_body)
        if loop_m and target_m:
            arr_cnt = int(loop_m.group(2))
            lbody = loop_m.group(3)
            m_type = re.search(r"\.setDescriptorType\s*\(\s*vk::DescriptorType::(e[A-Za-z0-9_]+)\s*\)", lbody)
            m_cnt = re.search(r"\.setDescriptorCount\s*\(\s*([^)]+)\s*\)", lbody)
            m_stg = re.search(r"\.setStageFlags\s*\(\s*([^;]+?)\s*\)\s*;", lbody)
            if m_type and m_cnt and m_stg:
                bmap = {}
                dtype = VK_HPP_TO_C_DESCRIPTOR_TYPE.get(m_type.group(1), f"UNKNOWN_{m_type.group(1)}")
                dcnt = _parse_descriptor_count_expr(m_cnt.group(1), consts)
                dstg = _parse_stage_flags_expr(m_stg.group(1), local_stages)
                for b_idx in range(arr_cnt):
                    bmap[b_idx] = {"type": dtype, "count": dcnt, "stages": set(dstg)}
                layout_name = f"{cls_name}::{target_m.group(1)}"
                layouts[layout_name] = bmap
                sl_m = re.search(r"setPSetLayouts\s*\(\s*&(m_\w+)\s*\)", fn_body)
                if sl_m and (f'"src/shaders/{shader_rel}"' in fn_body or f'"shaders/{shader_rel}.spv"' in fn_body):
                    abs_pos = fn_m.start(1) + sl_m.start()
                    ln = txt[:abs_pos].count("\n") + 1
                    shader_layouts[shader_rel] = ([f"{cls_name}::{sl_m.group(1)}"], f"{cpp_rel}:{ln}")

    # 5. TemporalUpscaler (`src/render/gi/temporal_upscaler.cpp` -> gi/temporal_upscale.comp, gi/temporal_rcas.comp)
    upscaler_rel = "src/render/gi/temporal_upscaler.cpp"
    upscaler_cpp = repo_root / upscaler_rel
    if upscaler_cpp.is_file():
        txt = _strip_cpp_comments(upscaler_cpp.read_text(encoding="utf-8"))
        desc_m = re.search(
            r"bool\s+TemporalUpscaler::createDescriptors\b(.*?)\n(?:bool|vk::ShaderModule)\s+TemporalUpscaler::",
            txt,
            re.S,
        )
        if desc_m:
            dbody = desc_m.group(1)
            local_stages = _parse_local_stage_vars(dbody)
            arr_re = re.compile(
                r"(?:const\s+)?std::array<vk::DescriptorSetLayoutBinding\s*,\s*\d+>\s+(\w+)\s*=\s*\{\{(.*?)\}\}\s*;",
                re.S,
            )
            arr_matches = list(arr_re.finditer(dbody))
            for idx, am in enumerate(arr_matches):
                tail_end = arr_matches[idx + 1].start() if idx + 1 < len(arr_matches) else len(dbody)
                tail = dbody[am.end() : tail_end]
                target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+)\s*\)", tail)
                if target_m:
                    layout_name = f"TemporalUpscaler::{target_m.group(1)}"
                    layouts[layout_name] = _parse_aggregate_binding_entries(am.group(2), local_stages, consts)

        pipe_m = re.search(
            r"bool\s+TemporalUpscaler::createPipelines\b(.*?)\n(?:bool|void)\s+TemporalUpscaler::",
            txt,
            re.S,
        )
        if pipe_m:
            pbody = pipe_m.group(1)
            for sh in ("gi/temporal_upscale.comp", "gi/temporal_rcas.comp"):
                sh_pos = pbody.find(f'"src/shaders/{sh}"')
                if sh_pos == -1:
                    continue
                seg_start = max(0, sh_pos - 600)
                seg = pbody[seg_start:sh_pos]
                sl_matches = list(re.finditer(r"setPSetLayouts\s*\(\s*&(m_\w+)\s*\)", seg))
                if sl_matches:
                    last_sl = sl_matches[-1]
                    abs_pos = pipe_m.start(1) + seg_start + last_sl.start()
                    ln = txt[:abs_pos].count("\n") + 1
                    shader_layouts[sh] = ([f"TemporalUpscaler::{last_sl.group(1)}"], f"{upscaler_rel}:{ln}")

    # 6. VolumetricPass (`src/render/gi/volumetric_pass.cpp` -> gi/volumetric_raymarch.comp)
    vol_rel = "src/render/gi/volumetric_pass.cpp"
    vol_cpp = repo_root / vol_rel
    if vol_cpp.is_file():
        txt = _strip_cpp_comments(vol_cpp.read_text(encoding="utf-8"))
        fn_m = re.search(
            r"bool\s+VolumetricPass::createPipelineAndDescriptors\b(.*?)\n(?:bool|void)\s+VolumetricPass::",
            txt,
            re.S,
        )
        if fn_m:
            fn_body = fn_m.group(1)
            local_stages = _parse_local_stage_vars(fn_body)
            bmap = {}
            assign_re = re.compile(
                r"\bbindings\s*\[\s*\d+\s*\]\s*=\s*(\{[^}]+\})\s*;",
                re.S,
            )
            for am in assign_re.finditer(fn_body):
                bmap.update(_parse_aggregate_binding_entries(am.group(1), local_stages, consts))
            target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+)\s*\)", fn_body)
            if bmap and target_m:
                layout_name = f"VolumetricPass::{target_m.group(1)}"
                layouts[layout_name] = bmap
                sl_m = re.search(r"setPSetLayouts\s*\(\s*&(m_\w+)\s*\)", fn_body)
                if sl_m and '"src/shaders/gi/volumetric_raymarch.comp"' in fn_body:
                    abs_pos = fn_m.start(1) + sl_m.start()
                    ln = txt[:abs_pos].count("\n") + 1
                    shader_layouts["gi/volumetric_raymarch.comp"] = (
                        [f"VolumetricPass::{sl_m.group(1)}"],
                        f"{vol_rel}:{ln}",
                    )

    return layouts, shader_layouts


def _parse_spirv_reflect_structs(section_text: str) -> Dict[str, Dict[str, Any]]:
    """Parse ALL structs (including `size == 0` SSBO wrapper blocks) and their exact members from spirv-reflect."""
    structs: Dict[str, Dict[str, Any]] = {}
    lines = section_text.splitlines()
    stack: List[Dict[str, Any]] = []

    size_comment_re = re.compile(
        r"(?:abs\s+offset\s*=\s*(\d+),\s*rel\s+offset\s*=\s*(\d+),\s*)?"
        r"size\s*=\s*(\d+),\s*padded\s+size\s*=\s*(\d+)"
        r"(?:,\s*array\s+stride\s*=\s*(\d+))?"
    )
    struct_open_re = re.compile(r"^\s*struct\s+(\w+)\s*\{")
    struct_close_re = re.compile(r"^\s*\}\s*([A-Za-z_]\w*)?\s*;")
    member_re = re.compile(
        r"^\s*(?:(?:column_major|row_major)\s+)?([A-Za-z_]\w*)\s+([A-Za-z_]\w*)((?:\[\d+\])*)\s*;\s*//\s*(.*)$"
    )

    for idx, line in enumerate(lines):
        ms = struct_open_re.match(line)
        if ms:
            sname = ms.group(1)
            size = 0
            padded = 0
            abs_off: Optional[int] = None
            rel_off: Optional[int] = None
            arr_stride: Optional[int] = None
            # Preceding comment line describes this struct's size & offset
            for back in range(idx - 1, max(-1, idx - 3), -1):
                prev = lines[back].strip()
                if not prev:
                    continue
                cm = size_comment_re.search(prev)
                if cm:
                    if cm.group(1) is not None:
                        abs_off = int(cm.group(1))
                    if cm.group(2) is not None:
                        rel_off = int(cm.group(2))
                    size = int(cm.group(3))
                    padded = int(cm.group(4))
                    if cm.group(5) is not None:
                        arr_stride = int(cm.group(5))
                break
            node: Dict[str, Any] = {
                "name": sname,
                "size": size,
                "padded_size": padded,
                "abs_offset": abs_off,
                "rel_offset": rel_off,
                "array_stride": arr_stride,
                "members": [],
                "nested_structs": [],
            }
            stack.append(node)
            continue

        mc = struct_close_re.match(line)
        if mc and stack:
            finished = stack.pop()
            instance_name = mc.group(1) or ""
            structs[finished["name"]] = finished
            if stack:
                stack[-1]["nested_structs"].append(
                    {
                        "struct_name": finished["name"],
                        "member_name": instance_name,
                        "abs_offset": finished["abs_offset"],
                        "rel_offset": finished["rel_offset"],
                        "size": finished["size"],
                        "padded_size": finished["padded_size"],
                        "array_stride": finished["array_stride"],
                    }
                )
            continue

        if stack:
            mm = member_re.match(line)
            if mm:
                gtype = mm.group(1)
                mname = mm.group(2)
                arr_dims = [int(d) for d in re.findall(r"\[(\d+)\]", mm.group(3) or "")]
                comment = mm.group(4)
                cm = size_comment_re.search(comment)
                if cm and cm.group(1) is not None and cm.group(2) is not None:
                    stack[-1]["members"].append(
                        {
                            "name": mname,
                            "glsl_type": gtype,
                            "array_dims": arr_dims,
                            "abs_offset": int(cm.group(1)),
                            "rel_offset": int(cm.group(2)),
                            "size": int(cm.group(3)),
                            "padded_size": int(cm.group(4)),
                            "array_stride": int(cm.group(5)) if cm.group(5) is not None else None,
                        }
                    )

    return structs


def parse_spirv_reflect_output(text: str) -> Dict[str, Any]:
    """Parse structured text emitted by `spirv-reflect <file.spv>`."""
    push_blocks: List[Dict[str, Any]] = []
    bindings: Dict[Tuple[int, int], Dict[str, Any]] = {}

    all_structs = _parse_spirv_reflect_structs(text)
    descriptor_structs: Dict[str, Dict[str, Any]] = {}
    push_structs: Dict[str, Dict[str, Any]] = {}

    desc_sec = re.search(r"Descriptor bindings:\s*\d+(.*)\Z", text, re.S)
    if desc_sec:
        descriptor_structs = _parse_spirv_reflect_structs(desc_sec.group(1))

    # Parse Push constant blocks section
    pc_sec = re.search(
        r"Push constant blocks:\s*(\d+)(.*?)(?:\n\s*(?:Input variables|Output variables|Descriptor bindings):|\Z)",
        text,
        re.S,
    )
    if pc_sec and int(pc_sec.group(1)) > 0:
        sec_body = pc_sec.group(2)
        push_structs = _parse_spirv_reflect_structs(sec_body)
        for bm in re.finditer(
            r"name\s*:\s*([^\n]+)\n\s*//\s*size\s*=\s*(\d+),\s*padded size\s*=\s*(\d+)",
            sec_body,
        ):
            raw_name = bm.group(1).strip()
            type_m = re.search(r"\((\w+)\)", raw_name)
            push_blocks.append(
                {
                    "raw_name": raw_name,
                    "struct_name": type_m.group(1) if type_m else raw_name,
                    "size": int(bm.group(2)),
                    "padded_size": int(bm.group(3)),
                }
            )

    # Parse Descriptor bindings section (including descriptor count)
    for bm in re.finditer(
        r"Binding\s+(\d+)\.(\d+)\s*\n(.*?)(?=\n\s*Binding\s+\d+\.\d+|\Z)",
        text,
        re.S,
    ):
        b_set = int(bm.group(1))
        b_num = int(bm.group(2))
        body = bm.group(3)
        type_m = re.search(r"type\s*:\s*(VK_DESCRIPTOR_TYPE_[A-Z0-9_]+)", body)
        cnt_m = re.search(r"count\s*:\s*(\d+)", body)
        name_m = re.search(r"name\s*:\s*([^\n]+)", body)
        bindings[(b_set, b_num)] = {
            "set": b_set,
            "binding": b_num,
            "descriptor_type": type_m.group(1) if type_m else "UNKNOWN",
            "count": int(cnt_m.group(1)) if cnt_m else 1,
            "name": name_m.group(1).strip() if name_m else "",
        }

    return {
        "push_blocks": push_blocks,
        "bindings": bindings,
        "structs": all_structs,
        "descriptor_structs": descriptor_structs,
        "push_structs": push_structs,
    }


def extract_spirv_cross_bindings(
    ref_json: Dict[str, Any],
) -> Tuple[Dict[Tuple[int, int], Dict[str, Any]], List[str]]:
    """Extract (set, binding) map and any duplicate-slot collisions from `spirv-cross --reflect` JSON."""
    out: Dict[Tuple[int, int], Dict[str, Any]] = {}
    collisions: List[str] = []
    categories = (
        "ubos",
        "ssbos",
        "textures",
        "separate_images",
        "separate_samplers",
        "images",
        "acceleration_structures",
        "subpass_inputs",
    )
    for cat in categories:
        for item in ref_json.get(cat, []):
            key = (int(item["set"]), int(item["binding"]))
            entry = {
                "category": cat,
                "name": item.get("name", ""),
                "block_size": item.get("block_size"),
            }
            if key in out:
                collisions.append(
                    f"Duplicate descriptor slot (set={key[0]}, binding={key[1]}): "
                    f"{out[key]['name']!r} ({out[key]['category']}) vs {entry['name']!r} ({cat})"
                )
            else:
                out[key] = entry
    return out, collisions


def run_spirv_contracts(
    repo_root: pathlib.Path,
    build_dir: pathlib.Path,
    spirv_cross: pathlib.Path,
    spirv_reflect: pathlib.Path,
) -> Dict[str, Any]:
    violations: List[Dict[str, Any]] = []
    shader_reports: List[Dict[str, Any]] = []

    def add_violation(shader: str, check: str, message: str) -> None:
        violations.append({"shader": shader, "check": check, "message": message})

    render_cmake = repo_root / "src/render/CMakeLists.txt"
    exts = parse_glsl_extensions_from_cmake(render_cmake)
    shader_src_root = repo_root / "src/shaders"
    spv_root = build_dir / "shaders"

    glsl_rel_set: Set[str] = set()
    for ext in exts:
        for p in shader_src_root.rglob(ext):
            glsl_rel_set.add(p.relative_to(shader_src_root).as_posix())

    spv_files = sorted(spv_root.rglob("*.spv")) if spv_root.is_dir() else []
    spv_rel_map: Dict[str, pathlib.Path] = {}
    for spv in spv_files:
        rel_spv = spv.relative_to(spv_root).as_posix()
        if rel_spv.endswith(".spv"):
            spv_rel_map[rel_spv[:-4]] = spv

    if not glsl_rel_set:
        add_violation("<global>", "shader_discovery", "No GLSL entrypoints found under src/shaders/")
    if not spv_rel_map:
        add_violation("<global>", "spv_discovery", f"No compiled .spv files found under {spv_root}")

    for missing in sorted(glsl_rel_set - set(spv_rel_map.keys())):
        add_violation(missing, "spv_completeness", f"Missing compiled SPIR-V binary: {spv_root / (missing + '.spv')}")
    for orphan in sorted(set(spv_rel_map.keys()) - glsl_rel_set):
        add_violation(orphan, "spv_completeness", f"Orphan SPIR-V binary with no GLSL source: {orphan}.spv")

    cpp_consts = parse_cpp_constexpr_ints(repo_root)
    cpp_struct_sizes = parse_cpp_static_assert_sizes(repo_root)
    cpp_offsetofs = parse_cpp_offsetof_asserts(repo_root)
    cpp_struct_layouts = parse_cpp_struct_layouts(repo_root, cpp_consts)
    cpp_push_sizes = parse_cpp_pipeline_push_sizes(repo_root, cpp_struct_sizes)
    cpp_all_layouts, cpp_shader_layouts = parse_cpp_all_descriptor_layouts(repo_root, cpp_consts)

    if not cpp_all_layouts or not cpp_shader_layouts:
        add_violation(
            "<global>",
            "cpp_descriptor_layout_parse",
            "Failed to parse C++ VkDescriptorSetLayout definitions from src/render/",
        )

    # Verify every C++ static_assert(sizeof) matches its parsed C++ struct layout
    for sname, (assert_sz, assert_loc) in sorted(cpp_struct_sizes.items()):
        layout = cpp_struct_layouts.get(sname)
        if layout is None:
            add_violation(
                "<global>",
                "cpp_struct_layout_parse",
                f"Failed to parse C++ struct definition for '{sname}' (static_assert(sizeof) == {assert_sz} at {assert_loc})",
            )
        elif layout["size"] != assert_sz:
            add_violation(
                "<global>",
                "cpp_struct_layout_size",
                f"Parsed C++ layout sizeof({sname}) = {layout['size']}B ({layout['loc']}) != static_assert({assert_sz}B at {assert_loc})",
            )

    # Track global Set 0 bindings across Lumen shaders for cross-shader ABI consistency
    set0_contracts: Dict[int, Tuple[str, str]] = {}
    total_members_verified = 0
    total_ssbo_wrappers_verified = 0
    binding_bearing_shaders = 0

    for shader_rel in sorted(glsl_rel_set & set(spv_rel_map.keys())):
        spv_path = spv_rel_map[shader_rel]
        raw_bytes = spv_path.read_bytes()
        if len(raw_bytes) < 20 or len(raw_bytes) % 4 != 0:
            add_violation(shader_rel, "spirv_header", f"Invalid SPIR-V byte length: {len(raw_bytes)}")
            continue
        magic = struct.unpack("<I", raw_bytes[:4])[0]
        if magic != SPIRV_MAGIC:
            add_violation(shader_rel, "spirv_header", f"Invalid SPIR-V magic: {hex(magic)}")
            continue

        # 1. File-first spirv-cross <file.spv> --reflect
        sc_proc = subprocess.run(
            [str(spirv_cross), str(spv_path), "--reflect"],
            capture_output=True,
            text=True,
            check=False,
        )
        if sc_proc.returncode != 0:
            add_violation(shader_rel, "spirv_cross", f"spirv-cross --reflect failed: {sc_proc.stderr.strip()}")
            continue
        try:
            sc_json = json.loads(sc_proc.stdout)
        except json.JSONDecodeError as exc:
            add_violation(shader_rel, "spirv_cross", f"Invalid JSON from spirv-cross --reflect: {exc}")
            continue

        # 2. spirv-reflect <file.spv>
        sr_proc = subprocess.run(
            [str(spirv_reflect), str(spv_path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if sr_proc.returncode != 0:
            add_violation(shader_rel, "spirv_reflect", f"spirv-reflect failed: {sr_proc.stderr.strip()}")
            continue
        sr_data = parse_spirv_reflect_output(sr_proc.stdout)

        # Entrypoint & stage check
        entry_points = sc_json.get("entryPoints", [])
        expected_stage = EXT_TO_STAGE.get(pathlib.Path(shader_rel).suffix)
        if not entry_points:
            add_violation(shader_rel, "entrypoint", "No entryPoints found in SPIR-V reflection")
            continue
        ep = entry_points[0]
        shader_stage = ep.get("mode")
        if ep.get("name") != "main":
            add_violation(shader_rel, "entrypoint", f"Expected entrypoint 'main', got {ep.get('name')!r}")
        if expected_stage and shader_stage != expected_stage:
            add_violation(
                shader_rel,
                "stage_match",
                f"Expected shader stage '{expected_stage}', reflected '{shader_stage}'",
            )
        wg = ep.get("workgroup_size")
        if expected_stage == "comp":
            if not (isinstance(wg, list) and len(wg) == 3 and all(isinstance(v, int) and v >= 1 for v in wg)):
                add_violation(shader_rel, "workgroup_size", f"Invalid compute workgroup_size: {wg!r}")

        # Binding parity & zero duplicate-slot collisions between spirv-cross and spirv-reflect
        sc_bindings, sc_collisions = extract_spirv_cross_bindings(sc_json)
        for col in sc_collisions:
            add_violation(shader_rel, "binding_collision", col)
        sr_bindings = sr_data["bindings"]
        if set(sc_bindings.keys()) != set(sr_bindings.keys()):
            add_violation(
                shader_rel,
                "binding_parity",
                f"spirv-cross bindings {sorted(sc_bindings.keys())} != spirv-reflect bindings {sorted(sr_bindings.keys())}",
            )

        # Push-constant size bounds & C++ pipeline parity
        sr_pcs = sr_data["push_blocks"]
        sc_pcs = sc_json.get("push_constants", [])
        if len(sr_pcs) != len(sc_pcs):
            add_violation(
                shader_rel,
                "push_constant_parity",
                f"spirv-cross push_constants count ({len(sc_pcs)}) != spirv-reflect ({len(sr_pcs)})",
            )
        reflected_pc_size = sr_pcs[0]["padded_size"] if sr_pcs else 0
        if reflected_pc_size > MAX_VULKAN_MIN_PUSH_CONSTANT_BYTES:
            add_violation(
                shader_rel,
                "push_constant_limit",
                f"Push constant size {reflected_pc_size}B exceeds Vulkan minimum 128B guarantee",
            )
        if shader_rel in cpp_push_sizes:
            cpp_pc_size, cpp_loc = cpp_push_sizes[shader_rel]
            if reflected_pc_size != cpp_pc_size:
                add_violation(
                    shader_rel,
                    "cpp_push_constant_size",
                    f"SPIR-V push constant size ({reflected_pc_size}B) != C++ pipeline size ({cpp_pc_size}B at {cpp_loc})",
                )
        elif reflected_pc_size > 0:
            add_violation(
                shader_rel,
                "missing_cpp_push_contract",
                f"SPIR-V shader declares {reflected_pc_size}B push constants, "
                "but no matching C++ PushConstantRange contract was parsed in src/render/",
            )

        # Struct size, member byte-offset, array stride & `size == 0` SSBO wrapper verification
        checked_structs: Dict[str, Dict[str, Any]] = {}
        checked_ssbo_wrappers: Dict[str, Dict[str, Any]] = {}
        desc_struct_names = set(sr_data["descriptor_structs"].keys())

        for glsl_struct, spv_sinfo in sr_data["structs"].items():
            spv_size = spv_sinfo["padded_size"] if spv_sinfo["padded_size"] > 0 else spv_sinfo["size"]
            nested = spv_sinfo["nested_structs"]
            direct_members = spv_sinfo["members"]

            # Case A: Outer `size == 0` SSBO wrapper block (NOT dropped!)
            if spv_size == 0 and glsl_struct in desc_struct_names:
                total_ssbo_wrappers_verified += 1
                if nested:
                    # Wrapper around an array of inner structs (e.g., MaterialBuffer -> GpuOpenPBRMaterial)
                    if direct_members:
                        add_violation(
                            shader_rel,
                            "ssbo_wrapper_layout",
                            f"SSBO wrapper '{glsl_struct}' mixes nested structs {[n['struct_name'] for n in nested]} "
                            f"with unexpected direct members {[m['name'] for m in direct_members]}",
                        )
                    for ninfo in nested:
                        if ninfo["rel_offset"] not in (None, 0):
                            add_violation(
                                shader_rel,
                                "ssbo_wrapper_offset",
                                f"SSBO wrapper '{glsl_struct}.{ninfo['member_name']}' ({ninfo['struct_name']}) "
                                f"starts at unexpected rel_offset={ninfo['rel_offset']}B (expected 0B)",
                            )
                    checked_ssbo_wrappers[glsl_struct] = {
                        "kind": "struct_array_wrapper",
                        "nested_structs": [n["struct_name"] for n in nested],
                    }
                elif glsl_struct in SSBO_PRIMITIVE_BUFFER_CONTRACTS:
                    contract_members = SSBO_PRIMITIVE_BUFFER_CONTRACTS[glsl_struct]
                    if len(direct_members) != len(contract_members):
                        add_violation(
                            shader_rel,
                            "ssbo_primitive_layout",
                            f"SSBO '{glsl_struct}' has {len(direct_members)} member(s), expected {len(contract_members)}",
                        )
                    else:
                        for dm, cm in zip(direct_members, contract_members):
                            total_members_verified += 1
                            if dm["name"] != cm["name"]:
                                add_violation(
                                    shader_rel,
                                    "ssbo_primitive_layout",
                                    f"SSBO '{glsl_struct}' member '{dm['name']}' != expected '{cm['name']}'",
                                )
                            if dm["rel_offset"] != cm["rel_offset"]:
                                add_violation(
                                    shader_rel,
                                    "ssbo_primitive_offset",
                                    f"SSBO '{glsl_struct}.{dm['name']}' rel_offset={dm['rel_offset']}B != expected {cm['rel_offset']}B",
                                )
                            if dm["glsl_type"] != cm["glsl_type"]:
                                add_violation(
                                    shader_rel,
                                    "ssbo_primitive_type",
                                    f"SSBO '{glsl_struct}.{dm['name']}' type '{dm['glsl_type']}' != expected '{cm['glsl_type']}'",
                                )
                            ginfo = GLSL_TYPE_INFO.get(dm["glsl_type"])
                            actual_elem_bytes = ginfo[0] if ginfo else -1
                            if cm["runtime_array"]:
                                if dm["size"] != 0 or actual_elem_bytes != cm["elem_bytes"]:
                                    add_violation(
                                        shader_rel,
                                        "ssbo_primitive_size",
                                        f"SSBO runtime array '{glsl_struct}.{dm['name']}' size={dm['size']}B elem={actual_elem_bytes}B "
                                        f"!= expected runtime array elem={cm['elem_bytes']}B",
                                    )
                            else:
                                if dm["size"] != cm["elem_bytes"]:
                                    add_violation(
                                        shader_rel,
                                        "ssbo_primitive_size",
                                        f"SSBO '{glsl_struct}.{dm['name']}' size={dm['size']}B != expected {cm['elem_bytes']}B",
                                    )
                    checked_ssbo_wrappers[glsl_struct] = {
                        "kind": "primitive_ssbo",
                        "members": [
                            {
                                "name": m["name"],
                                "glsl_type": m["glsl_type"],
                                "rel_offset": m["rel_offset"],
                                "size": m["size"],
                            }
                            for m in direct_members
                        ],
                    }
                elif glsl_struct not in GPU_INTERNAL_STRUCT_ALLOWLIST:
                    add_violation(
                        shader_rel,
                        "unmapped_ssbo_wrapper",
                        f"Reflected size==0 SSBO block '{glsl_struct}' (members={[m['name'] for m in direct_members]}) "
                        "has no nested C++ struct or SSBO_PRIMITIVE_BUFFER_CONTRACTS entry",
                    )
                continue

            # Case B: UBO wrapper block containing a single nested struct (e.g. Lumen `FrameUBO` -> `GpuFrameUniforms`)
            if nested and not direct_members:
                for ninfo in nested:
                    if ninfo["rel_offset"] not in (None, 0):
                        add_violation(
                            shader_rel,
                            "ubo_wrapper_offset",
                            f"UBO wrapper '{glsl_struct}.{ninfo['member_name']}' starts at rel_offset={ninfo['rel_offset']}B != 0B",
                        )
                    inner_sz = ninfo["padded_size"] if ninfo["padded_size"] > 0 else ninfo["size"]
                    if inner_sz != spv_size:
                        add_violation(
                            shader_rel,
                            "ubo_wrapper_size",
                            f"UBO wrapper '{glsl_struct}' size ({spv_size}B) != inner struct '{ninfo['struct_name']}' size ({inner_sz}B)",
                        )
                continue

            # Case C: Concrete struct (UBO element, SSBO element, or PushConstant block)
            cpp_name = (
                SHADER_STRUCT_TO_CPP_ALIAS.get((shader_rel, glsl_struct))
                or GLSL_STRUCT_TO_CPP_ALIAS.get(glsl_struct)
                or glsl_struct
            )
            if cpp_name in cpp_struct_sizes or cpp_name in cpp_struct_layouts:
                cpp_size = cpp_struct_sizes[cpp_name][0] if cpp_name in cpp_struct_sizes else cpp_struct_layouts[cpp_name]["size"]
                cpp_loc = cpp_struct_sizes[cpp_name][1] if cpp_name in cpp_struct_sizes else cpp_struct_layouts[cpp_name]["loc"]
                checked_structs[glsl_struct] = {
                    "spv_bytes": spv_size,
                    "cpp_struct": cpp_name,
                    "cpp_bytes": cpp_size,
                    "cpp_loc": cpp_loc,
                    "members_verified": len(direct_members),
                }
                if spv_size != cpp_size:
                    add_violation(
                        shader_rel,
                        "cpp_struct_size",
                        f"SPIR-V struct '{glsl_struct}' ({spv_size}B) != C++ sizeof({cpp_name}) ({cpp_size}B at {cpp_loc})",
                    )
                cpp_layout = cpp_struct_layouts.get(cpp_name)
                if cpp_layout is not None:
                    total_members_verified += len(direct_members)
                    layout_errs = verify_struct_member_layout(
                        shader_rel,
                        glsl_struct,
                        spv_sinfo,
                        cpp_name,
                        cpp_layout,
                        cpp_offsetofs.get(cpp_name, {}),
                    )
                    for chk_id, msg in layout_errs:
                        add_violation(shader_rel, chk_id, msg)
                else:
                    add_violation(
                        shader_rel,
                        "cpp_struct_layout_parse",
                        f"Missing parsed C++ struct body for '{cpp_name}' to verify member offsets of '{glsl_struct}'",
                    )
            elif glsl_struct in VULKAN_SPEC_STRUCTS:
                spec_layout = VULKAN_SPEC_STRUCTS[glsl_struct]
                spec_size = spec_layout["size"]
                checked_structs[glsl_struct] = {
                    "spv_bytes": spv_size,
                    "cpp_struct": spec_layout["cpp_struct"],
                    "cpp_bytes": spec_size,
                    "cpp_loc": spec_layout["loc"],
                    "members_verified": len(direct_members),
                }
                if spv_size != spec_size:
                    add_violation(
                        shader_rel,
                        "vulkan_struct_size",
                        f"SPIR-V struct '{glsl_struct}' ({spv_size}B) != Vulkan spec ({spec_size}B)",
                    )
                total_members_verified += len(direct_members)
                for chk_id, msg in verify_struct_member_layout(
                    shader_rel, glsl_struct, spv_sinfo, spec_layout["cpp_struct"], spec_layout, {}
                ):
                    add_violation(shader_rel, chk_id, msg)
            elif glsl_struct in desc_struct_names:
                if glsl_struct not in GPU_INTERNAL_STRUCT_ALLOWLIST:
                    add_violation(
                        shader_rel,
                        "unmapped_descriptor_struct",
                        f"Reflected UBO/SSBO struct '{glsl_struct}' ({spv_size}B) has no C++ static_assert(sizeof(...)) "
                        "mapping (add a static_assert + alias or document it in GPU_INTERNAL_STRUCT_ALLOWLIST)",
                    )
            else:
                # Internal push-constant block without a named C++ struct (e.g., GBufferPush, HiZPush, CachePush, AtrousPush):
                # verify member offsets are monotonic, non-overlapping, and fit within padded_size.
                prev_end = 0
                for dm in direct_members:
                    total_members_verified += 1
                    if dm["rel_offset"] < prev_end or dm["rel_offset"] + dm["size"] > spv_size:
                        add_violation(
                            shader_rel,
                            "push_member_bounds",
                            f"Push constant '{glsl_struct}.{dm['name']}' range [{dm['rel_offset']}, {dm['rel_offset'] + dm['size']}) "
                            f"overlaps prior member (end={prev_end}) or exceeds block size ({spv_size}B)",
                        )
                    prev_end = dm["rel_offset"] + dm["size"]

        # Cross-check reflected SPIR-V descriptor sets, types, stageFlags, and descriptorCount against C++ VkDescriptorSetLayout
        if sr_bindings:
            binding_bearing_shaders += 1
            if shader_rel not in cpp_shader_layouts:
                add_violation(
                    shader_rel,
                    "missing_cpp_descriptor_layout",
                    f"SPIR-V shader declares {len(sr_bindings)} descriptor binding(s), "
                    "but no matching C++ VkDescriptorSetLayout contract was parsed in src/render/",
                )
            else:
                layout_names, layout_loc = cpp_shader_layouts[shader_rel]
                for (b_set, b_num), binfo in sorted(sr_bindings.items()):
                    spv_dtype = binfo["descriptor_type"]
                    spv_count = binfo["count"]
                    if b_set >= len(layout_names):
                        add_violation(
                            shader_rel,
                            "cpp_descriptor_set_layout",
                            f"SPIR-V uses descriptor set {b_set} binding {b_num} ({spv_dtype}), "
                            f"but C++ pipeline layout at {layout_loc} only binds {len(layout_names)} set(s): {layout_names}",
                        )
                        continue
                    lname = layout_names[b_set]
                    cpp_bindings = cpp_all_layouts.get(lname)
                    if cpp_bindings is None:
                        add_violation(
                            shader_rel,
                            "cpp_descriptor_set_layout",
                            f"C++ descriptor set layout '{lname}' (set {b_set}, {layout_loc}) was not parsed",
                        )
                        continue
                    if b_num not in cpp_bindings:
                        add_violation(
                            shader_rel,
                            "cpp_descriptor_binding_missing",
                            f"SPIR-V set {b_set} binding {b_num} ({spv_dtype}) is missing from C++ layout '{lname}' ({layout_loc})",
                        )
                        continue
                    cb = cpp_bindings[b_num]
                    if cb["type"] != spv_dtype:
                        add_violation(
                            shader_rel,
                            "cpp_descriptor_type_mismatch",
                            f"SPIR-V set {b_set} binding {b_num} type {spv_dtype} != C++ layout '{lname}' type {cb['type']} ({layout_loc})",
                        )
                    # Stage flag verification
                    if shader_stage and shader_stage not in cb["stages"]:
                        add_violation(
                            shader_rel,
                            "cpp_descriptor_stage_mismatch",
                            f"SPIR-V stage '{shader_stage}' uses set {b_set} binding {b_num}, "
                            f"but C++ layout '{lname}' stageFlags only cover {sorted(cb['stages'])} ({layout_loc})",
                        )
                    # Descriptor count verification
                    cpp_cnt = cb["count"]
                    if spv_count == 0:
                        # Unsized runtime descriptor array in SPIR-V (e.g., bindlessTextures[])
                        valid_bindless = (cpp_cnt == "DYNAMIC_BINDLESS") or (isinstance(cpp_cnt, int) and cpp_cnt > 1)
                        if not valid_bindless:
                            add_violation(
                                shader_rel,
                                "cpp_descriptor_count_mismatch",
                                f"SPIR-V set {b_set} binding {b_num} is an unsized descriptor array (count=0), "
                                f"but C++ layout '{lname}' declares descriptorCount={cpp_cnt!r} ({layout_loc})",
                            )
                    else:
                        if cpp_cnt != spv_count:
                            add_violation(
                                shader_rel,
                                "cpp_descriptor_count_mismatch",
                                f"SPIR-V set {b_set} binding {b_num} count={spv_count} != "
                                f"C++ layout '{lname}' descriptorCount={cpp_cnt!r} ({layout_loc})",
                            )

        # Cross-shader Lumen GI global Set 0 descriptor type consistency
        if shader_rel in LUMEN_SET0_SHADERS:
            for (b_set, b_num), binfo in sorted(sr_bindings.items()):
                if b_set != 0:
                    continue
                dtype = binfo["descriptor_type"]
                if b_num not in set0_contracts:
                    set0_contracts[b_num] = (dtype, shader_rel)
                else:
                    prev_dtype, prev_shader = set0_contracts[b_num]
                    if dtype != prev_dtype:
                        add_violation(
                            shader_rel,
                            "set0_consistency",
                            f"Set 0 binding {b_num} descriptor type {dtype} conflicts with {prev_shader} ({prev_dtype})",
                        )

        shader_reports.append(
            {
                "shader": shader_rel,
                "stage": shader_stage,
                "workgroup_size": wg,
                "binding_count": len(sr_bindings),
                "push_constant_bytes": reflected_pc_size,
                "checked_structs": checked_structs,
                "checked_ssbo_wrappers": checked_ssbo_wrappers,
            }
        )

    return {
        "verdict": "PASS" if not violations else "FAIL",
        "build_dir": str(build_dir),
        "spirv_cross": str(spirv_cross),
        "spirv_reflect": str(spirv_reflect),
        "glsl_entrypoints": len(glsl_rel_set),
        "spv_verified": len(shader_reports),
        "binding_bearing_shaders": binding_bearing_shaders,
        "cpp_static_asserts_parsed": len(cpp_struct_sizes),
        "cpp_offsetof_structs_parsed": len(cpp_offsetofs),
        "cpp_struct_layouts_parsed": len(cpp_struct_layouts),
        "cpp_struct_members_verified": total_members_verified,
        "ssbo_wrappers_verified": total_ssbo_wrappers_verified,
        "cpp_push_contracts_parsed": len(cpp_push_sizes),
        "cpp_descriptor_layouts_parsed": len(cpp_all_layouts),
        "cpp_shader_layouts_checked": sum(1 for r in shader_reports if r["shader"] in cpp_shader_layouts),
        "lumen_set0_bindings": {str(k): {"type": v[0], "first_seen": v[1]} for k, v in sorted(set0_contracts.items())},
        "violation_count": len(violations),
        "violations": violations,
        "shaders": shader_reports,
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    caller_cwd = pathlib.Path.cwd()
    parser = argparse.ArgumentParser(
        description="Verify compiled SPIR-V shaders against C++ struct/member-offset/push-constant & descriptor-layout ABI contracts."
    )
    parser.add_argument("--build-dir", default=None, help="Build directory containing shaders/*.spv")
    parser.add_argument("--vulkan-bin-dir", default=None, help="Directory containing spirv-cross and spirv-reflect")
    parser.add_argument("--repo-root", default=None, help="Repository root directory")
    parser.add_argument("--json", action="store_true", help="Print structured JSON report to stdout")
    parser.add_argument("--json-out", default=None, help="Write structured JSON report to file")
    args = parser.parse_args(argv)

    repo_root = (
        pathlib.Path(args.repo_root).resolve()
        if args.repo_root
        else pathlib.Path(__file__).resolve().parents[2]
    )
    build_dir = resolve_build_dir(repo_root, caller_cwd, args.build_dir)
    if build_dir is None or not (build_dir / "shaders").is_dir():
        print(
            f"[spirv_contracts] ERROR: No shaders/ directory found in build dir ({args.build_dir or 'auto'}). "
            "Build the project first.",
            file=sys.stderr,
        )
        return 1

    explicit_bin = pathlib.Path(args.vulkan_bin_dir).resolve() if args.vulkan_bin_dir else None
    spirv_cross = find_vulkan_tool("spirv-cross", repo_root, explicit_bin)
    spirv_reflect = find_vulkan_tool("spirv-reflect", repo_root, explicit_bin)
    if not spirv_cross or not spirv_reflect:
        print(
            f"[spirv_contracts] ERROR: Missing Vulkan reflection tools "
            f"(spirv-cross={spirv_cross}, spirv-reflect={spirv_reflect}). "
            "Run `python3 scripts/bootstrap.py toolchain` or pass --vulkan-bin-dir.",
            file=sys.stderr,
        )
        return 1

    report = run_spirv_contracts(repo_root, build_dir, spirv_cross, spirv_reflect)

    if args.json_out:
        out_path = pathlib.Path(args.json_out)
        if not out_path.is_absolute():
            out_path = (caller_cwd / out_path).resolve()
        try:
            if out_path.exists() and out_path.is_dir():
                raise OSError(f"Output path is a directory: {out_path}")
            out_path.parent.mkdir(parents=True, exist_ok=True)
            out_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        except OSError as exc:
            print(f"[spirv_contracts] ERROR: Failed writing --json-out: {exc}", file=sys.stderr)
            return 1

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(
            f"[spirv_contracts] {report['verdict']}: "
            f"{report['spv_verified']}/{report['glsl_entrypoints']} shaders reflected, "
            f"{report['cpp_static_asserts_parsed']} C++ sizeof assertions, "
            f"{report['cpp_struct_members_verified']} member offsets/strides & "
            f"{report['ssbo_wrappers_verified']} size==0 SSBO blocks verified, "
            f"{report['cpp_push_contracts_parsed']} C++ push-constant ranges & "
            f"{report['cpp_descriptor_layouts_parsed']} C++ descriptor layouts "
            f"({report['cpp_shader_layouts_checked']}/{report['binding_bearing_shaders']} binding-bearing shaders) cross-checked, "
            f"{report['violation_count']} violation(s)."
        )
        for v in report["violations"]:
            print(f"  MISMATCH [{v['check']}] {v['shader']}: {v['message']}", file=sys.stderr)

    return 0 if report["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
