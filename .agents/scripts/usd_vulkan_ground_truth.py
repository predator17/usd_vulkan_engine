#!/usr/bin/env python3
"""Deterministic repository architecture, module-boundary, and VFX CY2026 ground-truth oracle.

Python 3.9+ standard library ONLY. Exits 0 on 0 violations, 1 on any violation or error,
and 2 on CLI usage errors.
"""

from __future__ import annotations

import argparse
import json
import os
import pathlib
import posixpath
import re
import sys
from typing import Any, Dict, List, Optional, Sequence, Tuple

NAMESPACE_USD_VK_ALLOWLIST = frozenset(
    {
        "src/app/main.cpp",
        "src/render/vma_impl.cpp",
        "src/material/image_io_impl.cpp",
        "src/scene/volume.hpp",
        "src/ui/imgui_test_hooks.cpp",
    }
)

RAW_VK_ALLOC_ALLOWLIST = frozenset(
    {
        "src/render/vma_impl.cpp",
    }
)

EXPECTED_TIER1_USDA_COUNT = 10
EXPECTED_GLSL_ENTRYPOINT_COUNT = 21
EXPECTED_USER_PRESETS_COUNT = 9
AGENTS_MD_MAX_BYTES = 6144

EXPECTED_VFX_CY2026 = {
    "cxx_standard": "23",
    "vulkan_sdk": "1.4.370.0",
    "native_stack": {
        "oneTBB": "2023.2.0",
        "MaterialX": "1.39.6",
        "OpenUSD": "26.11.1",
    },
}

PXR_BEARING_USD_HEADERS = frozenset(
    {
        "src/usd/stage_internal.hpp",
        "src/usd/mesh_extractor.hpp",
        "src/usd/material_extractor.hpp",
        "src/usd/primvar_policy.hpp",
        "src/usd/volume_extractor.hpp",
    }
)

PXR_BEARING_USD_INCLUDES = frozenset(
    p[len("src/") :] for p in PXR_BEARING_USD_HEADERS
)

CPP_IMPL_SUFFIXES = frozenset({".cpp", ".cc", ".cxx", ".c"})

INCLUDE_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]')
JTHREAD_RE = re.compile(r"\bstd\s*::\s*jthread\b")
VK_ALLOC_RE = re.compile(r"\bvkAllocateMemory\b|\ballocateMemory(?:Unique)?\s*\(")
NS_USD_VK_OPEN_RE = re.compile(r"namespace\s+usd_vk(?:\s*::\s*[A-Za-z_]\w*)*\s*\{")
EXTERN_C_BLOCK_RE = re.compile(r'extern\s+"C"\s*\{')
EXTERN_C_DECL_RE = re.compile(r'^extern\s+"C"\b')
ALLOWED_OUTSIDE_FWD_DECL_RE = re.compile(
    r"^(?:struct|class|enum(?:\s+class)?|union)\s+[A-Za-z_]\w*\s*;$"
)
ALLOWED_OUTSIDE_NS_ALIAS_RE = re.compile(
    r"^namespace\s+[A-Za-z_]\w*\s*=\s*[A-Za-z_][\w:]*\s*;$"
)
SCENE_VOLUME_DEF_RE = re.compile(r"\b(?:struct|class)\s+SceneVolume\s*(?::[^{;]+)?\{")
TMP_LITERAL_RE = re.compile(r'(?:"|R"[^\s()\\]{0,16}\()/tmp(?:/|"|\)[^\s()\\]{0,16}")')
RAW_STRING_RE = re.compile(r'(?:u8|u|U|L)?R"([^\s()\\]{0,16})\((.*?)\)\1"', re.S)
TEMP_DIR_FALLBACK_RE = re.compile(r"\bec\s*\?\s*(?:std::filesystem::path\s*\()?\s*\"/tmp")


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
    # Numeric literals start with an ASCII digit (excludes char literal prefixes like u8'a')
    return text[j].isdigit()


