"""Run the launcher's actual shell supervisor, using temporary local helpers."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
SCRIPT = re.search(r"local native_audio_script = \[\[(.*?)\]\]",
                   (ROOT / "rex/idrex.lua").read_text(), re.S)[1]

# Immediate failure of the first forward simulates a broken tunnel. The watch
# succeeds only after the test closes the simulated game block.
HELPER = r"""#!/bin/sh
case "$0 $*" in
  *idrex_audio*) role=receiver; printf '%s\n' "$@" > args ;;
  *' forward open '*)
    role=forward
    printf '%s\n' "$@" >> ports
    if [ ! -f failed ]; then touch failed; exit 1; fi
    if [ -e invalid ]; then echo http://example.com:30001
    elif [ -e restarted ]; then echo http://127.0.0.1:30002
    else echo http://localhost:30001; fi ;;
  *' -b '*)
    printf '%s\n' "$@" > query
    # A four-second SSH setup must fit in the timeout for a single probe.
    case " $* " in *" -S slow --timeout "[123]"s "*) exit 1 ;; esac
    if [ ! -e queried ]; then touch queried; exit 0; fi
    if [ -e missing ]; then exit 0; fi
    echo 20001
    exit 0 ;;
  *) role=watch ;;
esac
trap 'touch "$role.stopped"; exit 0' TERM
touch "$role.started"
while [ ! -f "$role.close" ]; do sleep 0.05; done
if [ "$role" = forward ]; then rm -f forward.close; touch restarted; fi
"""


class SupervisorTests(unittest.TestCase):
    def launch(self, remote="", session="", block="game", *flags, invalid=False, missing=False):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        if invalid:
            (self.home / "invalid").touch()
        if missing:
            (self.home / "missing").touch()
            # Advance the clock past the discovery deadline after the first query.
            clock = self.home / "date"
            clock.write_text("#!/bin/sh\nif [ -e queried ]; then echo 30; else echo 0; fi\n")
            clock.chmod(0o755)
        for name in ("rex", "idrex_audio"):
            program = self.home / name
            program.write_text(HELPER)
            program.chmod(0o755)
        self.process = subprocess.Popen(
            ["/bin/sh", "-c", SCRIPT, "_", self.home / "idrex_audio",
             remote, session, block, *flags],
            cwd=self.home, env={"PATH": f"{self.home}:/bin:/usr/bin", "HOME": tmp.name,
                                "TMPDIR": tmp.name})
        self.addCleanup(self.stop)

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            self.process.wait(timeout=3)

    def wait_for(self, name, content=""):
        end = time.monotonic() + 3
        while not (self.home / name).exists() or content not in (self.home / name).read_text():
            self.assertIsNone(self.process.poll())
            self.assertLess(time.monotonic(), end, name)
            time.sleep(0.02)

    def test_tunnel_restart_and_block_close(self):
        self.launch("remote", "session", "game", "--low-latency")
        for name in ("failed", "receiver.started", "watch.started", "forward.started"):
            self.wait_for(name)
        args = (self.home / "args").read_text().splitlines()
        self.assertNotIn("--exit-on-eof", args)
        self.assertNotIn("--buffer-ms", args)
        self.assertEqual(args.count("--low-latency"), 1)
        self.assertIn("30001", args)
        self.assertIn("-b\ngame\n", (self.home / "query").read_text())
        self.assertIn("--url-only\n127.0.0.1:20001", (self.home / "ports").read_text())
        (self.home / "forward.close").touch()
        self.wait_for("restarted")
        self.wait_for("args", "30002")
        self.assertEqual((self.home / "args").read_text().splitlines().count("--low-latency"), 1)
        self.assertTrue((self.home / "receiver.stopped").exists())
        (self.home / "watch.close").touch()
        self.assertEqual(self.process.wait(timeout=3), 0)
        for name in ("receiver.stopped", "forward.stopped"):
            self.assertTrue((self.home / name).exists(), name)

        self.assertFalse(list(self.home.glob("idrex-forward.*")))

    def test_unusable_forward_never_starts_receiver(self):
        self.launch("remote", "session", invalid=True)
        self.assertEqual(self.process.wait(timeout=5), 1)
        self.assertFalse((self.home / "receiver.started").exists())
        self.assertEqual((self.home / "ports").read_text().count("--url-only"), 4)
        self.assertFalse(list(self.home.glob("idrex-forward.*")))

    def test_slow_remote_probe_retries_until_game_is_ready(self):
        self.launch("slow", "session")
        self.wait_for("receiver.started")
        self.assertIn("127.0.0.1:20001", (self.home / "ports").read_text())

    def test_missing_port_stops_at_discovery_deadline(self):
        self.launch("remote", "session", missing=True)
        self.assertEqual(self.process.wait(timeout=3), 1)
        self.assertTrue((self.home / "queried").exists())
        self.assertFalse((self.home / "ports").exists())
        self.assertFalse((self.home / "receiver.started").exists())
        self.assertFalse(list(self.home.glob("idrex-forward.*")))

    def test_no_watcher_exits_on_eof(self):
        self.launch()
        self.wait_for("receiver.started")
        self.assertIn("--timeout\n2s\n", (self.home / "query").read_text())
        self.assertIn("--exit-on-eof", (self.home / "args").read_text())
        self.assertNotIn("--low-latency", (self.home / "args").read_text())
        self.assertIn("20001", (self.home / "args").read_text())
        (self.home / "receiver.close").touch()
        self.assertEqual(self.process.wait(timeout=3), 0)
        self.assertFalse((self.home / "watch.started").exists())
        self.assertFalse((self.home / "forward.started").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
