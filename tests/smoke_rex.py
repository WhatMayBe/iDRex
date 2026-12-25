"""Play a short, silent Freedoom session through the Rex CLI on a chosen host."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import time

from test_runtime import player_loadout

# Keep this terminal alive while the game and log panes open and close. Only
# expose the header of the slot created here, even on servers without rex cp.
CONTROL = r"""
set -eu
dir=$(mktemp -d /tmp/idrex-smoke.XXXXXXXX)
slot="$dir/doomsav0.dsg"
cleanup() {
    if [ -f "$slot" ]; then unlink "$slot"; fi
    rmdir "$dir"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
echo "READY $dir"
read -r request
if [ "$request" = slot ] && [ -s "$slot" ]; then
    printf 'SLOT '
    head -c 512 "$slot" | od -An -v -tx1 | tr -d ' \n'
    echo END
    read -r request
fi
cleanup
trap - EXIT
echo CLEAN
read -r request
"""


def wait_for(description, probe, timeout=12):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        value = probe()
        if value:
            return value
        time.sleep(0.15)
    raise RuntimeError(f"Timed out waiting for {description}")


def quit_game(rex, session, block):
    # iDRex exits on press. Over a slow connection Rex can attempt the
    # default key release after the game pane has already closed.
    rex("send-key", "-s", session, "-b", block, "--action", "press", "ctrl+q")


def smoke(server, version):
    def rex(*args):
        return subprocess.check_output(
            ["rex", "--autostart=false", "-S", server, *args], text=True, timeout=20).strip()

    session = rex("new", "--shell=none", "--", "/bin/sh", "-c", CONTROL)

    def blocks():
        return rex("block", "ls", "-s", session, "-q", "--short=false").splitlines()

    def screen(block):
        return rex("capture", "-s", session, "-b", block, "--unwrap", "--trim")

    def keys(block, *names):
        rex("send-key", "-s", session, "-b", block, *names)

    def focus(block):
        rex("focus", "-s", session, block)
        view = json.loads(rex("session", "inspect", session, "--json"))
        active = next(w for w in view["windows"] if w["window_id"] == view["active_window_id"])
        if active["focused_block_id"] != block:
            raise RuntimeError("Rex did not focus the requested pane")

    try:
        control, = blocks()
        directory = wait_for("a private save directory", lambda: re.search(
            r"READY (/tmp/idrex-smoke\.[a-zA-Z0-9]+)", screen(control)))[1]
        result = json.loads(rex("do", "-s", session, "--json", "idrex", "logs=true",
                                "adaptive=true", "fps=24", "wad=freedoom1.wad",
                                f"save_dir={directory}"))
        game, log = result["block_ids"]

        def title():
            result = rex("do", "-s", session, "-b", game, "--json",
                         "com.superlogical.terminal.title")
            return json.loads(result).get("title", "")

        wait_for("the Freedoom title", lambda: "Freedoom: Phase 1" in title())
        def startup():
            text = screen(log)
            return text if "for savegames" in text and "[idrex] init" in text else None

        report = wait_for("startup telemetry", startup)
        if f"version={version}" not in report.split():
            raise RuntimeError(f"Expected iDRex {version} on the server. Aborting before saving.")
        for expected in (f"Using {directory}/ for savegames", "target_fps=24"):
            if expected not in report:
                raise RuntimeError(f"Missing {expected!r} in startup telemetry. Aborting before saving.")
        print(f"Rex launched iDRex {version} with a private save directory", flush=True)

        for _ in range(4):  # Main menu, new game, episode, skill
            keys(game, "enter")
            time.sleep(0.2)
        wait_for("live gameplay", lambda: "E1M1 · 100 HP" in title())
        time.sleep(1.2)
        focus(log)
        focus(game)
        for _ in range(3):
            keys(game, "f")
            time.sleep(0.55)
        keys(game, "f2")
        wait_for("the save menu", lambda: "Menu" in title())
        keys(game, "enter", "s", "enter")
        wait_for("return to play", lambda: re.search(r"E1M1 · \d+ HP", title()))
        keys(control, "s", "l", "o", "t", "enter")
        record = wait_for("the test save", lambda: re.search(
            r"SLOT ([a-f0-9]+)END", screen(control).replace("\n", "")))
        weapon, bullets = player_loadout(bytes.fromhex(record[1]))
        if (weapon, bullets) != (1, 47):
            raise RuntimeError(f"Expected pistol with 47 bullets, got {(weapon, bullets)}")
        if "cap=24" not in screen(log).replace("\n", ""):
            raise RuntimeError("Missing adaptive video telemetry")
        print("Switched focus and saved E1M1 with 47 bullets at a 24 fps cap", flush=True)
        # A menu dismissal alone must not count as a successful reload.
        keys(game, *"idclev12")
        wait_for("a different level", lambda: "E1M2 · 100 HP" in title())
        keys(game, "f3")
        wait_for("the load menu", lambda: "E1M2 · Menu" in title())
        keys(game, "enter")
        wait_for("the saved level", lambda: re.search(r"E1M1 · \d+ HP", title()))
        print("Changed levels and restored E1M1 through the load menu", flush=True)
        quit_game(rex, session, game)
        wait_for("both gameplay panes to close", lambda: blocks() == [control])
        keys(control, "enter")
        wait_for("remote cleanup", lambda: "CLEAN" in screen(control))
    finally:
        rex("kill", session)
    print("Closed the game, telemetry pane, and disposable Rex session")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, help="Rex host label or endpoint")
    parser.add_argument("--version", help="expected server build (defaults to ./idrex --version)")
    args = parser.parse_args()
    binary = Path(__file__).resolve().parents[1] / "idrex"
    smoke(args.server, args.version or subprocess.check_output(
        [binary, "--version"], text=True).split()[1])
