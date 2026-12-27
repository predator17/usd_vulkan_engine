#!/usr/bin/env python3
"""Pure-stdlib GCC gcov (--json-format --stdout) coverage aggregator for usd_vulkan_engine.

Auto-resolves GCC 15.2.1 gcov (`/opt/rh/gcc-toolset-15/root/usr/bin/gcov` -> `$GCOV_BIN` -> `gcov`),
aggregates per-file and per-module (`src/*`) line & non-throw branch coverage across `.gcno`/`.gcda`
artifacts, excludes third_party/ and system headers, and emits a Markdown summary table + optional JSON.

Python 3.9+ standard library ONLY. Exits 0 on PASS, 1 on missing .gcda / threshold failure / error,
2 on invalid CLI arguments.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import pathlib
import re
import shutil
import subprocess
import sys
from typing import Any, Dict, List, Optional, Sequence, Tuple

GCOV_FATAL_STDERR_RE = re.compile(
    r"(?:not a gcov (?:data|notes) file|stamp mismatch|cannot merge|"
    r"cannot open notes file|corrupted|version mismatch)",
    re.IGNORECASE,
)


def resolve_gcov_bin(explicit: Optional[str]) -> Optional[pathlib.Path]:
    candidates: List[str] = []
    if explicit:
        candidates.append(explicit)
    env_gcov = (os.environ.get("GCOV_BIN") or "").strip()
    if env_gcov:
        candidates.append(env_gcov)
    candidates.extend(
        [
            "/opt/rh/gcc-toolset-15/root/usr/bin/gcov",
            "gcov-15",
            "gcov-14",
            "gcov",
        ]
    )
    for cand in candidates:
        if os.path.isabs(cand):
            p = pathlib.Path(cand)
            if p.is_file() and os.access(p, os.X_OK):
                return p
        else:
            found = shutil.which(cand)
            if found:
                return pathlib.Path(found)
    return None


def parse_json_stream(text: str) -> List[Dict[str, Any]]:
    """Decode one or more concatenated JSON objects from gcov --json-format --stdout."""
    dec = json.JSONDecoder()
    objs: List[Dict[str, Any]] = []
    idx = 0
    n = len(text)
    while idx < n:
        while idx < n and text[idx].isspace():
            idx += 1
        if idx >= n:
            break
        if text[idx] != "{":
            nxt = text.find("{", idx)
            if nxt == -1:
                break
            idx = nxt
        obj, end = dec.raw_decode(text, idx)
        if isinstance(obj, dict):
            objs.append(obj)
        idx = end
    return objs


def normalize_repo_rel_path(
    raw_file: str,
    gcov_cwd: str,
    repo_root: pathlib.Path,
    src_prefix: str,
) -> Optional[str]:
    """Return normalized repo-relative POSIX path iff file belongs under src_prefix (not third_party/system)."""
    if not raw_file:
        return None
    p = pathlib.Path(raw_file)
    if not p.is_absolute():
        p = pathlib.Path(gcov_cwd) / p
    try:
        resolved = p.resolve()
        rel = resolved.relative_to(repo_root.resolve()).as_posix()
    except (OSError, ValueError):
        return None

    clean_prefix = src_prefix.strip("/").replace("\\", "/")
    if clean_prefix and not (rel == clean_prefix or rel.startswith(clean_prefix + "/")):
        return None
    if rel.startswith(("third_party/", ".toolchain/", "build/", "_deps/")):
        return None
    return rel


def _is_excluded_coverage_artifact(path: pathlib.Path) -> bool:
    return any(
        part in ("_deps", "CMakeTmp", "CMakeScratch", "CompilerIdC", "CompilerIdCXX")
        or part.startswith("CompilerId")
        for part in path.parts
    )


def collect_coverage(
    repo_root: pathlib.Path,
    build_dir: pathlib.Path,
    gcov_bin: pathlib.Path,
    src_prefix: str = "src/",
    include_throw_branches: bool = False,
) -> Dict[str, Any]:
    gcda_files = [
        p
        for p in sorted(build_dir.rglob("*.gcda"))
        if not _is_excluded_coverage_artifact(p)
    ]
    if not gcda_files:
        raise RuntimeError(
            f"No .gcda coverage data files found under {build_dir}. "
            "Configure with `--coverage` (-DCMAKE_CXX_FLAGS=--coverage -DCMAKE_EXE_LINKER_FLAGS=--coverage), "
            "build, and run CTest before invoking coverage_report.py."
        )

    # Scan all .gcno files (excluding third_party/_deps/CMakeTmp) so unexecuted TUs count as 0%
    gcno_files = [
        p
        for p in sorted(build_dir.rglob("*.gcno"))
        if not _is_excluded_coverage_artifact(p)
    ]
    targets = gcno_files if gcno_files else gcda_files

    # Aggregate: file -> line_no -> execution count
    line_counts: Dict[str, Dict[int, int]] = {}
    # Aggregate: file -> (line_no, branch_idx) -> hit count
    branch_counts: Dict[str, Dict[Tuple[int, int], int]] = {}
    gcov_errors: List[str] = []

    for obj_file in targets:
        proc = subprocess.run(
            [str(gcov_bin), "-b", "-j", "-t", obj_file.name],
            cwd=str(obj_file.parent),
            capture_output=True,
            text=True,
            check=False,
        )
        stderr_txt = proc.stderr.strip()
        fatal_stderr = bool(GCOV_FATAL_STDERR_RE.search(stderr_txt))
        if proc.returncode != 0 or fatal_stderr:
            detail = stderr_txt or f"gcov exited with rc={proc.returncode}"
            gcov_errors.append(f"{obj_file.relative_to(build_dir)} (rc={proc.returncode}): {detail}")
            continue

        try:
            docs = parse_json_stream(proc.stdout)
        except json.JSONDecodeError as exc:
            gcov_errors.append(f"{obj_file.relative_to(build_dir)}: malformed gcov JSON ({exc})")
            continue

        for doc in docs:
            gcov_cwd = str(doc.get("current_working_directory") or obj_file.parent)
            for fentry in doc.get("files", []):
                rel = normalize_repo_rel_path(
                    str(fentry.get("file", "")),
                    gcov_cwd,
                    repo_root,
                    src_prefix,
                )
                if not rel:
                    continue
                flines = line_counts.setdefault(rel, {})
                fbranches = branch_counts.setdefault(rel, {})
                for lentry in fentry.get("lines", []):
                    lno = int(lentry.get("line_number", 0))
                    if lno <= 0:
                        continue
                    cnt = int(lentry.get("count", 0))
                    flines[lno] = flines.get(lno, 0) + cnt
                    b_idx = 0
                    for bentry in lentry.get("branches", []):
                        if not include_throw_branches and bool(bentry.get("throw", False)):
                            continue
                        bcnt = int(bentry.get("count", 0))
                        key = (lno, b_idx)
                        fbranches[key] = fbranches.get(key, 0) + bcnt
                        b_idx += 1

    per_file: List[Dict[str, Any]] = []
    per_module_acc: Dict[str, Dict[str, int]] = {}
    total_lines = 0
    covered_lines = 0
    total_branches = 0
    covered_branches = 0

    for rel in sorted(line_counts.keys()):
        flines = line_counts[rel]
        fbranches = branch_counts.get(rel, {})
        ltot = len(flines)
        lcov = sum(1 for c in flines.values() if c > 0)
        btot = len(fbranches)
        bcov = sum(1 for c in fbranches.values() if c > 0)

        total_lines += ltot
        covered_lines += lcov
        total_branches += btot
        covered_branches += bcov

        parts = rel.split("/")
        module = "/".join(parts[:2]) if len(parts) >= 2 else parts[0]
        m = per_module_acc.setdefault(
            module,
            {"files": 0, "lines_total": 0, "lines_covered": 0, "branches_total": 0, "branches_covered": 0},
        )
        m["files"] += 1
        m["lines_total"] += ltot
        m["lines_covered"] += lcov
        m["branches_total"] += btot
        m["branches_covered"] += bcov

        per_file.append(
            {
                "file": rel,
                "module": module,
                "lines_covered": lcov,
                "lines_total": ltot,
                "line_pct": round((100.0 * lcov / ltot), 2) if ltot else 0.0,
                "branches_covered": bcov,
                "branches_total": btot,
                "branch_pct": round((100.0 * bcov / btot), 2) if btot else None,
            }
        )

    per_module: List[Dict[str, Any]] = []
    for mod in sorted(per_module_acc.keys()):
        m = per_module_acc[mod]
        ltot = m["lines_total"]
        btot = m["branches_total"]
        per_module.append(
            {
                "module": mod,
                "files": m["files"],
                "lines_covered": m["lines_covered"],
                "lines_total": ltot,
                "line_pct": round((100.0 * m["lines_covered"] / ltot), 2) if ltot else 0.0,
                "branches_covered": m["branches_covered"],
                "branches_total": btot,
                "branch_pct": round((100.0 * m["branches_covered"] / btot), 2) if btot else None,
            }
        )

    overall_line_pct = round((100.0 * covered_lines / total_lines), 2) if total_lines else 0.0
    overall_branch_pct = round((100.0 * covered_branches / total_branches), 2) if total_branches else None

    return {
        "build_dir": str(build_dir),
        "gcov_bin": str(gcov_bin),
        "src_prefix": src_prefix,
        "gcda_count": len(gcda_files),
        "gcno_count": len(gcno_files),
        "files_reported": len(per_file),
        "summary": {
            "lines_covered": covered_lines,
            "lines_total": total_lines,
            "line_pct": overall_line_pct,
            "branches_covered": covered_branches,
            "branches_total": total_branches,
            "branch_pct": overall_branch_pct,
        },
        "modules": per_module,
        "files": per_file,
        "gcov_errors": gcov_errors,
    }


def format_markdown(report: Dict[str, Any]) -> str:
    s = report["summary"]
    b_str = f"{s['branches_covered']}/{s['branches_total']} ({s['branch_pct']:.2f}%)" if s["branch_pct"] is not None else "N/A"
    lines = [
        f"## Coverage Summary (`{report['build_dir']}`)",
        "",
        f"- **gcov:** `{report['gcov_bin']}` (`.gcda`: {report['gcda_count']}, `.gcno`: {report['gcno_count']}, files: {report['files_reported']})",
        f"- **Total Lines:** `{s['lines_covered']}/{s['lines_total']}` (**{s['line_pct']:.2f}%**)",
        f"- **Total Branches:** `{b_str}`",
        "",
        "| Module | Files | Lines | Line % | Branches | Branch % |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for m in report["modules"]:
        mb_pct = f"{m['branch_pct']:.2f}%" if m["branch_pct"] is not None else "N/A"
        lines.append(
            f"| `{m['module']}` | {m['files']} | {m['lines_covered']}/{m['lines_total']} | "
            f"{m['line_pct']:.2f}% | {m['branches_covered']}/{m['branches_total']} | {mb_pct} |"
        )
    if report.get("gcov_errors"):
        lines.append("")
        lines.append(f"### gcov Errors ({len(report['gcov_errors'])})")
        for err in report["gcov_errors"][:25]:
            lines.append(f"- `{err}`")
        if len(report["gcov_errors"]) > 25:
            lines.append(f"- ... and {len(report['gcov_errors']) - 25} more")
    return "\n".join(lines)


def main(argv: Optional[Sequence[str]] = None) -> int:
    caller_cwd = pathlib.Path.cwd()
    parser = argparse.ArgumentParser(
        description="Aggregate GCC gcov JSON v2 line & branch coverage across a CMake/Ninja build directory."
    )
    parser.add_argument(
        "--build-dir",
        default="build/local-coverage",
        help="Build directory containing .gcda/.gcno files (default: build/local-coverage).",
    )
    parser.add_argument("--gcov-bin", default=None, help="Explicit gcov binary path.")
    parser.add_argument("--repo-root", default=None, help="Repository root directory.")
    parser.add_argument("--src-prefix", default="src/", help="Repo-relative source prefix to include (default: src/).")
    parser.add_argument(
        "--include-throw-branches",
        action="store_true",
        help="Include C++ exception-throw edges in branch coverage counts (default: exclude).",
    )
    parser.add_argument(
        "--min-line-pct",
        type=float,
        default=None,
        help="Optional minimum overall line coverage percentage gate [0.0, 100.0].",
    )
    parser.add_argument("--json", action="store_true", help="Print JSON report to stdout instead of Markdown.")
    parser.add_argument("--json-out", default=None, help="Write structured JSON report to a file.")
    args = parser.parse_args(argv)

    if args.min_line_pct is not None:
        if not math.isfinite(args.min_line_pct) or args.min_line_pct < 0.0 or args.min_line_pct > 100.0:
            parser.error("--min-line-pct must be a finite number in [0.0, 100.0]")

    repo_root = (
        pathlib.Path(args.repo_root).resolve()
        if args.repo_root
        else pathlib.Path(__file__).resolve().parents[2]
    )
    bdir = pathlib.Path(args.build_dir)
    if not bdir.is_absolute():
        cand_caller = (caller_cwd / bdir).resolve()
        cand_repo = (repo_root / bdir).resolve()
        bdir = cand_caller if cand_caller.exists() else cand_repo
    else:
        bdir = bdir.resolve()

    if not bdir.is_dir():
        print(
            f"[coverage_report] ERROR: Build directory not found: {bdir}. "
            "Configure a coverage build (`--coverage`) and run CTest first.",
            file=sys.stderr,
        )
        return 1

    gcov_bin = resolve_gcov_bin(args.gcov_bin)
    if gcov_bin is None:
        print("[coverage_report] ERROR: gcov executable not found (checked GCC 15 toolset, $GCOV_BIN, PATH).", file=sys.stderr)
        return 1

    try:
        report = collect_coverage(
            repo_root=repo_root,
            build_dir=bdir,
            gcov_bin=gcov_bin,
            src_prefix=args.src_prefix,
            include_throw_branches=args.include_throw_branches,
        )
    except RuntimeError as exc:
        print(f"[coverage_report] ERROR: {exc}", file=sys.stderr)
        return 1

    verdict = "PASS"
    if report["gcov_errors"]:
        verdict = "FAIL"
    elif report["summary"]["lines_total"] == 0:
        verdict = "FAIL"
    elif args.min_line_pct is not None and report["summary"]["line_pct"] < args.min_line_pct:
        verdict = "FAIL"
    report["verdict"] = verdict
    report["min_line_pct"] = args.min_line_pct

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
            print(f"[coverage_report] ERROR: Failed writing --json-out: {exc}", file=sys.stderr)
            return 1

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(format_markdown(report))
        if report["gcov_errors"]:
            print(
                f"[coverage_report] FAIL: {len(report['gcov_errors'])} gcov error(s) encountered; refusing incomplete coverage report.",
                file=sys.stderr,
            )
        elif report["summary"]["lines_total"] == 0:
            print(
                f"[coverage_report] FAIL: 0 instrumented source lines matched under '{args.src_prefix}'.",
                file=sys.stderr,
            )
        elif args.min_line_pct is not None and verdict == "FAIL":
            print(
                f"[coverage_report] FAIL: Line coverage {report['summary']['line_pct']:.2f}% < --min-line-pct {args.min_line_pct:.2f}%.",
                file=sys.stderr,
            )

    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    raise SystemExit(main())
