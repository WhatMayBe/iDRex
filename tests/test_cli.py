"""CLI paths that must run without touching the terminal or a game."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CommandLineTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name).resolve()
        data_dir = self.home / "custom data"
        self.env = dict(os.environ, HOME=str(self.home), XDG_DATA_HOME=str(data_dir),
                        DOOMWADDIR=str(self.home / "mods"), IDREX_WAD_DIR=str(self.home / "mods"))

    def command(self, program, *args):
        return subprocess.run([ROOT / program, *args], cwd=self.home, env=self.env,
                              capture_output=True, text=True, timeout=3, start_new_session=True)

    def test_binaries_identify_the_same_build_without_a_terminal(self):
        programs = ["idrex", "rex_gfx_bench"]
        if (ROOT / "idrex_audio").is_file():
            programs.append("idrex_audio")
        versions = set()
        for name in programs:
            with self.subTest(name=name):
                result = self.command(name, "--version")
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stderr, "")
                binary, version, *_ = result.stdout.split()
                self.assertEqual(binary, name)
                self.assertRegex(version, r"^\d+\.\d+\.\d+(-[a-z0-9.-]+)?(\+g[0-9a-f]{12,64}(\.dirty)?)?$")
                flag = "--rex-help" if name == "idrex" else "--help"
                self.assertIn(f"{name} {version}", self.command(name, flag).stderr)
                versions.add(version)
        self.assertEqual(len(versions), 1)

    def test_wad_listing_uses_headers_and_real_paths(self):
        games = {
            "mods/Unknown.WaD": "IWAD",
            "wads/DOOM2.WAD": "PWAD",
            "custom data/idrex/pwads/base game.wad": "IWAD",
            ".local/share/idrex/wads/my mod.wad": "PWAD",
            "wads/broken.wad": "DATA",
            "wads/other.dat": "IWAD",
        }
        for name, kind in games.items():
            game = self.home / name
            game.parent.mkdir(parents=True, exist_ok=True)
            game.write_bytes(struct.pack("<4sII", kind.encode(), 0, 12))
        (self.home / "wads/truncated.wad").write_bytes(struct.pack("<4sII", b"IWAD", 10, 12))
        result = self.command("idrex", "--list-wads")
        self.assertEqual(result.returncode, 0, result.stderr)
        entries = [line for line in result.stdout.splitlines() if str(self.home) in line]
        self.assertCountEqual(entries, [f"{kind}\t{self.home / name}" for name, kind in games.items()
                                         if kind != "DATA" and name.lower().endswith(".wad")])

    def test_automatic_selection_requires_a_compatible_base(self):
        mods = self.home / "mods"
        mods.mkdir()
        for name, kind, marker in (("doom2.wad", b"IWAD", b"MAP01"),
                                   ("episode.wad", b"PWAD", b"E1M2"),
                                   ("numbered.wad", b"PWAD", b"MAP02")):
            (mods / name).write_bytes(struct.pack("<4sIIII8s", kind, 1, 12, 12, 0, marker))
        # A host with a system-wide game may actually have a good match.
        others = [line for line in self.command("idrex", "--list-wads").stdout.splitlines()
                  if line.startswith("IWAD") and str(mods) not in line]
        if not others:
            result = self.command("idrex", "-file", "episode.wad")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("no compatible ExMy", result.stderr)
            self.assertNotIn("/dev/tty", result.stderr)
        result = self.command("idrex", "-file", "episode.wad", "numbered.wad")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("mix ExMy and MAPxx", result.stderr)
        self.assertIn("-iwad", result.stderr)

    def test_invalid_options_fail_before_opening_terminal(self):
        cases = [
            ("idrex", "--fps"), ("idrex", "--fps", "30fps"),
            ("idrex", "--save-dir"), ("idrex", "-iwad"), ("idrex", "-file", "-warp"),
            ("idrex", "-loadgame"), ("idrex", "-loadgame", "s"), ("idrex", "-loadgame", "-1"),
            ("idrex", "-loadgame", "0oops"), ("idrex", "-loadgame", "999999999999"),
            ("idrex", "--audio-pcm-port", "-1"), ("idrex", "--audio-ws-port", "auto"),
            ("idrex", "--audio-pcm-port", "65536"), ("idrex", "--audio-ws-port", "-1"),
            ("idrex", "--audio-open", "--audio-ws-port", "0"),
            ("rex_gfx_bench", "--fps", "0"), ("rex_gfx_bench", "--duration", "NaN"),
            ("rex_gfx_bench", "--burst", "abc"), ("rex_gfx_bench", "--adaptive", "--burst"),
        ]
        if (ROOT / "idrex_audio").exists():
            cases.extend([("idrex_audio", "--connect-timeout", "inf"),
                          ("idrex_audio", "--buffer-ms", "5"), ("idrex_audio", "--port", "0")])
        for program, option, *values in cases:
            with self.subTest(program=program, option=option, values=values):
                result = self.command(program, option, *values)
                self.assertGreater(result.returncode, 0)
                self.assertIn(option, result.stderr)
                self.assertNotIn("/dev/tty", result.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=2)
