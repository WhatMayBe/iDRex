# Input & Rex Integration

`iDRex` (`idrex`) speaks standard terminal protocols over `/dev/tty` instead of linking against Rex directly. This keeps the C backend tiny and lets Rex handle remote streaming, session persistence, and split-pane telemetry transparently.

Related files: [`kitty_input.h`](../src/kitty_input.h), [`kitty_input.c`](../src/kitty_input.c), [`rex_tty.c`](../src/rex_tty.c), [`rex_status.h`](../src/rex_status.h), [`rex_status.c`](../src/rex_status.c), [`doomgeneric_rex.c`](../src/doomgeneric_rex.c), [`rex/idrex.lua`](../rex/idrex.lua).

## 1. Why Traditional Terminals Break FPS Movement

Classic POSIX PTYs transmit bytes, not key states:

- **No key-release events:** pressing `W` sends `'w'`, but releasing `W` sends nothing. Doom expects explicit press and release edges.
- **OS key-repeat stalls on chords:** holding `W` generates repeat bytes until you press another key (such as `←`). The OS stops repeating `W` and starts repeating `←`, making forward movement stop abruptly while turning.
- **Modifiers are invisible:** standalone `Ctrl`, `Shift`, and `Alt` emit no bytes on their own, breaking fire/run/strafe holds.

## 2. Kitty Keyboard Protocol: Why `CSI > 11 u` (Not `3`)

On startup, [`rex_tty.c`](../src/rex_tty.c) enables raw non-blocking mode (`ICANON`, `ECHO`, `ISIG`, `IEXTEN`, `IXON`, `ICRNL` off; `VMIN=0`, `VTIME=0`) and pushes Kitty Keyboard mode:

```text
Enter:  CSI ? 1049 h   CSI ? 25 l   CSI > 11 u   CSI 2 J  CSI H
Exit:   APC G a=d,...  OSC 7501 (state=done:app=idrex)  CSI < u  CSI ? 25 h  CSI ? 1049 l
```

`11` is the bitmask `1 | 2 | 8`:

| Bit | Value | Flag | Why `iDRex` needs it |
|---:|---:|---|---|
| 0 | `1` | Disambiguate escape codes | Separates `Esc`, modifiers, and special keys cleanly. |
| 1 | `2` | Report event types | Adds press (`1`), repeat (`2`), and release (`3`) events. |
| 3 | `8` | Report all keys as escape codes | Forces plain keys (`WASD`) and standalone modifiers to use CSI `u` encoding with real release events. |

**Why bit 3 is mandatory:** with `CSI > 3 u` (`1 | 2`), plain `WASD` still arrives as raw legacy ASCII with no release event. Pressing an arrow key stops OS repeat for `W`, so `idrex` drops forward movement—the exact FPS bug the protocol is meant to fix.

## 3. Event Parsing & Exit Handling

[`kitty_input.c`](../src/kitty_input.c) reads pending bytes non-blockingly from `/dev/tty` into a 2048-byte buffer and pushes decoded edges into a 128-entry ring buffer for `DG_GetKey`.

```text
/dev/tty ─▶ CSI <key>[:shifted[:base]][;<mods>[:<event>]] <final>
               ├─ event == 2 (repeat) ──▶ dropped (Doom tracks holds itself)
               ├─ final == 'u'        ──▶ source "kitty_u" (letters, Space, modifiers)
               ├─ final A/B/C/D/~/... ──▶ source "kitty_csi" (arrows, nav, F1-F12)
               └─ ESC O / plain byte  ──▶ source "legacy" (120 ms auto-release)
```

- **Repeats ignored:** `parse_csi_params` defaults `mods = 1` and `event = 1`. Any `ev == 2` event is discarded; `ev != 3` maps to press, `ev == 3` to release.
- **Standalone modifiers:** mapped directly from Kitty functional key codepoints in `map_codepoint_to_doom`:

| Codepoint(s) | Key | Doom binding |
|---|---|---|
| `57441`, `57447` | Left / Right `Shift` | `KEY_RSHIFT` (run) |
| `57442`, `57448` | Left / Right `Ctrl` | `KEY_FIRE` |
| `57443`, `57449` | Left / Right `Alt` | `KEY_LALT` |

- **Clean exit:** because `ISIG` is disabled in raw mode, `Ctrl+Q` and `Ctrl+C` are caught in the parser (`ctrl_held` with `mods - 1 & 4`, or legacy `0x11` / `0x03`) and set `g_quit_requested = 1`.
- **Stray replies & debug hook:** unexpected APC/OSC replies (`ESC _` / `ESC ]` up to `BEL` or `ST`) are discarded so they never trigger phantom keys. [`rex_gfx_bench.c`](../src/rex_gfx_bench.c) attaches `kitty_input_set_debug_cb` to log parsed `[key]` events to `stderr`.

## 4. Physical-Key Tracking, Refcounting & Legacy Fallback

Multiple physical keys alias to the same Doom key. If you hold `W` and `↑` together and release `W`, Doom must stay moving forward.

`kitty_input.c` solves this with two layers:

1. **Physical-key table (`g_held_keys[32]`):** each active key is keyed by a namespaced `phys_id`:
   - `kitty_u`: `(1 << 24) | lowercase_codepoint`
   - `kitty_csi`: `(2 << 24) | (final_ch << 16) | (final_ch == '~' ? code : 0)`
   - `legacy`: `(3 << 24) | doom_key`
   Duplicate presses for an already-held `phys_id` are ignored.
