#!/usr/bin/env python3
"""Regression: the setup wizard asks only for the discs its program boots.

A set can be several programs, one per disc ([game] program_discs). The runtime
listed only the program's own discs, but the setup host listed the whole set:
the wizard said "1 of 2 located - all discs are required" to a player who had
the only disc that program needs. This compiles the host translation unit into
a probe and prints the roster it publishes.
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
int main(int argc, char** argv) {
    int i;
    if (argc != 2) return 2;
    snprintf(g_game_toml, sizeof(g_game_toml), "%s", argv[1]);
    load_game_toml_disc_roster();
    printf("%d", g_program_subset);
    for (i = 0; i < g_num_discs; ++i)
        printf(" %d:%s", g_disc_roster[i].number, g_disc_roster[i].path);
    return 0;
}
"""

THREE = '[game]\ndiscs = ["/a.cue", "/b.cue", "/c.cue"]\n'
CASES = [
    ("no program_discs: the whole set", THREE, "0 1:/a.cue 2:/b.cue 3:/c.cue"),
    ("every disc named: the whole set", THREE + "program_discs = [1, 2, 3]\n",
     "0 1:/a.cue 2:/b.cue 3:/c.cue"),
    ("a program of one disc: the one-image layout", THREE + "program_discs = [2]\n", "1"),
    ("a program of two discs: those two", THREE + "program_discs = [2, 3]  # not 1\n",
     "1 1:/b.cue 2:/c.cue"),
    ("the key before discs, over two lines",
     '[game]\nprogram_discs = [\n  1, 3 ]\ndiscs = ["/a.cue", "/b.cue", "/c.cue"]\n',
     "1 1:/a.cue 2:/c.cue"),
    ("the key in another section is not ours", THREE + "[other]\nprogram_discs = [1]\n",
     "0 1:/a.cue 2:/b.cue 3:/c.cue"),
]


def main() -> int:
    ui = find_recomp_ui()
    cc = os.environ.get("CC") or shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if ui is None or cc is None:
        print("SKIP: needs recomp-ui (RECOMP_UI_ROOT) and a C compiler")
        return 0
    failures = 0
    with tempfile.TemporaryDirectory() as tmp_name:
        tmp = Path(tmp_name)
        (tmp / "probe.c").write_text(PROBE, encoding="utf-8")
        exe = tmp / ("probe.exe" if os.name == "nt" else "probe")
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
        for why, toml, expected in CASES:
            (tmp / "game.toml").write_text(toml, encoding="utf-8")
            run = subprocess.run([str(exe), str(tmp / "game.toml")], capture_output=True,
                                 text=True, encoding="utf-8", errors="replace")
            ok = run.returncode == 0 and run.stdout == expected
            failures += not ok
            print(("ok: " if ok else "FAIL: ") + why
                  + ("" if ok else "\n  expected=%r got=%r" % (expected, run.stdout)))
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
