# iDRex (`idrex`)

A minimal, zero-dependency PoC running [Doom](https://github.com/ozkl/doomgeneric) (via Freedoom Phase 1) inside [Rex](https://www.superlogical.com/rex/docs) using modern terminal protocols built into `libghostty` and Rex.

Named as a nod to classic `IDDQD` / `IDKFA` cheat codes—`doomgeneric` supports the whole family of id Software WADs (Doom 1/Shareware, Ultimate Doom, Doom II, Final Doom TNT & Plutonia, Freedoom 1 & 2, Chex Quest, Hacx), and the decoupled Rex terminal backend can host other id Tech classics later.

Every milestone is committed in [Conventional Commit](https://www.conventionalcommits.org/) format with detailed explanations of *why* each decision was made—run `git log` to read through the design from the ground up.

## Design Docs

See [`docs/README.md`](docs/README.md) for concise deep-dives on each subsystem:

- [01 — TTY & Runtime](docs/01_tty_and_runtime.md)
- [02 — Video Rendering](docs/02_video_rendering.md)
- [03 — Input & Rex Integration](docs/03_input_and_rex_integration.md)
- [04 — Audio Streaming & A/V Sync](docs/04_audio_streaming_and_sync.md) *(audio code currently on `spike/audio`)*

## Architecture

```text
┌─────────────────────────── Rex Server (local or remote) ───────────────────────────┐
│  [idrex]    ──/dev/tty (APC/CSI/OSC)──▶ [PTY] ──▶ [libghostty terminal state]      │
│             ◀─/dev/tty (Kitty keys)───       ◀──                                   │
│             ──stderr──────────────────▶ doom.log (tail -f in a split Rex pane)     │
└───────────────────────────────────────────────▲────────────────────────────────────┘
                                                │ Unix socket / SSH / Tailscale
┌───────────────────────────────────────────────▼────────────────────────────────────┐
│  Rex Client (Mac / Windows / iOS) — renders libghostty surface + sends input       │
└────────────────────────────────────────────────────────────────────────────────────┘
```

Because `idrex` speaks standard terminal escape sequences over a POSIX PTY, it never links against Rex itself—yet automatically inherits Rex's session persistence, remote streaming, and multi-device attach.

## Key Design Decisions

| File | What it solves |
|---|---|
| [`src/rex_tty.c`](src/rex_tty.c) | Opens `/dev/tty` directly so Doom's `printf()` and our `stderr` logs never corrupt Kitty APC image frames. Switches the PTY to raw non-blocking mode (`ICANON`, `ECHO`, `ISIG`, `IXON` off), enters the alternate screen (`DEC 1049`), hides the cursor (`DEC 25`), pushes Kitty Keyboard mode (`CSI > 11 u`: flags `1 \| 2 \| 8`), and restores everything cleanly on exit/signals. Uses `select(2)` instead of `poll(2)` because macOS/XNU returns `POLLNVAL (0x20)` instead of `POLLOUT` on `/dev/tty`. |
| [`src/kitty_gfx.c`](src/kitty_gfx.c) | Packs `0x00RRGGBB` → RGB24 (`192 KB`), optionally zlib-compresses (`o=z`), base64-encodes, and writes 4 KB Kitty APC chunks with direct inline transfer (`t=d`, safe across remote Rex servers), fixed image slot reuse (`i=1`), and quiet mode (`q=2`). Brackets each frame in `DEC 2026` synchronized output to eliminate tearing. Uses Rex's reported cell pixel dimensions to fit an exact centered `4:3` rectangle (fixing Doom's `320×200` non-square pixel aspect ratio). Skips identical frames via FNV-1a and drops frames before writing when the PTY isn't ready. Includes `--halfblock` (`▀`, 24-bit ANSI) fallback. |
| [`src/kitty_input.c`](src/kitty_input.c) | Parses Kitty Keyboard Protocol press/repeat/release CSI sequences (`event_type` `1`/`2`/`3`), ignores OS repeats (`2`), and refcounts physical keys mapped to aliased Doom bindings (e.g. `W` and `↑` → `KEY_UPARROW`). Enabling flag `8` (`CSI > 11 u`, "report all keys as escape codes") is essential—without it, plain `WASD` still arrives as legacy ASCII bytes with no key-release event, so pressing an arrow key stops OS key-repeat and drops `W`. Falls back to legacy ASCII/SS3 input with a 120 ms auto-release timer for clients without Kitty keyboard encoding. |
| [`src/rex_status.c`](src/rex_status.c) | Emits rate-limited (~2 Hz) `OSC 7501` Program Status reports (`app=idrex`, `state`, `progress`, base64 `msg`) so Rex displays live level/HP/FPS in tab headers, the session picker, and Lua event listeners. |
| [`src/rex_gfx_bench.c`](src/rex_gfx_bench.c) | Standalone 320×200 renderer & input harness for benchmarking Rex throughput (`--burst`) and inspecting raw Kitty Keyboard press/release events before running Doom. |
| [`src/doomgeneric_rex.c`](src/doomgeneric_rex.c) | Implements the 6 upstream `doomgeneric` hooks (`DG_Init`, `DG_DrawFrame`, `DG_SleepMs`, `DG_GetTicksMs`, `DG_GetKey`, `DG_SetWindowTitle`) at native `320×200` (`fb_scaling=1`) with `-lm -lz` only—no SDL or X11. Auto-discovers installed IWADs when `-iwad` is omitted. |
| [`rex/idrex.lua`](rex/idrex.lua) | Optional Rex Lua module adding **`iDRex: Play…`** (`rex do idrex`) and **`iDRex: Graphics & Input Benchmark`** (`rex do idrex_bench`) to Rex's Command Palette, with a `rex.ui.pick` WAD selector when multiple WADs are installed and direct `shell = "none"` launching. |

## Empirical Benchmarks (Rex 1.0.1 on macOS)

### Synthetic 2-second burst (`rex_gfx_bench --burst 2`)
Local Unix socket, `291×86` pane (`4074×2408` px), centered `4:3` placement `229×86@32,1`:

| Mode | Avg FPS | Avg Payload | Avg Wire | Throughput | Drops |
|---|---:|---:|---:|---:|---:|
| `kitty+zlib` | **1355.5** | **9.6 KB** | **12.9 KB** | 17.13 MB/s | 0 |
| `kitty+raw` | 647.0 | 187.5 KB | 250.6 KB | 158.35 MB/s | 1 |
| `halfblock` | 294.9 | 187.5 KB | 171.8 KB | 49.46 MB/s | 0 |

### Live Freedoom Phase 1 (`idrex -iwad wads/freedoom1.wad`)
Split pane (`144×54@1,17`), default `kitty+zlib`:

- **Static title screen:** `skip` increments continuously via FNV-1a hash deduplication (`0` wasted frames).
- **Live E1M6 demo:** **~25–29 FPS**, **~46–50 KB** zlib payload (**~62–68 KB** wire/frame, ~3.8–4.6× smaller than raw `187.5 KB`), **0 dropped frames**.
- **Rex API verification:** `screen: "alternate"`, `cursor_visible: false`, `synchronized_output: true`, `program_status: {"state":"working","progress":100,"app":"doom","msg":"E1M6 | 100 HP | 27 fps"}`.

## Workspace Layout (Worktree-Ready)

```text
rex/
└── main/               # Primary checkout (this repository)
    ├── Makefile
    ├── scripts/fetch_deps.sh
    ├── src/            # Rex terminal backend + benchmark harness
    ├── third_party/    # Fetched ozkl/doomgeneric (gitignored)
    └── wads/           # Fetched freedoom1.wad (gitignored)
```

To spin up side-by-side branches using git worktrees:

```sh
git -C main worktree add ../experiment -b feat/experiment
```

## Quickstart

Requires `clang`, `make`, `zlib`, `curl`, and `unzip` (all standard on macOS).

### 1. One-command build & install

```sh
cd /Users/jdangerhofer/projects/rex/main
make install
```

`make install` fetches `doomgeneric` + Freedoom Phase 1 if needed, compiles `idrex` and `rex_gfx_bench`, and installs:
- binaries → `~/.local/bin/` (`idrex`, `rex_gfx_bench`)
- WADs → `~/.local/share/idrex/wads/`
- Rex launcher → `~/.config/rex/idrex.lua`

To remove everything cleanly later: `make uninstall`.

### 2. Boot straight from Rex's Command Palette

Add one line to `~/.config/rex/init.lua` and reload Rex:

```sh
echo 'require("idrex")' >> ~/.config/rex/init.lua
rex config reload
```

Now you can:
- Open Rex's Command Palette and run **`iDRex: Play…`** (or **`iDRex: Graphics & Input Benchmark`**)
- Or run from any shell: `rex do idrex` (supports `wad=…`, `fps=20`, `logs=true`)
- Or launch zero-flag from anywhere on your `PATH`: `idrex`

Drop extra IWADs (Doom, Doom II, Freedoom 2, TNT, Plutonia, Chex Quest, Hacx) into `~/.local/share/idrex/wads/` and `iDRex: Play…` automatically shows a `rex.ui.pick` selector.

### Run directly from the checkout (with a split telemetry pane)

**POSIX shells (`zsh`/`bash`):**
```sh
./idrex -iwad wads/freedoom1.wad 2> doom.log
```

**Nushell:**
```nu
./idrex -iwad wads/freedoom1.wad err> doom.log
```

In a split Rex pane:
```sh
tail -f doom.log
```

### Options

- `--fps N` — cap frame rate (default: `35`; lower to save bandwidth over slow/mobile links)
- `--no-zlib` — send uncompressed RGB24 (lower CPU, ~4–19× more bandwidth)
- `--halfblock` — 24-bit ANSI `▀` fallback mode
- `--no-status` — disable `OSC 7501` tab-bar status updates
- `--rex-help` — print Rex backend flags

### Benchmark harness

```sh
./rex_gfx_bench --burst 2 2> bench_zlib.log
./rex_gfx_bench --burst 2 --no-zlib 2> bench_raw.log
./rex_gfx_bench --burst 2 --halfblock 2> bench_halfblock.log
```

Omit `--burst` to run interactively and test WASD/arrow key press+release events.

## Controls

| Action | Key(s) |
|---|---|
| Move forward / back | `W` / `S` or `↑` / `↓` |
| Turn left / right | `←` / `→` |
| Strafe left / right | `A` / `D` |
| Fire | `Ctrl` or `F` |
| Use / Open door | `Space` or `E` |
| Run | `Shift` |
| Weapons | `1`–`7` |
| Menu / Pause | `Esc` / `Enter` |
| Quit cleanly | `Ctrl+Q` or `Ctrl+C` |
