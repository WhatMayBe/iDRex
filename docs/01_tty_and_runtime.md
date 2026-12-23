# 01 — TTY & Runtime Architecture

`idrex` is a standalone C binary that runs Doom inside any Rex terminal pane. It links against **no** Rex libraries, GUI toolkits, or audio frameworks — everything flows over standard POSIX terminal byte streams.

## 1. The Two-Pipe PTY Mental Model

From Doom's perspective, Rex is not a window system with a GPU or keyboard API. It is a pseudoterminal (PTY) exposing two byte streams:

```text
+------------------+     escape sequences / frames     +-------------------+
|      idrex       | --------------------------------> |    Rex Terminal   |
|  (doomgeneric +  |         (write to /dev/tty)       |  (Kitty graphics  |
|   iDRex glue)    | <-------------------------------- |   + keyboard UI)  |
+------------------+     Kitty key events / bytes      +-------------------+
                             (read from /dev/tty)
```

No IPC sockets, shared memory, or Rex SDK calls are used. Frames, title updates, and status metadata go out as terminal escape sequences; keypresses arrive as bytes.

## 2. Dedicated `/dev/tty` Stream Isolation

In [`src/rex_tty.c`](../src/rex_tty.c), `rex_tty_init()` opens `/dev/tty` directly (`O_RDWR | O_NOCTTY`) rather than writing frames to `STDOUT_FILENO`. This keeps graphics and input completely separate from Doom's own `printf()`/`puts()` output and `idrex` diagnostics.

`STDOUT_FILENO` is redirected based on whether `stderr` is attached to the live pane:

| Condition | `STDOUT_FILENO` target | `rex_tty_log_enabled()` | Why |
| --- | --- | --- | --- |
| `!isatty(STDERR_FILENO)` (e.g., `2> doom.log`) | `dup2(STDERR_FILENO, STDOUT_FILENO)` (line-buffered) | `1` | Doom startup output and FPS logs land cleanly in the log file. |
| `isatty(STDERR_FILENO)` (interactive pane) | `/dev/null` | `0` | Stray prints can never interleave with or corrupt Kitty APC image chunks. |

## 3. Raw Non-Blocking `termios`

After saving the shell's original settings with `tcgetattr()`, `rex_tty_init()` switches `g_tty_fd` into raw mode and applies `O_NONBLOCK` via `fcntl(F_SETFL)`.

| Flag / Setting | Change | Plain-English Purpose |
| --- | --- | --- |
| `ICANON` | off | Deliver every keypress immediately instead of buffering until Enter. |
| `ECHO` | off | Do not echo typed characters over rendered game frames. |
| `ISIG` | off | Stop terminal from turning `Ctrl+C`/`Ctrl+Q` into signals so Doom sees Ctrl (exit is handled in the input parser). |
| `IEXTEN` | off | Disable implementation-defined input preprocessing. |
| `IXON` | off | Disable `Ctrl+S` / `Ctrl+Q` software flow control. |
| `ICRNL` | off | Preserve CR (`13`) vs. LF (`10`) as distinct keys. |
| `BRKINT`, `INPCK`, `ISTRIP` | off | Disable break-interrupt signals, parity checks, and 8th-bit stripping. |
| `VMIN = 0`, `VTIME = 0` | set | Make `read()` return immediately when no input bytes are queued. |
| `O_NONBLOCK` | on | Ensure reads and pre-frame writes never stall the game loop. |

## 4. Screen Lifecycle, Keyboard Protocol & Cleanup

On startup, `rex_tty_init()` emits `k_enter_seq` to enter "game mode", and registers `rex_tty_shutdown()` with `atexit()` plus fatal signal handlers (`SIGINT`, `SIGTERM`, `SIGHUP`, `SIGQUIT`).

| Phase | Sequence | Effect |
| --- | --- | --- |
| Enter | `CSI ? 1049 h` (`\x1b[?1049h`) | Switch to alternate screen buffer (preserves shell scrollback). |
| Enter | `CSI ? 25 l` (`\x1b[?25l`) | Hide text cursor. |
| Enter | `CSI > 11 u` (`\x1b[>11u`) | Push Kitty Keyboard mode: bits `1` (disambiguate), `2` (press/repeat/release), and `8` (report all keys as escape codes so plain WASD and standalone modifiers emit release events). |
| Enter | `CSI 2 J` + `CSI H` | Clear screen and home cursor. |
| Exit | `APC G a=d,d=i,i=1,q=2 ST` | Delete Kitty image slot `i=1` quietly. |
| Exit | `OSC 7501;state=done:app=idrex ST` (`\x1b]7501;...\x1b\\`) | Reset Rex tab/session status to `done`. |
| Exit | `CSI < u` (`\x1b[<u`) | Pop Kitty Keyboard mode back to shell default. |
| Exit | `CSI ? 25 h` / `CSI ? 1049 l` | Show cursor and leave alternate screen. |

`rex_tty_shutdown()` is guarded by `g_shutting_down` (`volatile sig_atomic_t`), so calling it from both a signal handler and `atexit()` is idempotent. After emitting `k_exit_seq` (best-effort), it restores `g_orig_termios` via `tcsetattr(..., TCSANOW, ...)` and closes `g_tty_fd`. Signal handlers then restore `SIG_DFL` and re-`raise(sig)`.

## 5. macOS/XNU `poll(2)` Quirk (`POLLNVAL`)

