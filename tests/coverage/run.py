#!/usr/bin/env python3
"""Measures the coverage of SGCL's headers on this machine, and judges it.

    python3 tests/coverage/run.py measure   builds the tests instrumented, runs them, writes build-coverage/measurement.json
    python3 tests/coverage/run.py check     the same, then compares this platform with tests/coverage/baseline.txt
    python3 tests/coverage/run.py update    the same, then records this platform there

`--gate` names a checkout of https://github.com/Guayacan-studio/NatPy, whose tools/coverage_gate.py does the counting
(default: ../NatPy). It needs Python 3.11 and Clang with llvm-cov.
"""
from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
BUILD = ROOT / "build-coverage"
# The collector runs beside the tests, so one run takes some paths of a race and the next one others. The union of
# several takes every path that is not rare; the rare ones are `race` entries of unreachable.txt.
RUNS = 12
TESTS = ("tests/tests", "tests/static_init_test", "tests/multi_image/multi_image_test")
IMAGES = ("a", "b", "core", "d")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("measure", "check", "update"))
    parser.add_argument("--gate", type=Path, default=ROOT.parent / "NatPy", help="a checkout of NatPy")
    parser.add_argument("--cxx", default="clang++")
    args = parser.parse_args()
    gate = args.gate.resolve() / "tools" / "coverage_gate.py"
    if not gate.is_file():
        parser.error(f"{gate} not found: pass --gate <checkout of NatPy>")

    # Atomic counters: a condition's sides are differences of counters, which a lost increment would falsify. NDEBUG:
    # an assert is a condition that is never false by design, and the plain build is the one that checks them.
    flags = "-O0 -DNDEBUG -fprofile-instr-generate -fcoverage-mapping -fprofile-update=atomic"
    # Continuous mode keeps the counts of the death tests' processes, which abort. Windows has none; its aborts are the
    # same code as the others'. One file per process and image: joining a file that another one is counting in loses counts.
    continuous = "" if sys.platform == "win32" else "%c"
    if sys.platform == "linux":
        flags += " -mllvm -runtime-counter-relocation"
    subprocess.run(["cmake", "-S", str(ROOT), "-B", str(BUILD), "-G", "Ninja", "-DCMAKE_BUILD_TYPE=None",
                    f"-DCMAKE_CXX_COMPILER={args.cxx}", f"-DCMAKE_CXX_FLAGS={flags}"], check=True)
    subprocess.run(["cmake", "--build", str(BUILD)], check=True)

    profiles = BUILD / "profiles"
    shutil.rmtree(profiles, ignore_errors=True)
    exe = ".exe" if sys.platform == "win32" else ""
    env = {**os.environ, "LLVM_PROFILE_FILE": str(profiles / f"%p-%m{continuous}.profraw")}
    for _ in range(RUNS):
        for test in TESTS:
            subprocess.run([str(BUILD / (test + exe)), *(["--gtest_brief=1"] if "multi" not in test else [])],
                           check=True, env=env)

    images = [path for name in IMAGES for path in (BUILD / "tests" / "multi_image").glob(f"*{name}.*")
              if path.stem.removeprefix("lib") == name and path.suffix in (".so", ".dylib", ".dll")]
    programs = [f"--program={path}={profiles}" for path in [*(BUILD / (test + exe) for test in TESTS), *images]]
    measurement = BUILD / "measurement.json"
    subprocess.run([sys.executable, str(gate), "--root", str(ROOT), "measure", *programs, "--headers", "sgcl",
                    "--cxx", args.cxx, "--out", str(measurement)], check=True)
    shutil.rmtree(profiles)
    if args.command == "measure":
        return 0
    out = ["--out", str(BUILD / "coverage")] if args.command == "check" else []
    return subprocess.run([sys.executable, str(gate), "--root", str(ROOT), args.command, str(measurement), *out]).returncode


if __name__ == "__main__":
    sys.exit(main())
