"""Launch real bundled IWADs on disposable terminals with sound disabled."""
import os
from pathlib import Path
import tempfile
import unittest

from test_runtime import ENTER, GAME, LEAVE, Terminal, WADS


class BundledGameTests(unittest.TestCase):
    def check_launch(self, wad, status, *options):
        args = [GAME, "-iwad", WADS / wad, "-nosound", *options]
        with tempfile.TemporaryDirectory() as home, Terminal(Path(home), args) as game:
            title = f"\033]2;iDRex · {status}".encode()
            frame = b"\033[?2026l"
            game.wait(lambda: title in game.output and frame in game.output)
            frames = game.output.count(frame)
            # A static title transmits only once until input changes the scene.
            game.send(b"\033")
            game.wait(lambda: game.output.count(frame) > frames)
            game.send(b"\x11")
            self.assertEqual(game.finish(), 0)
            self.assertIn(ENTER, game.output)
            self.assertIn(LEAVE, game.output)
            self.assertEqual(game.output.count(b"\033[?2026h"), game.output.count(frame))

    def check_game(self, wad, title, *levels):
        if not (WADS / wad).is_file():
            if os.environ.get("IDREX_REQUIRE_BUNDLED") == "1":
                self.fail(f"Missing bundled game {WADS / wad}")
            self.skipTest(f"run make bundled-wads for {wad}")
        with self.subTest(game=wad, screen="title"):
            self.check_launch(wad, title + "\a")
        for level in levels:
            with self.subTest(game=wad, level=level):
                warp = (1, 1) if level == "E1M1" else (int(level[-2:]),)
                self.check_launch(wad, f"{level} · 100 HP", "-warp", *warp)

    def test_doom_shareware(self):
        self.check_game("doom1.wad", "DOOM Shareware", "E1M1")

    def test_freedoom_phase_1(self):
        self.check_game("freedoom1.wad", "Freedoom: Phase 1", "E1M1")

    def test_freedoom_phase_2(self):
        self.check_game("freedoom2.wad", "Freedoom: Phase 2", "MAP01")

    def test_freedm(self):
        self.check_game("freedm.wad", "FreeDM", "MAP01")

    def test_hacx_without_doom_music(self):
        # The title and each level request different, absent Doom II music lumps.
        self.check_game("hacx.wad", "Hacx", "MAP01", "MAP02")