def strip_cpp_lexical(text: str, *, strip_strings: bool = True) -> str:
    """Strip C++ comments (and optionally string/char/raw literals) preserving newlines."""
    out: List[str] = []
    n = len(text)
    i = 0
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""

        # Line comment // ...
        if ch == "/" and nxt == "/":
            i += 2
            out.append("  ")
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue

        # Block comment /* ... */
        if ch == "/" and nxt == "*":
            i += 2
            out.append("  ")
            while i < n:
                if text[i] == "*" and i + 1 < n and text[i + 1] == "/":
                    out.append("  ")
                    i += 2
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            continue

        # Raw string literal: R"delim(...)delim" (with optional u8/u/U/L prefix)
        if ch == "R" and nxt == '"':
            prev_is_ident = i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")
            # Allow u8R", uR", UR", LR"
            if prev_is_ident:
                if not (
                    (i >= 1 and text[i - 1] in ("L", "u", "U") and (i == 1 or not (text[i - 2].isalnum() or text[i - 2] == "_")))
                    or (i >= 2 and text[i - 2 : i] == "u8" and (i == 2 or not (text[i - 3].isalnum() or text[i - 3] == "_")))
                ):
                    out.append(ch)
                    i += 1
                    continue
            delim_end = text.find("(", i + 2)
            if delim_end != -1 and delim_end - (i + 2) <= 16:
                delim = text[i + 2 : delim_end]
                if not any(c in delim for c in " \t\r\n()\\"):
                    close_seq = f"){delim}\""
                    close_pos = text.find(close_seq, delim_end + 1)
                    end_idx = (close_pos + len(close_seq)) if close_pos != -1 else n
                    segment = text[i:end_idx]
                    if strip_strings:
                        out.append("".join("\n" if c == "\n" else " " for c in segment))
                    else:
                        out.append(segment)
                    i = end_idx
                    continue

        # Standard string or char literal (ignoring C++14 numeric digit separators like 10'000)
        if ch == "'" and _is_cpp14_digit_separator(text, i):
            out.append(ch)
            i += 1
            continue
        if ch in ('"', "'"):
            quote = ch
            start = i
            i += 1
            while i < n:
                c = text[i]
                if c == "\\" and i + 1 < n:
                    i += 2
                    continue
                if c == quote:
                    i += 1
                    break
                if c == "\n":
                    break
                i += 1
            segment = text[start:i]
            if strip_strings:
                out.append("".join("\n" if c == "\n" else " " for c in segment))
            else:
                out.append(segment)
            continue

        out.append(ch)
        i += 1
    return "".join(out)


def parse_glsl_extensions_from_cmake(cmake_path: pathlib.Path) -> List[str]:
    """Extract GLSL entrypoint glob extensions from src/render/CMakeLists.txt."""
    text = cmake_path.read_text(encoding="utf-8")
    m = re.search(r"file\s*\(\s*GLOB_RECURSE\s+GLSL_SHADERS\b([^)]+)\)", text, re.S)
    if not m:
        return []
    exts = sorted(set(re.findall(r"\*\.[a-z0-9]+", m.group(1))))
    return exts


CPP_SOURCE_SUFFIXES = frozenset({".hpp", ".cpp", ".h", ".c", ".cc", ".cxx", ".hh", ".hxx"})


def strip_cmake_comments(text: str) -> str:
    """Strip CMake `#` line comments (outside double-quoted strings) preserving line structure."""
    out_lines: List[str] = []
    for line in text.splitlines():
        in_quote = False
        escaped = False
        buf: List[str] = []
        for ch in line:
            if escaped:
                buf.append(ch)
                escaped = False
                continue
            if ch == "\\" and in_quote:
                buf.append(ch)
                escaped = True
                continue
            if ch == '"':
                in_quote = not in_quote
                buf.append(ch)
                continue
            if ch == "#" and not in_quote:
                break
            buf.append(ch)
        out_lines.append("".join(buf))
    return "\n".join(out_lines)


def _blank_preprocessor_lines(text: str) -> str:
    """Replace C/C++ preprocessor directive lines (including `\\` continuations) with blanks preserving line count."""
    out_lines: List[str] = []
    in_pp = False
    for line in text.splitlines():
        if in_pp:
            out_lines.append("")
            in_pp = line.rstrip().endswith("\\")
            continue
        if re.match(r"^\s*#", line):
            out_lines.append("")
            in_pp = line.rstrip().endswith("\\")
            continue
        out_lines.append(line)
    return "\n".join(out_lines)


