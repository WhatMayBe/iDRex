# Rex Block Plugin (`idrex-block`)

Rex 1.1 can host *block plugins*: programs that provide their own block
flavors. `idrex-block` registers **`io.github.whatmaybe.idrex.doom`**, so a
Doom game can be a first-class Rex block with its own options, saved state,
and restore after a server restart, instead of a command typed into a shell
pane.

It does not link doomgeneric. One `idrex-block` process serves every block,
and each block with an attached terminal runs an unmodified `idrex` child on
a pty, so the rendering and input code in `src/kitty_gfx.c` and
`src/kitty_input.c` is used exactly as it is in a normal terminal.

```text
Rex server ⇄ JSON lines (fds from REX_PLUGIN_PIPES) ⇄ idrex-block
                                                       │  per block:
   data socket (framed input, raw output) ◀──────────▶ │  pty ⇄ idrex
```

## How a block runs the game

- **Start.** On `terminal.open`, `idrex-block` dials the data socket and
  starts `idrex` with `forkpty()`. The pty gets the pane's columns, rows
  and pixel size (`cell_width × columns`, `cell_height × rows`), and the
  child gets the terminal's `TERM`/`COLORTERM`.
- **Where things live.** The child's working directory is
  `<plugin state_dir>/blocks/<block id>/`, so Doom's `.default.cfg` and
  `.savegame/` are per block and survive restarts. Its stderr (iDRex's
  once-a-second telemetry) goes to `idrex.log` in the same directory.
- **Finding idrex.** `idrex` next to the `idrex-block` binary, or
  `$IDREX_BIN`. A development checkout also passes `IDREX_WAD_DIR=./wads`.
- **Relay.** Input frames are written to the pty; pty output is queued
  for the socket. Above 256 KB queued, the plugin stops reading the pty,
  so idrex sees `/dev/tty` as busy and drops frames instead of building
  latency. Resize frames become `TIOCSWINSZ`, which sends `SIGWINCH`.
- **Game exits** (for example Ctrl+Q): the block shows a prompt; Enter
  starts a new game.
- **Pane closes or the stream is cancelled:** the child gets `SIGHUP`,
  then `SIGKILL` after 2 seconds if it is still running.
