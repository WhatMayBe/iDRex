# iDRex Architecture & Design Overview

## Architecture

```text
┌─────────────────────────── Rex Server (local or remote) ───────────────────────────┐
│  [idrex]    ──/dev/tty (APC/CSI/OSC)──▶ [PTY] ──▶ [libghostty terminal state]      │
│             ◀─/dev/tty (Kitty keys)───       ◀──                                   │
│             ──stderr──────────────────▶ doom.log (tail -f in a split Rex pane)     │
└───────────────────────────────────────────────▲────────────────────────────────────┘
                                                │ Rex transport (local or remote)
┌───────────────────────────────────────────────▼────────────────────────────────────┐
│  Rex Client (Mac / Windows / iOS) — renders libghostty surface + sends input       │
└────────────────────────────────────────────────────────────────────────────────────┘
```

Because `idrex` speaks standard terminal escape sequences over a POSIX PTY, it never links against Rex itself—yet automatically inherits Rex's session persistence, remote streaming, and multi-device attach.

## Key Design Decisions

| File | What it solves |
|---|---|
| [`src/rex_tty.c`](../src/rex_tty.c) | Opens `/dev/tty` directly so Doom's `printf()` and our `stderr` logs never corrupt Kitty APC image frames. Switches the PTY to raw non-blocking mode (`ICANON`, `ECHO`, `ISIG`, `IXON` off), enters the alternate screen (`DEC 1049`), hides the cursor (`DEC 25`), pushes Kitty Keyboard mode (`CSI > 11 u`: flags `1 \| 2 \| 8`), and restores everything cleanly on exit/signals. Uses `select(2)` instead of `poll(2)` because macOS/XNU returns `POLLNVAL (0x20)` instead of `POLLOUT` on `/dev/tty`. |
| [`src/kitty_gfx.c`](../src/kitty_gfx.c) | Packs `0x00RRGGBB` → RGB24 (`192 KB`), optionally zlib-compresses (`o=z`), base64-encodes, and writes 4 KB Kitty APC chunks with direct inline transfer (`t=d`, safe across remote Rex servers), fixed image slot reuse (`i=1`), and quiet mode (`q=2`). Brackets each frame in `DEC 2026` synchronized output to eliminate tearing. Uses Rex's reported cell pixel dimensions to fit an exact centered `4:3` rectangle (fixing Doom's `320×200` non-square pixel aspect ratio). Skips identical frames via FNV-1a and drops frames before writing when the PTY isn't ready. Includes `--halfblock` (`▀`, 24-bit ANSI) fallback. |
| [`src/kitty_input.c`](../src/kitty_input.c) | Parses Kitty Keyboard Protocol press/repeat/release CSI sequences (`event_type` `1`/`2`/`3`), ignores OS repeats (`2`), and refcounts physical keys mapped to aliased Doom bindings (e.g. `W` and `↑` → `KEY_UPARROW`). Enabling flag `8` (`CSI > 11 u`, "report all keys as escape codes") is essential—without it, plain `WASD` still arrives as legacy ASCII bytes with no key-release event, so pressing an arrow key stops OS key-repeat and drops `W`. Falls back to legacy ASCII/SS3 input with a 120 ms auto-release timer for clients without Kitty keyboard encoding. |
| [`src/rex_status.c`](../src/rex_status.c) | Emits rate-limited (~2 Hz) `OSC 7501` Program Status reports (`app=idrex`, `state`, `progress`, base64 `msg`) so Rex displays live level/HP/FPS in tab headers, the session picker, and Lua event listeners. |
| [`src/rex_gfx_bench.c`](../src/rex_gfx_bench.c) | Standalone 320×200 renderer & input harness for benchmarking Rex throughput (`--burst`) and inspecting raw Kitty Keyboard press/release events before running Doom. |
| [`src/doomgeneric_rex.c`](../src/doomgeneric_rex.c) | Implements the 6 upstream `doomgeneric` hooks (`DG_Init`, `DG_DrawFrame`, `DG_SleepMs`, `DG_GetTicksMs`, `DG_GetKey`, `DG_SetWindowTitle`) at native `320×200` (`fb_scaling=1`), linking only `-lm -lz` (standard math and `zlib`, with no SDL/X11 graphics or audio libraries required). Auto-discovers installed IWADs when `-iwad` is omitted. |
| [`rex/idrex.lua`](../rex/idrex.lua) | Optional Rex Lua module adding **`iDRex: Play…`** (`rex do idrex`) and **`iDRex: Graphics & Input Benchmark`** (`rex do idrex_bench`) to Rex's Command Palette, with a target-host `/bin/sh -c` launcher, `rex.ui.pick` WAD selector, and coupled live stats split panes. |

## Empirical Benchmarks (Rex 1.0.1 on macOS)

### Synthetic 2-second burst (`rex_gfx_bench --burst 2`)
Local Unix socket, `291×86` pane (`4074×2408` px), centered `4:3` placement `229×86@32,1`:

| Mode | Avg FPS | Avg Payload | Avg Wire | Throughput | Drops |
|---|---:|---:|---:|---:|---:|
| `kitty+zlib` | **1355.5** | **9.6 KB** | **12.9 KB** | 17.13 MB/s | 0 |
| `kitty+raw` | 647.0 | 187.5 KB | 250.6 KB | 158.35 MB/s | 1 |
| `halfblock` | 294.9 | 187.5 KB | 171.8 KB | 49.46 MB/s | 0 |

### Live Freedoom Phase 1 (`idrex -iwad wads/freedoom1.wad`)

- **Local (`144×54@1,17`):** ~25–29 FPS during E1M6 demo, ~46–50 KB zlib payload (~62–68 KB wire/frame, ~3.8–4.6× smaller than raw `187.5 KB`), `0` dropped frames. Static title screens skip continuously via FNV-1a deduplication.
- **Remote LAN host (`64×24@9,1`):** ~29–32 FPS during E1M6 demo, ~48–51 KB zlib payload (~64–68 KB wire/frame), `0` dropped frames. Synthetic 2s burst: `1490.0 FPS`, `9.6 KB` payload, `12.9 KB` wire, `18.83 MB/s`, `0` drops.
- **Rex API verification:** `screen: "alternate"`, `cursor_visible: false`, `synchronized_output: true`, Kitty Keyboard `^[[=11;1u`, `program_status: {"state":"working","progress":100,"app":"idrex","msg":"E1M6 | 100 HP | 27 fps"}`.

## Workspace Layout (Worktree-Ready)

```text
rex/
└── main/               # Primary checkout (this repository)
    ├── Makefile
    ├── docs/           # Concise subsystem design docs
    ├── rex/            # Rex Lua Command Palette module
    ├── scripts/        # fetch_deps.sh (upstream sources & free IWADs)
    ├── src/            # Rex terminal backend + benchmark harness
    ├── third_party/    # Fetched ozkl/doomgeneric (gitignored)
    └── wads/           # Fetched free IWADs (gitignored)
```

To spin up side-by-side branches using git worktrees:

```sh
git -C main worktree add ../experiment -b feat/experiment
```

## Deep-Dive Docs

- [01 — TTY & Runtime](01_tty_and_runtime.md)
- [02 — Video Rendering](02_video_rendering.md)
- [03 — Input & Rex Integration](03_input_and_rex_integration.md)
- [04 — Audio Streaming & A/V Sync](04_audio_streaming_and_sync.md)
