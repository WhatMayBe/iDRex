# iDRex

Yes, [Rex](https://www.superlogical.com/rex/docs) runs Doom.

[doomgeneric](https://github.com/ozkl/doomgeneric) backend over standard terminal protocols (Kitty Graphics, Kitty Keyboard, `DEC 2026`, `OSC 7501`) via [`libghostty`](https://ghostty.org/)—builds with just a C compiler and `zlib` (no graphics or multimedia libraries needed), and works on any local or remote Rex server from Mac and iOS, with Freedoom and classic id Software WADs. Once Rex ships GUI blocks, we'll aim higher than Doom in a terminal.

## Setup

Rex separates the **server** (where Doom runs) from the **client** (the app you look at):

| Machine | Install | Required? |
| --- | --- | --- |
| **Rex Server** (local Mac, or remote Mac/Linux host) | `make install` (`idrex`, `rex_gfx_bench`, free WADs) | **Yes** |
| **Rex Client** (your Mac running Rex.app) | `~/.config/rex/idrex.lua` + `require("idrex")` | Optional (adds Command Palette launcher) |

*Playing locally? Your Mac is both server and client.*

### Prerequisites (on the Rex server)

- **macOS:** `xcode-select --install` (`clang`, `make`, `zlib`, `curl`, `unzip`)
- **Linux (Debian/Ubuntu):** `sudo apt install clang make zlib1g-dev curl unzip git` *(or `make CC=gcc`)*
- **[Rex](https://www.superlogical.com/rex/docs)** `1.0.1+` (or any Kitty Graphics + Kitty Keyboard terminal)

### 1. Install on the Rex server

```sh
git clone https://github.com/WhatMayBe/iDRex.git
cd iDRex
make install
```

Fetches `ozkl/doomgeneric` and free IWADs (`doom1.wad`, `freedoom1.wad`, `freedoom2.wad`, `freedm.wad`, `hacx.wad`), builds `idrex` and `rex_gfx_bench`, and installs into `~/.local/bin`, `~/.local/share/idrex/wads`, and `~/.config/rex/idrex.lua` (no `sudo`). Ensure `~/.local/bin` is on `PATH`. Update with `make update`; remove with `make uninstall` (preserves custom WADs).

### 2. (Optional) Enable Command Palette on your Rex client

- **Local Mac** (`idrex.lua` is already in `~/.config/rex/`):
  ```sh
  echo 'require("idrex")' >> ~/.config/rex/init.lua
  rex config reload
  ```
- **Remote server** (run on your client Mac):
  ```sh
  mkdir -p ~/.config/rex
  curl -fsSL https://raw.githubusercontent.com/WhatMayBe/iDRex/main/rex/idrex.lua -o ~/.config/rex/idrex.lua
  echo 'require("idrex")' >> ~/.config/rex/init.lua
  rex config reload
  ```

### 3. Play

- **Command Palette:** **`iDRex: Play…`** (or **`iDRex: Graphics & Input Benchmark`**)
- **Rex CLI:** `rex do idrex`
- **Shell on server:** `idrex`

Flags: `--fps N` (default `35`), `--halfblock` (24-bit ANSI fallback), `--no-zlib`, `--no-status`, `--audio`, `--audio-open`, `--rex-help`. Drop extra IWADs (`doom.wad`, `doom2.wad`, `tnt.wad`, `plutonia.wad`) or PWADs into `~/.local/share/idrex/wads/` (or `pwads/`) on the server and they appear in **`iDRex: Play…`**.

### 4. (Optional, Rex 1.1+) Play in a Rex block

`idrex-block` is an optional Rex block plugin that makes Doom a block type of its own (`io.github.whatmaybe.idrex.doom`), with saved options and saves per block. It is not built by default; on the machine whose Rex server runs the game:

```sh
make install-block   # builds it (fetching cJSON on first use) and installs it
echo 'require("idrex-block")' >> ~/.config/rex/init.lua
rex config reload
```

Then pick **`iDRex: Play in Block…`** from the Command Palette, run `rex do idrex_block wad=freedoom1.wad`, or split the focused pane with `rex block new io.github.whatmaybe.idrex.doom '{"wad":"freedoom1.wad"}'`. The palette lists the actions of the Mac you're using, so if the game runs on a remote Rex server, that Mac also needs `idrex.lua` and `require("idrex")` (step 2); the plugin itself only needs to be on the server. Details: [`docs/05_block_plugin.md`](docs/05_block_plugin.md).

## Audio (Experimental)

Opt-in 22.05 kHz stereo sound-effects mixer built directly into `idrex` (no external audio libraries needed) and streamed out-of-band over Rex's tunnel (`com.superlogical.tunnel`). **`iDRex: Play with Audio…`** automatically uses the native macOS CoreAudio receiver (`idrex_audio`) on Mac—auto-forwarding remote servers and cleaning up both receiver and tunnel on exit—and falls back to the browser `AudioWorklet` player on iOS or clients without `idrex_audio`.

```sh
# Native macOS CoreAudio receiver (zero browser tab):
idrex --audio
# On your Mac (add `rex -S myhost forward new -L 1993:127.0.0.1:1993` if remote):
idrex_audio --port 1993 --buffer-ms 70 --exit-on-eof

# Or browser AudioWorklet player (Mac + iOS, auto-forwarded by `rex open`):
idrex --audio-open
```

**Platform limitations:**
- **No native terminal/Rex audio protocol yet:** Rex 1.0.1 has no PTY audio escape sequence or audio block, so sound rides out-of-band over `com.superlogical.tunnel` instead of inside the terminal pane.
- **SFX only:** Decodes Doom DMX sound effects; MIDI/MUS background music is not yet implemented.
- **Browser autoplay & iOS backgrounding:** `--audio-open` requires one click on **Start Audio** in the opened tab, and iOS Safari may suspend audio if backgrounded.
- **macOS-only native receiver:** `idrex_audio` uses CoreAudio (`AudioToolbox`) and needs a `rex forward` tunnel for remote hosts.
- **~105–125 ms latency & shared-link congestion:** Fixed 70 ms jitter buffer lags video slightly (~70–85 ms), and high-FPS video on a slow link can starve audio on the shared tunnel (lower `--fps`).

## Controls

| Action | Key(s) |
| --- | --- |
| Move forward / back | `W` / `S` or `↑` / `↓` |
| Turn left / right | `←` / `→` |
| Strafe left / right | `A` / `D` |
| Fire / Use | `Ctrl` or `F` / `Space` or `E` |
| Run / Weapons | `Shift` / `1`–`7` |
| Menu / Automap | `Esc` / `Tab` (`=`/`-` zoom) |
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

- **Original code in this repo** (`src/`, `rex/`, `scripts/`, `docs/`, `Makefile`): **MIT** — see [`LICENSE`](LICENSE).
- **Compiled `idrex` binaries:** **GPL-2.0** (linked against `ozkl/doomgeneric`).
- **Game data:** Free IWADs are fetched at build time under their respective licenses (e.g. Freedoom: BSD-3-Clause; Doom Shareware: id Software shareware; Hacx 1.2: freeware). Commercial IWADs are not included.
