"""Exercise the real executables on disposable POSIX terminals, with audio off."""
import base64
import errno
import fcntl
import os
from pathlib import Path
import pty
import re
import resource
import select
import signal
import socket
import struct
import tempfile
import termios
import time
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
WADS = Path(os.environ.get("IDREX_TEST_WADS", ROOT / "wads")).resolve()
GAME = ROOT / "idrex"
BENCH = ROOT / "rex_gfx_bench"
ENTER = b"\x1b[?1049h"
LEAVE = b"\x1b[?1049l"
GAME_TITLE = re.compile("\033]2;iDRex · ([^\033\a]+)\a".encode())


def saw_title(output, summary, start=0):
    """Match a complete OSC 2 title, allowing extra fields such as kill counts."""
    expected = summary.encode()
    return any(m[1] == expected or m[1].startswith(expected + " · ".encode())
               for m in GAME_TITLE.finditer(output, start))


def key(char):
    code = ord(char)
    return f"\033[{code};1:1u\033[{code};1:3u".encode()


def player_loadout(data):
    # The vanilla player record has ready/pending weapon, 9 ownership
    # flags, ammo[4], then maxammo[4]. All are little-endian words.
    ammo = data.index(struct.pack("<4I", 200, 50, 300, 50)) - 4 * 4
    weapon = ammo - (2 + 9) * 4
    return struct.unpack_from("<I", data, weapon)[0], struct.unpack_from("<I", data, ammo)[0]


