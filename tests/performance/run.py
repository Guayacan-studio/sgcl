#!/usr/bin/env python3
"""Measures what SGCL's operations cost, and judges it.

    python3 tests/performance/run.py show                    the nanoseconds of every operation
    python3 tests/performance/run.py compare --base <rev>    fails when this tree is slower than the commit <rev>
    python3 tests/performance/run.py growth                  fails when an operation costs more the larger the heap is

Nothing is compared with times from another machine or another day: `compare` builds benchmarks.cpp against the headers
of both versions and runs them by turns, and `growth` runs one version at two sizes. What a machine does besides can
only add time, so each figure is the best of several runs, and a suspicious one is run again before it fails.
"""
from __future__ import annotations

import argparse
import io
import os
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
HERE = ROOT / "tests" / "performance"
BUILD = ROOT / "build-performance"
FLAGS = ["-std=c++20", "-O2", "-DNDEBUG", "-pthread"]

ROUNDS = 5
MORE_ROUNDS = 15         # for the benchmarks that the first rounds find slower
SLOWER = 1.25            # times the base's figure
# Threads and tail latencies depend on the machine's scheduler more than on SGCL.
SLOWER_OF = {"allocate_on_threads": 1.5, "start_thread": 1.5, "store_while_collecting": 2.0}

TIMEOUT = 60             # seconds: a run takes about one

LARGER = 10
# What one operation may cost on ten times the data. Caches explain some growth; quadratic work costs ten times as much.
GROWTH = 4.0
GROWING = ("allocate_tree", "follow_list", "push_numbers", "push_pointers", "map_insert", "map_drain",
           "collect_live_objects", "collect_live_pointers", "collect_live_strings", "collect_garbage",
           "store_while_collecting")


def build(cxx: str, headers: Path, name: str) -> Path:
    BUILD.mkdir(exist_ok=True)
    program = BUILD / (name + (".exe" if sys.platform == "win32" else ""))
    subprocess.run([cxx, *FLAGS, f"-I{headers}", str(HERE / "benchmarks.cpp"), "-o", str(program)], check=True)
    return program


def headers_of(revision: str) -> Path:
    """The headers of a commit, in a folder of their own."""
    folder = BUILD / "base"
    shutil.rmtree(folder, ignore_errors=True)
    archive = subprocess.run(["git", "archive", revision, "sgcl"], cwd=ROOT, check=True, capture_output=True).stdout
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        tar.extractall(folder, filter="data")
    return folder


def nanoseconds(program: Path, benchmark: str, scale: int = 1) -> float:
    try:
        done = subprocess.run([str(program), benchmark, str(scale)], check=True, capture_output=True, text=True,
                              timeout=TIMEOUT)
    except subprocess.TimeoutExpired:
        return float("inf")
    return float(done.stdout)


def names_of(program: Path, wanted: list[str]) -> list[str]:
    names = subprocess.run([str(program), "--list"], check=True, capture_output=True, text=True).stdout.split()
    return [n for n in names if not wanted or n in wanted]


def accepted() -> dict[str, float]:
    result = {}
    for row in (HERE / "accepted.txt").read_text(encoding="utf-8").splitlines():
        if row.strip() and not row.startswith("#"):
            entry, _, why = row.partition(":")
            name, limit = entry.split()
            if not why.strip():
                raise SystemExit(f"accepted.txt: {name}: say what the time buys")
            result[name] = float(limit)
    return result


def report(title: str, head: list[str], rows: list[list[str]], failed: list[str]) -> int:
    lines = [f"### {title}", "", "| " + " | ".join(head) + " |", "|---" + "|--:" * (len(head) - 1) + "|",
             *("| " + " | ".join(row) + " |" for row in rows), ""]
    print("\n".join(lines))
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as stream:
            stream.write("\n".join(lines) + "\n")
    print(f"FAIL: {', '.join(failed)}" if failed else "PASS")
    return 1 if failed else 0


def show(args: argparse.Namespace) -> int:
    program = build(args.cxx, ROOT, "head")
    rows = [[name, f"{min(nanoseconds(program, name) for _ in range(ROUNDS)):.1f}"] for name in names_of(program, args.only)]
    return report("Cost of each operation", ["Benchmark", "ns"], rows, [])


def compare(args: argparse.Namespace) -> int:
    head, base = build(args.cxx, ROOT, "head"), build(args.cxx, headers_of(args.base), "before")
    excuses = accepted()
    rows, failed = [], []
    for name in names_of(head, args.only):
        limit = max(SLOWER_OF.get(name, SLOWER), excuses.get(name, 0))
        best = {head: float("inf"), base: float("inf")}
        for done in range(1, ROUNDS + MORE_ROUNDS + 1):
            for program in (head, base) if done % 2 else (base, head):
                best[program] = min(best[program], nanoseconds(program, name))
            if done >= ROUNDS and best[head] <= best[base] * limit or best[head] == float("inf"):
                break
        ratio = best[head] / best[base]
        if ratio > limit:
            failed.append(name)
        rows.append([name, f"{best[base]:.1f}", f"{best[head]:.1f}", f"{ratio:.2f}", f"{limit:.2f}"])
    return report(f"Cost against {args.base}", ["Benchmark", "Before, ns", "Now, ns", "Now / before", "Limit"], rows, failed)


def growth(args: argparse.Namespace) -> int:
    program = build(args.cxx, ROOT, "head")
    rows, failed = [], []
    for name in names_of(program, args.only or list(GROWING)):
        small = large = float("inf")
        for _ in range(3):
            small, large = min(small, nanoseconds(program, name)), min(large, nanoseconds(program, name, LARGER))
            if large <= small * GROWTH or large > small * LARGER:
                break
        if large > small * GROWTH:
            failed.append(name)
        rows.append([name, f"{small:.1f}", f"{large:.1f}", f"{large / small:.2f}", f"{GROWTH:.2f}"])
    return report(f"Cost on {LARGER} times the data", ["Benchmark", "ns", "ns, larger", "Growth", "Limit"], rows, failed)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("show", "compare", "growth"))
    parser.add_argument("--base", default="origin/main", help="the commit to compare with (default: origin/main)")
    parser.add_argument("--only", action="append", default=[], metavar="BENCHMARK", help="may be repeated")
    parser.add_argument("--cxx", default="clang++")
    args = parser.parse_args()
    return {"show": show, "compare": compare, "growth": growth}[args.command](args)


if __name__ == "__main__":
    sys.exit(main())