On macOS/XNU, calling `poll(2)` on a `/dev/tty` descriptor returns `POLLNVAL` (`0x20`) instead of `POLLOUT`, which would make readiness checks fail and drop every frame.

To avoid that, `wait_writable()` in [`src/rex_tty.c`](../src/rex_tty.c) uses `select(2)` (checking `fd < FD_SETSIZE`):

- **`rex_tty_can_write()`** calls `wait_writable(g_tty_fd, 0)` before starting a frame; if the PTY buffer is full, the caller drops the frame rather than building latency.
- **`rex_tty_write_all()`** loops until all `len` bytes are written, retrying on `EINTR` or `EAGAIN`/`EWOULDBLOCK` via `wait_writable(g_tty_fd, 50)`. Once a Kitty APC frame begins, it must finish completely or the terminal parser stalls waiting for `ST` (`\x1b\\`).

## 6. `SIGWINCH` Resize Handling

A `SIGWINCH` handler sets `volatile sig_atomic_t g_resized = 1` (async-signal-safe). On each frame, `DG_DrawFrame()` calls `rex_tty_consume_resize(&sz)`:

- When `g_resized` is set, it clears the flag, invokes `ioctl(g_tty_fd, TIOCGWINSZ, &ws)` to refresh `cols`, `rows`, `xpixel`, and `ypixel`, and returns `1` so the renderer forces a redraw.
- Rex populates `xpixel` and `ypixel` at startup, allowing exact aspect-ratio sizing without guessing character cell proportions.

## 7. The 6-Function `doomgeneric` Seam

[`src/doomgeneric_rex.c`](../src/doomgeneric_rex.c) isolates all platform integration behind the six hooks required by `doomgeneric` (`DOOMGENERIC_RESX=320`, `DOOMGENERIC_RESY=200`):

| Hook | Responsibility |
| --- | --- |
| `DG_Init()` | Calls `rex_tty_init()`, creates `kitty_gfx_renderer_t`, initializes `kitty_input` and `rex_status`, records start time (`CLOCK_MONOTONIC`), emits initial status and optional init log. |
| `DG_DrawFrame()` | Polls input, consumes `SIGWINCH` resize (forcing redraw), enforces optional `--fps` cap (default `35`), draws `DG_ScreenBuffer`, logs per-second wire/encode/write stats if logging is enabled, and updates OSC 7501 status. |
| `DG_SleepMs(ms)` | Sleeps via `usleep(ms * 1000)`. |
| `DG_GetTicksMs()` | Returns elapsed milliseconds since `DG_Init()` via `rex_tty_now_ms()`. |
| `DG_GetKey(pressed, key)` | Polls `/dev/tty` via `kitty_input_poll()` and pops queued Doom key events via `kitty_input_pop()`. |
| `DG_SetWindowTitle(title)` | Writes OSC 2 (`\x1b]2;iDRex — <title>\x07` or `iDRex`) to `/dev/tty`. |

Runtime flags (`--fps N`, `--no-zlib`, `--halfblock`, `--no-status`, `--rex-help`) are stripped in `main()` before forwarding the remaining arguments to `doomgeneric_Create()`.

## 8. Zero-Flag IWAD Auto-Discovery

If `-iwad` is not passed on the command line, `find_default_iwad()` searches these directories in order, stopping at the first directory containing at least one `.wad` file (case-insensitive):

1. `./wads`
2. `$IDREX_WAD_DIR`
3. `$DOOMWADDIR`
4. `$XDG_DATA_HOME/idrex/wads` (falls back to `$HOME/.local/share/idrex/wads`)
5. `$HOME/Library/Application Support/idrex/wads`
6. `/opt/homebrew/share/idrex/wads`
7. `/usr/local/share/idrex/wads`

Within the matching directory, `find_wad_in_dir()` ranks candidates by this preference order (any other `.wad` ranks last):

`doom.wad`, `doomu.wad`, `doom2.wad`, `freedoom1.wad`, `freedoom2.wad`, `doom1.wad`, `tnt.wad`, `plutonia.wad`, `chex.wad`, `hacx.wad`.

## 9. Minimal-Dependency Build & Install Layout

[`Makefile`](../Makefile) builds both `rex_gfx_bench` and `idrex` with `clang -O2`, `-D_DEFAULT_SOURCE` (for POSIX APIs under Linux glibc), and only `-lm -lz`. `make deps` runs [`scripts/fetch_deps.sh`](../scripts/fetch_deps.sh) to shallow-clone `ozkl/doomgeneric` and download Freedoom Phase 1 (`v0.13.0`, `freedoom1.wad`) into `third_party/` and `wads/`.

With default `PREFIX=$(HOME)/.local` and `REX_CONFIG_DIR=$(HOME)/.config/rex`:

| Target | Path | Contents |
| --- | --- | --- |
| `make install` | `$(PREFIX)/bin/` | `idrex`, `rex_gfx_bench` (`0755`) |
| `make install` | `$(PREFIX)/share/idrex/wads/` | `wads/*.wad` (`0644`) |
| `make install` | `$(REX_CONFIG_DIR)/idrex.lua` | Rex Command Palette action (`0644`) |
| `make uninstall` | Removes all three | Deletes binaries, `idrex.lua`, `wads/`, and empty `share/idrex/` |

Enable the Rex action once with `echo 'require("idrex")' >> ~/.config/rex/init.lua` and `rex config reload`.
