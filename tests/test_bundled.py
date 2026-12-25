"""Launch real bundled IWADs on disposable terminals with sound disabled."""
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

    @unittest.skipUnless((WADS / "hacx.wad").is_file(), "run make bundled-wads for Hacx")
    def test_hacx_without_doom_music(self):
        # The title and each level request different, absent Doom II music lumps.
        for level in (None, 1, 2):
            with self.subTest(level=level):
                if level is None:
                    self.check_launch("hacx.wad", "Hacx")
                else:
                    self.check_launch("hacx.wad", f"MAP{level:02} · 100 HP", "-warp", level)
