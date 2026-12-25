# iDRex

Yes, [Rex](https://www.superlogical.com/rex/docs) runs Doom.

iDRex connects [doomgeneric](https://github.com/ozkl/doomgeneric) to Rex through Kitty Graphics, Kitty Keyboard, synchronized output, and Rex program status. Run the game on a Mac or Linux server and play from a local or remote Rex client. The terminal carries video and input. Optional sound effects travel separately.

## Setup

### 1. Install on the game server

On macOS, run `xcode-select --install` to get the build tools. On Debian or Ubuntu, run `sudo apt install clang make patch zlib1g-dev curl unzip git`. Use [Rex](https://www.superlogical.com/rex/docs) 1.0.1+ or a terminal with Kitty Graphics and Kitty Keyboard support.

```sh
git clone https://github.com/WhatMayBe/iDRex.git
cd iDRex
make -j4 install
```

Installation fetches the pinned [engine revision](scripts/fetch_deps.sh) and checks the [SHA-256 hashes](scripts/wads.sha256) of the five bundled game files. It installs the binaries in `~/.local/bin`, the WADs in `~/.local/share/idrex/wads`, and the launcher in `~/.config/rex/idrex.lua`. On macOS it also installs `idrex_audio`. Add `~/.local/bin` to `PATH`.

Update with `make update`. Installation records the WADs and launcher it owns. Updates and `make uninstall` leave other WADs, locally modified copies, symlinks, mods, and saves in place. This includes WADs from older installations without a receipt. If a cached dependency differs from the pinned copy, move it aside before retrying. The fetcher leaves the existing file in place.

### 2. Enable the optional Command Palette launcher

A Mac running both Rex and the game already has the launcher after installation. For a remote game server, first copy [rex/idrex.lua](rex/idrex.lua) from the same checkout to `~/.config/rex/idrex.lua` on the client Mac.

From a checkout on the client, append [the optional loader](rex/enable.lua) once. It skips a missing launcher and reports errors in an installed one.

```sh
cat rex/enable.lua >> ~/.config/rex/init.lua
rex config check
rex config reload
```

On the client, run `make uninstall` and then `rex config reload` to remove the installed actions. Install and uninstall leave `init.lua` untouched. If it still contains the old `require("idrex")` line, uninstall leaves an inactive module so Rex can keep loading your config. Remove that line and rerun `make uninstall` to remove the module, or replace the line with the optional loader before uninstalling. Locally edited and symlinked launchers stay in place.

### 3. Play

Choose **iDRex: Play…** in the Command Palette, run `rex do idrex`, or type `idrex` on the server. For diagnostics, use **iDRex: Graphics & Input Benchmark** or **iDRex: Open Telemetry Pane**.

The game defaults to 35 fps. For a slower connection, run `idrex --adaptive`. The game adjusts frame rate and lossless compression when terminal writes slow down. Use `--fps 25` for a fixed cap or `--adaptive --fps 25` to adapt up to 25 fps. Game logic and input continue at their usual rate.

The Rex play actions enable adaptation on remote sessions unless you specify `fps`. Use `rex do idrex adaptive=false` to turn it off or `rex do idrex adaptive=true fps=25` to set an adaptive ceiling. Older game hosts keep their fixed pacing.

Run `idrex --rex-help` for all terminal options. Use `--halfblock` for terminals without Kitty Graphics, `--no-zlib` for uncompressed frames, or `--no-status` to suppress the tab title and program status.

## Games, mods, and saves

Put games in `~/.local/share/idrex/wads/` and mods in `~/.local/share/idrex/pwads/` on the server. Both directories are searched. `idrex --list-wads` prints the type and absolute path of each recognized file without starting Doom. Hosts with `rex.exec.session` and a current iDRex binary use the same header-based discovery in the picker. Older hosts infer types from names and folders. With map mods, automatic selection checks the map markers in the installed games, including renamed files. Use `-iwad` to choose the base yourself, especially for mods that mix `ExMy` and `MAPxx` levels.

```sh
idrex -iwad freedoom1.wad
idrex -iwad freedoom2.wad -file first.wad "my mod.wad"
idrex -file episode.wad
```

Each base game and ordered set of mods has its own save slots. Moving or renaming identical data keeps the same slots. Changing content or mod order selects another directory under `$XDG_DATA_HOME/idrex/saves/`, or `~/.local/share/idrex/saves/` by default. The startup log prints the selected directory.

iDRex can save large levels that exceed the original game's 176 KiB limit. If a save fails, the previous slot stays intact. Check the in-game message and the log for the affected path and error.

**Existing saves stay in place.** To open old shared slots, select the matching game and mods and pass `--save-dir .savegame` from the original working directory. For games previously started from the palette, use `--save-dir "$HOME/.local/share/idrex/.savegame"` or `rex do idrex save_dir=.savegame`. The override also writes new saves there.

Use `-loadgame 0` to start from the first slot. For example, `idrex -iwad freedoom1.wad --save-dir .savegame -loadgame 0` loads the first shared slot. If the slot is missing or its header is incompatible, startup restores the terminal and reports the path. During play, dismiss the load error to keep playing the current level.

## Audio (experimental)

**iDRex: Play with Audio…** uses a local `idrex_audio` receiver on supported Mac clients and forwards remote sessions through Rex. The launcher asks the game host and Rex to allocate free ports for each session. Other clients open the browser player. On a client Mac that only has the Lua launcher, run `make idrex_audio` from a checkout and install that binary in `~/.local/bin` to use native audio.

```sh
# Start the game on the server
idrex --audio

# Run on the Mac in a separate terminal for remote games
rex -S myhost forward new -L 1993:127.0.0.1:1993

# Start the native receiver in another terminal on the Mac
idrex_audio --port 1993 --connect-timeout 15

# Or start the game with the browser player and click Start Audio
idrex --audio-open
```

`--audio-open` starts just the browser listener by default. If port 1994 is busy, it opens a free port. An explicit `--audio-ws-port` must be available. `--audio` requests both listeners and keeps either one running if the other port is busy. Set a port to zero to disable that listener. Use `--audio-pcm-port auto --audio-ws-port 0` for a native-only session with a free port. The startup log shows the selected port.

Both receivers start with a 120 ms target. They increase it on late packets and reduce it as delivery settles, within a 40–160 ms range. For a fixed target, pass `--buffer-ms 70` to the native client or turn off automatic adjustment in the browser. The native client retries interrupted streams. `--exit-on-eof` stops after an established stream ends. `--connect-timeout` bounds the wait for a complete packet at startup and on reconnection.

For lower latency on a Mac, update the client launcher and receiver, then run `rex do idrex_audio low_latency=true`. For a manual connection, use `idrex_audio --low-latency --port 1993`. This sends effects directly to the output AudioUnit while keeping the adaptive network buffer. AudioQueue remains the default and fallback. Browser playback is unchanged.

The mixer streams sound effects only. Audio can lag video on a congested tunnel. Lower `--fps` to limit video traffic if congestion persists. Safari may suspend a background tab on iOS. See [audio transport and buffering](docs/04_audio_streaming_and_sync.md) for protocol details and historical measurements.

## Development and testing

```sh
make -j4                          # Build the binaries and fetch only the engine
./scripts/fetch_deps.sh --freedoom-only
make -j4 test
```

Tests use Python 3.9+, disposable terminals and homes, and loopback sockets. The C and browser tests replay captured packet timings without opening an audio device. Node.js and Lua enable the browser and launcher tests. Without both Freedoom IWADs the gameplay tests skip. Set `IDREX_TEST_WADS` to reuse a directory containing `freedoom1.wad` and `freedoom2.wad`. Native receiver tests run on macOS with output disabled.

Run `make test-bundled` for title, level, save, and reload checks on all five games. Use `make test-maps` to save and reload every map in the bundle. Run `make -j4 release-check` for the regression suite with all five verified WADs, Node.js, and Lua. Use `./idrex --version` to identify the build and `make check-install` to compare the installed binaries and launcher with this checkout. See [release checks](docs/05_release_checks.md) for remote gameplay, audio, and commit verification.

To compare video settings, use `rex do idrex_bench adaptive=true fps=25` for a paced benchmark or `python3 -B tests/measure_video.py --kib 768` to run the same Freedoom scene with fixed and adaptive pacing on a rate-limited terminal. See [video measurements](docs/02_video_rendering.md#measuring-recovery) for details.

[Architecture and subsystem notes](docs/README.md) describe the renderer, keyboard protocol, save layout, and audio paths.

## Controls

| Action | Key(s) |
| --- | --- |
| Move forward / back | `W` / `S` or `↑` / `↓` |
| Turn left / right | `←` / `→` |
| Strafe left / right | `A` / `D` |
| Fire / Use | `Ctrl` or `F` / `Space` or `E` |
| Run / Weapons | `Shift` / `1`–`7` |
| Menu / Automap | `Esc` / `Tab` (`=`/`-` zoom) |
| Automap follow / grid | `F` / `G` while the map is open. `Ctrl` still fires. |
| Quit | `Ctrl+Q` or `Ctrl+C` |

## Credits

- [Rex](https://www.superlogical.com/rex/docs) — client/server terminal multiplexer and Lua actions
- [Ghostty / `libghostty`](https://ghostty.org/) — terminal rendering core
- [ozkl/doomgeneric](https://github.com/ozkl/doomgeneric) — 6-hook Doom platform layer (GPL-2.0)
- [Chocolate Doom](https://www.chocolate-doom.org/) & [id Software DOOM](https://github.com/id-Software/DOOM) — engine codebase (GPL-2.0)
- [Freedoom](https://freedoom.github.io/) — free IWADs (BSD-3-Clause)
- [Kitty Graphics](https://sw.kovidgoyal.net/kitty/graphics-protocol/) & [Keyboard](https://sw.kovidgoyal.net/kitty/keyboard-protocol/) protocols — inline frames and key release events
- [zlib](https://zlib.net/) — per-frame compression

## License

- **Original code in this repo** (`src/`, `rex/`, `web/`, `tests/`, `scripts/`, `docs/`, `Makefile`): **MIT** — see [`LICENSE`](LICENSE).
- **Engine patches** in `src/patches/` apply to GPL-2.0-or-later doomgeneric code and retain its license.
- **Compiled `idrex` binaries:** **GPL-2.0** (linked against `ozkl/doomgeneric`).
- **Game data:** Free IWADs are fetched at build time under their respective licenses (e.g. Freedoom: BSD-3-Clause; Doom Shareware: id Software shareware; Hacx 1.2: freeware). Commercial IWADs are not included.