def _audit_namespace_usd_vk(comment_stripped_text: str, full_stripped_text: str) -> List[Tuple[int, str]]:
    """Verify file opens `namespace usd_vk { ... }` and has no disallowed top-level defs outside it.

    Rejects `using namespace usd_vk;` and any top-level declaration/definition outside `namespace usd_vk`
    except opaque third-party forward declarations (`struct Foo;`), namespace aliases (`namespace mx = ...;`),
    and explicit `extern "C"` linkage blocks/declarations.
    """
    issues: List[Tuple[int, str]] = []
    code = _blank_preprocessor_lines(full_stripped_text)
    raw_code = _blank_preprocessor_lines(comment_stripped_text)
    # Build character-to-line lookup on demand via newline counts
    n = len(code)
    raw_n = len(raw_code)
    i = 0
    depth = 0
    ns_usd_vk_depths: List[int] = []
    extern_c_depths: List[int] = []
    ns_opened = False

    buf_chars: List[str] = []
    buf_raw_chars: List[str] = []
    buf_start_idx: Optional[int] = None

    def _line_of(idx: int) -> int:
        return code[:idx].count("\n") + 1

    def _flush_outside_stmt() -> None:
        nonlocal buf_chars, buf_raw_chars, buf_start_idx
        stmt = "".join(buf_chars).strip()
        raw_stmt = "".join(buf_raw_chars).strip()
        start_idx = buf_start_idx
        buf_chars = []
        buf_raw_chars = []
        buf_start_idx = None
        if not stmt or not stmt.strip(";"):
            return
        norm = " ".join(stmt.split())
        raw_norm = " ".join(raw_stmt.split())
        if ALLOWED_OUTSIDE_FWD_DECL_RE.fullmatch(norm):
            return
        if ALLOWED_OUTSIDE_NS_ALIAS_RE.fullmatch(norm):
            return
        if EXTERN_C_DECL_RE.match(raw_norm):
            return
        ln = _line_of(start_idx if start_idx is not None else 0)
        snippet = norm[:100] + ("..." if len(norm) > 100 else "")
        if re.search(r"\busing\s+namespace\s+usd_vk\b", norm):
            issues.append(
                (
                    ln,
                    f"'using namespace usd_vk;' at top level does not enclose declarations inside namespace usd_vk: {snippet!r}",
                )
            )
        else:
            issues.append(
                (
                    ln,
                    f"Top-level declaration/definition outside 'namespace usd_vk {{ ... }}': {snippet!r}",
                )
            )

    def _is_word_boundary_before(idx: int) -> bool:
        return idx == 0 or not (code[idx - 1].isalnum() or code[idx - 1] == "_")

    def _preceded_by_using(idx: int) -> bool:
        prefix = code[max(0, idx - 32) : idx].rstrip()
        return bool(re.search(r"\busing$", prefix))

    while i < n:
        in_allowed_scope = bool(ns_usd_vk_depths or extern_c_depths)

        if depth == 0 and not in_allowed_scope and _is_word_boundary_before(i):
            if code.startswith("namespace", i) and not _preceded_by_using(i):
                m_ns = NS_USD_VK_OPEN_RE.match(code, i)
                if m_ns:
                    _flush_outside_stmt()
                    ns_opened = True
                    depth += 1
                    ns_usd_vk_depths.append(depth)
                    i = m_ns.end()
                    continue
            if i < raw_n and raw_code.startswith("extern", i):
                m_ec = EXTERN_C_BLOCK_RE.match(raw_code, i)
                if m_ec:
                    _flush_outside_stmt()
                    depth += 1
                    extern_c_depths.append(depth)
                    i = m_ec.end()
                    continue

        ch = code[i]
        raw_ch = raw_code[i] if i < raw_n else ch

        if ch == "{":
            depth += 1
            if not in_allowed_scope:
                if buf_start_idx is None:
                    buf_start_idx = i
                buf_chars.append(ch)
                buf_raw_chars.append(raw_ch)
            i += 1
            continue

        if ch == "}":
            if ns_usd_vk_depths and depth == ns_usd_vk_depths[-1]:
                ns_usd_vk_depths.pop()
                depth -= 1
            elif extern_c_depths and depth == extern_c_depths[-1]:
                extern_c_depths.pop()
                depth -= 1
            else:
                depth = max(0, depth - 1)
                if not in_allowed_scope:
                    if buf_start_idx is None:
                        buf_start_idx = i
                    buf_chars.append(ch)
                    buf_raw_chars.append(raw_ch)
                    if depth == 0:
                        # Consume trailing semicolon if part of struct/class/enum definition
                        j = i + 1
                        while j < n and code[j].isspace():
                            j += 1
                        if j < n and code[j] == ";":
                            buf_chars.append(";")
                            buf_raw_chars.append(";")
                            i = j + 1
                            _flush_outside_stmt()
                            continue
                        _flush_outside_stmt()
            i += 1
            continue

        if not in_allowed_scope:
            if not ch.isspace() and buf_start_idx is None:
                buf_start_idx = i
            if buf_start_idx is not None:
                buf_chars.append(ch)
                buf_raw_chars.append(raw_ch)
                if ch == ";" and depth == 0:
                    _flush_outside_stmt()
        i += 1

    _flush_outside_stmt()

    if not ns_opened:
        issues.insert(
            0,
            (
                1,
                "Engine source/header file missing a 'namespace usd_vk { ... }' definition block",
            ),
        )
    return issues


def iter_cpp_files(root: pathlib.Path) -> List[pathlib.Path]:
    if not root.is_dir():
        return []
    files: List[pathlib.Path] = []
    for p in sorted(root.rglob("*")):
        if p.is_file() and p.suffix in CPP_SOURCE_SUFFIXES:
            files.append(p)
    return files