2. **Per-Doom-key refcount (`g_doom_refcount[256]`):** press is forwarded only on `0 → 1`, and release only on `1 → 0`. Covered aliases include `W`/`↑` (`KEY_UPARROW`), `S`/`↓` (`KEY_DOWNARROW`), `F`/`LCtrl`/`RCtrl` (`KEY_FIRE`), `E`/`Space` (`KEY_USE`), and left/right `Shift`/`Ctrl`/`Alt`. If a release arrives for a key held before launch (`refcount == 0`), it is still forwarded to prevent stuck movement.

For clients without Kitty keyboard encoding, plain ASCII bytes and SS3 sequences (`ESC O A/B/C/D/P/Q/R/S`) enter `g_legacy_active[16]`. Repeated bytes refresh `last_seen_ms` without emitting duplicate presses, and `expire_legacy_keys()` synthesizes a release (`legacy_timeout`) after `LEGACY_AUTO_RELEASE_MS` (`120 ms`).

## 5. `OSC 7501` Program Status Protocol

[`rex_status.c`](../src/rex_status.c) reports live game state to Rex's tab bar, session picker, and Lua subscribers:

```text
ESC ] 7501 ; state=<state>:app=idrex[:progress=<0..100>]:msg=<base64> ESC \
```

- **Full-record replacement:** every `OSC 7501` frame replaces the entire status record, so `app=idrex` is included on every emission—including the exit sequence in [`rex_tty.c`](../src/rex_tty.c) (`state=done:app=idrex`).
- **Sanitization & encoding:** control characters (`0x00..0x1F`, `0x7F`) in `msg_utf8` are replaced with spaces (capped at 255 bytes), then base64-encoded via `kitty_base64_encode`.
- **Throttling:** `STATUS_MIN_INTERVAL_MS = 500` (~2 Hz). State transitions (or the very first report) bypass the timer and emit immediately.

In [`doomgeneric_rex.c`](../src/doomgeneric_rex.c) (`emit_doom_status`):

| Doom state | `state` | `progress` | `msg` |
|---|---|---|---|
| `GS_LEVEL`, HP > 0 | `working` | HP clamped `0..100` | `E%dM%d \| %d HP \| %.0f fps` |
| `GS_LEVEL`, HP == 0 | `blocked` | `0` | `E%dM%d \| 0 HP \| %.0f fps` |
| Intermission / Finale / Menu | `working` | omitted (`-1`) | `<Screen> \| %.0f fps` |
| Clean exit (`rex_tty_shutdown`) | `done` | omitted | *(record cleared)* |

## 6. Rex Lua Integration (`rex/idrex.lua`)

[`rex/idrex.lua`](../rex/idrex.lua) registers two Command Palette actions (loaded via `require("idrex")` in `~/.config/rex/init.lua`):

| Action | Title | Args | Window Layout |
|---|---|---|---|
| `idrex` | `iDRex: Play…` | `wad?`, `fps?`, `logs?` | Single pane, or `0.75` horizontal split with live log pane when `logs=true` |
| `idrex_bench` | `iDRex: Graphics & Input Benchmark` | `burst?`, `fps?`, `halfblock?`, `no_zlib?` | Always `0.68` horizontal split with live stats & `[key]` event pane |

Key design details:

- **`keywords` must be a string:** Rex's action schema expects a single space-separated string (e.g. `"doom freedoom game idrex wad"`), not a Lua table/array.
- **`rex.exec` instead of `io.popen`:** `io.popen` bypasses Rex's managed execution model and always runs on the client machine. Probing uses `rex.exec` so commands stay sandboxed and host-aware.
- **Rex 1.0.1 lacks `rex.exec.session`:** `has_exec_session()` checks `type(rex.exec) == "table" and type(rex.exec.session) == "function"`. On Rex 1.0.1, `probe_session_host()` returns empty and `idrex` handles IWAD auto-discovery itself on the target host. On future Rex versions with `rex.exec.session`, `probe_script` scans WAD directories remotely and opens `rex.ui.pick` when multiple WADs are found.
- **Target-host `/bin/sh -c` wrapper:** both actions launch with `shell = "none"` and pass `launch_script` to `/bin/sh -c`. This resolves `$HOME`, `${XDG_DATA_HOME:-$HOME/.local/share}/idrex`, bare WAD names, and binary paths on the *session's* host (local or remote) without leaking client Mac paths. When `run_dir` is empty (no log pane), it `exec`s the binary directly to replace the shell process.
- **Coupled live stats split pane:** when a log pane is attached, both panes share a unique `run_dir` (`/tmp/idrex_run_<os.time()>_<seq>`). `launch_script` redirects `stderr` to `output.log`, runs the binary with `< /dev/tty &`, and writes `game.pid`; `log_script` tails `output.log` and writes `log.pid`. Signal/exit traps drop a `closed` sentinel, `SIGTERM` both the child and peer PID, and remove `run_dir` once both PID files vanish—so closing either pane cleanly closes both.

## 7. Remote SSH Tunnel Hygiene

When Rex connects to a remote Mac or Linux host over SSH, its background `ssh-tunnel` can wedge if the machine sleeps overnight and the macOS Keychain locks: OpenSSH blocks indefinitely waiting on an askpass prompt nobody can see.

Avoid wedged tunnels with either approach:

1. **Fail fast with `BatchMode yes`** in `~/.ssh/config` for the remote host so non-interactive tunnels exit immediately instead of hanging on a Keychain/password prompt. Use a key already loaded in `ssh-agent` or unlocked independently.
2. **Use Rex's built-in Tailscale listener** where available, bypassing SSH askpass and Keychain prompts entirely for persistent multi-device attach.
