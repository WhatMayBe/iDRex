"""Exercise fresh parallel installs offline in a disposable checkout and HOME."""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / "third_party/doomgeneric"
WADS = ("doom1.wad", "freedoom1.wad", "freedoom2.wad", "freedm.wad", "hacx.wad")


class BuildTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name) / "source tree"
        self.repo.mkdir()
        for directory in ("scripts", "src", "rex", "web"):
            shutil.copytree(ROOT / directory, self.repo / directory)
        shutil.copy(ROOT / "Makefile", self.repo)
        self.home = Path(tmp.name) / "empty home"
        self.home.mkdir()
        # Force git to use the exact local source already used for the tests.
        (self.home / ".gitconfig").write_text(
            f'[url "{ENGINE.as_uri()}"]\n\tinsteadOf = https://github.com/ozkl/doomgeneric.git\n')
        self.env = dict(os.environ, HOME=str(self.home), GIT_ALLOW_PROTOCOL="file",
                        GIT_CONFIG_NOSYSTEM="1", MAKEFLAGS="", MFLAGS="")
        self.env.pop("GIT_CONFIG_GLOBAL", None)
        for key in ("PREFIX", "REX_CONFIG_DIR", "BINDIR", "DATADIR"):
            self.env.pop(key, None)
        self.env["PATH"] = str(self.home) + ":" + self.env["PATH"]
        self.wads = self.repo / "wads"
        self.wads.mkdir()
        manifest = []
        for name in WADS:
            blob = b"IWAD" + bytes(8) + name.encode()
            (self.wads / name).write_bytes(blob)
            manifest.append(f"{hashlib.sha256(blob).hexdigest()}  {name}\n")
        (self.repo / "scripts/wads.sha256").write_text("".join(manifest))
        # No network requests from the fixture, even if the downloader changes.
        curl = self.home / "curl"
        curl.write_text('#!/bin/sh\nwhile [ "$1" != "-o" ]; do shift || exit 1; done\n'
                        'cp "$HOME/fake.zip" "$2"\n')
        curl.chmod(0o755)

    def run_make(self, target, success=True):
        result = subprocess.run(
            ["make", "-s", "-j4", target], cwd=self.repo, env=self.env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=120)
        self.assertEqual(result.returncode == 0, success, result.stdout[-1600:])
        return result.stdout

    def test_fresh_parallel_install_and_uninstall(self):
        (self.wads / "private.wad").write_bytes(b"custom")
        self.run_make("install")
        executable = self.home / ".local/bin/idrex"
        data = self.home / ".local/share/idrex"
        self.assertTrue(executable.is_file())
        self.assertTrue((self.home / ".config/rex/idrex.lua").is_file())
        self.assertEqual(sorted(p.name for p in (data / "wads").iterdir()), sorted(WADS))
        self.assertNotIn("[cc]", self.run_make("all"))
        (data / "wads/private.wad").write_bytes(b"game")
        (data / "saves").mkdir()
        (data / "saves/slot").write_bytes(b"save")
        self.run_make("uninstall")
        self.assertFalse(executable.exists())
        self.assertEqual((data / "wads/private.wad").read_bytes(), b"game")
        self.assertEqual((data / "saves/slot").read_bytes(), b"save")

    def test_bad_cached_and_downloaded_data_never_installed(self):
        wad = self.wads / "freedm.wad"
        original = wad.read_bytes()
        wad.write_bytes(b"different")
        self.assertIn("freedm.wad", self.run_make("bundled-wads", success=False))
        self.assertEqual(wad.read_bytes(), b"different")
        wad.unlink()
        for payload in (b"truncated", original):
            with zipfile.ZipFile(self.home / "fake.zip", "w") as archive:
                archive.writestr("freedm/FREEDM.WAD", payload)
            self.run_make("bundled-wads", success=(payload == original))
            self.assertEqual(wad.exists(), payload == original)
        self.assertEqual(wad.read_bytes(), original)

    def test_existing_engine_is_never_replaced(self):
        engine = self.repo / "third_party/doomgeneric"
        engine.mkdir(parents=True)
        marker = engine / "local"
        marker.write_bytes(b"keep")
        self.assertIn("doomgeneric", self.run_make("engine", success=False))
        self.assertEqual(marker.read_bytes(), b"keep")


if __name__ == "__main__":
    unittest.main(verbosity=2)
