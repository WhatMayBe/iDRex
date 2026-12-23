# iDRex

Yes, [Rex](https://www.superlogical.com/rex/docs) runs Doom.

Zero-dependency [doomgeneric](https://github.com/ozkl/doomgeneric) backend over standard terminal protocols (Kitty Graphics, Kitty Keyboard, `DEC 2026`, `OSC 7501`) via [`libghostty`](https://ghostty.org/)—works on any local or remote Rex server from Mac and iOS, with Freedoom and classic id Software WADs. Once Rex ships GUI blocks, we'll aim higher than Doom in a terminal.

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

Fetches `ozkl/doomgeneric` and free IWADs (`doom1.wad`, `freedoom1.wad`, `freedoom2.wad`, `freedm.wad`, `hacx.wad`), builds `idrex` and `rex_gfx_bench`, and installs into `~/.local/bin`, `~/.local/share/idrex/wads`, and `~/.config/rex/idrex.lua` (no `sudo`). Ensure `~/.local/bin` is on `PATH`. Remove with `make uninstall`.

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

Flags: `--fps N` (default `35`), `--halfblock` (24-bit ANSI fallback), `--no-zlib`, `--no-status`, `--rex-help`. Drop extra IWADs (`doom.wad`, `doom2.wad`, `tnt.wad`, `plutonia.wad`) or PWADs into `~/.local/share/idrex/wads/` (or `pwads/`) on the server and they appear in **`iDRex: Play…`**.

*Experimental out-of-band audio lives on the [`spike/audio`](https://github.com/WhatMayBe/iDRex/tree/spike/audio) branch.*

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