class Terminal:
    def __init__(self, home, args, log=True, env=None, *, file_limit=None):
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
            if file_limit is not None:
                # Only the child gets short writes. Never fill the test host's disk.
                signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
                resource.setrlimit(resource.RLIMIT_FSIZE, (file_limit, file_limit))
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

    def _read(self, wait, limit=65536):
        if select.select([self.fd], [], [], wait)[0]:
            try:
                chunk = os.read(self.fd, limit)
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

    def pump_limited(self, seconds, kib_per_second):
        """Drain the PTY at a controlled rate without banking idle time."""
        speed = kib_per_second * 1024
        packet = max(1, int(speed * 0.008))
        ready = time.monotonic()
        end = ready + seconds
        while time.monotonic() < end:
            now = time.monotonic()
            if now < ready:
                time.sleep(min(ready, end) - now)
                continue
            before = len(self.output)
            if self._read(0.02, packet):
                ready = max(ready, time.monotonic() - 0.004) + (len(self.output) - before) / speed

    def wait_for_video_recovery(self, cap):
        pattern = rb"\[video\] adaptive target=(\d+) cap=%d " % cap

        def targets():
            return [int(rate) for rate in re.findall(pattern, self.log.read_bytes())]

        limited = targets()
        if not limited or not 0 < limited[-1] < cap:
            raise AssertionError(f"Expected a lower target under load, got {limited}, cap={cap}")
        self.wait(lambda: any(rate > limited[-1] for rate in targets()[len(limited):]), timeout=6)
        if max(targets()) > cap:
            raise AssertionError(f"Exceeded {cap} fps after recovery")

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
    def test_titles_ignore_graphics_and_earlier_states(self):
        # A Kitty frame from E1M2 contained the literal base64 substring 'Menu'.
        playing = "\033]2;iDRex · E1M2 · 100 HP\a".encode()
        output = bytearray(playing)
        start = len(output)
        output.extend(b"\033_Gm=0;PnTCUJmVMenuQsJE\033\\")
        self.assertFalse(saw_title(output, "E1M2 · 100 HP", start))
        self.assertFalse(saw_title(output, "E1M2 · Menu", start))
        output.extend("\033]2;iDRex · E1M2 · Menu".encode())
        self.assertFalse(saw_title(output, "E1M2 · Menu", start))
        output.extend(b"\a")
        self.assertTrue(saw_title(output, "E1M2 · Menu", start))
        output.extend("\033]2;iDRex · E1M2 · 100 HP · 0/97\a".encode())
        self.assertTrue(saw_title(output, "E1M2 · 100 HP", start))

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)

    def launch(self, binary, *extra, run_dir="", wad="", env=None, fake_sleep=False):
        lua = (ROOT / "rex/idrex.lua").read_text()
        launch = re.search(r"local launch_script = \[\[(.*?)\]\]", lua, re.S)[1]
        if fake_sleep:
            launch = 'sleep() { echo "sleep $*"; }\n' + launch
        args = ["/bin/sh", "-c", launch, "_", binary, run_dir, wad, *extra]
        return Terminal(self.home, args, log=False, env=env)

    def test_paired_panes_close_in_both_directions(self):
        stub = self.home / ".local/bin/rex_gfx_bench"
        stub.parent.mkdir(parents=True)
        stub.write_text("#!/bin/sh\ntrap 'exit 0' TERM\necho running >&2\n"
                        "while :; do sleep 0.05; done\n")
        stub.chmod(0o755)
        for close_game in (True, False):
            run = self.home / "paired"
            with self.subTest(close_game=close_game), \
                    self.launch("__log__", run_dir=run) as log, \
                    self.launch("rex_gfx_bench", run_dir=run) as game:
                log.wait(lambda: b"running" in log.output)
                os.kill(game.pid if close_game else log.pid, signal.SIGTERM)
                self.assertEqual(game.finish(), 0)
                self.assertEqual(log.finish(), 0)
                self.assertFalse(run.exists())

    def test_paired_failure_reports_the_error_even_when_log_is_late(self):
        binary = self.home / ".local/bin/idrex"
        binary.parent.mkdir(parents=True)
        binary.symlink_to(GAME)
        for late in (True, False):
            with self.subTest(late=late):
                run = self.home / "pair"

                def fail():
                    with self.launch("idrex", "-file", "missing.wad", run_dir=run) as game:
                        self.assertNotEqual(game.finish(), 0)
                        self.assertIn(b"missing.wad", game.output)

                if late:
                    fail()
                # If the game already exited, verify the polling budget directly.
                # Scheduling 40 external sleeps can exceed the wall-clock guard.
                with self.launch("__log__", run_dir=run, fake_sleep=late) as log:
                    if not late:
                        log.wait(lambda: (run / "log.pid").exists())
                        fail()
                    log.pump(3)
                    if log.code is None:
                        os.kill(log.pid, signal.SIGTERM)
                        log.finish()
                        self.fail("orphaned log pane")
                    self.assertEqual(log.code, 0)
                    if late:
                        self.assertEqual(log.output.splitlines(), [b"sleep 0.05"] * 40)
                self.assertFalse(run.exists())

    def test_host_probe_uses_installed_binary(self):
        binary = self.home / ".local/bin/idrex"
        binary.parent.mkdir(parents=True)
        binary.symlink_to(GAME)
        wad = self.home / "data/idrex/wads/test game.wad"
        wad.parent.mkdir(parents=True)
        wad.write_bytes(struct.pack("<4sII", b"IWAD", 0, 12))
        with self.launch("idrex", "--list-wads") as probe:
            self.assertEqual(probe.finish(), 0)
            self.assertIn(f"IWAD\t{wad.resolve()}".encode(), probe.output)
            self.assertNotIn(ENTER, probe.output)

    def test_older_host_launches_without_audio_flags(self):
        stub = self.home / ".local/bin/idrex"
        stub.parent.mkdir(parents=True)
        stub.write_text("#!/bin/sh\nif [ \"$1\" = --rex-help ]; then echo 'old help';"
                        " else printf '%s\\n' \"$@\" > \"$HOME/argv\"; fi\n")
        stub.chmod(0o755)
        for flags in (["--audio", "--audio-pcm-port", "19930", "--audio-ws-port", "0"],
                      ["--audio-open"]):
            args = ["--fps", "25", *flags, "-file", "one mod.wad", "two.wad", "--adaptive"]
            with self.subTest(flags=flags), self.launch("idrex", *args, wad="freedoom1.wad") as t:
                t.wait(lambda: b"Press Enter" in t.output)
                t.send(b"\n")
                self.assertEqual(t.finish(), 0)
                self.assertEqual((self.home / "argv").read_text().splitlines(),
                                 ["--fps", "25", "-file", "one mod.wad", "two.wad",
                                  "-iwad", "freedoom1.wad"])

    def test_host_without_auto_pcm_offers_silent_play(self):
        stub = self.home / ".local/bin/idrex"
        stub.parent.mkdir(parents=True)
        stub.write_text('#!/bin/sh\nif [ "$1" = --rex-help ]; then echo "--audio --adaptive";'
                        ' else printf "%s\\n" "$@" > "$HOME/argv"; fi\n')
        stub.chmod(0o755)
        with self.launch("idrex", "--audio", "--audio-pcm-port", "auto", "--audio-ws-port",
                         "0", "--adaptive", wad="my game.wad") as game:
            game.wait(lambda: b"Press Enter" in game.output)
            game.send(b"\n")
            self.assertEqual(game.finish(), 0)
            self.assertEqual((self.home / "argv").read_text().splitlines(),
                             ["--adaptive", "-iwad", "my game.wad"])

    def test_older_benchmark_keeps_requested_fixed_rate(self):
        stub = self.home / ".local/bin/rex_gfx_bench"
        stub.parent.mkdir(parents=True)
        stub.write_text("#!/bin/sh\nif [ \"$1\" = --help ]; then echo 'old help';"
                        " else printf '%s\\n' \"$@\" > \"$HOME/argv\"; fi\n")
        stub.chmod(0o755)
        with self.launch("rex_gfx_bench", "--fps", "24", "--adaptive", "--halfblock") as t:
            self.assertEqual(t.finish(), 0)
            self.assertEqual((self.home / "argv").read_text().splitlines(),
                             ["--fps", "24", "--halfblock"])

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
            self.assert_benchmark_frames(t.output, compressed=False)

    def assert_benchmark_frames(self, output, compressed):
        frames = output.split(b"\x1b[?2026h")[1:]
        self.assertGreaterEqual(len(frames), 2)
        for frame in frames:
            body, end, _ = frame.partition(b"\x1b[?2026l")
            self.assertTrue(end)
            chunks = re.findall(rb"\x1b_G[^;]*?m=([01]);([A-Za-z0-9+/=]+)\x1b\\", body)
            self.assertTrue(chunks)
            self.assertEqual(b"".join(m for m, _ in chunks), b"1" * (len(chunks) - 1) + b"0")
            pixels = base64.b64decode(b"".join(s for _, s in chunks), validate=True)
            self.assertEqual(b",o=z," in body, compressed)
            if compressed:
                pixels = zlib.decompress(pixels)
            self.assertEqual(len(pixels), 320 * 200 * 3)

            center = (100 * 320 + 160) * 3
            self.assertEqual(pixels[center:center + 3], b"\xff\x3b\x30")

    def test_adaptive_benchmark_responds_to_a_slow_reader_and_recovers(self):
        with Terminal(self.home, [BENCH, "--adaptive", "--fps", 24]) as t:
            t.wait(lambda: b"[bench] start" in t.log.read_bytes())
            t.pump_limited(1.35, 80)
            t.wait_for_video_recovery(24)
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
            self.assert_benchmark_frames(t.output, compressed=True)

    def test_adaptive_respects_raw_and_halfblock_output(self):
        for mode in ("--no-zlib", "--halfblock"):
            with self.subTest(mode=mode), Terminal(self.home, [BENCH, "--adaptive", mode,
                                                                "--fps", 10, "--duration", 1.35]) as t:
                self.assertEqual(t.finish(), 0)
                self.assertRegex(t.log.read_bytes(), rb"\[video\] adaptive target=\d+ cap=10 zlib=0")
                self.assertNotIn(b",o=z", t.output)
                self.assertEqual(b"\x1b_Ga=T" in t.output, mode == "--no-zlib")

    def test_focus_reporting_and_cleanup(self):
        with Terminal(self.home, [BENCH]) as t:
            t.wait(lambda: ENTER in t.output)
            t.send(b"\033[119;1:1u\033[102;1:1u")
            t.wait(lambda: t.log.read_bytes().count(b"[key] DOWN") == 2)
            t.send(b"\033[O\033[I")
            t.pump(.2)
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
            self.assertEqual(t.log.read_bytes().count(b"[key] UP"), 2)
            self.assertIn(b"\x1b[?1004h", t.output)
            self.assertIn(b"\x1b[?1004l", t.output)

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

    def save(self, name='', game=1, extra=(), *, sequence=None, file_limit=None):
        args = [GAME, "-iwad", WADS / f"freedoom{game}.wad", "-nosound", "-nogui",
                "-nomonsters", "-warp", "1"]
        if game == 1:
            args.append("1")
        with Terminal(self.home, args + list(extra), file_limit=file_limit) as t:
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

        return t.log.read_text(errors="replace")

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
                "--audio-ws-port", str(port)]
        with Terminal(self.home, args, env={"PATH": str(self.home)}) as t:
            result = self.home / "open-args"
            t.wait(lambda: result.exists() and result.stat().st_size)
            self.assertEqual(result.read_text().splitlines(), ["open", f"http://127.0.0.1:{port}"])
            self.assertIn(f"audio=1 (pcm=0 ws={port})", t.log.read_text())
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_parallel_browser_games_open_distinct_listeners(self):
        stub = self.home / "rex"
        stub.write_text('#!/bin/sh\nprintf "%s\\n" "$2" > "$HOME/url"\n')
        stub.chmod(0o755)
        second_home = self.home / "second"
        second_home.mkdir()
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "--audio-open"]
        env = {"PATH": str(self.home)}
        with Terminal(self.home, args, env=env) as first, Terminal(second_home, args, env=env) as second:
            urls = set()
            for game, home in ((first, self.home), (second, second_home)):
                url = home / "url"
                game.wait(lambda: url.exists() and url.stat().st_size)
                address = url.read_text().strip()
                urls.add(address)
                port = int(address.rsplit(":", 1)[1])
                self.assertIn(f"audio=1 (pcm=0 ws={port})", game.log.read_text())
            self.assertEqual(len(urls), 2)
            for game in (first, second):
                game.send(b"\x11")
                self.assertEqual(game.finish(), 0)

    def test_browser_audio_survives_occupied_pcm_port(self):
        stub = self.home / "rex"
        stub.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$HOME/open-args"\n')
        stub.chmod(0o755)
        with socket.socket() as held:
            held.bind(("127.0.0.1", 0))
            held.listen()
            with socket.socket() as web:
                web.bind(("127.0.0.1", 0))
                port = web.getsockname()[1]
            args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "--audio-open",
                    "--audio-pcm-port", held.getsockname()[1], "--audio-ws-port", port]
            with Terminal(self.home, args, env={"PATH": str(self.home)}) as t:
                t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
                t.pump(0.25)
                t.send(b"\x11")
                self.assertEqual(t.finish(), 0)
                self.assertIn(f"audio=1 (pcm=0 ws={port})", t.log.read_text())
                self.assertEqual((self.home / "open-args").read_text().splitlines(),
                                 ["open", f"http://127.0.0.1:{port}"])

    def test_explicit_busy_browser_port_does_not_open_a_different_game(self):
        with socket.socket() as held:
            held.bind(("127.0.0.1", 0))
            held.listen()
            args = [GAME, "--audio-open", "--audio-ws-port", held.getsockname()[1], "-nosound"]
            with Terminal(self.home, args, env={"PATH": str(self.home)}) as t:
                self.assertNotEqual(t.finish(), 0)
                self.assertNotIn(ENTER, t.output)
                self.assertIn("--audio-ws-port", t.log.read_text())

    def test_parallel_native_games_own_distinct_listeners(self):
        second_home = self.home / "second"
        second_home.mkdir()
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "--audio",
                "--audio-pcm-port", "auto", "--audio-ws-port", "0"]
        with Terminal(self.home, args) as first, Terminal(second_home, args) as second:
            ports = []
            for game in (first, second):
                game.wait(lambda: b"I_InitGraphics" in game.log.read_bytes())
                match = re.search(rb"audio=1 \(pcm=(\d+) ws=0\)", game.log.read_bytes())
                self.assertIsNotNone(match)
                port = int(match[1])
                self.assertGreater(port, 0)
                self.assertNotIn(port, ports)
                # The supervisor needs the actual port even on servers that
                # report terminal port inspection as unsupported.
                announcement = f"\033]7501;state=working:app=idrex:id=pcm.{port}:".encode()
                game.wait(lambda: announcement in game.output)
                self.assertEqual(game.output.count(announcement), 1)
                ports.append(port)
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    pass
            first.send(b"\x11")
            self.assertEqual(first.finish(), 0)
            with socket.create_connection(("127.0.0.1", ports[1]), timeout=1):
                pass
            second.send(b"\x11")
            self.assertEqual(second.finish(), 0)

    def test_explicit_busy_native_port_stays_explicit(self):
        with socket.socket() as held:
            held.bind(("127.0.0.1", 0))
            held.listen()
            args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound",
                    "--audio-pcm-port", held.getsockname()[1], "--audio-ws-port", "0"]
            with Terminal(self.home, args) as game:
                self.assertNotEqual(game.finish(), 0)
                self.assertNotIn(ENTER, game.output)
                self.assertIn("--audio-pcm-port", game.log.read_text())

    def test_native_audio_survives_occupied_web_port(self):
        with socket.socket() as held:
            held.bind(("127.0.0.1", 0))
            held.listen()
            with socket.socket() as raw:
                raw.bind(("127.0.0.1", 0))
                port = raw.getsockname()[1]
            args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "--audio",
                    "--audio-pcm-port", port, "--audio-ws-port", held.getsockname()[1]]
            with Terminal(self.home, args) as t:
                t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
                self.assertIn(f"audio=1 (pcm={port} ws=0)", t.log.read_text())
                with socket.create_connection(("127.0.0.1", port), timeout=1):
                    pass
                t.send(b"\x11")
                self.assertEqual(t.finish(), 0)

    def test_renamed_base_matches_episode_mod(self):
        wads = self.home / "wads"
        wads.mkdir()
        (wads / "freedoom2.wad").symlink_to(WADS / "freedoom2.wad")
        (wads / "renamed.wad").symlink_to(WADS / "freedoom1.wad")
        (wads / "mod.wad").write_bytes(struct.pack("<4sIIII8s", b"PWAD", 1, 12, 12, 0, b"E9M9"))
        with Terminal(self.home, [GAME, "-file", "mod.wad", "-nosound", "-warp", 1, 1]) as t:
            t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
            self.assertIn("renamed.wad", t.log.read_text())
            t.wait(lambda: saw_title(t.output, "E1M1"))
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_mod_map_family_selects_compatible_base_across_dirs(self):
        for folder, n in (("wads", 1), ("data/idrex/wads", 2)):
            path = self.home / folder / f"freedoom{n}.wad"
            path.parent.mkdir(parents=True)
            path.symlink_to(WADS / path.name)
        mod = self.home / "wads" / "Mod.WAD"
        for lump, n in ((b"MAP99", 2), (b"E9M9", 1)):
            mod.write_bytes(struct.pack("<4sIIII8s", b"PWAD", 1, 12, 12, 0, lump))
            with self.subTest(lump=lump), Terminal(self.home, [GAME, "-iwad", "mod.wad", "-nosound"]) as t:
                t.wait(lambda: b"I_InitGraphics: Auto-scaling" in t.log.read_bytes())
                self.assertIn(f"freedoom{n}.wad".encode(), t.log.read_bytes())
                t.send(b"\x11")
                self.assertEqual(t.finish(), 0)

    def test_equally_compatible_bases_keep_directory_precedence(self):
        for folder in ("wads", "data/idrex/wads"):
            game = self.home / folder / "freedoom2.wad"
            game.parent.mkdir(parents=True)
            game.symlink_to(WADS / game.name)
        mod = self.home / "level.wad"
        mod.write_bytes(struct.pack("<4sIIII8s", b"PWAD", 1, 12, 12, 0, b"MAP99"))
        with Terminal(self.home, [GAME, "-file", mod, "-nosound"]) as t:
            t.wait(lambda: b"I_InitGraphics: Auto-scaling" in t.log.read_bytes())
            self.assertIn(str(self.home.resolve() / "wads/freedoom2.wad"), t.log.read_text())
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_missing_mod_does_not_launch_a_different_game(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-file", "absent.wad"]
        with Terminal(self.home, args) as t:
            self.assertEqual(t.finish(), 1)
            self.assertIn(b"absent.wad", t.log.read_bytes())
            self.assertNotIn(ENTER, t.output)

    def test_game_status_changes_between_capped_frames(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters",
                "-warp", 1, 1, "--fps", 1]
        with Terminal(self.home, args) as t:
            # Let the level transition finish. Open the menu just after a frame.
            t.wait(lambda: t.output.count(b"\x1b[?2026l") >= 3)
            self.assertIn(b"\x1b]7501;state=working", t.output)
            start = len(t.output)
            t.send(key("\x1b"))
            t.wait(lambda: b"\x1b]7501;state=idle" in t.output[start:])
            before_idle = t.output[start:].split(b"\x1b]7501;state=idle", 1)[0]
            self.assertNotIn(b"\x1b[?2026h", before_idle)
            self.assertNotIn(b"[video] adaptive", t.log.read_bytes())
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_adaptive_game_catches_up_after_a_stalled_reader(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters",
                "-warp", 1, 1, "--adaptive", "--fps", 20]
        with Terminal(self.home, args) as t:
            t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
            t.send(b"\033[1;1:1D")
            t.pump_limited(1.5, 240)
            t.wait_for_video_recovery(20)
            t.send(b"\033[1;1:3D\x11")
            self.assertEqual(t.finish(), 0)
            self.assertEqual(t.output.count(b"\x1b[?2026h"), t.output.count(b"\x1b[?2026l"))

    def test_no_status_suppresses_title_and_status_on_exit(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "--no-status",
                "--audio-pcm-port", "auto", "--audio-ws-port", "0"]
        with Terminal(self.home, args) as t:
            t.wait(lambda: b"\x1b[?2026h" in t.output)
            t.pump(0.35)
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
            self.assertFalse(b"\x1b]7501;" in t.output)
            self.assertFalse(b"\x1b]2;" in t.output)

    def player_snapshot(self, t):
        """Read the selected weapon and bullet count from a real slot."""
        t.send(b"\033[12;1:1~\033[12;1:3~")  # F2
        t.pump(.2)
        t.send(b"\rs\r")
        t.pump(.6)
        data = next(self.home.rglob("doomsav0.dsg")).read_bytes()
        return player_loadout(data)

    def test_quick_weapon_and_fire_taps_survive_one_read(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters",
                "-warp", 1, 1, "--fps", 10]
        with Terminal(self.home, args) as t:
            t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
            t.pump(1.6)
            # Each complete press and release arrives together.
            for char, weapon in (("1", 0), ("2", 1)):
                t.send(key(char))
                t.pump(.85)
                with self.subTest(weapon=char):
                    self.assertEqual(self.player_snapshot(t), (weapon, 50))
            for tap, bullets in ((key("f"), 47), (b"\033[57442;5:1u\033[57442;1:3u", 44)):
                for _ in range(3):
                    t.send(tap)
                    t.pump(.60)
                with self.subTest(fire=tap):
                    self.assertEqual(self.player_snapshot(t), (1, bullets))
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_losing_focus_stops_automatic_fire(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters", "-warp", 1, 1]
        with Terminal(self.home, args) as t:
            t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
            t.pump(1.6)
            t.send(b"\033[102;1:1u")
            t.pump(.12)
            t.send(b"\033[O")
            t.pump(1.3)
            t.send(b"\033[I\033[102;1:3u")
            self.assertEqual(self.player_snapshot(t), (1, 49))
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_automap_follow_does_not_fire(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters", "-warp", 1, 1]
        with Terminal(self.home, args) as t:
            t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
            t.pump(1.6)

            # F is pressed before Tab is released, in a single PTY write.
            t.send(b"\033[9;1:1u\033[102;1:1u\033[9;1:3u")
            t.pump(0.4)
            t.send(b"\033[102;1:3u")
            t.pump(0.35)
            t.send(key("\t"))
            t.pump(0.2)
            self.assertEqual(self.player_snapshot(t)[1], 50)
            t.send(b"\033[102;1:1u")
            t.pump(0.4)
            t.send(b"\033[102;1:3u")
            t.pump(0.4)
            self.assertLess(self.player_snapshot(t)[1], 50)
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_typed_level_change_keeps_mapped_letters(self):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters", "-warp", 1, 1]
        with Terminal(self.home, args) as t:
            t.wait(lambda: saw_title(t.output, "E1M1 · 100 HP"))
            t.pump(0.75)
            t.send(b"".join(key(c) for c in "idclev12"))
            t.wait(lambda: saw_title(t.output, "E1M2"), timeout=3)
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
        # Load the first game's slot again under a different name, after
        # the second game used the same slot number.
        moved = self.home / "renamed.wad"
        moved.symlink_to(WADS / "freedoom1.wad")
        with Terminal(self.home, [GAME, "-iwad", moved, "-nosound", "-loadgame", "0"]) as t:
            t.wait(lambda: saw_title(t.output, "E1M1 · 100 HP"))
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
        self.assertEqual(len(list((self.home / "data/idrex/saves").iterdir())), 2)

    def test_failed_overwrite_preserves_loadable_slot(self):
        self.save(sequence=b"\rfirst\r")
        slot = next(self.home.rglob("doomsav0.dsg"))
        original = slot.read_bytes()
        self.assertGreater(len(original), 8192)
        # The second limit allows all full buffers through. Only the last
        # partial buffer fails, which used to silently replace the slot.
        for limit in (8192, len(original) - 1):
            with self.subTest(limit=limit):
                log = self.save(sequence=b"\r two\r", file_limit=limit)
                self.assertTrue(slot.read_bytes() == original, "previous save was replaced")
                self.assertIn("Save failed", log)
                self.assertFalse(list(slot.parent.glob("*.tmp.*")))
        with Terminal(self.home, [GAME, "-iwad", WADS / "freedoom1.wad",
                                  "-nosound", "-loadgame", "0"]) as t:
            t.wait(lambda: saw_title(t.output, "E1M1 · 100 HP"))
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)

    def test_failed_slot_replacement_keeps_game_running(self):
        folder = self.home / "my saves"
        slot = folder / "doomsav0.dsg"
        slot.mkdir(parents=True)
        (slot / "keep").write_bytes(b"keep")
        log = self.save(sequence=b"\rnew\r", extra=["--save-dir", folder])
        self.assertIn("Save failed", log)
        self.assertEqual((slot / "keep").read_bytes(), b"keep")
        self.assertEqual(list(folder.iterdir()), [slot])

    def test_save_does_not_reuse_another_sessions_temporary_file(self):
        temp = self.home / "temp.dsg"
        temp.write_bytes(b"another session")
        self.save(sequence=b"\rnew\r", extra=["--save-dir", self.home])
        self.assertEqual(temp.read_bytes(), b"another session")
        self.assertEqual(self.titles(), [b"NEW"])

    def load_slot(self, *options, failure=False):
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", *options, "-loadgame", 0]
        with Terminal(self.home, args) as game:
            if failure:
                self.assertGreater(game.finish(), 0)  # No signal, even with an empty slot
            else:
                game.wait(lambda: saw_title(game.output, "E1M1 · 100 HP"))
                game.send(b"\x11")
                self.assertEqual(game.finish(), 0)
            self.assertIn(LEAVE, game.output)
            if failure:
                message = game.output.split(LEAVE)[-1]
                self.assertIn(b"Cannot load", message)
                self.assertIn(b"doomsav0.dsg", message)
                return message

    def test_missing_and_unreadable_slots_restore_terminal(self):
        for kind in ("missing", "directory", "pipe", "empty", "short", "wrong version"):
            with self.subTest(kind=kind):
                folder = self.home / kind
                folder.mkdir()
                slot = folder / "doomsav0.dsg"
                if kind == "directory":
                    slot.mkdir()
                elif kind == "pipe":
                    os.mkfifo(slot)
                elif kind == "empty":
                    slot.touch()
                elif kind == "short":
                    slot.write_bytes(b"OLD".ljust(24, b"\0"))
                elif kind == "wrong version":
                    slot.write_bytes(b"OLD".ljust(24, b"\0") + b"version 100" + bytes(50) + b"\x1d")
                self.load_slot("--save-dir", folder, failure=True)
                self.assertEqual(slot.exists(), kind != "missing")

    def test_explicit_legacy_save_directory(self):
        self.save("one", extra=["--save-dir", ".savegame"])
        slot = self.home / ".savegame/doomsav0.dsg"
        original = slot.read_bytes()
        # A pre-upgrade command should explain the new location, never guess
        # which game the old shared slot belongs to.
        self.assertIn(b"--save-dir", self.load_slot(failure=True))
        self.load_slot("--save-dir", ".savegame")
        self.assertTrue(slot.read_bytes() == original)
        self.assertEqual(self.titles(), [b"ONE"])

    def test_long_slot_paths_in_menu_and_command_line(self):
        for size in (255, 256):
            # Use relative paths so the boundary is independent of TMPDIR.
            folder = Path("a" * 120) / ("b" * (size - 120 - len("//doomsav0.dsg")))
            slot = folder / "doomsav0.dsg"
            self.assertEqual(len(os.fsencode(slot)), size)
            extra = ["--save-dir", folder]
            self.save(sequence=b"\rlong\r", extra=extra)
            self.assertTrue((self.home / slot).is_file())
            with self.subTest(size=size, source="command line"):
                self.load_slot(*extra)
            with self.subTest(size=size, source="menu"):
                self.load_from_menu(extra)

    def load_from_menu(self, extra, *, remove=None, failure=False):
        # Exercise a menu load after a successful startup load as well as
        # after a fresh warp. Only a failed startup should exit the game.
        start = ["-loadgame", 0] if remove else ["-warp", 1, 2]
        level = "E1M1" if remove else "E1M2"
        playing = f"{level} · 100 HP"
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters", *start, *extra]
        with Terminal(self.home, args) as game:
            game.wait(lambda: saw_title(game.output, playing))
            game.pump(0.6)
            start_menu = len(game.output)
            game.send(b"\033[13;1:1~\033[13;1:3~")  # F3
            game.wait(lambda: saw_title(game.output, f"{level} · Menu", start_menu))
            if remove:
                remove.unlink()
            game.send(key("\r"))
            if failure:
                game.wait(lambda: b"Cannot load" in game.log.read_bytes())
                resume = len(game.output)
                game.send(key(" "))  # Acknowledge and continue the current game
                game.wait(lambda: saw_title(game.output, playing, resume))
            else:
                game.wait(lambda: saw_title(game.output, "E1M1 · 100 HP", start_menu))
            game.send(b"\x11")
            self.assertEqual(game.finish(), 0)
            self.assertIn(LEAVE, game.output)

    def test_slot_removed_while_load_menu_is_open(self):
        self.save(sequence=b"\rgone\r")
        self.load_from_menu([], remove=next(self.home.rglob("doomsav0.dsg")), failure=True)

    def test_truncated_save_keeps_current_level(self):
        self.save(sequence=b"\rshort\r")
        slot = next(self.home.rglob("doomsav0.dsg"))
        incomplete = slot.read_bytes()[:-1]
        slot.write_bytes(incomplete)
        self.load_slot(failure=True)
        self.load_from_menu([], failure=True)
        self.assertTrue(slot.read_bytes() == incomplete)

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
        # Multiple -file groups must select the same slots as the single form.
        args = [GAME, "-iwad", WADS / "freedoom1.wad", "-nosound",
                "-file", mods[0], "-file", mods[1]]
        with Terminal(self.home, args) as t:
            t.wait(lambda: b"I_InitGraphics: Auto-scaling" in t.log.read_bytes())
            t.send(b"\x11")
            self.assertEqual(t.finish(), 0)
        self.assertEqual(len(list((self.home / "data/idrex/saves").iterdir())), 1)
        self.save("2", extra=["-file", *reversed(mods)])
        self.assertEqual(self.titles(), [b"1", b"2", b"OLD"])
        self.assertEqual(slot.read_bytes(), b"OLD".ljust(24, b"\0"))


if __name__ == "__main__":
    unittest.main(verbosity=2)
