# 03 — Input and Rex integration

## Keyboard events

Doom needs separate press and release events. A traditional terminal sends bytes for a press and can repeat one key at a time. Holding W while turning with an arrow can therefore interrupt movement. Standalone modifiers also need explicit events.

[rex_tty.c](../src/rex_tty.c) enables the Kitty Keyboard Protocol with `CSI > 11 u`, then requests the current flags with `CSI ? u`. The bitmask combines three features.

| Flag | Purpose |
| --- | --- |
| `1` | Disambiguate Escape, special keys, and modifiers |
| `2` | Report press, repeat, and release events |
| `8` | Encode ordinary letters and standalone modifiers, so releasing W or Ctrl produces an event |

[kitty_input.c](../src/kitty_input.c) reads up to 2,048 bytes at a time and queues physical edges in a 128-entry ring. Incomplete terminal sequences can span multiple reads. Kitty Escape (`CSI 27 u`) is immediate. A lone legacy Escape waits up to 35 ms for a possible sequence continuation. Unexpected APC and OSC replies are discarded.

The parser recognizes Kitty letter and modifier reports (`CSI u`), arrow and function-key reports, legacy ASCII, and SS3. It ignores explicit Kitty repeat events. Ctrl+Q and Ctrl+C set the quit flag, including their legacy byte equivalents. The benchmark's debug callback logs delivered keys alongside renderer metrics.

| Physical input | Gameplay binding |
| --- | --- |
| W or Up, S or Down | Move forward or backward |
| A or D | Strafe left or right |
| F or Ctrl (`57442`, `57448`) | Fire |
| E or Space | Use |
| Shift (`57441`, `57447`) | Run |
| Alt (`57443`, `57449`) | Strafe modifier |

## Held keys and text entry

Each physical key stores the binding selected on press. Doom receives the first press and final release of each binding. Holding W and Up keeps movement active until both are released, including if one key is released inside a menu.

[DG_GetKey](../src/doomgeneric_rex.c) checks the engine's map, save-name, chat, and prompt flags at delivery time. It ends an input batch at a transition so the engine can change modes before translating an overlapping letter. On the automap, F toggles follow while Ctrl still fires. An [input patch](../src/patches/i_input.patch) passes printable characters to Doom independently of action bindings so typed codes work during play. The editor receives printable letters and spaces, including repeated legacy characters from the same read.

During play, fire, use, and weapon selection each end the input batch so a press and release in one read still produce a button press for a game tick. The game and benchmark request terminal focus reports with `CSI ? 1004 h`. On focus loss (`CSI O`), the input queue releases all held keys through the same binding counts. This also handles a window switch that loses a key-up. Subsequent presses work normally even if the terminal omits the focus-in report. Terminals without focus reports still need normal key releases.

Legacy input lacks releases. A 120 ms timer expires inactive keys, including unmodified arrows until a Kitty mode report or typed event establishes support for releases. Repeated input refreshes this timer. Real Kitty events can hold keys indefinitely.

## Title and program status

The first draw publishes initialized game state. The window title uses OSC 2 and checks for changes at most four times per second. [rex_status.c](../src/rex_status.c) sends OSC 7501 at most twice per second unless the state changes. It strips control characters from the message, base64-encodes it, and includes `app=idrex`. The terminal writer orders both updates behind any partial video frame. `--no-status` suppresses both, including the exit message.

With `--audio-pcm-port auto`, the game also publishes a `working` [child record](https://www.superlogical.com/rex/docs/build/program-status) named `pcm.<port>` once at startup. The launcher reads this ID from the new block to connect the receiver. The root record still carries gameplay status.

| Screen | Status | Information |
| --- | --- | --- |
| Active level | `working` | Map, health, optional armor and kills, and FPS. Progress is health clamped to 0–100. |
| Dead | `blocked` | Map, death, and zero progress |
| Paused or menu in a level | `idle` | Map, paused or menu state, and health progress |
| Title or demo | `idle` | Game title or demo map |
| Intermission or finale | `working` | Screen name |
| Exit | `done` | Clear the active status |

## Rex launcher

The standalone [Lua module](../rex/idrex.lua) registers four Command Palette actions. Commands run inside a terminal block on the game host. The audio supervisor runs on the client Mac.

| Action | Arguments | Behavior |
| --- | --- | --- |
| `idrex` | `wad`, `pwad`, `fps`, `adaptive`, `save_dir`, `logs`, `audio`, `audio_open` | Play a selected game, optionally with a paired log pane |
| `idrex_audio` | `wad`, `pwad`, `fps`, `adaptive`, `save_dir`, `logs`, `browser` | Prefer native Mac audio when available. Force the browser with `browser=true`. |
| `idrex_bench` | `burst`, `fps`, `adaptive`, `halfblock`, `no_zlib` | Run the graphics and input benchmark with logs |
| `idrex_telemetry` | `block_id`, `ratio` | Attach a separate, independently closable log pane to a running game or benchmark |

Both play actions enable [adaptive rendering](02_video_rendering.md#adaptive-pacing) for remote sessions when the caller omits `fps`. The launcher recognizes a named server, an iOS client, or a connection over TCP, Tailscale, or pairing. Unknown clients keep fixed pacing. Setting `adaptive=false` keeps the cap fixed. Setting `adaptive=true` works locally or remotely and treats `fps` as the ceiling. The benchmark requires explicit opt-in and rejects combining `adaptive=true` with `burst`. The launcher checks the host executable's help and omits `--adaptive` for older versions.

When `rex.exec.session` is available, the launcher checks `--rex-help` before calling `--list-wads` on the same executable used for gameplay. Older hosts fall back to `com.superlogical.terminal.list_dir` and filename heuristics. Picking a mod offers automatic base selection or an explicit non-shareware base. Commas separate mods in an explicit `pwad` argument. The picker keeps complete paths intact.

Game, benchmark, and telemetry panes run commands directly with `login=false`. This preserves the session host's `HOME` on macOS so the action uses the intended installation and save directories.

The paired pane scripts share a run directory and exchange process IDs. Closing either pane closes its companion and removes the run files. On a failed launch, the game pane prints the end of the log after terminal restoration. A log arriving after cleanup waits up to two seconds for a game before exiting. The on-demand telemetry pane instead follows `/tmp/idrex_telemetry_<pid>.log` while the game lives. It can identify a running process by name, executable path, or program status.

See [audio streaming](04_audio_streaming_and_sync.md) for forwarding, reconnection, and cleanup. If a remote terminal no longer connects after sleep, check that the underlying Rex session can reconnect before troubleshooting the audio receiver.
