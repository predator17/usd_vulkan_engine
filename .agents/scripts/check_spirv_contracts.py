#!/usr/bin/env python3
"""Deterministic SPIR-V <-> C++ ABI contract oracle using spirv-cross + spirv-reflect.

Validates every compiled .spv under <build-dir>/shaders/ against:
  1. 1:1 completeness with GLSL entrypoints under src/shaders/ + valid SPIR-V magic/alignment
  2. File-first `spirv-cross <file.spv> --reflect` JSON (stage, entrypoint, workgroup_size, bindings)
  3. `spirv-reflect <file.spv>` (VK_DESCRIPTOR_TYPE_*, push-constant byte size <= 128B, UBO/SSBO struct sizes)
  4. Live-parsed C++ `static_assert(sizeof(...))` & `PushConstantRange` / `makeCompute` sizes in src/
  5. Cross-shader global Set 0 descriptor-type consistency across all Lumen GI shaders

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

# Explicit mapping from GLSL block/struct names (where different from C++ struct name)
# to live-parsed C++ static_assert(sizeof(<CppStruct>) == N) symbols.
GLSL_STRUCT_TO_CPP_ALIAS: Dict[str, str] = {
    "FrameUBO": "GpuFrameUniforms",
    "PushConstants": "DrawPushConstants",
    "FrustumCullPush": "FrustumCullPushConstants",
    "SkinningPush": "SkinningPushConstants",
    "UpscalePush": "UpscalePushConstants",
    "RcasPush": "RcasPushConstants",
    "VolumetricUniforms": "VolumetricUniformData",
}

# Shader-specific UBO block aliases (basic.{vert,frag} uses FrameUniforms=144B, Lumen shaders use GpuFrameUniforms=512B)
SHADER_STRUCT_TO_CPP_ALIAS: Dict[Tuple[str, str], str] = {
    ("basic.vert", "FrameUBO"): "FrameUniforms",
    ("basic.frag", "FrameUBO"): "FrameUniforms",
}

# Vulkan spec struct sizes that do not require a custom C++ static_assert in src/
VULKAN_SPEC_STRUCT_SIZES: Dict[str, int] = {
    "DrawIndexedIndirectCommand": 20,  # VkDrawIndexedIndirectCommand: 5 * uint32_t
}

# Auditable allowlist for GPU-internal UBO/SSBO structs never shared with CPU code.
# Currently empty: every UBO/SSBO struct reflected in Descriptor bindings maps 1:1 to a C++ static_assert or Vulkan spec.
GPU_INTERNAL_STRUCT_ALLOWLIST: Dict[str, str] = {}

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

# Shaders sharing LumenGIPipeline::m_sceneSetLayout at Descriptor Set 0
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
    candidates: List[pathlib.Path] = []
    if explicit_bin_dir is not None:
        candidates.append(explicit_bin_dir / tool_name)
    vulkan_root = repo_root / ".toolchain/vulkan"
    for sdk_bin in sorted(
        vulkan_root.glob("*/x86_64/bin"),
        key=lambda p: _vulkan_sdk_version_key(p, vulkan_root),
        reverse=True,
    ):
        candidates.append(sdk_bin / tool_name)
    for sdk_bin in sorted(
        vulkan_root.glob("*/bin"),
        key=lambda p: _vulkan_sdk_version_key(p, vulkan_root),
        reverse=True,
    ):
        candidates.append(sdk_bin / tool_name)
    env_sdk = (os.environ.get("VULKAN_SDK") or "").strip()
    if env_sdk:
        candidates.append(pathlib.Path(env_sdk) / "bin" / tool_name)
        candidates.append(pathlib.Path(env_sdk) / "Bin" / tool_name)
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

    # 1. LumenGIPipeline::makeCompute({layouts}, <pushBytes>, "src/shaders/<rel>", ...)
    lumen_cpp = repo_root / "src/render/gi/lumen_gi_pipeline.cpp"
    if lumen_cpp.is_file():
        txt = _strip_cpp_comments(lumen_cpp.read_text(encoding="utf-8"))
        make_re = re.compile(
            r'makeCompute\s*\(\s*\{[^}]*\}\s*,\s*([^,\n]+)\s*,\s*"src/shaders/([^"]+)"',
            re.S,
        )
        for m in make_re.finditer(txt):
            sz = eval_size_expr(m.group(1))
            if sz is not None:
                ln = txt[: m.start()].count("\n") + 1
                result[m.group(2)] = (sz, f"src/render/gi/lumen_gi_pipeline.cpp:{ln}")

        # Graphics pipelines in lumen_gi_pipeline.cpp (anchored on method definitions)
        gfx_patterns = [
            ("tonemap.frag", r"bool\s+LumenGIPipeline::createTonemapPipeline\b(.*?)\nbool\s+LumenGIPipeline::"),
            (
                "selection_highlight.frag",
                r"bool\s+LumenGIPipeline::createSelectionHighlightPipeline\b(.*?)\nbool\s+LumenGIPipeline::",
            ),
            ("gbuffer.vert", r"bool\s+LumenGIPipeline::createPipelines\b(.*?)\n\s*auto\s+makeCompute\b"),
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
                        result[shader_rel] = (sz, f"src/render/gi/lumen_gi_pipeline.cpp:{ln}")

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
        # Locate shader path reference inside pipeline creation code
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

        # Match either aggregate init `vk::PushConstantRange var{stage, 0, <expr>}`
        # or setter `var.setSize(<expr>)` after `vk::PushConstantRange var`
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
        # Pick the PushConstantRange closest to the shader load site
        best_pos, best_sz = min(candidates, key=lambda item: abs(item[0] - pos))
        ln = txt[:best_pos].count("\n") + 1
        return best_sz, f"{cpp_rel}:{ln}"

    standalone_sources = [
        ("basic.vert", "src/render/renderer.cpp", 200, 1200),
        ("gi/frustum_cull.comp", "src/render/gi/gpu_culling.cpp", 1000, 200),
        ("gi/skel_skin.comp", "src/render/gi/gpu_skinning.cpp", 1000, 200),
        ("gi/temporal_upscale.comp", "src/render/gi/temporal_upscaler.cpp", 700, 100),
        ("gi/temporal_rcas.comp", "src/render/gi/temporal_upscaler.cpp", 700, 100),
    ]
    for shader_rel, cpp_rel, win_b, win_a in standalone_sources:
        parsed = extract_push_size_near_shader(cpp_rel, shader_rel, win_b, win_a)
        if parsed is not None:
            result[shader_rel] = parsed

    return result


def parse_cpp_lumen_descriptor_layouts(
    repo_root: pathlib.Path,
) -> Tuple[Dict[str, Dict[int, str]], Dict[str, Tuple[List[str], str]]]:
    """Parse C++ descriptor set layouts & per-shader Set 0/1 layout lists from lumen_gi_pipeline.cpp.

    Returns:
      - layouts: layout_member_name -> {binding_index: VK_DESCRIPTOR_TYPE_*}
      - shader_layouts: shader_rel -> ([set0_layout_name, ...], "file:line")
    """
    layouts: Dict[str, Dict[int, str]] = {}
    shader_layouts: Dict[str, Tuple[List[str], str]] = {}
    lumen_cpp = repo_root / "src/render/gi/lumen_gi_pipeline.cpp"
    if not lumen_cpp.is_file():
        return layouts, shader_layouts

    txt = _strip_cpp_comments(lumen_cpp.read_text(encoding="utf-8"))

    # 1. Extract bindings inside LumenGIPipeline::createDescriptorLayoutsAndPool
    fn_m = re.search(
        r"bool\s+LumenGIPipeline::createDescriptorLayoutsAndPool\b(.*?)\nbool\s+LumenGIPipeline::",
        txt,
        re.S,
    )
    if fn_m:
        fn_body = fn_m.group(1)
        vec_re = re.compile(
            r"std::vector<vk::DescriptorSetLayoutBinding>\s+(\w+)\s*=\s*\{(.*?)\}\s*;",
            re.S,
        )
        entry_re = re.compile(
            r"\{\s*(\d+)[uU]?\s*,\s*vk::DescriptorType::(e[A-Za-z0-9_]+)\s*,",
        )
        vec_matches = list(vec_re.finditer(fn_body))
        for idx, vm in enumerate(vec_matches):
            var_name = vm.group(1)
            vec_body = vm.group(2)
            tail_end = vec_matches[idx + 1].start() if idx + 1 < len(vec_matches) else len(fn_body)
            tail = fn_body[vm.end() : tail_end]

            # Find layout target via `makeLayout(<var>, m_xxxSetLayout)` or `createDescriptorSetLayout(..., &m_xxxSetLayout)`
            target_m = re.search(rf"makeLayout\s*\(\s*{re.escape(var_name)}\s*,\s*(m_\w+SetLayout)\s*\)", tail)
            if not target_m:
                target_m = re.search(r"createDescriptorSetLayout\s*\([^,]+,\s*nullptr\s*,\s*&(m_\w+SetLayout)\s*\)", tail)
            if not target_m:
                continue

            layout_name = target_m.group(1)
            bmap: Dict[int, str] = {}
            for em in entry_re.finditer(vec_body):
                b_idx = int(em.group(1))
                vk_enum = em.group(2)
                bmap[b_idx] = VK_HPP_TO_C_DESCRIPTOR_TYPE.get(vk_enum, f"UNKNOWN_{vk_enum}")
            layouts[layout_name] = bmap

    # 2. Extract shader -> ordered descriptor set layouts from makeCompute & graphics pipelines
    make_re = re.compile(
        r'makeCompute\s*\(\s*\{([^}]*)\}\s*,\s*[^,\n]+\s*,\s*"src/shaders/([^"]+)"',
        re.S,
    )
    for m in make_re.finditer(txt):
        set_names = [tok.strip() for tok in m.group(1).split(",") if tok.strip()]
        ln = txt[: m.start()].count("\n") + 1
        shader_layouts[m.group(2)] = (set_names, f"src/render/gi/lumen_gi_pipeline.cpp:{ln}")

    gfx_layout_patterns = [
        (["gbuffer.vert", "gbuffer.frag"], r"bool\s+LumenGIPipeline::createPipelines\b(.*?)\n\s*auto\s+makeCompute\b"),
        (["tonemap.frag"], r"bool\s+LumenGIPipeline::createTonemapPipeline\b(.*?)\nbool\s+LumenGIPipeline::"),
        (["selection_highlight.frag"], r"bool\s+LumenGIPipeline::createSelectionHighlightPipeline\b(.*?)\nbool\s+LumenGIPipeline::"),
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
                shader_layouts[srel] = ([sl_m.group(1)], f"src/render/gi/lumen_gi_pipeline.cpp:{ln}")

    return layouts, shader_layouts


def parse_spirv_reflect_output(text: str) -> Dict[str, Any]:
    """Parse structured text emitted by `spirv-reflect <file.spv>`."""
    push_blocks: List[Dict[str, Any]] = []
    bindings: Dict[Tuple[int, int], Dict[str, Any]] = {}
    structs: Dict[str, int] = {}
    descriptor_structs: Dict[str, int] = {}

    def _collect_structs(section_text: str) -> Dict[str, int]:
        found: Dict[str, int] = {}
        sec_lines = section_text.splitlines()
        for idx, line in enumerate(sec_lines):
            ms = re.match(r"^\s*struct\s+(\w+)\s*\{", line)
            if ms and idx > 0:
                sz_m = re.search(r"size\s*=\s*(\d+),\s*padded size\s*=\s*(\d+)", sec_lines[idx - 1])
                if sz_m:
                    sname = ms.group(1)
                    padded = int(sz_m.group(2))
                    size = int(sz_m.group(1))
                    if padded > 0 or size > 0:
                        found[sname] = padded if padded > 0 else size
        return found

    structs = _collect_structs(text)

    desc_sec = re.search(r"Descriptor bindings:\s*\d+(.*)\Z", text, re.S)
    if desc_sec:
        descriptor_structs = _collect_structs(desc_sec.group(1))

    # Parse Push constant blocks section
    pc_sec = re.search(
        r"Push constant blocks:\s*(\d+)(.*?)(?:\n\s*(?:Input variables|Output variables|Descriptor bindings):|\Z)",
        text,
        re.S,
    )
    if pc_sec and int(pc_sec.group(1)) > 0:
        sec_body = pc_sec.group(2)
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

    # Parse Descriptor bindings section
    for bm in re.finditer(
        r"Binding\s+(\d+)\.(\d+)\s*\n(.*?)(?=\n\s*Binding\s+\d+\.\d+|\Z)",
        text,
        re.S,
    ):
        b_set = int(bm.group(1))
        b_num = int(bm.group(2))
        body = bm.group(3)
        type_m = re.search(r"type\s*:\s*(VK_DESCRIPTOR_TYPE_[A-Z0-9_]+)", body)
        name_m = re.search(r"name\s*:\s*([^\n]+)", body)
        bindings[(b_set, b_num)] = {
            "set": b_set,
            "binding": b_num,
            "descriptor_type": type_m.group(1) if type_m else "UNKNOWN",
            "name": name_m.group(1).strip() if name_m else "",
        }

    return {
        "push_blocks": push_blocks,
        "bindings": bindings,
        "structs": structs,
        "descriptor_structs": descriptor_structs,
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

    cpp_struct_sizes = parse_cpp_static_assert_sizes(repo_root)
    cpp_push_sizes = parse_cpp_pipeline_push_sizes(repo_root, cpp_struct_sizes)
    cpp_lumen_layouts, cpp_shader_layouts = parse_cpp_lumen_descriptor_layouts(repo_root)
    if not cpp_lumen_layouts or not cpp_shader_layouts:
        add_violation(
            "<global>",
            "cpp_descriptor_layout_parse",
            "Failed to parse C++ Lumen descriptor set layouts from src/render/gi/lumen_gi_pipeline.cpp",
        )

    # Track global Set 0 bindings across Lumen shaders for cross-shader ABI consistency
    set0_contracts: Dict[int, Tuple[str, str]] = {}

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
        if ep.get("name") != "main":
            add_violation(shader_rel, "entrypoint", f"Expected entrypoint 'main', got {ep.get('name')!r}")
        if expected_stage and ep.get("mode") != expected_stage:
            add_violation(
                shader_rel,
                "stage_match",
                f"Expected shader stage '{expected_stage}', reflected '{ep.get('mode')}'",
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

        # Struct size parity vs live-parsed C++ static_assert(sizeof(...))
        # Fail closed if any reflected UBO/SSBO descriptor struct lacks a C++ sizeof mapping (unless allowlisted).
        checked_structs: Dict[str, Dict[str, Any]] = {}
        desc_struct_names = set(sr_data["descriptor_structs"].keys())
        for glsl_struct, spv_size in sr_data["structs"].items():
            cpp_name = SHADER_STRUCT_TO_CPP_ALIAS.get((shader_rel, glsl_struct)) or GLSL_STRUCT_TO_CPP_ALIAS.get(glsl_struct) or glsl_struct
            if cpp_name in cpp_struct_sizes:
                cpp_size, cpp_loc = cpp_struct_sizes[cpp_name]
                checked_structs[glsl_struct] = {
                    "spv_bytes": spv_size,
                    "cpp_struct": cpp_name,
                    "cpp_bytes": cpp_size,
                    "cpp_loc": cpp_loc,
                }
                if spv_size != cpp_size:
                    add_violation(
                        shader_rel,
                        "cpp_struct_size",
                        f"SPIR-V struct '{glsl_struct}' ({spv_size}B) != C++ sizeof({cpp_name}) ({cpp_size}B at {cpp_loc})",
                    )
            elif glsl_struct in VULKAN_SPEC_STRUCT_SIZES:
                spec_size = VULKAN_SPEC_STRUCT_SIZES[glsl_struct]
                checked_structs[glsl_struct] = {
                    "spv_bytes": spv_size,
                    "cpp_struct": f"Vk{glsl_struct}",
                    "cpp_bytes": spec_size,
                    "cpp_loc": "Vulkan spec",
                }
                if spv_size != spec_size:
                    add_violation(
                        shader_rel,
                        "vulkan_struct_size",
                        f"SPIR-V struct '{glsl_struct}' ({spv_size}B) != Vulkan spec ({spec_size}B)",
                    )
            elif glsl_struct in desc_struct_names:
                if glsl_struct not in GPU_INTERNAL_STRUCT_ALLOWLIST:
                    add_violation(
                        shader_rel,
                        "unmapped_descriptor_struct",
                        f"Reflected UBO/SSBO struct '{glsl_struct}' ({spv_size}B) has no C++ static_assert(sizeof(...)) "
                        "mapping (add a static_assert + alias or document it in GPU_INTERNAL_STRUCT_ALLOWLIST)",
                    )

        # Cross-check reflected SPIR-V descriptor sets & types against C++ VkDescriptorSetLayout in lumen_gi_pipeline.cpp
        if shader_rel in cpp_shader_layouts:
            layout_names, layout_loc = cpp_shader_layouts[shader_rel]
            for (b_set, b_num), binfo in sorted(sr_bindings.items()):
                spv_dtype = binfo["descriptor_type"]
                if b_set >= len(layout_names):
                    add_violation(
                        shader_rel,
                        "cpp_descriptor_set_layout",
                        f"SPIR-V uses descriptor set {b_set} binding {b_num} ({spv_dtype}), "
                        f"but C++ pipeline layout at {layout_loc} only binds {len(layout_names)} set(s): {layout_names}",
                    )
                    continue
                lname = layout_names[b_set]
                cpp_bindings = cpp_lumen_layouts.get(lname)
                if cpp_bindings is None:
                    add_violation(
                        shader_rel,
                        "cpp_descriptor_set_layout",
                        f"C++ descriptor set layout '{lname}' (set {b_set}, {layout_loc}) was not parsed in createDescriptorLayoutsAndPool()",
                    )
                    continue
                if b_num not in cpp_bindings:
                    add_violation(
                        shader_rel,
                        "cpp_descriptor_binding_missing",
                        f"SPIR-V set {b_set} binding {b_num} ({spv_dtype}) is missing from C++ layout '{lname}' ({layout_loc})",
                    )
                elif cpp_bindings[b_num] != spv_dtype:
                    add_violation(
                        shader_rel,
                        "cpp_descriptor_type_mismatch",
                        f"SPIR-V set {b_set} binding {b_num} type {spv_dtype} != C++ layout '{lname}' type {cpp_bindings[b_num]} ({layout_loc})",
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
                "stage": ep.get("mode"),
                "workgroup_size": wg,
                "binding_count": len(sr_bindings),
                "push_constant_bytes": reflected_pc_size,
                "checked_structs": checked_structs,
            }
        )

    return {
        "verdict": "PASS" if not violations else "FAIL",
        "build_dir": str(build_dir),
        "spirv_cross": str(spirv_cross),
        "spirv_reflect": str(spirv_reflect),
        "glsl_entrypoints": len(glsl_rel_set),
        "spv_verified": len(shader_reports),
        "cpp_static_asserts_parsed": len(cpp_struct_sizes),
        "cpp_push_contracts_parsed": len(cpp_push_sizes),
        "cpp_lumen_layouts_parsed": len(cpp_lumen_layouts),
        "cpp_shader_layouts_checked": sum(1 for r in shader_reports if r["shader"] in cpp_shader_layouts),
        "lumen_set0_bindings": {str(k): {"type": v[0], "first_seen": v[1]} for k, v in sorted(set0_contracts.items())},
        "violation_count": len(violations),
        "violations": violations,
        "shaders": shader_reports,
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    caller_cwd = pathlib.Path.cwd()
    parser = argparse.ArgumentParser(
        description="Verify compiled SPIR-V shaders against C++ struct/push-constant & Set-0 ABI contracts."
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
            f"{report['cpp_push_contracts_parsed']} C++ push-constant ranges & "
            f"{report['cpp_lumen_layouts_parsed']} C++ descriptor layouts ({report['cpp_shader_layouts_checked']} shaders) cross-checked, "
            f"{report['violation_count']} violation(s)."
        )
        for v in report["violations"]:
            print(f"  MISMATCH [{v['check']}] {v['shader']}: {v['message']}", file=sys.stderr)

    return 0 if report["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