- **Nobody viewing:** a block counts as viewed while it is in its session's
  active window (and no other block is zoomed over it). Block ownership is
  no signal: Rex assigns an owner at creation and keeps it when you switch
  tabs. The plugin only gets an empty `session_view_changed` event, so it
  runs `rex api call session.view` and checks `active_window_id`. The rex
  CLI is `$REX_BIN_DIR/rex` when set, otherwise the binary of the server
  that launched the plugin (the Rex app's server doesn't set
  `REX_BIN_DIR`, and rex isn't on its PATH). When a block stops
  being viewed, the plugin waits a second, presses Esc if the title says the
  game is mid-level (opening Doom's menu stops game logic in single player),
  then `SIGSTOP`s idrex. When the block is viewed again it sends `SIGCONT`;
  the menu stays open until the player presses Esc. Typing into a paused
  block also resumes it (input means someone is looking) and rechecks the
  view. A query that fails or returns something other than a view changes
  nothing, and one that hangs is killed after 5 seconds and retried. Opening the menu first
  matters: Doom's clock keeps running while the process is stopped, and on
  resume it replays up to ~2 seconds of tics.
- **A new stream for a running game** (a client reattaching) moves the
  game to the new stream and sends `SIGWINCH` so it redraws.

Files: [`../src/rex_block_plugin.c`](../src/rex_block_plugin.c) (main loop,
lifecycle), [`../src/rex_block_proto.c`](../src/rex_block_proto.c) (wire
format), [`../rex/dev-init.lua`](../rex/dev-init.lua) (test config).
JSON parsing uses [cJSON](https://github.com/DaveGamble/cJSON) (MIT), pinned
by commit in `scripts/fetch_block_deps.sh`; only the plugin uses it.

## Installing and starting a game

The plugin is optional and not part of `make`/`make install`.
`make block` builds it (fetching cJSON on first use), and
`make install-block` runs `make install`, installs `idrex-block` next to
`idrex`, and writes `~/.config/rex/idrex-block.lua`, a `rex.plugin` entry
pointing at the
installed binary. Enable it on the machine whose Rex server runs the game
with `require("idrex-block")` in `init.lua`, then `rex config reload`.

Start a game with **iDRex: Play in Block…** in the Command Palette (from
`rex/idrex.lua`, so it also needs `require("idrex")`). It uses the same game
picker as **iDRex: Play…** and opens the block in a new window. From the
command line: `rex do idrex_block wad=freedoom1.wad [pwad=a.wad,b.wad]
[fps=N] [halfblock=true]`.

### With `rex block new`

`rex block new` creates a Doom block directly, without the Lua action, so
the client needs no `idrex.lua`. It splits an existing pane (by default the
focused one, to its right), so the session needs a window first. The
options are the [block options](#block-options), as JSON:

```sh
rex block new io.github.whatmaybe.idrex.doom '{"wad":"freedoom2.wad","fps":30}'
rex block new --split=below io.github.whatmaybe.idrex.doom   # idrex picks a WAD
rex block new io.github.whatmaybe.idrex.doom @doom.json      # options from a file
rex -S HOST block new io.github.whatmaybe.idrex.doom         # on another Rex server
```

`rex block types --json` lists the options. Rex does not enforce the
options schema, and the plugin ignores keys it doesn't know, so a misspelled
option is silently dropped.

## Block options

| Option | Type | `idrex` flag |
|---|---|---|
| `wad` | string | `-iwad` |
| `pwads` | array of strings | `-file …` |
| `fps` | integer 1–70 | `--fps` |
| `halfblock` | boolean | `--halfblock` |
| `no_zlib` | boolean | `--no-zlib` |

Options are saved with the block (`block.snapshot` writes `state.json`) and
come back on `block.restore`.

## Protocol notes (Rex 1.1.0-preview.2, API revision 64)

These were observed with tracing on, which logs every control message and
data frame to the server log. Turn it on with `IDREX_BLOCK_TRACE=1` in the
plugin's environment, or by creating a file named `trace` in the plugin's
`state_dir` and restarting the plugin
(`rex api call server.plugin_restart '{"name":"idrex"}'`).

- **Handshake.** The plugin answers `hello` with `min(host revision, 65)`.
  Answering a revision the host doesn't speak makes Rex refuse the plugin.
- **`terminal.open`** carries `size.columns`, `size.rows`, `size.cell_width`
  and `size.cell_height`. Cell pixel sizes mean the pty can report real
  `ws_xpixel`/`ws_ypixel`, so iDRex's exact 4:3 placement works in a block.
- **Resize** arrives on the data socket as frame type `0x02`: four
  big-endian `uint32`s (columns, rows, cell width px, cell height px). It
  is not delivered as a `block.call`. A `size_changed` `block.event` also
  arrives on the control channel.
- **Input** arrives as frame type `0x01`, raw bytes.
- **`block.restore`** includes the block's `options` directly; `state.json`
  is only a fallback.
- The first `resize` of a block that has no terminal triggers
  `terminal.open`.
- **Closing a block.** Closing through the API (`rex block close`) closes
  the data socket, then sends `data.cancel` and `block.close` (which
  expects a reply) right away. Closing with the pane's × button in the app
  does not: the block stays alive for a few minutes so the close can be
  undone, and the game keeps running until Rex cancels the stream.
- **`shutdown`** (`{"type":"shutdown","grace_ms":5000}`) arrives on a plugin
  restart, after Rex has saved the blocks. The plugin must exit within
  `grace_ms` or it is killed. `idrex-block` sends its games `SIGHUP`,
  `SIGKILL`s any still running at half the grace time, and exits.

## Testing without the Rex app

```sh
make block-server      # foreground Rex server on ./state/rex.sock
make block-client      # in another shell: create a Doom block, print its screen
```

## Known issues

- **× doesn't stop the game promptly.** After closing a Doom pane with its
  × button (Mac app 1.0.2 viewing a 1.1.0-preview.2 server), the game kept
  running until another pane was created and focused, and the stream was
  only cancelled then. `rex block close` stops it immediately. Not yet
  investigated; it may be the app's undo-close handling rather than the
  plugin. A block in no window of its session counts as not viewed, so
  such a game should be paused in the meantime (untested: `rex block
  close` can't reproduce the × path).

## Testing

`make block-test` runs `scripts/test_block_plugin.sh` against an isolated
server in `./state`: two blocks with their own options, pause and resume on
window switches, input resuming a paused game, Ctrl+Q and the restart
prompt, closing one block, a full server restart with restore, a server
crash while a game is paused, a clean shutdown, and a plugin run through a
symlink with `IDREX_BIN` a bare name.
