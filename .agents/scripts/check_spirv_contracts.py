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


def find_vulkan_tool(tool_name: str, repo_root: pathlib.Path, explicit_bin_dir: Optional[pathlib.Path]) -> Optional[pathlib.Path]:
    candidates: List[pathlib.Path] = []
    if explicit_bin_dir is not None:
        candidates.append(explicit_bin_dir / tool_name)
    for sdk_bin in sorted((repo_root / ".toolchain/vulkan").glob("*/x86_64/bin"), reverse=True):
        candidates.append(sdk_bin / tool_name)
    for sdk_bin in sorted((repo_root / ".toolchain/vulkan").glob("*/bin"), reverse=True):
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


def _strip_cpp_comments(text: str) -> str:
    """Strip C++ // and /* */ comments while preserving newlines."""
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

    # 2. Standalone passes with static_assert push structs
    standalone_map = [
        ("basic.vert", "DrawPushConstants"),
        ("gi/frustum_cull.comp", "FrustumCullPushConstants"),
        ("gi/skel_skin.comp", "SkinningPushConstants"),
        ("gi/temporal_upscale.comp", "UpscalePushConstants"),
        ("gi/temporal_rcas.comp", "RcasPushConstants"),
    ]
    for shader_rel, struct_name in standalone_map:
        if struct_name in cpp_struct_sizes:
            result[shader_rel] = cpp_struct_sizes[struct_name]

    return result


def parse_spirv_reflect_output(text: str) -> Dict[str, Any]:
    """Parse structured text emitted by `spirv-reflect <file.spv>`."""
    push_blocks: List[Dict[str, Any]] = []
    bindings: Dict[Tuple[int, int], Dict[str, Any]] = {}
    structs: Dict[str, int] = {}

    lines = text.splitlines()

    # Extract every reflected struct size (`// ... size = N, padded size = M` followed by `struct Name {`)
    for idx, line in enumerate(lines):
        ms = re.match(r"^\s*struct\s+(\w+)\s*\{", line)
        if ms and idx > 0:
            sz_m = re.search(r"size\s*=\s*(\d+),\s*padded size\s*=\s*(\d+)", lines[idx - 1])
            if sz_m:
                sname = ms.group(1)
                padded = int(sz_m.group(2))
                size = int(sz_m.group(1))
                # Record non-zero struct sizes (runtime-array SSBO wrappers report 0; inner element struct has exact stride)
                if padded > 0 or size > 0:
                    structs[sname] = padded if padded > 0 else size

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
        checked_structs: Dict[str, Dict[str, Any]] = {}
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
            f"{report['cpp_static_asserts_parsed']} C++ sizeof assertions & "
            f"{report['cpp_push_contracts_parsed']} C++ push-constant ranges cross-checked, "
            f"{report['violation_count']} violation(s)."
        )
        for v in report["violations"]:
            print(f"  MISMATCH [{v['check']}] {v['shader']}: {v['message']}", file=sys.stderr)

    return 0 if report["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