def run_ground_truth(repo_root: pathlib.Path) -> Dict[str, Any]:
    violations: List[Dict[str, Any]] = []
    checks: Dict[str, Dict[str, Any]] = {}

    def add_violation(check: str, path: str, line: Optional[int], message: str) -> None:
        violations.append(
            {
                "check": check,
                "path": path,
                "line": line,
                "message": message,
            }
        )

    src_dir = repo_root / "src"
    tests_dir = repo_root / "tests"
    src_files = iter_cpp_files(src_dir)
    test_files = iter_cpp_files(tests_dir)

    # Pre-strip source files once
    comment_stripped_src: Dict[str, List[str]] = {}
    full_stripped_src: Dict[str, str] = {}
    for p in src_files:
        rel = p.relative_to(repo_root).as_posix()
        raw = p.read_text(encoding="utf-8", errors="replace")
        comment_stripped_src[rel] = strip_cpp_lexical(raw, strip_strings=False).splitlines()
        full_stripped_src[rel] = strip_cpp_lexical(raw, strip_strings=True)

    # 1-4: Module include boundaries (pxr, MaterialX, render->ui, command isolation)
    def resolve_include_candidates(rel_file: str, delim: str, raw_inc: str) -> List[str]:
        inc_posix = raw_inc.replace("\\", "/").strip()
        cands: List[str] = []
        norm_direct = posixpath.normpath(inc_posix).lstrip("/")
        cands.append(norm_direct)
        if rel_file.startswith("src/") and (delim == '"' or inc_posix.startswith(".")):
            file_dir = posixpath.dirname(rel_file[len("src/") :])
            norm_rel = posixpath.normpath(posixpath.join(file_dir, inc_posix))
            if norm_rel not in cands:
                cands.append(norm_rel)
        return cands

    pxr_v = 0
    mtlx_v = 0
    render_ui_v = 0
    cmd_v = 0

    def _is_pxr_allowed_file(rel_path: str) -> bool:
        if rel_path == "src/scene/scene.cpp":
            return True
        if rel_path.startswith("src/usd/"):
            suffix = pathlib.Path(rel_path).suffix
            if suffix in CPP_IMPL_SUFFIXES:
                return True
            return rel_path in PXR_BEARING_USD_HEADERS
        return False

    for rel, lines in comment_stripped_src.items():
        for lineno, line in enumerate(lines, 1):
            m = INCLUDE_RE.match(line)
            if not m:
                continue
            delim = m.group(1)
            inc = m.group(2).strip()
            cands = resolve_include_candidates(rel, delim, inc)
            basenames = {posixpath.basename(c) for c in cands}

            if any(c.startswith("pxr/") or "/pxr/" in c for c in cands):
                if not _is_pxr_allowed_file(rel):
                    pxr_v += 1
                    if rel.startswith("src/usd/"):
                        add_violation(
                            "pxr_isolation",
                            rel,
                            lineno,
                            f"Forbidden <pxr/...> include '{inc}' in public USD header '{rel}' "
                            f"(only {sorted(PXR_BEARING_USD_HEADERS)} may include <pxr/...>)",
                        )
                    else:
                        add_violation(
                            "pxr_isolation",
                            rel,
                            lineno,
                            f"Forbidden <pxr/...> include '{inc}' outside src/usd/ and src/scene/scene.cpp",
                        )
            if any(
                c in PXR_BEARING_USD_INCLUDES or any(c.endswith("/" + h) for h in PXR_BEARING_USD_INCLUDES)
                for c in cands
            ):
                if not _is_pxr_allowed_file(rel):
                    pxr_v += 1
                    add_violation(
                        "pxr_isolation",
                        rel,
                        lineno,
                        f"Forbidden transitive <pxr/...>-bearing header '{inc}' in '{rel}' "
                        "(only src/usd/*.cpp, internal extractor headers, and src/scene/scene.cpp may include it)",
                    )
            if any(c.startswith("MaterialX") or "/MaterialX" in c for c in cands):
                if rel != "src/material/materialx_compiler.cpp":
                    mtlx_v += 1
                    add_violation(
                        "materialx_isolation",
                        rel,
                        lineno,
                        f"Forbidden <MaterialX*> include '{inc}' outside src/material/materialx_compiler.cpp",
                    )
            if rel.startswith("src/render/") and (
                any(c.startswith(("ui/", "imgui/")) or "/ui/" in c or "/imgui/" in c for c in cands)
                or any(b == "imgui.h" or b.startswith("imgui_") or b == "ImGuiFileDialog.h" for b in basenames)
            ):
                render_ui_v += 1
                add_violation(
                    "render_ui_decoupling",
                    rel,
                    lineno,
                    f"src/render/ must not include UI header '{inc}' (use OverlayRenderCallback)",
                )
            if rel.startswith("src/command/") and (
                any(
                    c.startswith(("ui/", "render/", "usd/", "app/", "pxr/", "MaterialX", "imgui/", "GLFW/", "glfw/"))
                    or "/ui/" in c
                    or "/render/" in c
                    or "/usd/" in c
                    or "/app/" in c
                    or "/pxr/" in c
                    or "/MaterialX" in c
                    or "/imgui/" in c
                    or "/GLFW/" in c
                    or "/glfw/" in c
                    for c in cands
                )
                or any(
                    b == "imgui.h"
                    or b.startswith("imgui_")
                    or b == "ImGuiFileDialog.h"
                    or b.startswith("ImGuiFileDialog")
                    or b in ("glfw3.h", "glfw3native.h")
                    for b in basenames
                )
            ):
                cmd_v += 1
                add_violation(
                    "command_layer_isolation",
                    rel,
                    lineno,
                    f"src/command/ must not depend on '{inc}'",
                )

    # Check src/render/CMakeLists.txt does not link/reference UI targets or ImGui
    render_cmake_path = repo_root / "src/render/CMakeLists.txt"
    if render_cmake_path.is_file():
        stripped_render_cmake = strip_cmake_comments(render_cmake_path.read_text(encoding="utf-8"))
        for lineno, code in enumerate(stripped_render_cmake.splitlines(), 1):
            for forbidden_tok in ("usd_vk_ui", "imgui", "ImGuiFileDialog"):
                if re.search(rf"\b{re.escape(forbidden_tok)}\b", code, re.IGNORECASE):
                    render_ui_v += 1
                    add_violation(
                        "render_ui_decoupling",
                        "src/render/CMakeLists.txt",
                        lineno,
                        f"src/render/CMakeLists.txt references forbidden UI target/library '{forbidden_tok}'",
                    )

    # Check src/command/CMakeLists.txt link dependencies too
    # Per docs/architecture.md (command -> core/scene/animation/material/camera), usd_vk_material is allowed
    # because MaterialX* is PRIVATE inside usd_vk_material; ui/render/usd/pxr/MaterialX*/imgui/glfw are forbidden.
    cmd_cmake = repo_root / "src/command/CMakeLists.txt"
    if cmd_cmake.is_file():
        stripped_cmd_cmake = strip_cmake_comments(cmd_cmake.read_text(encoding="utf-8"))
        for lineno, code in enumerate(stripped_cmd_cmake.splitlines(), 1):
            for forbidden_tok in (
                "usd_vk_ui",
                "usd_vk_render",
                "usd_vk_usd",
                "usd_vk_app",
                "pxr",
                "MaterialX",
                "MaterialXCore",
                "MaterialXFormat",
                "MaterialXGenShader",
                "MaterialXGenGlsl",
                "imgui",
                "ImGuiFileDialog",
                "glfw",
            ):
                if re.search(rf"\b{re.escape(forbidden_tok)}\b", code):
                    cmd_v += 1
                    add_violation(
                        "command_layer_isolation",
                        "src/command/CMakeLists.txt",
                        lineno,
                        f"src/command/CMakeLists.txt references forbidden target '{forbidden_tok}'",
                    )

    checks["pxr_isolation"] = {
        "status": "PASS" if pxr_v == 0 else "FAIL",
        "violations": pxr_v,
        "pxr_bearing_usd_headers": sorted(PXR_BEARING_USD_HEADERS),
    }
    checks["materialx_isolation"] = {"status": "PASS" if mtlx_v == 0 else "FAIL", "violations": mtlx_v}
    checks["render_ui_decoupling"] = {"status": "PASS" if render_ui_v == 0 else "FAIL", "violations": render_ui_v}
    checks["command_layer_isolation"] = {"status": "PASS" if cmd_v == 0 else "FAIL", "violations": cmd_v}

    # 4b: SceneVolume ownership invariant (AGENTS.md: src/usd/volume_data.hpp owns SceneVolume)
    sv_v = 0
    vol_data_rel = "src/usd/volume_data.hpp"
    vol_data_code = full_stripped_src.get(vol_data_rel)
    if vol_data_code is None:
        sv_v += 1
        add_violation(
            "scene_volume_ownership",
            vol_data_rel,
            None,
            "Missing src/usd/volume_data.hpp (canonical owner of struct SceneVolume)",
        )
    elif not SCENE_VOLUME_DEF_RE.search(vol_data_code):
        sv_v += 1
        add_violation(
            "scene_volume_ownership",
            vol_data_rel,
            1,
            "src/usd/volume_data.hpp must declare 'struct SceneVolume { ... }'",
        )
    for rel, stripped in full_stripped_src.items():
        if rel == vol_data_rel:
            continue
        m_dup = SCENE_VOLUME_DEF_RE.search(stripped)
        if m_dup:
            ln = stripped[: m_dup.start()].count("\n") + 1
            sv_v += 1
            add_violation(
                "scene_volume_ownership",
                rel,
                ln,
                f"Duplicate SceneVolume definition outside {vol_data_rel}",
            )
    checks["scene_volume_ownership"] = {
        "status": "PASS" if sv_v == 0 else "FAIL",
        "violations": sv_v,
        "owner": vol_data_rel,
    }

    # 5: No std::jthread in macOS core targets (src/{core,camera,animation}, tests/core)
    jthread_v = 0
    macos_core_roots = [
        repo_root / "src/core",
        repo_root / "src/camera",
        repo_root / "src/animation",
        repo_root / "tests/core",
    ]
    for root in macos_core_roots:
        for p in iter_cpp_files(root):
            rel = p.relative_to(repo_root).as_posix()
            stripped = full_stripped_src.get(rel)
            if stripped is None:
                stripped = strip_cpp_lexical(p.read_text(encoding="utf-8", errors="replace"), strip_strings=True)
            for lineno, line in enumerate(stripped.splitlines(), 1):
                if JTHREAD_RE.search(line):
                    jthread_v += 1
                    add_violation(
                        "macos_core_no_jthread",
                        rel,
                        lineno,
                        "std::jthread is forbidden in macOS core targets (AppleClang compatibility)",
                    )
    checks["macos_core_no_jthread"] = {"status": "PASS" if jthread_v == 0 else "FAIL", "violations": jthread_v}

    # 6: VMA-only GPU allocation (zero raw vkAllocateMemory or vulkan.hpp allocateMemory[Unique] outside vma_impl.cpp)
    vk_alloc_v = 0
    for rel, stripped in full_stripped_src.items():
        if rel in RAW_VK_ALLOC_ALLOWLIST:
            continue
        for lineno, line in enumerate(stripped.splitlines(), 1):
            m_alloc = VK_ALLOC_RE.search(line)
            if m_alloc:
                vk_alloc_v += 1
                add_violation(
                    "vma_only_no_raw_vk_alloc",
                    rel,
                    lineno,
                    f"Raw Vulkan memory allocation ({m_alloc.group(0).strip()}) found; allocate GPU memory via VMA",
                )
    checks["vma_only_no_raw_vk_alloc"] = {"status": "PASS" if vk_alloc_v == 0 else "FAIL", "violations": vk_alloc_v}

    # 7: 100% namespace usd_vk across src/ (excluding minimal verified allowlist)
    ns_v = 0
    for rel, stripped in full_stripped_src.items():
        if rel in NAMESPACE_USD_VK_ALLOWLIST:
            continue
        comment_only = "\n".join(comment_stripped_src[rel])
        for lineno, msg in _audit_namespace_usd_vk(comment_only, stripped):
            ns_v += 1
            add_violation("namespace_usd_vk", rel, lineno, msg)
    checks["namespace_usd_vk"] = {
        "status": "PASS" if ns_v == 0 else "FAIL",
        "violations": ns_v,
        "allowlist": sorted(NAMESPACE_USD_VK_ALLOWLIST),
    }

    # 8: No unconditional hardcoded "/tmp/..." paths in C++ src/ or tests/ (including raw string literals)
    tmp_v = 0
    for p in src_files + test_files:
        rel = p.relative_to(repo_root).as_posix()
        raw = p.read_text(encoding="utf-8", errors="replace")
        no_comments = strip_cpp_lexical(raw, strip_strings=False)
        no_comments_lines = no_comments.splitlines()
        flagged_lines: set[int] = set()
        for lineno, line in enumerate(no_comments_lines, 1):
            if TMP_LITERAL_RE.search(line):
                # Allow ONLY explicit temp_directory_path(ec) error-code fallback ternaries
                context_window = "\n".join(no_comments_lines[max(0, lineno - 4) : lineno])
                if TEMP_DIR_FALLBACK_RE.search(line) and "temp_directory_path" in context_window:
                    continue
                flagged_lines.add(lineno)
                tmp_v += 1
                add_violation(
                    "no_hardcoded_tmp_paths",
                    rel,
                    lineno,
                    f"Hardcoded /tmp path literal in C++ code: {line.strip()[:120]}",
                )
        # Also catch multi-line raw string literals containing /tmp paths
        for rm in RAW_STRING_RE.finditer(no_comments):
            body = rm.group(2)
            if re.search(r"(?:^|\s)/tmp(?:/|$|\s)", body):
                lineno = no_comments[: rm.start()].count("\n") + 1
                if lineno not in flagged_lines:
                    flagged_lines.add(lineno)
                    tmp_v += 1
                    add_violation(
                        "no_hardcoded_tmp_paths",
                        rel,
                        lineno,
                        f"Hardcoded /tmp path in C++ raw string literal: {rm.group(0).splitlines()[0][:120]}",
                    )
    checks["no_hardcoded_tmp_paths"] = {"status": "PASS" if tmp_v == 0 else "FAIL", "violations": tmp_v}

    # 9: Exactly 10 Tier-1 .usda files (non-empty + #usda 1.0 header)
    tier1_v = 0
    usda_files = sorted(
        list((repo_root / "data/scenes").glob("*.usda"))
        + list((repo_root / "data/scenes/lib").glob("*.usda"))
    )
    if len(usda_files) != EXPECTED_TIER1_USDA_COUNT:
        tier1_v += 1
        add_violation(
            "tier1_usda_count",
            "data/scenes",
            None,
            f"Expected {EXPECTED_TIER1_USDA_COUNT} Tier-1 .usda files, found {len(usda_files)}",
        )
    for uf in usda_files:
        rel = uf.relative_to(repo_root).as_posix()
        first_line = uf.read_text(encoding="utf-8", errors="replace").splitlines()[:1]
        if not first_line or not first_line[0].startswith("#usda 1.0"):
            tier1_v += 1
            add_violation("tier1_usda_count", rel, 1, "Missing '#usda 1.0' header")
    checks["tier1_usda_count"] = {
        "status": "PASS" if tier1_v == 0 else "FAIL",
        "count": len(usda_files),
        "expected": EXPECTED_TIER1_USDA_COUNT,
    }

    # 10: Exactly 21 GLSL entrypoints matching src/render/CMakeLists.txt
    glsl_v = 0
    render_cmake = repo_root / "src/render/CMakeLists.txt"
    exts = parse_glsl_extensions_from_cmake(render_cmake) if render_cmake.is_file() else []
    shader_root = repo_root / "src/shaders"
    glsl_files: List[pathlib.Path] = []
    if not exts:
        glsl_v += 1
        add_violation(
            "glsl_entrypoints_count",
            "src/render/CMakeLists.txt",
            None,
            "Failed to parse GLSL_SHADERS extensions from src/render/CMakeLists.txt",
        )
    else:
        for ext in exts:
            glsl_files.extend(shader_root.rglob(ext))
        glsl_files = sorted(set(glsl_files))
        if len(glsl_files) != EXPECTED_GLSL_ENTRYPOINT_COUNT:
            glsl_v += 1
            add_violation(
                "glsl_entrypoints_count",
                "src/shaders",
                None,
                f"Expected {EXPECTED_GLSL_ENTRYPOINT_COUNT} GLSL entrypoints, found {len(glsl_files)}",
            )
    checks["glsl_entrypoints_count"] = {
        "status": "PASS" if glsl_v == 0 else "FAIL",
        "count": len(glsl_files),
        "expected": EXPECTED_GLSL_ENTRYPOINT_COUNT,
        "extensions": exts,
    }

    # 11: CMakePresets.json — 9 user-facing presets across configure/build/test
    presets_v = 0
    presets_path = repo_root / "CMakePresets.json"
    preset_counts: Dict[str, int] = {}
    if not presets_path.is_file():
        presets_v += 1
        add_violation("cmake_presets_contract", "CMakePresets.json", None, "Missing CMakePresets.json")
    else:
        try:
            pdata = json.loads(presets_path.read_text(encoding="utf-8"))
            if not isinstance(pdata, dict):
                raise ValueError("CMakePresets.json root must be a JSON object")
        except (OSError, json.JSONDecodeError, ValueError) as exc:
            presets_v += 1
            lineno = getattr(exc, "lineno", None)
            add_violation("cmake_presets_contract", "CMakePresets.json", lineno, f"Invalid JSON: {exc}")
            pdata = {}
        cfg_visible = {p["name"] for p in pdata.get("configurePresets", []) if not p.get("hidden", False)}
        bld_visible = [p for p in pdata.get("buildPresets", []) if not p.get("hidden", False)]
        tst_visible = [p for p in pdata.get("testPresets", []) if not p.get("hidden", False)]
        preset_counts = {
            "configure": len(cfg_visible),
            "build": len(bld_visible),
            "test": len(tst_visible),
        }
        for kind, cnt in preset_counts.items():
            if cnt != EXPECTED_USER_PRESETS_COUNT:
                presets_v += 1
                add_violation(
                    "cmake_presets_contract",
                    "CMakePresets.json",
                    None,
                    f"Expected {EXPECTED_USER_PRESETS_COUNT} non-hidden {kind}Presets, found {cnt}",
                )
        for p in bld_visible + tst_visible:
            if p.get("configurePreset") not in cfg_visible:
                presets_v += 1
                add_violation(
                    "cmake_presets_contract",
                    "CMakePresets.json",
                    None,
                    f"Preset '{p.get('name')}' references unknown/hidden configurePreset '{p.get('configurePreset')}'",
                )
    checks["cmake_presets_contract"] = {
        "status": "PASS" if presets_v == 0 else "FAIL",
        "counts": preset_counts,
        "expected": EXPECTED_USER_PRESETS_COUNT,
    }

    # 12: AGENTS.md strictly < 6,144 bytes
    agents_v = 0
    agents_md = repo_root / "AGENTS.md"
    agents_bytes = agents_md.stat().st_size if agents_md.is_file() else -1
    if agents_bytes < 0:
        agents_v += 1
        add_violation("agents_md_budget", "AGENTS.md", None, "Missing AGENTS.md")
    elif agents_bytes >= AGENTS_MD_MAX_BYTES:
        agents_v += 1
        add_violation(
            "agents_md_budget",
            "AGENTS.md",
            None,
            f"AGENTS.md size {agents_bytes} B >= {AGENTS_MD_MAX_BYTES} B cap",
        )
    checks["agents_md_budget"] = {
        "status": "PASS" if agents_v == 0 else "FAIL",
        "bytes": agents_bytes,
        "limit": AGENTS_MD_MAX_BYTES,
    }

    # 13: VFX Reference Platform CY2026 & C++23 / Vulkan SDK version pins
    vfx_v = 0
    cmakelists = repo_root / "CMakeLists.txt"
    manifest_path = repo_root / "deps.manifest.json"
    observed_versions: Dict[str, Any] = {}
    if cmakelists.is_file():
        cm_txt = strip_cmake_comments(cmakelists.read_text(encoding="utf-8"))
        m_cxx = re.search(r"set\s*\(\s*CMAKE_CXX_STANDARD\s+(\d+)\s*\)", cm_txt)
        observed_versions["cxx_standard"] = m_cxx.group(1) if m_cxx else None
        if observed_versions["cxx_standard"] != EXPECTED_VFX_CY2026["cxx_standard"]:
            vfx_v += 1
            add_violation(
                "vfx_cy2026_versions",
                "CMakeLists.txt",
                None,
                f"Expected CMAKE_CXX_STANDARD {EXPECTED_VFX_CY2026['cxx_standard']}, got {observed_versions['cxx_standard']!r}",
            )
    else:
        vfx_v += 1
        add_violation("vfx_cy2026_versions", "CMakeLists.txt", None, "Missing CMakeLists.txt")

    if manifest_path.is_file():
        mdata: Optional[Dict[str, Any]] = None
        try:
            parsed_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
            if not isinstance(parsed_manifest, dict):
                raise ValueError("deps.manifest.json root must be a JSON object")
            mdata = parsed_manifest
        except (OSError, json.JSONDecodeError, ValueError) as exc:
            vfx_v += 1
            lineno = getattr(exc, "lineno", None)
            add_violation("vfx_cy2026_versions", "deps.manifest.json", lineno, f"Invalid JSON: {exc}")
        if mdata is not None:
            proj = mdata.get("project") if isinstance(mdata.get("project"), dict) else {}
            manifest_cxx = str(proj.get("cxx_standard")) if proj.get("cxx_standard") is not None else None
            observed_versions["manifest_cxx_standard"] = manifest_cxx
            if manifest_cxx != EXPECTED_VFX_CY2026["cxx_standard"]:
                vfx_v += 1
                add_violation(
                    "vfx_cy2026_versions",
                    "deps.manifest.json",
                    None,
                    f"Expected project.cxx_standard {EXPECTED_VFX_CY2026['cxx_standard']}, got {manifest_cxx!r}",
                )
            tools = {t["name"]: t.get("version") for t in mdata.get("toolchain", {}).get("tools", []) if isinstance(t, dict) and "name" in t}
            observed_versions["vulkan_sdk"] = tools.get("vulkan_sdk")
            if observed_versions["vulkan_sdk"] != EXPECTED_VFX_CY2026["vulkan_sdk"]:
                vfx_v += 1
                add_violation(
                    "vfx_cy2026_versions",
                    "deps.manifest.json",
                    None,
                    f"Expected vulkan_sdk {EXPECTED_VFX_CY2026['vulkan_sdk']}, got {observed_versions['vulkan_sdk']!r}",
                )
            native = {p["name"]: p.get("version") for p in mdata.get("native_stack", []) if isinstance(p, dict) and "name" in p}
            observed_versions["native_stack"] = native
            for pkg_name, exp_ver in EXPECTED_VFX_CY2026["native_stack"].items():
                if native.get(pkg_name) != exp_ver:
                    vfx_v += 1
                    add_violation(
                        "vfx_cy2026_versions",
                        "deps.manifest.json",
                        None,
                        f"Expected native_stack '{pkg_name}' == {exp_ver}, got {native.get(pkg_name)!r}",
                    )
    else:
        vfx_v += 1
        add_violation("vfx_cy2026_versions", "deps.manifest.json", None, "Missing deps.manifest.json")

    checks["vfx_cy2026_versions"] = {
        "status": "PASS" if vfx_v == 0 else "FAIL",
        "observed": observed_versions,
    }

    return {
        "verdict": "PASS" if not violations else "FAIL",
        "repo_root": str(repo_root),
        "checks_total": len(checks),
        "checks_passed": sum(1 for c in checks.values() if c["status"] == "PASS"),
        "violation_count": len(violations),
        "checks": checks,
        "violations": violations,
    }


