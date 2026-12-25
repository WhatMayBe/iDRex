# 01 — Terminal and runtime

## Terminal lifecycle

The six [doomgeneric hooks](../src/doomgeneric_rex.c) run in the game process on the session host. The game reads and writes a dedicated `/dev/tty` descriptor. A terminal with Kitty Graphics and Kitty Keyboard support can run the binary directly. Rex adds the launcher, session persistence, and optional audio forwarding.

[rex_tty.c](../src/rex_tty.c) opens the terminal with `O_RDWR | O_NOCTTY | O_CLOEXEC` and isolates ordinary stdio before emitting graphics.

| Initial stderr | Where diagnostics go |
| --- | --- |
| Redirected to a file or pipe | Both stdout and stderr use that destination. When the launcher sets `IDREX_LOG_FILE`, the PID-specific telemetry path points to it. |
| Interactive terminal | Both streams go to `/tmp/idrex_telemetry_<pid>.log`. If opening the log fails, stdout goes to `/dev/null` and diagnostic counters are disabled. |

The game saves the original terminal settings, disables canonical input, echo, signal generation, flow control, and carriage-return translation, and sets `VMIN` and `VTIME` to zero. Nonblocking reads let the game poll input on each tick. Raw mode makes the game responsible for Ctrl+C and Ctrl+Q.

| Stage | Sequences or operation |
| --- | --- |
| Enter | `CSI ? 1049 h` switches to the alternate screen, `CSI ? 25 l` hides the cursor, `CSI ? 1004 h` requests focus reports, `CSI > 11 u` enables Kitty Keyboard, and `CSI ? u` requests the active flags. The terminal is cleared and the cursor returns home. |
| Resize | `SIGWINCH` sets a flag. At the next draw, `TIOCGWINSZ` refreshes character and pixel dimensions. A forced redraw stays pending through backpressure. |
| Normal exit | Allow up to 100 ms for pending output, cancel any incomplete command, close synchronized output if necessary, mark program status done when enabled, delete image 1, pop the keyboard flags, disable focus reports, and restore the cursor, screen, and terminal settings. |
| Signal exit | `SIGINT`, `SIGTERM`, `SIGHUP`, and `SIGQUIT` use a separate best-effort handler with no allocation or drain loop. It restores terminal settings, removes the telemetry link or log, restores the signal default, and raises it again. |

Terminal setup registers an idempotent exit handler. Fatal engine diagnostics are saved before upstream cleanup and printed on the normal screen. The build redirects the upstream error function definition and the save-directory call site. The [engine patches](../src/patches) apply to build copies and leave the checked-out engine untouched.

## Drawing and backpressure

On macOS the PTY readiness check uses `select` because `poll` on `/dev/tty` returned `POLLNVAL` in the original Rex tests. Socket clients can use `poll` normally.

The output buffer holds a single frame plus up to 1 KiB of control messages. A write that reaches `EAGAIN` preserves its byte offset. New frames wait for a future draw opportunity, and status updates follow the pending frame. The game and input loop never wait for a blocked writer. [Video rendering](02_video_rendering.md) explains pacing, duplicate detection, and timing counters.

| Hook | Responsibility |
| --- | --- |
| `DG_Init` | Enter terminal mode, create the renderer, and initialize input, status, and the monotonic clock. |
| `DG_DrawFrame` | Poll input, handle resizing, and render when a frame is due. Check adaptive pacing, publish timings, and update the title and status even between frames. |
| `DG_SleepMs` | Use the engine's existing sleep budget to drain pending bytes, then sleep for the remainder. |
| `DG_GetTicksMs` | Return milliseconds since initialization. |
| `DG_GetKey` | Poll input and translate the next queued key using the current gameplay or text-entry state. |
| `DG_SetWindowTitle` | Store the game title. The next draw publishes the initialized state. |

## Games and saves

