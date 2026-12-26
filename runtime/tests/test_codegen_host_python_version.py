#!/usr/bin/env python3
"""Regression: on macOS and Linux the setup host takes a Python that can run
the tools (3.11 or newer, for tomllib), not just any python3.

macOS's own /usr/bin/python3 is 3.9. With cmake and ninja installed beside it
the setup called the machine ready, then generate stopped with "No module named
'tomllib'". This compiles the host translation unit into a probe and gives it a
PATH of small stand-ins.
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_codegen_host_disc_cfg_handoff import ROOT, find_recomp_ui

PROBE = """
#include "psxrecomp_codegen_host.c"
const uint32_t psx_bios_builtin_registry_count = 1;
int recomp_launcher_relaunch_exe(char* o, size_t c) { (void)o; (void)c; return 0; }
int main(void) {
    char python[1200] = "";
    int found = find_python(python, sizeof(python));
    printf("%d %d %s\\n", host_system_toolchain_ready(), found, found ? python : "-");
    return 0;
}
"""


def main() -> int:
    if os.name == "nt":
        print("SKIP: Windows brings its own Python")
        return 0
    ui = find_recomp_ui()
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if ui is None or cc is None:
        print("SKIP: needs recomp-ui (RECOMP_UI_ROOT) and a C compiler")
        return 0
    failures = 0
    with tempfile.TemporaryDirectory() as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "probe.c").write_text(PROBE, encoding="utf-8")
        exe = tmp / "probe"
        build = subprocess.run(
            [cc, "-std=gnu11", "-o", str(exe), str(tmp / "probe.c"),
             '-DPSX_SETUP_BIOS_STEMS="SCPH1001"',
             '-DPSX_SETUP_FRAMEWORK_REL="psxrecomp"',
             "-I", str(ROOT / "host"), "-I", str(ROOT / "runtime" / "include"),
             "-I", str(ui / "src"), "-I", str(ui / "src" / "common")],
            capture_output=True, text=True, encoding="utf-8", errors="replace")
        if build.returncode != 0:
            print("FAIL: could not build probe\n" + build.stderr[-2000:])
            return 1

        # stand-in name -> its Python version; expected answer: ready, found, name
        cases = [
            ({"python3": 9}, "0 0 -", "Python 3.9 alone is not enough"),
            ({"python3": 10}, "0 0 -", "Python 3.10 alone is not enough"),
            ({"python3": 11}, "1 1 python3", "Python 3.11 is enough"),
            ({"python3": 9, "python3.12": 12}, "1 1 python3.12", "a newer one beside an old python3 is found"),
            ({"python3": 14, "python3.12": 12}, "1 1 python3", "python3 comes first when it is new enough"),
            ({}, "0 0 -", "no Python at all"),
        ]
        for index, (pythons, expected, why) in enumerate(cases):
            bin_dir = tmp / f"bin{index}"
            bin_dir.mkdir()

            def stand_in(name: str, body: str) -> None:
                path = bin_dir / name
                path.write_text("#!/bin/sh\n" + body + "\n", encoding="utf-8")
                path.chmod(0o755)

            for name in ("cmake", "ninja", "cc", "c++", "xcode-select"):
                stand_in(name, "exit 0")
            for name, minor in pythons.items():
                # Answers --version, and the question as that version would.
                stand_in(name, 'case "$1" in -c) case "$2" in *"(3, 11)"*) '
                         f"exit {0 if minor >= 11 else 1};; esac;; esac; exit 0")
            env = {"PATH": str(bin_dir), "HOME": str(tmp)}
            run = subprocess.run([str(exe)], env=env, cwd=tmp, capture_output=True, text=True)
            got = run.stdout.strip()
            ok = run.returncode == 0 and got == expected
            failures += not ok
            print(("ok: " if ok else "FAIL: ") + why + ("" if ok else f"\n  expected {expected!r}, got {got!r} rc={run.returncode}"))
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
