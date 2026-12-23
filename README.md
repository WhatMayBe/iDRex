# iDRex

Yes, [Rex](https://www.superlogical.com/rex/docs) runs Doom.

Zero-dependency [doomgeneric](https://github.com/ozkl/doomgeneric) backend over standard terminal protocols (Kitty Graphics, Kitty Keyboard, `DEC 2026`, `OSC 7501`) via [`libghostty`](https://ghostty.org/)—works on any local or remote Rex server from Mac and iOS, with Freedoom and classic id Software WADs. Once Rex ships GUI blocks, we'll aim higher than Doom in a terminal.

## Setup Guide

### Where does everything go?

Rex separates the **server** (where programs run) from the **client** (the app you look at). Install each piece on the right machine:

| Machine | What to install | Required? |
| --- | --- | --- |
| **Rex Server** (local Mac, or remote Mac/Linux host where Doom runs) | `idrex`, `rex_gfx_bench`, and WADs via `make install` | **Yes** |
| **Rex Client** (your Mac running Rex.app) | `~/.config/rex/idrex.lua` + `require("idrex")` in `init.lua` | Optional (adds **`iDRex: Play…`** to the Command Palette) |

*Playing locally on your Mac? Your Mac is both server and client, so Steps 1 and 2 happen on the same machine.*

### Prerequisites (on the Rex server)

- **macOS:** Xcode Command Line Tools (`xcode-select --install`) — provides `clang`, `make`, `zlib`, `curl`, and `unzip`.
- **Linux (Debian/Ubuntu):**
  ```sh
  sudo apt install clang make zlib1g-dev curl unzip git
  ```
  *(To build with GCC instead of Clang, pass `make CC=gcc`.)*
- **[Rex](https://www.superlogical.com/rex/docs)** (`1.0.1+`, or any terminal supporting Kitty Graphics Protocol + Kitty Keyboard Protocol for standalone use).

### 1. Install on the Rex server

Run this **on the machine hosting your Rex server** (the local Mac, or the remote server you connect Rex to):

```sh
git clone https://github.com/WhatMayBe/iDRex.git
cd iDRex
make install
```

`make install` (no `sudo`, default `PREFIX=~/.local`) fetches `ozkl/doomgeneric` + Freedoom Phase 1 (`freedoom1.wad`, v0.13.0) if missing, builds `idrex` and `rex_gfx_bench`, and installs:

| Artifact | Default destination |
| --- | --- |
| Binaries (`idrex`, `rex_gfx_bench`) | `~/.local/bin/` |
| IWADs (`*.wad`) | `~/.local/share/idrex/wads/` |
| Rex Command Palette module | `~/.config/rex/idrex.lua` |

Make sure `~/.local/bin` is on your `PATH` on that server. To remove everything cleanly: `make uninstall`.

### 2. (Optional) Enable Command Palette launcher on your Rex client

- **If the Rex server is your local Mac** (`idrex.lua` was already installed in Step 1):
  ```sh
  echo 'require("idrex")' >> ~/.config/rex/init.lua
  rex config reload
  ```
- **If the Rex server is a separate remote machine** (run this on your client Mac):
  ```sh
  mkdir -p ~/.config/rex
  curl -fsSL https://raw.githubusercontent.com/WhatMayBe/iDRex/main/rex/idrex.lua -o ~/.config/rex/idrex.lua
  echo 'require("idrex")' >> ~/.config/rex/init.lua
  rex config reload
  ```

This single client config works across every local or remote Rex server where Step 1 is installed—`rex/idrex.lua` resolves binaries and WADs inside the *target* session's block via a `/bin/sh -c` wrapper.

### 3. Launch

- **Command Palette (client):** search **`iDRex: Play…`** (or **`iDRex: Graphics & Input Benchmark`**)
- **Rex CLI:** `rex do idrex` (supports `wad=…`, `fps=20`, `logs=true`), or for a remote server directly:
  ```sh
  rex -S myhost new doom --cwd ~/.local/share/idrex -- idrex --fps 20
  ```
- **Any shell on the server:** just `idrex`

### 4. Add more WADs (optional)

Drop extra IWADs (`doom.wad`, `doom2.wad`, `freedoom2.wad`, `tnt.wad`, `plutonia.wad`, `chex.wad`, `hacx.wad`) into `~/.local/share/idrex/wads/` **on the Rex server**. When `-iwad` is omitted, `idrex` auto-discovers WADs in `./wads`, `$IDREX_WAD_DIR`, `$DOOMWADDIR`, `~/.local/share/idrex/wads`, `~/Library/Application Support/idrex/wads`, `/opt/homebrew/share/idrex/wads`, and `/usr/local/share/idrex/wads`.

### 5. Experimental audio spike (`spike/audio`)

Audio is prototyped out-of-band over `com.superlogical.tunnel` on the [`spike/audio`](https://github.com/WhatMayBe/iDRex/tree/spike/audio) branch (zero SDL deps, 22.05 kHz stereo DMX SFX mixer):

```sh
git checkout spike/audio
make -j8

# Browser Web Audio API AudioWorklet player (zero client install, Mac + iOS)
./idrex --audio-open -iwad wads/freedoom1.wad

# Or native macOS CoreAudio receiver (no browser tab)
./idrex --audio -iwad wads/freedoom1.wad
# In another pane (add `rex -S myhost forward new -L 1993:127.0.0.1:1993` if remote):
./idrex_audio --port 1993 --buffer-ms 70
```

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
| [`src/rex_tty.c`](src/rex_tty.c) | Opens `/dev/tty` directly so Doom's `printf()` and our `stderr` logs never corrupt Kitty APC image frames. Switches the PTY to raw non-blocking mode (`ICANON`, `ECHO`, `ISIG`, `IXON` off), enters the alternate screen (`DEC 1049`), hides the cursor (`DEC 25`), pushes Kitty Keyboard mode (`CSI > 11 u`: flags `1 \| 2 \| 8`), and restores everything cleanly on exit/signals. Uses `select(2)` instead of `poll(2)` because macOS/XNU returns `POLLNVAL (0x20)` instead of `POLLOUT` on `/dev/tty`. |
| [`src/kitty_gfx.c`](src/kitty_gfx.c) | Packs `0x00RRGGBB` → RGB24 (`192 KB`), optionally zlib-compresses (`o=z`), base64-encodes, and writes 4 KB Kitty APC chunks with direct inline transfer (`t=d`, safe across remote Rex servers), fixed image slot reuse (`i=1`), and quiet mode (`q=2`). Brackets each frame in `DEC 2026` synchronized output to eliminate tearing. Uses Rex's reported cell pixel dimensions to fit an exact centered `4:3` rectangle (fixing Doom's `320×200` non-square pixel aspect ratio). Skips identical frames via FNV-1a and drops frames before writing when the PTY isn't ready. Includes `--halfblock` (`▀`, 24-bit ANSI) fallback. |
| [`src/kitty_input.c`](src/kitty_input.c) | Parses Kitty Keyboard Protocol press/repeat/release CSI sequences (`event_type` `1`/`2`/`3`), ignores OS repeats (`2`), and refcounts physical keys mapped to aliased Doom bindings (e.g. `W` and `↑` → `KEY_UPARROW`). Enabling flag `8` (`CSI > 11 u`, "report all keys as escape codes") is essential—without it, plain `WASD` still arrives as legacy ASCII bytes with no key-release event, so pressing an arrow key stops OS key-repeat and drops `W`. Falls back to legacy ASCII/SS3 input with a 120 ms auto-release timer for clients without Kitty keyboard encoding. |
| [`src/rex_status.c`](src/rex_status.c) | Emits rate-limited (~2 Hz) `OSC 7501` Program Status reports (`app=idrex`, `state`, `progress`, base64 `msg`) so Rex displays live level/HP/FPS in tab headers, the session picker, and Lua event listeners. |
| [`src/rex_gfx_bench.c`](src/rex_gfx_bench.c) | Standalone 320×200 renderer & input harness for benchmarking Rex throughput (`--burst`) and inspecting raw Kitty Keyboard press/release events before running Doom. |
| [`src/doomgeneric_rex.c`](src/doomgeneric_rex.c) | Implements the 6 upstream `doomgeneric` hooks (`DG_Init`, `DG_DrawFrame`, `DG_SleepMs`, `DG_GetTicksMs`, `DG_GetKey`, `DG_SetWindowTitle`) at native `320×200` (`fb_scaling=1`) with `-lm -lz` only—no SDL or X11. Auto-discovers installed IWADs when `-iwad` is omitted. |
| [`rex/idrex.lua`](rex/idrex.lua) | Optional Rex Lua module adding **`iDRex: Play…`** (`rex do idrex`) and **`iDRex: Graphics & Input Benchmark`** (`rex do idrex_bench`) to Rex's Command Palette, with a target-host `/bin/sh -c` launcher, forward-compatible `rex.ui.pick` WAD selector, and coupled live stats split panes. |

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
| Automap | `Tab` (`=` / `-` to zoom) |
| Quit cleanly | `Ctrl+Q` or `Ctrl+C` |

## Workspace Layout (Worktree-Ready)

```text
rex/
└── main/               # Primary checkout (this repository)
    ├── Makefile
    ├── docs/           # Concise subsystem design docs
    ├── rex/            # Rex Lua Command Palette module
    ├── scripts/        # fetch_deps.sh (upstream sources & IWAD)
    ├── src/            # Rex terminal backend + benchmark harness
    ├── third_party/    # Fetched ozkl/doomgeneric (gitignored)
    └── wads/           # Fetched freedoom1.wad (gitignored)
```

To spin up side-by-side branches using git worktrees:

```sh
git -C main worktree add ../experiment -b feat/experiment
```

## Dependencies & Credits

This project stands on top of a great stack of open-source software and terminal specs:

- **[Rex](https://www.superlogical.com/rex/docs)** by Superlogical — client/server terminal multiplexer, Lua actions, `OSC 7501` Program Status Protocol, and `com.superlogical.tunnel`.
- **[Ghostty / `libghostty`](https://ghostty.org/)** — terminal emulation core powering Rex's Kitty Graphics, Kitty Keyboard, and `DEC 2026` synchronized rendering.
- **[ozkl/doomgeneric](https://github.com/ozkl/doomgeneric)** (GPL-2.0) — minimal 6-function platform abstraction over Doom, fetched at build time by `scripts/fetch_deps.sh`.
- **[Chocolate Doom](https://www.chocolate-doom.org/)** & **[id Software DOOM](https://github.com/id-Software/DOOM)** (GPL-2.0) — the upstream engine codebase carried by `doomgeneric`.
- **[Freedoom](https://freedoom.github.io/)** (BSD-3-Clause) — free, open-source `freedoom1.wad` IWAD fetched at build time (not vendored in git).
- **[Kitty Graphics Protocol](https://sw.kovidgoyal.net/kitty/graphics-protocol/)** & **[Kitty Keyboard Protocol](https://sw.kovidgoyal.net/kitty/keyboard-protocol/)** — inline compressed frame rendering and press/repeat/release keyboard input.
- **[zlib](https://zlib.net/)** (zlib License) — fast per-frame payload compression (`o=z`).

## License

- **Original code in this repository** (`src/`, `rex/`, `scripts/`, `docs/`, `Makefile`) is licensed under the **MIT License** — see [`LICENSE`](LICENSE).
- **Compiled `idrex` binaries** link against upstream [`ozkl/doomgeneric`](https://github.com/ozkl/doomgeneric), which is licensed under the **GNU General Public License v2.0 (GPL-2.0)**; any distributed `idrex` binary is therefore subject to GPL-2.0.
- **Game data:** `freedoom1.wad` is fetched separately at build time under the **BSD-3-Clause** license. Commercial Doom IWADs are not included and must be supplied by the user.
