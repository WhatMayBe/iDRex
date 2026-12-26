"""Exercise bundled games and real saves on disposable terminals with sound disabled."""
import os
from pathlib import Path
import re
import struct
import tempfile
import unittest

from test_runtime import ENTER, GAME, LEAVE, Terminal, WADS, saw_title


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

    def require_game(self, wad):
        if not (WADS / wad).is_file():
            if os.environ.get("IDREX_REQUIRE_BUNDLED") == "1":
                self.fail(f"Missing bundled game {WADS / wad}")
            self.skipTest(f"run make bundled-wads for {wad}")

    @staticmethod
    def warp(level):
        return (int(level[1]), int(level[3])) if level.startswith("E") else (int(level[-2:]),)

    @staticmethod
    def all_maps(wad):
        # Read just the lump directory of the verified bundle.
        with (WADS / wad).open("rb") as data:
            _, count, offset = struct.unpack("<4sII", data.read(12))
            data.seek(offset)
            names = (name.rstrip(b"\0") for _, _, name in
                     struct.iter_unpack("<II8s", data.read(count * 16)))
            return [name.decode("ascii") for name in names if re.fullmatch(rb"MAP\d\d|E\dM\d", name)]

    def check_game(self, wad, title, *levels, large=()):
        self.require_game(wad)
        with self.subTest(game=wad, screen="title"):
            self.check_launch(wad, title + "\a")
        for level in levels:
            with self.subTest(game=wad, level=level):
                self.check_launch(wad, f"{level} · 100 HP", "-warp", *self.warp(level))
        targets = (levels[0], *large)
        if os.environ.get("IDREX_ALL_MAPS") == "1":
            maps = self.all_maps(wad)
            self.assertTrue(set(targets).issubset(maps), f"Missing regression maps in {wad}")
            targets = maps
            print(f"\nChecking {len(maps)} maps in {wad}", flush=True)
        for level in targets:
            with self.subTest(game=wad, level=level, action="save and reload"):
                size = self.save_and_reload(wad, level)
                if level in large:
                    self.assertGreater(size, 176 * 1024)

    def save_and_reload(self, wad, level):
        args = [GAME, "-iwad", WADS / wad, "-nosound", "-nogui"]
        title = f"\033]2;iDRex · {level} · ".encode()
        with tempfile.TemporaryDirectory() as folder:
            home = Path(folder)
            with Terminal(home, [*args, "-skill", 3, "-warp", *self.warp(level)]) as game:
                game.wait(lambda: title in game.output and b" HP" in game.output)
                game.pump(0.6)
                start_menu = len(game.output)
                game.send(b"\033[12;1:1~\033[12;1:3~")  # F2
                game.wait(lambda: saw_title(game.output, f"{level} · Menu", start_menu))
                game.send(b"\rs\r")
                game.wait(lambda: any(home.rglob("doomsav0.dsg")) or
                          b"Save failed" in game.log.read_bytes())
                self.assertNotIn(b"Save failed", game.log.read_bytes()[-500:])
                game.send(b"\x11")
                self.assertEqual(game.finish(), 0)
                self.assertIn(LEAVE, game.output)
            slot, = home.rglob("doomsav0.dsg")
            with slot.open("rb") as save:
                self.assertEqual(save.read(2), b"S\0")
            # Deliberately omit -warp here. Only the saved game can select the map.
            with Terminal(home, [*args, "-loadgame", 0]) as game:
                game.wait(lambda: title in game.output and b" HP" in game.output)
                game.send(b"\x11")
                self.assertEqual(game.finish(), 0)
                self.assertIn(LEAVE, game.output)
            return slot.stat().st_size

    def test_doom_shareware(self):
        self.check_game("doom1.wad", "DOOM Shareware", "E1M1")

    def test_freedoom_phase_1(self):
        self.check_game("freedoom1.wad", "Freedoom: Phase 1", "E1M1",
                        large=("E1M7", "E2M9", "E3M3", "E3M9", "E4M2", "E4M7", "E4M9"))

    def test_freedoom_phase_2(self):
        self.check_game("freedoom2.wad", "Freedoom: Phase 2", "MAP01",
                        large=("MAP11", "MAP12", "MAP15", "MAP28"))

    def test_freedm(self):
        self.check_game("freedm.wad", "FreeDM", "MAP01")

    def test_hacx_without_doom_music(self):
        # The title and each level request different, absent Doom II music lumps.
        self.check_game("hacx.wad", "Hacx", "MAP01", "MAP02")