def write_json_safely(path: pathlib.Path, payload: Dict[str, Any]) -> None:
    if path.exists() and path.is_dir():
        raise OSError(f"Output path is a directory: {path}")
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify usd_vulkan_engine architecture, module-boundary, and VFX CY2026 invariants."
    )
    parser.add_argument(
        "--repo-root",
        default=None,
        help="Repository root directory (default: inferred from script location).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print structured JSON report to stdout.",
    )
    parser.add_argument(
        "--json-out",
        default=None,
        help="Write structured JSON report to a file.",
    )
    args = parser.parse_args(argv)

    repo_root = (
        pathlib.Path(args.repo_root).resolve()
        if args.repo_root
        else pathlib.Path(__file__).resolve().parents[2]
    )
    if not (repo_root / "CMakeLists.txt").is_file():
        print(f"[ground_truth] ERROR: Invalid repo root (missing CMakeLists.txt): {repo_root}", file=sys.stderr)
        return 1

    report = run_ground_truth(repo_root)

    if args.json_out:
        try:
            write_json_safely(pathlib.Path(args.json_out), report)
        except OSError as exc:
            print(f"[ground_truth] ERROR: Failed writing --json-out: {exc}", file=sys.stderr)
            return 1

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(
            f"[ground_truth] {report['verdict']}: "
            f"{report['checks_passed']}/{report['checks_total']} checks passed, "
            f"{report['violation_count']} violation(s)."
        )
        for name, info in report["checks"].items():
            detail = ""
            if "count" in info:
                detail = f" ({info['count']}/{info['expected']})"
            elif "bytes" in info:
                detail = f" ({info['bytes']} B < {info['limit']} B)"
            print(f"  [{info['status']:4s}] {name}{detail}")
        for v in report["violations"]:
            loc = f"{v['path']}:{v['line']}" if v["line"] is not None else v["path"]
            print(f"  VIOLATION [{v['check']}] {loc}: {v['message']}", file=sys.stderr)

    return 0 if report["verdict"] == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
