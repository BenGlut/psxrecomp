"""The Windows setup refuses a folder it cannot build in, and its failures name the first error.

GrandTheftAutoRecomp issue 1: the window said only "emitters cmake configure failed (exit 1)". Measured on Windows 11:
a game folder of 74 characters or with [ ] in it stops there, as does a stray CFLAGS variable. A folder over 70
characters now builds in the short layout, up to 128.
"""
import argparse
import importlib.util
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))
spec = importlib.util.spec_from_file_location("psxrecomp_cli_windows_folder", ROOT / "psxrecomp_cli.py")
cli = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = cli
spec.loader.exec_module(cli)


def folder(length: int) -> str:
    return "C:\\" + "a" * (length - 3)


class FolderTest(unittest.TestCase):
    def test_measured_lengths(self):
        self.assertEqual(cli.windows_folder_problem(folder(128), False), "")
        self.assertIn("129 characters long (128 at most)", cli.windows_folder_problem(folder(129), False))

    def test_long_folders_get_the_short_layout(self):
        with patch.object(cli.sys, "platform", "win32"):
            self.assertFalse(cli.windows_short_layout(folder(70)))
            self.assertEqual(cli._short_layout_args(folder(70)), [])
            self.assertTrue(cli.windows_short_layout(folder(71)))
            self.assertEqual(cli._short_layout_args(folder(71)), ["-DCMAKE_POLICY_DEFAULT_CMP0168=NEW"])
        with patch.object(cli.sys, "platform", "linux"):
            self.assertFalse(cli.windows_short_layout(folder(200)))

    def test_long_paths_setting_is_trusted(self):
        self.assertEqual(cli.windows_folder_problem(folder(200), True), "")

    def test_signs(self):
        for bad in ("C:\\GTA [PAL]", "C:\\GTA; 1"):
            self.assertIn("[ ] or ;", cli.windows_folder_problem(bad, True))
        self.assertEqual(cli.windows_folder_problem("C:\\Jeux vidéo\\GTA (En,Fr) & co!", False), "")

    def test_only_windows_builds_are_checked(self):
        args = argparse.Namespace(command="generate", project_root=".", config=None)
        with patch.object(cli.sys, "platform", "linux"), patch.dict(os.environ, {"CFLAGS": "-O2"}):
            self.assertEqual(cli._prepare_windows_build(args), "")
            self.assertEqual(os.environ["CFLAGS"], "-O2")
        with patch.object(cli.sys, "platform", "win32"), patch.dict(os.environ, {"CFLAGS": "/O2"}):
            cli._prepare_windows_build(args)
            self.assertNotIn("CFLAGS", os.environ)


class FirstErrorTest(unittest.TestCase):
    def test_compiler_line_wins(self):
        out = "-- ok\nCMake Error at x.cmake:67 (message):\n  The C compiler\nclang: error: no such file: '/O2'\n"
        self.assertEqual(cli.first_error_line(out), "clang: error: no such file: '/O2'")

    def test_cmake_message(self):
        out = "CMake Error at C:/g/CMakeLists.txt:54 (message):\n  needs the miniz target\n"
        self.assertEqual(cli.first_error_line(out), "needs the miniz target")

    def test_game_folder_is_not_repeated(self):
        out = "ninja: error: Stat(C:/Users/me/GTA/psxrecomp/x): Filename longer than 260 characters\n"
        line = cli.first_error_line(out, "C:\\Users\\me\\GTA")
        self.assertEqual(line, "ninja: error: Stat(<game folder>/psxrecomp/x): Filename longer than 260 characters")

    def test_nothing_found(self):
        self.assertEqual(cli.first_error_line("-- Configuring done\n"), "")


if __name__ == "__main__":
    unittest.main()
