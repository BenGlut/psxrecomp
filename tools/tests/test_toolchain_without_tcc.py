"""stage_toolchain on Linux when the tcc source cannot be fetched: a player who has a compiler still gets everything
the runtime needs to compile the game's code; a packager still gets an error. No download, no compiler runs."""
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT), str(ROOT / 'tools')]
import psxrecomp_cli as cli  # noqa: E402
import release_stage as rs  # noqa: E402


class ToolchainWithoutTcc(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.t = Path(self.tmp.name)
        self.emitters = self.t / 'emitters'
        self.emitters.mkdir()
        for name in ('psxrecomp-game', 'psxrecomp-bios'):
            (self.emitters / name).write_text('#!/bin/sh\n')
        py = self.t / 'python' / 'bin'
        py.mkdir(parents=True)
        (py / 'python3').write_text('#!/bin/sh\n')
        self.archive = self.t / 'python.tar.gz'
        with tarfile.open(self.archive, 'w:gz') as tar:
            tar.add(self.t / 'python', 'python')
        self.log = []
        for p in (mock.patch.object(rs, 'get_pinned_archive', self.fetch),
                  mock.patch.object(rs.co, 'codegen_hash', return_value=1),
                  mock.patch.object(rs, 'host_platform_tag', return_value='linux')):
            p.start()
            self.addCleanup(p.stop)
        self.addCleanup(self.tmp.cleanup)

    def fetch(self, url, sha256, destination, retries=4, log=print):
        if 'tcc' in url:
            raise rs.StageError('could not fetch ' + url)
        return str(self.archive)

    def stage(self, **kw):
        out = self.t / 'game'
        rs.stage_toolchain(str(out), str(self.emitters), str(ROOT / 'tools'), str(ROOT / 'runtime' / 'include'),
                           str(self.t / 'dl'), log=self.log.append, **kw)
        return out / 'overlay_toolchain'

    def test_player_keeps_the_rest(self):
        tk = self.stage(tcc_optional=True)
        for rel in ('python/bin/python3', 'psxrecomp-game', 'compile_overlays.py',
                    'include/overlay_dispatch_preamble.c.inc', 'bios/SCPH1001.toml'):
            self.assertTrue((tk / rel).is_file(), rel)
        self.assertFalse((tk / 'tcc').exists())
        self.assertTrue(any('tcc not staged' in line for line in self.log), self.log)

    def test_packager_is_told(self):
        with self.assertRaises(rs.StageError):
            self.stage()

    def product(self, compiler):
        exe_dir = self.t / 'game'
        exe_dir.mkdir()
        progress = mock.Mock()
        with mock.patch.object(cli, 'framework_root', return_value=ROOT), \
             mock.patch.object(cli, 'find_psxrecomp_game', return_value=self.emitters / 'psxrecomp-game'), \
             mock.patch.object(cli, 'overlay_compiler', return_value=compiler):
            return exe_dir, cli.stage_overlay_toolchain_for_product(self.t, exe_dir, progress)

    def test_set_up_with_gcc(self):
        exe_dir, tk = self.product(Path('/usr/bin/gcc'))
        self.assertEqual((tk / 'compiler.txt').read_text().strip(), str(Path('/usr/bin/gcc')))
        self.assertTrue((tk / 'compile_overlays.py').is_file())
        self.assertFalse((exe_dir / 'overlay_toolchain_error.txt').exists())

    def test_set_up_without_a_compiler_leaves_the_reason(self):
        exe_dir, tk = self.product(None)
        self.assertIsNone(tk)
        self.assertIn('could not fetch', (exe_dir / 'overlay_toolchain_error.txt').read_text())


if __name__ == '__main__':
    unittest.main()
