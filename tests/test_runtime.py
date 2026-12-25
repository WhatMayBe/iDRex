"""Exercise the real executables on disposable POSIX terminals, with audio off."""
import base64
import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import select
import signal
import socket
import struct
import tempfile
import termios
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
WADS = Path(os.environ.get("IDREX_TEST_WADS", ROOT / "wads")).resolve()
GAME = ROOT / "idrex"
BENCH = ROOT / "rex_gfx_bench"
ENTER = b"\x1b[?1049h"
LEAVE = b"\x1b[?1049l"


def key(char):
    code = ord(char)
    return f"\033[{code};1:1u\033[{code};1:3u".encode()


class Terminal:
    def __init__(self, home, args, log=True, env=None):
        self.log = home / "session.log" if log else None
        self.code = None
        self.output = bytearray()
        if self.log:
            self.log.write_bytes(b"")
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            os.chdir(home)
            for var in ("IDREX_WAD_DIR", "DOOMWADDIR", "DOOMWADPATH", "IDREX_LOG_FILE"):
                os.environ.pop(var, None)
            os.environ.update(HOME=str(home), XDG_DATA_HOME=str(home / "data"))
            os.environ.update(env or {})
            if self.log:
                with self.log.open("wb") as f:
                    os.dup2(f.fileno(), 2)
            fcntl.ioctl(1, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 80, 800, 480))
            os.execv(args[0], [str(v) for v in args])

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        if self.code is None:
            os.kill(self.pid, signal.SIGKILL)
        os.close(self.fd)
        if self.code is None:
            os.waitpid(self.pid, 0)

    def send(self, data):
        os.write(self.fd, data)

    def _read(self, wait):
        if select.select([self.fd], [], [], wait)[0]:
            try:
                chunk = os.read(self.fd, 65536)
            except OSError as err:
                if err.errno != errno.EIO:
                    raise
                chunk = b""
            self.output.extend(chunk)
            return bool(chunk)
        return False

    def poll(self, drain=True):
        if self.code is not None:
            return
        if drain:
            self._read(0.01)
        else:
            time.sleep(0.01)
        pid, status = os.waitpid(self.pid, os.WNOHANG)
        if pid:
            self.code = os.waitstatus_to_exitcode(status)
            while self._read(0):
                pass

    def pump(self, seconds):
        end = time.monotonic() + seconds
        while self.code is None and time.monotonic() < end:
            self.poll()

    def wait(self, condition, timeout=5, drain=True):
        end = time.monotonic() + timeout
        while not condition():
            if self.code is not None or time.monotonic() >= end:
                tail = self.log.read_bytes()[-500:] if self.log else self.output[-250:]
                raise AssertionError(f"PTY condition failed, exit={self.code}, tail={tail!r}")
            self.poll(drain)

    def finish(self):
        self.wait(lambda: self.code is not None)
        return self.code


class RuntimeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)

    def test_older_host_launches_without_audio_flags(self):
        lua = (ROOT / "rex/idrex.lua").read_text()
        launch = re.search(r"local launch_script = \[\[(.*?)\]\]", lua, re.S)[1]
        stub = self.home / ".local/bin/idrex"
        stub.parent.mkdir(parents=True)
        stub.write_text("#!/bin/sh\nif [ \"$1\" = --rex-help ]; then echo 'old help';"
                        " else printf '%s\\n' \"$@\" > \"$HOME/argv\"; fi\n")
        stub.chmod(0o755)
        for flags in (["--audio", "--audio-pcm-port", "19930", "--audio-ws-port", "0"],
                      ["--audio-open"]):
            args = ["/bin/sh", "-c", launch, "_", "idrex", "", "freedoom1.wad",
                    "--fps", "25", *flags, "-file", "one mod.wad", "two.wad"]
            with self.subTest(flags=flags), Terminal(self.home, args) as t:
                t.wait(lambda: b"Press Enter" in t.output)
                t.send(b"\n")
                self.assertEqual(t.finish(), 0)
                self.assertEqual((self.home / "argv").read_text().splitlines(),
                                 ["--fps", "25", "-file", "one mod.wad", "two.wad",
                                  "-iwad", "freedoom1.wad"])

    def test_missing_iwad_visible_after_terminal_restore(self):
        with Terminal(self.home, [GAME, "-iwad", "missing.wad", "-nogui"], log=False) as t:
            self.assertNotEqual(t.finish(), 0)
            self.assertIn(LEAVE, t.output)
            self.assertIn(b"missing.wad", t.output.split(LEAVE)[-1])

    def test_quit_works_when_output_is_stalled(self):
        with Terminal(self.home, [BENCH, "--no-zlib"]) as t:
            t.wait(lambda: b"[bench] start" in t.log.read_bytes(), drain=False)
            time.sleep(0.10)
            t.send(b"\x11")
            # macOS can wait for the PTY to drain during process exit. The
            # summary is written by the game loop before terminal teardown.
            t.wait(lambda: b"SUMMARY" in t.log.read_bytes(), timeout=1.0, drain=False)
            self.assertEqual(t.finish(), 0)

    def test_partial_frame_recovers_without_interleaving(self):
        with Terminal(self.home, [BENCH, "--no-zlib", "--fps", "20"]) as t:
            t.wait(lambda: b"[bench] start" in t.log.read_bytes(), drain=False)
            time.sleep(0.22)
            t.pump(0.25)
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
            frames = t.output.split(b"\x1b[?2026h")[1:]
            self.assertGreaterEqual(len(frames), 2)
            for frame in frames:
                body, end, _ = frame.partition(b"\x1b[?2026l")
                self.assertTrue(end)
                chunks = re.findall(rb"\x1b_G[^;]*?m=([01]);([A-Za-z0-9+/=]+)\x1b\\", body)
                self.assertTrue(chunks)
                self.assertEqual(b"".join(m for m, _ in chunks), b"1" * (len(chunks) - 1) + b"0")
                pixels = base64.b64decode(b"".join(s for _, s in chunks), validate=True)
                self.assertEqual(len(pixels), 320 * 200 * 3)

    def test_short_session(self):
        with Terminal(self.home, [BENCH, "--duration", "0.20"]) as t:
            self.assertEqual(t.finish(), 0)
            self.assertIn(ENTER, t.output)
            self.assertIn(LEAVE, t.output)
            self.assertIn(b"SUMMARY", t.log.read_bytes())
            self.assertGreater(t.output.count(b"\x1b[?2026h"), 0)
            self.assertEqual(t.output.count(b"\x1b[?2026h"), t.output.count(b"\x1b[?2026l"))