[rex_wad.c](../src/rex_wad.c) handles `--list-wads`, bare filenames, and automatic base selection. A path supplied explicitly takes precedence. Search starts with `./wads` and `./pwads`, then `IDREX_WAD_DIR` and `DOOMWADDIR`. Each of the following roots contributes `wads` and `pwads` in that order.

1. `$XDG_DATA_HOME/idrex` when the environment variable is absolute
2. `$HOME/.local/share/idrex`
3. `$HOME/Library/Application Support/idrex`
4. `/opt/homebrew/share/idrex`
5. `/usr/local/share/idrex`

Directory aliases are deduplicated. The header identifies each WAD as a base game (`IWAD`) or a mod (`PWAD`). Without mods, automatic selection prefers the first directory containing a base game. With map mods, the first directory containing a compatible base wins. The mod markers `ExMy` and `MAPxx` must match the base game's `E1M1` or `MAP01` marker. Renaming the game does not hide its map family. Automatic selection skips shareware and checks known filenames against the engine's mission assignments. Mixed map families and missing matches require an explicit `-iwad`. A PWAD supplied with `-iwad` joins the ordered mod list. Missing mods abort startup.

[rex_saves.c](../src/rex_saves.c) computes a content identifier from the length and bytes of each loaded WAD in engine order. It uses the engine's existing SHA-1 implementation for identification. The default path is `$XDG_DATA_HOME/idrex/saves/<id>/`, `$HOME/.local/share/idrex/saves/<id>/`, or `./.savegame/<id>/` when neither home is available. An explicit `--save-dir PATH` bypasses grouping for both read and write access. Legacy slots are never copied automatically.

A [build-time patch](../src/patches/g_game.patch) routes menu saves and quicksaves through `idrex_write_save`. The engine streams the original format to disk without the vanilla 176 KiB buffer limit. Each write gets a unique temporary file beside its destination. Write, flush, sync, and close checks all precede a single rename. An error preserves the old slot, refreshes the menu, and shows an in-game dialog. The log includes the path and error. Concurrent successful writes to the same slot still follow last-writer-wins behavior.

The [startup](../src/patches/d_main.patch) and [menu](../src/patches/m_menu.patch) paths pass the entire slot filename to the engine. It copies the path for the next tick because the slot lookup reuses its buffer. Before starting a new level, `idrex_begin_load` checks that the slot is a regular file with room for the header, a final save marker, and a compatible version. A failed startup load exits with a diagnostic after terminal cleanup. A failed menu or quickload at this stage refreshes the slots and leaves the current level running. The engine still handles errors during deserialization.

## Build and installation

The [Makefile](../Makefile) orders engine checkout before compilation and tracks headers for both first-party and upstream objects. `make engine` checks the pinned revision. `make bundled-wads` stages missing downloads and verifies the extracted contents against [the manifest](../scripts/wads.sha256). `make deps` performs both tasks.

| Default destination | Files |
| --- | --- |
| `$(PREFIX)/bin` | `idrex`, `rex_gfx_bench`, and on macOS `idrex_audio` |
| `$(PREFIX)/share/idrex/wads` | Only the five entries in the bundled WAD manifest |
| `$(REX_CONFIG_DIR)/idrex.lua` | The standalone launcher |

`PREFIX` defaults to `$HOME/.local` and `REX_CONFIG_DIR` to `$HOME/.config/rex`. The installer records the WADs it creates in `$(PREFIX)/share/idrex/.installed-wads.sha256`. A bundled file is eligible for replacement or removal only when its current contents match the last installed digest. Missing receipts, symlinks, and changed files are treated as local copies. Uninstall also removes the binaries and empty data directories.

The launcher receipt in `$(REX_CONFIG_DIR)/.idrex.sha256` tracks the installed module. For older installs, the installer recognizes an exact copy of the current launcher or one of the [previous unmodified launchers](../scripts/legacy-launchers.sha256). A direct `require("idrex")` in `init.lua` needs an inert module after uninstall. The [optional loader](../rex/enable.lua) lets uninstall remove the module and receipt. Neither path edits `init.lua`. See [setup and testing](../README.md) for commands.
