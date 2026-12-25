"""Check two native Mac receivers and the launcher's real forwards without playing audio."""
import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

from smoke_rex import quit_game, wait_for
from test_supervisor import ROOT, SCRIPT

# Run a deterministic, quiet level until the test fires the pistol. Request
# the same per-game listener settings as the native Play with Audio action.
GAME = r"""
set -eu
binary="$HOME/.local/bin/idrex"
case "$("$binary" --version)" in
  "idrex $1 "*) ;;
  *) echo "Expected iDRex $1" >&2; exit 1 ;;
esac
dir=$(mktemp -d /tmp/idrex-audio.XXXXXXXX)
trap 'rmdir "$dir"' EXIT
trap 'exit 1' HUP INT TERM
cd "$dir"
"$binary" -iwad freedoom1.wad -warp 1 1 -nomonsters --save-dir "$dir" \
    --audio --audio-pcm-port auto --audio-ws-port 0 --fps 15
"""


def smoke(server, receiver, version, directory):
    def rex(*args):
        return subprocess.check_output(
            ["rex", "--autostart=false", "-S", server, *args], text=True, timeout=20).strip()

    wrapper = directory / "receiver"
    wrapper.write_text('#!/bin/sh\nexec "$RECEIVER" --no-output "$@" 2>"$REPORT"\n')
    wrapper.chmod(0o700)

    def stop(proc):
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)

    def launch(index):
        result = json.loads(rex("run", "--json", "-s", session, "--shell=none",
                                "--", "/bin/sh", "-c", GAME, "_", version))
        block, = result["block_ids"]
        report = directory / f"receiver-{index}.log"
        report.touch()
        proc = subprocess.Popen(
            ["/bin/sh", "-c", SCRIPT, "_", wrapper, server, session, block],
            env=dict(os.environ, TMPDIR=str(directory), RECEIVER=str(receiver), REPORT=str(report)))
        cleanup.callback(stop, proc)
        return block, proc, report

    def stats(game):
        _, proc, report = game
        text = report.read_text()
        if proc.poll() is not None:
            raise RuntimeError(f"Receiver stopped early: {text[-400:]}")
        matches = re.findall(r"chunks=(\d+) .* ns=([\d.]+)%", text)
        if not matches:
            return 0, 0
        count, percent = matches[-1]
        return int(count), float(percent)

    def key(game, name):
        rex("send-key", "-s", session, "-b", game[0], name)

    def close(game):
        quit_game(rex, session, game[0])
        if game[1].wait(timeout=12):
            raise RuntimeError("Forward supervisor did not exit cleanly")
        if "SUMMARY" not in game[2].read_text():
            raise RuntimeError("Missing native receiver shutdown report")

    with ExitStack() as cleanup:
        # Keep the session alive until both game blocks and watchers exit.
        session = rex("new", "--shell=none", "--", "/bin/sh", "-c", "read -r done")
        cleanup.callback(rex, "kill", session)
        first, second = launch(1), launch(2)
        wait_for("both audio streams", lambda: stats(first)[0] and stats(second)[0], timeout=20)
        ports = [re.search(r"target=127\.0\.0\.1:(\d+)", g[2].read_text())[1]
                 for g in (first, second)]
        if ports[0] == ports[1]:
            raise RuntimeError("Both receivers are using the same forward")
        if stats(first)[1] or stats(second)[1]:
            raise RuntimeError("Expected quiet streams before firing")
        key(first, "f")
        wait_for("the first shot", lambda: stats(first)[1])
        before = stats(second)[0]
        wait_for("more packets on the second receiver", lambda: stats(second)[0] > before)
        if stats(second)[1]:
            raise RuntimeError("The second receiver heard the first shot")
        print(f"Independent Mac forwards on {ports[0]} and {ports[1]}", flush=True)
        close(first)
        before = stats(second)[0]
        key(second, "f")
        wait_for("the second shot after closing the first game",
                 lambda: stats(second)[0] > before and stats(second)[1])
        close(second)
        if any(directory.glob("idrex-forward.*")):
            raise RuntimeError("Forward supervisor left temporary state")
        print("Second receiver continued after the first game closed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True)
    parser.add_argument("--version", help="expected server build (defaults to the receiver version)")
    args = parser.parse_args()
    receiver = ROOT / "idrex_audio"
    if not receiver.is_file():
        parser.error("Build idrex_audio on the Mac client first")
    version = args.version or subprocess.check_output([receiver, "--version"], text=True).split()[1]
    with tempfile.TemporaryDirectory() as folder:
        smoke(args.server, receiver, version, Path(folder))
