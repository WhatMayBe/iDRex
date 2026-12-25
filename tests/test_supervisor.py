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
  *' forward new '*)
    role=forward
    if [ ! -f failed ]; then touch failed; exit 1; fi
    printf '%s\n' "$@" > ports ;;
  *) role=watch ;;
esac
trap 'touch "$role.stopped"; exit 0' TERM
touch "$role.started"
while [ ! -f "$role.close" ]; do sleep 0.05; done
"""


class SupervisorTests(unittest.TestCase):
    def launch(self, remote="", session="", block=""):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        for name in ("rex", "idrex_audio"):
            program = self.home / name
            program.write_text(HELPER)
            program.chmod(0o755)
        self.process = subprocess.Popen(
            ["/bin/sh", "-c", SCRIPT, "_", self.home / "idrex_audio", "30001",
             remote, session, "20001", block],
            cwd=self.home, env={"PATH": f"{self.home}:/bin:/usr/bin", "HOME": tmp.name})
        self.addCleanup(self.stop)

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            self.process.wait(timeout=3)

    def wait_for(self, name):
        end = time.monotonic() + 3
        while not (self.home / name).exists():
            self.assertIsNone(self.process.poll())
            self.assertLess(time.monotonic(), end, name)
            time.sleep(0.02)

    def test_tunnel_restart_and_block_close(self):
        self.launch("remote", "session", "game")
        for name in ("failed", "receiver.started", "watch.started", "forward.started"):
            self.wait_for(name)
        args = (self.home / "args").read_text().splitlines()
        self.assertNotIn("--exit-on-eof", args)
        self.assertNotIn("--buffer-ms", args)
        self.assertIn("30001:127.0.0.1:20001", (self.home / "ports").read_text())
        (self.home / "watch.close").touch()
        self.assertEqual(self.process.wait(timeout=3), 0)
        for name in ("receiver.stopped", "forward.stopped"):
            self.assertTrue((self.home / name).exists(), name)

    def test_no_watcher_exits_on_eof(self):
        self.launch()
        self.wait_for("receiver.started")
        self.assertIn("--exit-on-eof", (self.home / "args").read_text())
        (self.home / "receiver.close").touch()
        self.assertEqual(self.process.wait(timeout=3), 0)
        self.assertFalse((self.home / "watch.started").exists())
        self.assertFalse((self.home / "forward.started").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