@unittest.skipUnless(all((WADS / f"freedoom{n}.wad").is_file() for n in (1, 2)),
                     "set IDREX_TEST_WADS to a directory with both Freedoom IWADs")
class SaveTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)

    def save(self, name='', game=1, extra=(), *, sequence=None):
        args = [GAME, "-iwad", WADS / f"freedoom{game}.wad", "-nosound", "-nogui",
                "-nomonsters", "-warp", "1"]
        if game == 1:
            args.append("1")
        with Terminal(self.home, args + list(extra)) as t:
            t.wait(lambda: b"I_InitGraphics: Auto-scaling" in t.log.read_bytes())
            t.pump(0.85)
            t.send(b"\033[12;1:1~\033[12;1:3~")  # F2
            t.pump(0.18)
            if sequence is not None:
                t.send(sequence)
                t.pump(0.85)
            else:
                t.send(key("\r"))
                t.pump(0.18)
                for c in name:
                    t.send(key(c))
                    t.pump(0.065)
                t.send(key("\r"))
                t.pump(0.45)
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
            self.assertIn(LEAVE, t.output)

    def titles(self):
        return sorted(p.read_bytes()[:24].split(b"\0")[0]
                      for p in self.home.rglob("doomsav0.dsg"))

    def test_browser_launch_uses_selected_loopback_port(self):
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            port = listener.getsockname()[1]
        stub = self.home / "rex"
        stub.write_text("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$HOME/open-args\"\n")
        stub.chmod(0o755)
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "--audio-open",
                "--audio-pcm-port", "0", "--audio-ws-port", str(port)]
        with Terminal(self.home, args, env={"PATH": str(self.home)}) as t:
            result = self.home / "open-args"
            t.wait(lambda: result.exists() and result.stat().st_size)
            self.assertEqual(result.read_text().splitlines(), ["open", f"http://127.0.0.1:{port}"])
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_save_names_preserve_action_keys_and_spaces(self):
        self.save("save 1")
        self.assertEqual(self.titles(), [b"SAVE 1"])

    def test_first_letter_overlaps_enter(self):
        sequence = b"\033[13;1:1u" + key("s") + b"\033[13;1:3u"
        self.save(sequence=sequence + b"".join(key(c) for c in "afe fee\r"))
        self.assertEqual(self.titles(), [b"SAFE FEE"])

    def test_plain_text_and_enter_in_one_read(self):
        self.save(sequence=b"\rsafe fee\r")
        self.assertEqual(self.titles(), [b"SAFE FEE"])

    def test_same_slot_different_games(self):
        self.save("1", 1)
        self.save("2", 2)
        self.assertEqual(self.titles(), [b"1", b"2"])

    def test_explicit_legacy_save_directory(self):
        self.save("one", extra=["--save-dir", ".savegame"])
        self.assertTrue((self.home / ".savegame/doomsav0.dsg").is_file())
        self.assertEqual(self.titles(), [b"ONE"])

    def test_ordered_mods_and_legacy_saves(self):
        old = self.home / ".savegame"
        old.mkdir()
        slot = old / "doomsav0.dsg"
        slot.write_bytes(b"OLD".ljust(24, b"\0"))
        mods = []
        for c in ("a", "b"):
            path = self.home / (c + ".wad")
            # Two one-lump mods with identical layouts and different contents.
            path.write_bytes(struct.pack("<4sIIcII8s", b"PWAD", 1, 13, c.encode(), 12, 1, b"IDRTEST"))
            mods.append(path)
        self.save("1", extra=["-file", *mods])
        self.save("2", extra=["-file", *reversed(mods)])
        self.assertEqual(self.titles(), [b"1", b"2", b"OLD"])
        self.assertEqual(slot.read_bytes(), b"OLD".ljust(24, b"\0"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
