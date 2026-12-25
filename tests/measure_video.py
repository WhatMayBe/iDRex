"""Compare fixed and adaptive video on a rate-limited PTY, then let it drain."""
import argparse
from pathlib import Path
import tempfile
import time

from test_runtime import GAME, Terminal, WADS


SYNC_END = b"\x1b[?2026l"


def measure(t, phase, seconds, kib=None):
    # Use the reader's clock for explicit boundaries. A telemetry interval
    # in the game can straddle the instant we lift the throughput limit.
    start = len(t.output)
    before = t.output.count(SYNC_END)
    then = time.monotonic()
    if kib is None:
        t.pump(seconds)
    else:
        t.pump_limited(seconds, kib)
    elapsed = time.monotonic() - then
    frames = t.output.count(SYNC_END) - before
    size = (len(t.output) - start) / 1024
    print(f"{phase} frames={frames} fps={frames / elapsed:.1f} "
          f"received={size / elapsed:.1f}KiB/s elapsed={elapsed:.2f}s", flush=True)


def run(binary, adaptive, kib, seconds, recovery, fps, warmup):
    args = [binary, "-iwad", WADS / "freedoom1.wad", "-nosound", "-nomonsters",
            "-warp", "1", "1", "--fps", fps]
    if adaptive:
        args.append("--adaptive")
    print(f"\n{binary} {'adaptive' if adaptive else 'fixed'} {fps} fps, "
          f"{warmup}s warmup, {seconds}s at {kib} KiB/s, {recovery}s unrestricted", flush=True)
    with tempfile.TemporaryDirectory() as tmp, Terminal(Path(tmp), args) as t:
        t.wait(lambda: b"I_InitGraphics" in t.log.read_bytes())
        t.send(b"\033[1;1:1D")  # Turn continuously to keep the scene moving.
        t.pump(warmup)
        measure(t, "Limited", seconds, kib)
        measure(t, "Recovery", recovery)
        t.send(b"\033[1;1:3D\x11")
        if t.finish():
            raise RuntimeError(t.log.read_text())
        starts = t.output.count(b"\x1b[?2026h")
        ends = t.output.count(SYNC_END)
        for line in t.log.read_text().splitlines():
            if line.startswith(("[idrex] fps=", "[video]")):
                print(line)
        print(f"Synchronized frames opened={starts} closed={ends}", flush=True)
        if starts != ends or not ends:
            raise RuntimeError("incomplete synchronized frame")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kib", type=int, default=768)
    parser.add_argument("--warmup", type=int, default=2, help="set to 0 to include the opening wipe")
    parser.add_argument("--seconds", type=int, default=8)
    parser.add_argument("--recovery", type=int, default=8)
    parser.add_argument("--fps", type=int, default=35)
    args = parser.parse_args()
    if min(args.kib, args.seconds, args.recovery) <= 0 or args.warmup < 0:
        parser.error("durations and throughput must be positive, except warmup may be zero")
    if not 1 <= args.fps <= 35:
        parser.error("choose an fps ceiling from 1 to 35")
    if not GAME.is_file() or not (WADS / "freedoom1.wad").is_file():
        parser.error("run make and ./scripts/fetch_deps.sh --freedoom-only first")
    for adaptive in (False, True):
        run(GAME, adaptive, args.kib, args.seconds, args.recovery, args.fps, args.warmup)
