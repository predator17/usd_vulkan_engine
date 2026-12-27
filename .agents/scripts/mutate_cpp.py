#!/usr/bin/env python3
"""Scratch-worktree C++ mutation testing harness for usd_vulkan_engine.

Always operates inside an isolated detached `git worktree` under a private 0700 temp
directory with guaranteed cleanup (`git worktree remove --force` + `git worktree prune`)
so the live working tree is NEVER modified.

Python 3.9+ standard library ONLY. Exits 0 on PASS, 1 on baseline/score/tool failure,
2 on invalid CLI arguments.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from typing import Any, Dict, List, Optional, Sequence, Tuple

CORE_ONLY_SUITES = frozenset({"usd_vk_core_tests"})
KNOWN_TEST_TARGETS = frozenset(
    {
        "usd_vk_core_tests",
        "usd_vk_usd_tests",
        "usd_vk_command_tests",
        "usd_vk_material_tests",
        "usd_vk_render_tests",
        "usd_vk_lumen_gi_tests",
        "usd_vk_gui_tests",
    }
)

SKIP_LINE_RE = re.compile(
    r"^\s*#|\bstatic_assert\b|\bassert\s*\(|\bUSD_(?:TRUE|FALSE)\s*\(|\bconstexpr\b|\bSPDLOG_|NOLINT"
)


@dataclass(frozen=True)
class MutantCandidate:
    file_rel: str
    line: int
    start: int
    end: int
    operator: str
    original: str
    mutated: str
    line_preview: str


def _positive_int(val: str) -> int:
    try:
        parsed = int(val)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"must be a positive integer, got {val!r}") from exc
    if parsed <= 0:
        raise argparse.ArgumentTypeError(f"must be >= 1, got {parsed}")
    return parsed


def _positive_finite_float(val: str) -> float:
    try:
        parsed = float(val)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"must be a finite number > 0, got {val!r}") from exc
    if not math.isfinite(parsed) or parsed <= 0.0:
        raise argparse.ArgumentTypeError(f"must be a finite number > 0, got {val!r}")
    return parsed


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


def mask_cpp_non_code(text: str) -> str:
    """Return same-length string with comments, strings, chars, and raw strings replaced by spaces."""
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
                        out.append("".join("\n" if c == "\n" else " " for c in text[i:end_idx]))
                        i = end_idx
                        continue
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
            out.append("".join("\n" if c == "\n" else " " for c in text[start:i]))
            continue
        out.append(ch)
        i += 1
    return "".join(out)


TEMPLATE_LINE_RE = re.compile(r"\btemplate\s*<")
_STRING_CALL_RE = re.compile(r"(?:\bstd::(?:to_string|string|string_view)|\.(?:str|string|c_str|what))\s*$")
_STRING_START_RE = re.compile(
    r'^(?:(?:u8|u|U|L)?R?"|\bstd::(?:to_string|string|string_view)\s*\(|\b[A-Za-z_]\w*\.(?:str|string|c_str|what)\s*\()'
)


def _find_matching_open_paren(text: str, close_idx: int) -> int:
    depth = 0
    for i in range(close_idx, -1, -1):
        if text[i] == ")":
            depth += 1
        elif text[i] == "(":
            depth -= 1
            if depth == 0:
                return i
    return -1


def _find_matching_close_paren(text: str, open_idx: int) -> int:
    depth = 0
    for i in range(open_idx, len(text)):
        if text[i] == "(":
            depth += 1
        elif text[i] == ")":
            depth -= 1
            if depth == 0:
                return i
    return -1


def _is_likely_string_concat_add(rline: str, mline: str, match_start: int, match_end: int) -> bool:
    """Return True iff ` + ` at [match_start:match_end] is an obvious string concatenation site."""
    l_raw = rline[:match_start].rstrip()
    r_raw = rline[match_end:].lstrip()
    l_mask = mline[:match_start].rstrip()

    if l_raw.endswith('"') or _STRING_START_RE.search(r_raw):
        return True

    if l_mask.endswith(")"):
        open_i = _find_matching_open_paren(l_mask, len(l_mask) - 1)
        if open_i != -1:
            if _STRING_CALL_RE.search(l_mask[:open_i]):
                return True
            inner_mask = l_mask[open_i:]
            inner_raw = rline[open_i : len(l_mask)]
            if "?" in inner_mask and ":" in inner_mask and '"' in inner_raw:
                return True

    r_offset = match_end
    while r_offset < len(mline) and mline[r_offset].isspace():
        r_offset += 1
    if r_offset < len(mline) and mline[r_offset] == "(":
        close_i = _find_matching_close_paren(mline, r_offset)
        if close_i != -1:
            inner_mask = mline[r_offset : close_i + 1]
            inner_raw = rline[r_offset : close_i + 1]
            if "?" in inner_mask and ":" in inner_mask and '"' in inner_raw:
                return True

    # Also detect chained string concatenation at paren-depth 0 (e.g. `a + b + "lit"` or `std::string("a") + b + c`)
    depth = 0
    i = match_start - 1
    while i >= 0:
        ch = mline[i]
        if ch in ")]}":
            depth += 1
        elif ch in "([{":
            if depth == 0:
                break
            depth -= 1
        elif depth == 0:
            if ch in ";,=?:<&|^!" or (ch == ">" and not (i > 0 and mline[i - 1] == "-")):
                break
            if ch == "+" and i > 0 and mline[i - 1] != "+" and (i + 1 >= len(mline) or mline[i + 1] != "+"):
                seg_left = rline[:i].rstrip()
                seg_lmask = mline[:i].rstrip()
                if seg_left.endswith('"'):
                    return True
                if seg_lmask.endswith(")"):
                    open_i = _find_matching_open_paren(seg_lmask, len(seg_lmask) - 1)
                    if open_i != -1 and _STRING_CALL_RE.search(seg_lmask[:open_i]):
                        return True
        i -= 1

    depth = 0
    i = match_end
    n = len(mline)
    while i < n:
        ch = mline[i]
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            if depth == 0:
                break
            depth -= 1
        elif depth == 0:
            if ch in ";,=?:<&|^!" or (ch == ">" and not (i > 0 and mline[i - 1] == "-")):
                break
            if ch == "+" and (i == 0 or mline[i - 1] != "+") and (i + 1 >= n or mline[i + 1] != "+"):
                if _STRING_START_RE.search(rline[i + 1 :].lstrip()):
                    return True
        i += 1

    return False


def discover_mutants(repo_root: pathlib.Path, target_files: Sequence[pathlib.Path]) -> List[MutantCandidate]:
    """Scan C++ source files for safe operator/boundary/boolean mutation sites."""
    mutants: List[MutantCandidate] = []
    # Ordered patterns: (operator_name, regex, replacement)
    rules: List[Tuple[str, re.Pattern[str], str]] = [
        ("rel_le_to_lt", re.compile(r"(?<![<>=!])<=(?![=>])"), "<"),
        ("rel_ge_to_gt", re.compile(r"(?<![<>=!-])>=(?!=)"), ">"),
        ("rel_eq_to_ne", re.compile(r"(?<![<>=!])==(?!=)"), "!="),
        ("rel_ne_to_eq", re.compile(r"(?<![<>=!])!=(?!=)"), "=="),
        ("logic_and_to_or", re.compile(r"(?<=\s)&&(?=\s)"), "||"),
        ("logic_or_to_and", re.compile(r"(?<!\|)\|\|(?!=)"), "&&"),
        ("bool_true_to_false", re.compile(r"\btrue\b"), "false"),
        ("bool_false_to_true", re.compile(r"\bfalse\b"), "true"),
        ("arith_add_to_sub", re.compile(r"(?<=[A-Za-z0-9_)\]]) \+ (?=[A-Za-z0-9_(\[])"), " - "),
        ("arith_sub_to_add", re.compile(r"(?<=[A-Za-z0-9_)\]]) - (?=[A-Za-z0-9_(\[])"), " + "),
    ]

    for fpath in target_files:
        rel = fpath.relative_to(repo_root).as_posix()
        raw = fpath.read_text(encoding="utf-8", errors="replace")
        masked = mask_cpp_non_code(raw)
        raw_lines = raw.splitlines(keepends=True)
        masked_lines = masked.splitlines(keepends=True)
        if len(raw_lines) != len(masked_lines):
            continue

        offset = 0
        for lineno, (rline, mline) in enumerate(zip(raw_lines, masked_lines), 1):
            line_len = len(rline)
            stripped_m = mline.strip()
            if (
                not stripped_m
                or SKIP_LINE_RE.search(mline)
                or TEMPLATE_LINE_RE.search(mline)
                or "operator" in mline
                or "noexcept(" in mline
            ):
                offset += line_len
                continue

            for op_name, rx, repl in rules:
                for m in rx.finditer(mline):
                    # Avoid mutating obvious std::string(...) + / string-literal concat expressions
                    if op_name == "arith_add_to_sub" and _is_likely_string_concat_add(rline, mline, m.start(), m.end()):
                        continue
                    g_start = offset + m.start()
                    g_end = offset + m.end()
                    orig = raw[g_start:g_end]
                    if orig != m.group(0):
                        continue
                    mutants.append(
                        MutantCandidate(
                            file_rel=rel,
                            line=lineno,
                            start=g_start,
                            end=g_end,
                            operator=op_name,
                            original=orig,
                            mutated=repl,
                            line_preview=rline.strip()[:120],
                        )
                    )
            offset += line_len

    return mutants


def resolve_cmake_and_ninja(repo_root: pathlib.Path) -> Tuple[pathlib.Path, pathlib.Path]:
    cmake_cands = list(sorted((repo_root / ".toolchain/cmake").glob("*/bin/cmake"), reverse=True))
    cmake_cands.append(pathlib.Path("/usr/bin/cmake"))
    cmake_bin = next((c for c in cmake_cands if c.is_file() and os.access(c, os.X_OK)), None)
    if cmake_bin is None:
        found = shutil.which("cmake")
        if found:
            cmake_bin = pathlib.Path(found)

    ninja_cands = list(sorted((repo_root / ".toolchain/ninja").glob("*/ninja"), reverse=True))
    ninja_cands.append(pathlib.Path("/usr/bin/ninja"))
    ninja_bin = next((c for c in ninja_cands if c.is_file() and os.access(c, os.X_OK)), None)
    if ninja_bin is None:
        found = shutil.which("ninja")
        if found:
            ninja_bin = pathlib.Path(found)

    if cmake_bin is None or ninja_bin is None:
        raise RuntimeError(f"Missing build tools (cmake={cmake_bin}, ninja={ninja_bin}).")
    return cmake_bin, ninja_bin


def resolve_compilers() -> Tuple[Optional[str], Optional[str]]:
    cc = (os.environ.get("CC") or "").strip() or None
    cxx = (os.environ.get("CXX") or "").strip() or None
    if not cxx and pathlib.Path("/opt/rh/gcc-toolset-15/root/usr/bin/g++").is_file():
        cxx = "/opt/rh/gcc-toolset-15/root/usr/bin/g++"
        cc = cc or "/opt/rh/gcc-toolset-15/root/usr/bin/gcc"
    return cc, cxx


def infer_targets_from_suite(suite_spec: str) -> List[str]:
    """Extract explicit CMake test target names matching a suite regex or comma-separated list."""
    try:
        rx = re.compile(suite_spec)
    except re.error as exc:
        raise ValueError(f"Invalid --suite regex {suite_spec!r}: {exc}") from exc
    matched = [t for t in sorted(KNOWN_TEST_TARGETS) if rx.search(t)]
    if matched:
        return matched
    toks = [t.strip() for t in re.split(r"[\s,]+", suite_spec) if t.strip()]
    explicit = [t for t in toks if t in KNOWN_TEST_TARGETS]
    if explicit:
        return sorted(set(explicit))
    raise ValueError(
        f"--suite {suite_spec!r} matched 0 known test targets. "
        f"Known targets: {', '.join(sorted(KNOWN_TEST_TARGETS))}"
    )


def run_suite_tests(
    scratch_build: pathlib.Path,
    targets: Sequence[str],
    test_filter: Optional[str],
    timeout_sec: float,
    display: str,
) -> Tuple[str, str]:
    """Run selected test target binaries; return ('PASS'|'FAIL'|'TIMEOUT', detail)."""
    env = dict(os.environ)
    env["DISPLAY"] = display
    for tgt in targets:
        exe_candidates = [
            scratch_build / "tests" / tgt,
            scratch_build / tgt,
            scratch_build / "tests" / f"{tgt}.exe",
            scratch_build / f"{tgt}.exe",
        ]
        exe = next((c for c in exe_candidates if c.is_file()), None)
        if exe is None:
            return "FAIL", f"Missing built test binary for '{tgt}' under {scratch_build}"
        cmd = [str(exe), "--warn", "NoAssertions", "--warn", "UnmatchedTestSpec"]
        if test_filter:
            cmd.append(test_filter)
        try:
            proc = subprocess.run(
                cmd,
                cwd=str(scratch_build),
                env=env,
                capture_output=True,
                text=True,
                check=False,
                timeout=timeout_sec,
            )
        except subprocess.TimeoutExpired:
            return "TIMEOUT", f"{tgt} exceeded {timeout_sec:.1f}s timeout"
        if proc.returncode != 0:
            tail = (proc.stdout + "\n" + proc.stderr).strip().splitlines()[-3:]
            return "FAIL", f"{tgt} rc={proc.returncode}: {' | '.join(tail)}"
    return "PASS", f"{len(targets)} target(s) passed"


def symlink_readonly_deps(repo_root: pathlib.Path, worktree_dir: pathlib.Path) -> None:
    """Link gitignored hermetic dependency directories into scratch worktree (read-only reuse)."""
    for rel in (".toolchain", "third_party", "cmake/LocalDeps.cmake", "CMakeUserPresets.json"):
        src = repo_root / rel
        dst = worktree_dir / rel
        if src.exists() and not dst.exists():
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.symlink_to(src)


def sync_dirty_tracked_changes(repo_root: pathlib.Path, worktree_dir: pathlib.Path) -> None:
    """Mirror any uncommitted tracked diffs from repo_root into the scratch worktree without touching repo_root."""
    diff_proc = subprocess.run(
        ["git", "-C", str(repo_root), "diff", "--binary", "HEAD"],
        capture_output=True,
        check=False,
    )
    if diff_proc.returncode != 0 or not diff_proc.stdout:
        return
    apply_proc = subprocess.run(
        ["git", "-C", str(worktree_dir), "apply", "--whitespace=nowarn", "-"],
        input=diff_proc.stdout,
        capture_output=True,
        check=False,
    )
    if apply_proc.returncode != 0:
        raise RuntimeError(
            "Failed to sync uncommitted working-tree diff into scratch worktree: "
            + apply_proc.stderr.decode("utf-8", errors="replace").strip()
        )


def _max_matching_obj_mtime_ns(scratch_build: pathlib.Path, file_rel: str) -> int:
    """Return max st_mtime_ns among compiled object files matching file_rel under scratch_build."""
    basename = pathlib.Path(file_rel).name
    max_ns = 0
    for obj in scratch_build.rglob(f"{basename}.o*"):
        if obj.is_file():
            try:
                max_ns = max(max_ns, obj.stat().st_mtime_ns)
            except OSError:
                pass
    return max_ns


def _write_text_with_fresh_mtime(
    path: pathlib.Path,
    content: str,
    floor_mtime_ns: int,
) -> int:
    """Write text to path and nudge mtime past floor_mtime_ns if it collides (coarse/1s FS safe)."""
    path.write_text(content, encoding="utf-8")
    st = path.stat()
    cur_ns = st.st_mtime_ns
    if cur_ns <= floor_mtime_ns:
        for delta_ns in (1_000_000, 10_000_000, 1_000_000_000):
            target_ns = floor_mtime_ns + delta_ns
            os.utime(path, ns=(st.st_atime_ns, target_ns))
            cur_ns = path.stat().st_mtime_ns
            if cur_ns > floor_mtime_ns:
                break
    return cur_ns


def execute_mutations(
    repo_root: pathlib.Path,
    sampled: Sequence[MutantCandidate],
    suite_targets: Sequence[str],
    test_filter: Optional[str],
    build_preset: Optional[str],
    explicit_scratch_build: Optional[pathlib.Path],
    timeout_sec: float,
    display: str,
) -> Dict[str, Any]:
    cmake_bin, ninja_bin = resolve_cmake_and_ninja(repo_root)
    cc, cxx = resolve_compilers()

    tmp_root = pathlib.Path(tempfile.mkdtemp(prefix="usd_vk_mutate_"))
    os.chmod(tmp_root, 0o700)
    wt_dir = tmp_root / "wt"
    scratch_build = explicit_scratch_build if explicit_scratch_build is not None else (tmp_root / "build")

    worktree_created = False
    results: List[Dict[str, Any]] = []
    t_all = time.monotonic()

    def cleanup_worktree() -> None:
        nonlocal worktree_created
        if worktree_created:
            subprocess.run(
                ["git", "-C", str(repo_root), "worktree", "remove", "--force", str(wt_dir)],
                capture_output=True,
                text=True,
                check=False,
            )
            worktree_created = False
        shutil.rmtree(tmp_root, ignore_errors=True)
        subprocess.run(
            ["git", "-C", str(repo_root), "worktree", "prune"],
            capture_output=True,
            text=True,
            check=False,
        )

    prev_sigterm = signal.getsignal(signal.SIGTERM)
    prev_sighup = signal.getsignal(signal.SIGHUP) if hasattr(signal, "SIGHUP") else None

    def _handle_termination_signal(signum: int, _frame: Any) -> None:
        cleanup_worktree()
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, _handle_termination_signal)
    if hasattr(signal, "SIGHUP"):
        signal.signal(signal.SIGHUP, _handle_termination_signal)

    try:
        add_proc = subprocess.run(
            ["git", "-C", str(repo_root), "worktree", "add", "--detach", str(wt_dir), "HEAD"],
            capture_output=True,
            text=True,
            check=False,
        )
        if add_proc.returncode != 0:
            raise RuntimeError(f"git worktree add failed: {add_proc.stderr.strip()}")
        worktree_created = True

        sync_dirty_tracked_changes(repo_root, wt_dir)
        symlink_readonly_deps(repo_root, wt_dir)

        # Fail fast if any requested target file is untracked / absent from the scratch worktree
        for rel_target in sorted({c.file_rel for c in sampled}):
            wt_target = wt_dir / rel_target
            if not wt_target.is_file():
                raise RuntimeError(
                    f"Target file '{rel_target}' is not tracked in git HEAD (absent from scratch worktree); "
                    "commit or stage/track it before mutating."
                )

        # Configure scratch build once (core-only fast path when only usd_vk_core_tests is requested)
        core_only = set(suite_targets).issubset(CORE_ONLY_SUITES)
        cfg_cmd: List[str] = [str(cmake_bin)]
        if build_preset:
            cfg_cmd.extend(["--preset", build_preset, "-B", str(scratch_build)])
        else:
            cfg_cmd.extend(
                [
                    "-S",
                    str(wt_dir),
                    "-B",
                    str(scratch_build),
                    "-G",
                    "Ninja",
                    f"-DCMAKE_MAKE_PROGRAM={ninja_bin}",
                    "-DCMAKE_BUILD_TYPE=Release",
                    "-DUSD_VULKAN_ENGINE_BUILD_TESTS=ON",
                    "-DUSD_VULKAN_ENGINE_VALIDATION=OFF",
                    f"-DUSD_VK_REQUIRE_USD={'OFF' if core_only else 'ON'}",
                ]
            )
            if cc:
                cfg_cmd.append(f"-DCMAKE_C_COMPILER={cc}")
            if cxx:
                cfg_cmd.append(f"-DCMAKE_CXX_COMPILER={cxx}")

        cfg_proc = subprocess.run(
            cfg_cmd,
            cwd=str(wt_dir),
            capture_output=True,
            text=True,
            check=False,
        )
        if cfg_proc.returncode != 0:
            raise RuntimeError(
                f"Scratch CMake configure failed (rc={cfg_proc.returncode}):\n"
                + "\n".join((cfg_proc.stdout + "\n" + cfg_proc.stderr).splitlines()[-30:])
            )

        # Baseline build & test pass (fail closed if unmutated HEAD is broken)
        bld_cmd = [str(cmake_bin), "--build", str(scratch_build), "--parallel", "--target", *suite_targets]
        base_bld = subprocess.run(bld_cmd, cwd=str(wt_dir), capture_output=True, text=True, check=False)
        if base_bld.returncode != 0:
            raise RuntimeError(
                f"Baseline build failed (rc={base_bld.returncode}):\n"
                + "\n".join((base_bld.stdout + "\n" + base_bld.stderr).splitlines()[-30:])
            )

        base_status, base_detail = run_suite_tests(scratch_build, suite_targets, test_filter, timeout_sec, display)
        if base_status != "PASS":
            raise RuntimeError(f"Baseline unmutated test suite failed ({base_status}): {base_detail}")

        # Execute each mutant cleanly, restoring exact original file content in finally
        for idx, cand in enumerate(sampled, 1):
            wt_file = wt_dir / cand.file_rel
            original_content = wt_file.read_text(encoding="utf-8")
            if original_content[cand.start : cand.end] != cand.original:
                raise RuntimeError(
                    f"Mutant offset mismatch in scratch worktree for {cand.file_rel}:{cand.line} "
                    f"(expected {cand.original!r}, found {original_content[cand.start:cand.end]!r})"
                )
            mutated_content = original_content[: cand.start] + cand.mutated + original_content[cand.end :]
            mt0 = time.monotonic()
            status = "BUILD_ERROR"
            detail = ""
            pre_floor_ns = max(wt_file.stat().st_mtime_ns, _max_matching_obj_mtime_ns(scratch_build, cand.file_rel))
            mutated_mtime_ns = pre_floor_ns
            try:
                mutated_mtime_ns = _write_text_with_fresh_mtime(wt_file, mutated_content, pre_floor_ns)
                m_bld = subprocess.run(bld_cmd, cwd=str(wt_dir), capture_output=True, text=True, check=False)
                if m_bld.returncode != 0:
                    status = "BUILD_ERROR"
                    detail = "Mutant failed to compile"
                else:
                    test_res, test_detail = run_suite_tests(
                        scratch_build, suite_targets, test_filter, timeout_sec, display
                    )
                    if test_res == "PASS":
                        status = "SURVIVED"
                        detail = test_detail
                    elif test_res == "TIMEOUT":
                        status = "TIMEOUT"
                        detail = test_detail
                    else:
                        status = "KILLED"
                        detail = test_detail
            finally:
                restore_floor_ns = max(mutated_mtime_ns, _max_matching_obj_mtime_ns(scratch_build, cand.file_rel))
                _write_text_with_fresh_mtime(wt_file, original_content, restore_floor_ns)

            results.append(
                {
                    "index": idx,
                    "file": cand.file_rel,
                    "line": cand.line,
                    "operator": cand.operator,
                    "original": cand.original,
                    "mutated": cand.mutated,
                    "line_preview": cand.line_preview,
                    "status": status,
                    "elapsed_sec": round(time.monotonic() - mt0, 3),
                    "detail": detail,
                }
            )
    finally:
        signal.signal(signal.SIGTERM, prev_sigterm)
        if hasattr(signal, "SIGHUP") and prev_sighup is not None:
            signal.signal(signal.SIGHUP, prev_sighup)
        cleanup_worktree()

    killed = sum(1 for r in results if r["status"] == "KILLED")
    survived = sum(1 for r in results if r["status"] == "SURVIVED")
    timeouts = sum(1 for r in results if r["status"] == "TIMEOUT")
    build_errors = sum(1 for r in results if r["status"] == "BUILD_ERROR")
    effective_killed = killed + timeouts
    denom = effective_killed + survived
    score_pct = round((100.0 * effective_killed / denom), 2) if denom > 0 else None

    return {
        "mode": "live",
        "suite_targets": list(suite_targets),
        "test_filter": test_filter,
        "elapsed_sec": round(time.monotonic() - t_all, 2),
        "summary": {
            "total": len(results),
            "killed": killed,
            "timeout": timeouts,
            "survived": survived,
            "build_error": build_errors,
            "mutation_score_pct": score_pct,
        },
        "results": results,
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    caller_cwd = pathlib.Path.cwd()
    parser = argparse.ArgumentParser(
        description="Scratch-worktree C++ mutation testing harness for usd_vulkan_engine."
    )
    parser.add_argument(
        "--targets",
        nargs="+",
        required=True,
        help="Target C++ source file(s) under src/ to mutate (e.g. src/core/transform.cpp).",
    )
    parser.add_argument(
        "--suite",
        default="^(usd_vk_core_tests|usd_vk_command_tests)$",
        help="Test target name or regex (default: ^(usd_vk_core_tests|usd_vk_command_tests)$).",
    )
    parser.add_argument(
        "--test-filter",
        default=None,
        help="Optional Catch2 test filter/tag passed to test binary (e.g. '[cli]').",
    )
    parser.add_argument(
        "--build-preset",
        default=None,
        help="Optional CMake configure preset to use inside the scratch worktree.",
    )
    parser.add_argument(
        "--build-dir",
        default=None,
        help="Optional external scratch build directory (must lie outside repo root to preserve isolation).",
    )
    parser.add_argument(
        "--max-mutants",
        type=_positive_int,
        default=10,
        help="Maximum number of sampled mutants to evaluate (default: 10).",
    )
    parser.add_argument("--seed", type=int, default=42, help="Deterministic RNG seed (default: 42).")
    parser.add_argument(
        "--timeout",
        type=_positive_finite_float,
        default=30.0,
        help="Per-mutant test execution timeout in seconds (default: 30).",
    )
    parser.add_argument(
        "--min-score",
        type=float,
        default=None,
        help="Optional minimum mutation score percentage gate [0.0, 100.0].",
    )
    parser.add_argument(
        "--display",
        default=os.environ.get("DISPLAY", ":1"),
        help="X11 DISPLAY passed to test executables (default: $DISPLAY or :1).",
    )
    parser.add_argument("--dry-run", action="store_true", help="Discover and print sampled mutants without creating a worktree.")
    parser.add_argument("--json", action="store_true", help="Print JSON report to stdout.")
    parser.add_argument("--json-out", default=None, help="Write JSON report to a file.")
    parser.add_argument("--repo-root", default=None, help="Repository root directory.")
    args = parser.parse_args(argv)

    if args.min_score is not None:
        if not math.isfinite(args.min_score) or args.min_score < 0.0 or args.min_score > 100.0:
            parser.error("--min-score must be a finite number in [0.0, 100.0]")

    repo_root = (
        pathlib.Path(args.repo_root).resolve()
        if args.repo_root
        else pathlib.Path(__file__).resolve().parents[2]
    )

    resolved_targets: List[pathlib.Path] = []
    for raw_t in args.targets:
        p = pathlib.Path(raw_t)
        if not p.is_absolute():
            cand_caller = (caller_cwd / p).resolve()
            cand_repo = (repo_root / p).resolve()
            p = cand_caller if cand_caller.is_file() else cand_repo
        else:
            p = p.resolve()
        if not p.is_file():
            print(f"[mutate_cpp] ERROR: Target file not found: {raw_t}", file=sys.stderr)
            return 1
        try:
            p.relative_to(repo_root)
        except ValueError:
            print(f"[mutate_cpp] ERROR: Target file must live inside repo_root ({repo_root}): {p}", file=sys.stderr)
            return 1
        resolved_targets.append(p)

    explicit_scratch_build: Optional[pathlib.Path] = None
    if args.build_dir:
        bd = pathlib.Path(args.build_dir)
        bd = (caller_cwd / bd).resolve() if not bd.is_absolute() else bd.resolve()
        try:
            bd.relative_to(repo_root)
        except ValueError:
            explicit_scratch_build = bd
        else:
            parser.error(f"--build-dir must lie outside repo root ({repo_root}) for scratch isolation: {bd}")

    try:
        suite_targets = infer_targets_from_suite(args.suite)
    except ValueError as exc:
        parser.error(str(exc))

    all_candidates = discover_mutants(repo_root, resolved_targets)
    if not all_candidates:
        print("[mutate_cpp] ERROR: 0 mutation candidates discovered in specified target file(s).", file=sys.stderr)
        return 1

    rng = random.Random(args.seed)
    indices = list(range(len(all_candidates)))
    rng.shuffle(indices)
    sampled = [all_candidates[i] for i in sorted(indices[: args.max_mutants])]

    if args.dry_run:
        report: Dict[str, Any] = {
            "verdict": "DRY_RUN",
            "mode": "dry-run",
            "seed": args.seed,
            "suite_targets": suite_targets,
            "test_filter": args.test_filter,
            "candidates_total": len(all_candidates),
            "sampled_count": len(sampled),
            "sampled": [
                {
                    "index": idx,
                    "file": c.file_rel,
                    "line": c.line,
                    "operator": c.operator,
                    "original": c.original,
                    "mutated": c.mutated,
                    "line_preview": c.line_preview,
                }
                for idx, c in enumerate(sampled, 1)
            ],
        }
    else:
        try:
            report = execute_mutations(
                repo_root=repo_root,
                sampled=sampled,
                suite_targets=suite_targets,
                test_filter=args.test_filter,
                build_preset=args.build_preset,
                explicit_scratch_build=explicit_scratch_build,
                timeout_sec=args.timeout,
                display=args.display,
            )
        except RuntimeError as exc:
            print(f"[mutate_cpp] ERROR: {exc}", file=sys.stderr)
            return 1

        report["seed"] = args.seed
        report["candidates_total"] = len(all_candidates)
        score = report["summary"]["mutation_score_pct"]
        verdict = "PASS"
        if report["summary"]["total"] > 0 and score is None:
            verdict = "FAIL"
        elif args.min_score is not None and (score is None or score < args.min_score):
            verdict = "FAIL"
        report["verdict"] = verdict
        report["min_score"] = args.min_score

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
            print(f"[mutate_cpp] ERROR: Failed writing --json-out: {exc}", file=sys.stderr)
            return 1

    if args.json:
        print(json.dumps(report, indent=2))
    elif args.dry_run:
        print(
            f"[mutate_cpp] DRY-RUN: sampled {report['sampled_count']}/{report['candidates_total']} "
            f"mutants (seed={args.seed}, suite={suite_targets}, filter={args.test_filter}):"
        )
        for item in report["sampled"]:
            print(
                f"  #{item['index']:02d} {item['file']}:{item['line']} "
                f"[{item['operator']}: {item['original']!r} -> {item['mutated']!r}]  {item['line_preview']}"
            )
    else:
        s = report["summary"]
        score_str = f"{s['mutation_score_pct']:.2f}%" if s["mutation_score_pct"] is not None else "N/A"
        print(
            f"[mutate_cpp] {report['verdict']}: score={score_str} "
            f"(killed={s['killed']}, timeout={s['timeout']}, survived={s['survived']}, "
            f"build_error={s['build_error']}, elapsed={report['elapsed_sec']}s)"
        )
        for r in report["results"]:
            print(
                f"  [{r['status']:11s}] #{r['index']:02d} {r['file']}:{r['line']} "
                f"({r['original']!r} -> {r['mutated']!r}, {r['elapsed_sec']}s)  {r['line_preview']}"
            )

    return 0 if report["verdict"] in ("PASS", "DRY_RUN") else 1


if __name__ == "__main__":
    raise SystemExit(main())
