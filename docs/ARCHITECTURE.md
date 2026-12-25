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

## Source map

| Area | Implementation |
| --- | --- |
| Game integration | [doomgeneric_rex.c](../src/doomgeneric_rex.c) implements the six platform hooks, handles command-line options, and starts optional audio. [rex_args.h](../src/rex_args.h) validates numbers for all three binaries. |
| Data and saves | [rex_wad.c](../src/rex_wad.c) resolves games and ordered mods on the session host. [rex_saves.c](../src/rex_saves.c) selects slots by loaded content and commits saves atomically. |
| Terminal | [rex_tty.c](../src/rex_tty.c) owns `/dev/tty`, raw mode, atomic frame ordering, telemetry isolation, and restoration. |
| Video | [frame_pacer.h](../src/frame_pacer.h) keeps frame deadlines. [video_rate.c](../src/video_rate.c) adjusts the target and compression in adaptive mode. [kitty_gfx.c](../src/kitty_gfx.c) skips duplicates, fits the image to a centered 4∶3 rectangle, and sends Kitty Graphics or ANSI half blocks. |
| Input | [kitty_input.c](../src/kitty_input.c) tracks physical keys and translates them for movement, menus, and text entry. |
| Status and diagnostics | [rex_status.c](../src/rex_status.c) reports OSC 7501 program status. [rex_gfx_bench.c](../src/rex_gfx_bench.c) exercises the same keyboard, graphics, and terminal code without game data. |
| Audio | [rex_sound.c](../src/rex_sound.c) mixes sound effects on a separate thread. [rex_audio_srv.c](../src/rex_audio_srv.c) streams them over loopback to [CoreAudio](../src/idrex_audio.c) or the [embedded browser player](../web/player.html). |
| Rex integration | [idrex.lua](../rex/idrex.lua) registers game, audio, benchmark, and telemetry actions. It discovers games on the session host and manages native audio on the client. |

## Historical Rex 1.0.1 benchmarks on macOS

The following measurements predate the current frame scheduler and adaptive audio buffering.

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
    ├── src/            # Game, terminal backend, benchmark, and audio
    ├── tests/          # C, PTY, loopback, Lua, browser, and install checks
    ├── web/            # Browser player embedded in idrex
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
