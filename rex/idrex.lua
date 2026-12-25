-- iDRex launcher module for Rex (~/.config/rex/idrex.lua).
-- Append rex/enable.lua to ~/.config/rex/init.lua once, then run rex config reload.

-- Display order and titles also identify known games on older hosts that
-- can list files but cannot ask idrex to inspect the WAD headers.
local games = {
  ["doom.wad"]      = { order = 1, title = "Ultimate Doom" },
  ["doomu.wad"]     = { order = 2, title = "Ultimate Doom" },
  ["doom1.wad"]     = { order = 3, title = "Doom Shareware", shareware = true },
  ["doom2.wad"]     = { order = 4, title = "Doom II" },
  ["tnt.wad"]       = { order = 5, title = "Final Doom: TNT" },
  ["plutonia.wad"]  = { order = 6, title = "Final Doom: Plutonia" },
  ["freedoom1.wad"] = { order = 7, title = "Freedoom: Phase 1" },
  ["freedoom2.wad"] = { order = 8, title = "Freedoom: Phase 2" },
  ["freedm.wad"]    = { order = 9, title = "FreeDM" },
  ["chex.wad"]      = { order = 10, title = "Chex Quest" },
  ["hacx.wad"]      = { order = 11, title = "Hacx" },
}

local function add_wad(wads, seen, path, kind)
  if seen[path] then return end
  local dir, filename = path:match("^(.*)/([^/]+)$")
  if not filename or not filename:lower():match("%.wad$") then return end
  seen[path] = true
  local game = games[filename:lower()]
  local is_pwad = kind == "PWAD"
  if not kind then
    is_pwad = not game or dir:lower():match("/pwads$") ~= nil
  end
  table.insert(wads, {
    id = path, filename = filename, subtitle = dir, is_pwad = is_pwad,
    title = game and game.title or filename,
    order = game and game.order or 100,
    shareware = game and game.shareware,
  })
end

local function sort_wads(wads)
  table.sort(wads, function(a, b)
    local ap = a.is_pwad and 1 or 0
    local bp = b.is_pwad and 1 or 0
    if ap ~= bp then return ap < bp end
    if a.order ~= b.order then return a.order < b.order end
    if a.title ~= b.title then return a.title < b.title end
    return a.id < b.id
  end)
end

local function resolve_block_id(ctx)
  if ctx and ctx.block_id then
    return ctx.block_id
  end
  local ok, view = pcall(rex.session.view, {})
  if not ok or type(view) ~= "table" then
    return nil
  end
  for _, w in ipairs(view.windows or {}) do
    if w.window_id == view.active_window_id and w.focused_block_id then
      return w.focused_block_id
    end
  end
  if view.windows and view.windows[1] and view.windows[1].focused_block_id then
    return view.windows[1].focused_block_id
  end
  return nil
end

-- Rex 1.0.1 exposes com.superlogical.terminal.list_dir, which resolves '~' on
-- the active terminal's host (local OR remote) without needing rex.exec.session.
local function discover_wads_via_list_dir(ctx)
  local bid = resolve_block_id(ctx)
  if not bid then
    return {}
  end

  local seen, wads = {}, {}
  for _, root in ipairs({
    "~/.local/share/idrex", "~/Library/Application Support/idrex",
    "/opt/homebrew/share/idrex", "/usr/local/share/idrex",
  }) do
    for _, subdir in ipairs({ "/wads", "/pwads" }) do
      local ok, res = pcall(rex.block.call, "com.superlogical.terminal", "list_dir", {
        block_id = bid, path = root .. subdir, files = true,
      })
      if ok and res and res.status == "ok" and res.path then
        for _, entry in ipairs(res.entries or {}) do
          if entry.file and entry.name then
            add_wad(wads, seen, res.path .. "/" .. entry.name)
          end
        end
      end
    end
  end
  sort_wads(wads)
  return wads
end

local run_seq = 0
local function make_run_dir()
  run_seq = run_seq + 1
  -- Separate Rex clients can launch their first game in the same second.
  return string.format("/tmp/idrex_run_%d_%d_%08x", os.time(), run_seq, math.random(0, 0x7fffffff))
end

-- Universal POSIX launcher executed inside the target Rex block so $HOME,
-- binaries, data_dir, and bare WAD names always resolve on the session's host
-- (local OR remote) without leaking client Mac paths.
-- When run_dir is non-empty, couples this pane's lifecycle to its sibling log
-- pane via PID files and a sentinel flag so closing either pane closes both.
local launch_script = [[
bin="$1"; shift
run_dir="$1"; shift
wad_arg="$1"; shift

# Register before any compatibility prompts or early failures.
if [ -n "$run_dir" ]; then
  # A paired game and log pane share the same lifecycle in both directions.
  # A telemetry pane uses its own script and never owns the game.
  mkdir -p "$run_dir" || exit 1
  log_file="$run_dir/output.log"
  closed_flag="$run_dir/closed"
  if [ "$bin" = "__log__" ]; then
    self_pid_file="$run_dir/log.pid"
    peer_pid_file="$run_dir/game.pid"
  else
    self_pid_file="$run_dir/game.pid"
    peer_pid_file="$run_dir/log.pid"
  fi

  child=""
  cleanup() {
    trap '' HUP INT TERM
    : > "$closed_flag" 2>/dev/null || true
    if [ -n "$child" ]; then
      kill -TERM "$child" 2>/dev/null || true
      wait "$child" 2>/dev/null || true
    fi
    if [ -f "$peer_pid_file" ]; then
      peer_pid="$(cat "$peer_pid_file" 2>/dev/null)"
      if [ -n "$peer_pid" ]; then kill -TERM "$peer_pid" 2>/dev/null || true; fi
    fi
    rm -f "$self_pid_file"
    if [ ! -f "$peer_pid_file" ]; then
      rm -f "$log_file" "$closed_flag"
      rmdir "$run_dir" 2>/dev/null || true
    fi
  }
  trap 'exit 0' HUP INT TERM
  trap 'cleanup' EXIT
  [ -f "$closed_flag" ] && exit 0
  echo $$ > "$self_pid_file" || exit 1
  [ -f "$closed_flag" ] && exit 0
fi

data_dir="${XDG_DATA_HOME:-$HOME/.local/share}/idrex"
if [ -d "$data_dir" ]; then cd "$data_dir" || exit 1; fi

exe="$bin"
if [ "$bin" != "__log__" ]; then
  for p in "$HOME/.local/bin/$bin" "/opt/homebrew/bin/$bin" "/usr/local/bin/$bin"; do
    if [ -x "$p" ]; then exe="$p"; break; fi
  done
fi

# Probe through the same executable and working directory used for play.
# An older binary may pass an unknown option straight through to Doom.
if [ "$1" = "--list-wads" ]; then
  case "$("$exe" --rex-help 2>&1)" in
    *--list-wads*) exec "$exe" --list-wads ;;
    *) exit 1 ;;
  esac
fi

if [ "$bin" != "__log__" ]; then
  wants_audio=0
  auto_pcm=0
  previous=""
  adaptive=0
  for a do
    if [ "$previous" = "--audio-pcm-port" ] && [ "$a" = auto ]; then auto_pcm=1; fi
    previous="$a"
    case "$a" in
      --audio|--audio-open|--audio-pcm-port|--audio-ws-port) wants_audio=1 ;;
      --adaptive) adaptive=1 ;;
    esac
  done
  if [ "$adaptive" = 1 ] || [ "$wants_audio" = 1 ]; then
    help_flag=--rex-help
    if [ "$bin" = "rex_gfx_bench" ]; then help_flag=--help; fi
    help_out="$("$exe" "$help_flag" 2>&1 || true)"
  fi
  # A newer client can launch an older server at its original fixed cap.
  if [ "$adaptive" = 1 ]; then
    case "$help_out" in
      *--adaptive*) ;;
      *)
        for a do
          shift
          if [ "$a" != "--adaptive" ]; then set -- "$@" "$a"; fi
        done
        ;;
    esac
  fi
  if [ "$wants_audio" = 1 ]; then
    case "$auto_pcm:$help_out" in
      0:*--audio*|1:*pcm-auto*) ;;
      *)
        printf '\n[iDRex] This host'\''s idrex binary (%s) is older than the Rex launcher\n' "$exe" > /dev/tty
        printf '[iDRex] and does not support the requested audio options. Run `make update` (or `git pull && make install`)\n' > /dev/tty
        printf '[iDRex] on this host to upgrade.\n\n' > /dev/tty
        printf 'Press Enter to launch without audio, or Ctrl+C to cancel... ' > /dev/tty
        read -r _ < /dev/tty || exit 1
        # Rebuild argv in place. Quoted arguments (including mod paths with
        # spaces) stay intact, and neither port value reaches the old binary.
        skip=0
        for a do
          shift
          if [ "$skip" = 1 ]; then skip=0; continue; fi
          case "$a" in
            --audio|--audio-open) ;;
            --audio-pcm-port|--audio-ws-port) skip=1 ;;
            *) set -- "$@" "$a" ;;
          esac
        done
        ;;
    esac
  fi
fi

if [ -n "$wad_arg" ]; then set -- "$@" -iwad "$wad_arg"; fi
if [ -z "$run_dir" ]; then exec "$exe" "$@"; fi

if [ "$bin" = "__log__" ]; then
  # The game may already have failed and cleaned up before Rex starts
  # this pane. Never follow a newly created empty log indefinitely.
  attempts=0
  while [ ! -s "$peer_pid_file" ]; do
    if [ -f "$closed_flag" ] || [ "$attempts" -ge 40 ]; then exit 0; fi
    attempts=$((attempts + 1))
    sleep 0.05
  done
  touch "$log_file" || exit 1
  tail -n +1 -F "$log_file" &
else
  export IDREX_LOG_FILE="$log_file"
  "$exe" "$@" < /dev/tty 2> "$log_file" &
fi
child=$!
wait "$child"
rc=$?
child=""
# The terminal has been restored and the live log pane may not have
# read anything yet. Leave the actual diagnostic in the game pane.
if [ "$bin" != "__log__" ] && [ "$rc" != 0 ]; then
  tail -n 12 "$log_file" >&2
fi
exit "$rc"
]]

local telemetry_script = [[
pid="$1"
log_file="/tmp/idrex_telemetry_${pid}.log"

if [ ! -e "$log_file" ]; then
  printf 'No telemetry log found at %s (PID %s).\n' "$log_file" "$pid"
  printf 'Rebuild/install idrex (`make install`) on this host so running\n'
  printf 'sessions write live telemetry automatically.\n'
  printf '\nPress Enter or close this pane.\n'
  read -r _
  exit 0
fi

tail_pid=""
cleanup() {
  if [ -n "$tail_pid" ]; then
    kill -TERM "$tail_pid" 2>/dev/null || true
    wait "$tail_pid" 2>/dev/null || true
  fi
}

trap 'cleanup; exit 0' HUP INT TERM
trap 'cleanup' EXIT

tail -n 200 -F "$log_file" &
tail_pid=$!

# Follow while the game process is alive; closing this pane only stops tail,
# leaving the running game untouched.
while kill -0 "$pid" 2>/dev/null; do
  sleep 0.5
done
cleanup
exit 0
]]

local function make_launch_command(bin_name, run_dir, wad_arg, extra_args)
  local cmd = {
    "/bin/sh", "-c", launch_script, "_",
    bin_name,
    run_dir or "",
    wad_arg or "",
  }
  if extra_args then
    for _, a in ipairs(extra_args) do
      table.insert(cmd, a)
    end
  end
  return cmd
end

local function discover_wads(ctx)
  if type(rex.exec) == "table" and type(rex.exec.session) == "function" then
    local probe = make_launch_command("idrex", "", "", { "--list-wads" })
    local ok, res = pcall(rex.exec.session, probe)
    if ok and res and res.ok and type(res.output) == "string" then
      local seen, wads = {}, {}
      for line in res.output:gmatch("[^\r\n]+") do
        local kind, path = line:match("^([IP]WAD)\t(.+)$")
        if path then add_wad(wads, seen, path, kind) end
      end
      sort_wads(wads)
      return wads
    end
  end
  return discover_wads_via_list_dir(ctx)
end

local function shell_block(command, label)
  -- On macOS even a direct command can run through login and reset HOME.
  -- Resolve the executable and data using the session host's environment.
  return rex.layout.block{
    flavor  = "com.superlogical.terminal.shell",
    label   = label,
    options = { shell = "none", login = false, command = command },
  }
end

local function make_log_block(run_dir)
  return shell_block(make_launch_command("__log__", run_dir))
end

local function find_client(ctx)
  if not ctx or not ctx.client_id then return nil end
  local ok, res = pcall(rex.call, "client.list", {})
  if not ok or type(res) ~= "table" or type(res.clients) ~= "table" then return nil end
  for _, client in ipairs(res.clients) do
    if client.client_id == ctx.client_id then return client end
  end
end

local function is_remote_client(ctx)
  if ctx and ctx.server and ctx.server ~= "" then return true end
  -- Direct clients such as iOS run the action on the game host. In that
  -- case Rex leaves ctx.server unset and reports the connection on the client.
  local client = find_client(ctx)
  if not client then return false end
  if type(client.info) == "table" and client.info.platform == "ios" then return true end
  local transport = type(client.principal) == "table" and client.principal.transport
  return transport == "tcp" or transport == "tailscale" or transport == "pairing"
end

local function focus_new_window(ctx, win)
  if type(win) ~= "table" then
    return
  end

  if type(win.block_ids) == "table" and win.block_ids[1] then
    pcall(rex.session.focus_block, { block_id = win.block_ids[1] })
  elseif win.window_id then
    pcall(rex.session.focus_window, { window_id = win.window_id })
  end

  if not ctx or not win.window_id or type(rex.client) ~= "table" or
      type(rex.client.queue) ~= "function" then return end

  -- A bare "rex do" has a client ID too. Queuing a GUI action for the
  -- CLI reports a failure after the new window has already been created.
  if ctx.origin ~= "palette" and ctx.origin ~= "key" then
    local client = find_client(ctx)
    if not client or type(client.info) ~= "table" or client.info.kind == "cli" then return end
  end

  -- Find the 1-based tab index of win.window_id in the current session so we
  -- can focus it via client.tab.goto (works on both local AND remote sessions,
  -- whereas session.select resolves session_id on the local server only).
  local tab_index = nil
  local ok, view = pcall(rex.session.view, {})
  if ok and type(view) == "table" and type(view.windows) == "table" then
    for idx, w in ipairs(view.windows) do
      if w.window_id == win.window_id then
        tab_index = idx
        break
      end
    end
  end

  pcall(rex.client.queue, "client.tab.goto", { index = tab_index or -1 })
end

local native_audio_script = [[
audio_bin="$1"
remote_server="$2"
session_id="$3"
game_block_id="$4"
low_latency="$5"

rex_bin="rex"
if ! command -v rex >/dev/null 2>&1; then
  for p in /opt/homebrew/bin/rex /usr/local/bin/rex "$HOME/.local/bin/rex" \
           "/Applications/Rex.app/Contents/Helpers/Rex Server.rex/Contents/MacOS/rex" \
           /Applications/Rex.app/Contents/MacOS/rex; do
    if [ -x "$p" ]; then rex_bin="$p"; break; fi
  done
fi

watch_lua='
local target = rex.args.target
local function block_in_view()
  local view = rex.session.view{}
  if type(view) ~= "table" then return false end
  for _, w in ipairs(view.windows or {}) do
    for _, l in ipairs(w.layers or {}) do
      for _, b in ipairs(l.blocks or {}) do
        if b.block_id == target then return true end
      end
    end
  end
  return false
end
if not block_in_view() then rex.stop(0) end
rex.on("session_view_changed", function()
  if not block_in_view() then rex.stop(0) end
end)
rex.on("block_closed", function(_, ev)
  if ev and ev.block_id == target then rex.stop(0) end
end)
'

# The game reports the bound PCM port as a child of its own status record.
# Terminal process/port inspection is unavailable on some Rex hosts.
port_lua='
local result = rex.block.call("com.superlogical.terminal", "program_status", {})
for _, r in ipairs(result.records or {}) do
  if r.app == "idrex" and r.state == "working" and r.id then
    local port = r.id:match("^pcm%.(%d+)$")
    if port then return tonumber(port) end
  end
end
'

fwd_pid=""
audio_pid=""
watch_pid=""
state=""

stop_child() {
  [ -n "$1" ] || return 0
  kill -TERM "$1" 2>/dev/null || true
  wait "$1" 2>/dev/null || true
}

cleanup() {
  trap '' HUP INT TERM
  stop_child "$audio_pid"
  stop_child "$fwd_pid"
  stop_child "$watch_pid"
  if [ -n "$state" ]; then
    rm -f "$state/url"
    rmdir "$state"
  fi
}

trap 'exit 0' HUP INT TERM
trap 'cleanup' EXIT

watching() {
  [ -z "$watch_pid" ] || kill -0 "$watch_pid" 2>/dev/null
}

valid_port() {
  case "$1" in ''|*[!0-9]*) return 1 ;; esac
  [ "$1" -gt 0 ] && [ "$1" -le 65535 ]
}

set -- "$rex_bin"
probe_timeout=2
if [ -n "$remote_server" ]; then
  set -- "$@" -S "$remote_server"
  probe_timeout=8
  state=$(mktemp -d "${TMPDIR:-/tmp}/idrex-forward.XXXXXXXX") || exit 1
fi
if [ -n "$session_id" ]; then
  "$@" "do" -s "$session_id" -e "$watch_lua" "target=$game_block_id" >/dev/null 2>&1 &
  watch_pid=$!
fi

# new_window returns before the game finishes starting its audio server.
# Allow for SSH setup on each remote probe, but bound the whole retry loop
# when the game never publishes its port.
attempts=0
deadline=$(($(date +%s) + 16))
while watching; do
  port=$("$@" --timeout "${probe_timeout}s" "do" -s "$session_id" -b "$game_block_id" -e "$port_lua" 2>/dev/null) || port=""
  if valid_port "$port"; then break; fi
  attempts=$((attempts + 1))
  remaining=$((deadline - $(date +%s)))
  if [ "$attempts" -ge 60 ] || [ "$remaining" -le 0 ]; then
    echo "idrex: no PCM listener in the game block" >&2
    exit 1
  fi
  if [ "$remaining" -lt "$probe_timeout" ]; then probe_timeout=$remaining; fi
  sleep 0.1
done

start_receiver() {
  set -- --host 127.0.0.1 --port "$1" --connect-timeout 15
  if [ "$low_latency" = "--low-latency" ]; then set -- "$@" --low-latency; fi
  if [ -z "$watch_pid" ]; then set -- "$@" --exit-on-eof; fi
  "$audio_bin" "$@" >/dev/null 2>&1 &
  audio_pid=$!
}

retries=0
while watching; do
  local_port=$port
  if [ -n "$remote_server" ]; then
    # Rex binds an ephemeral local port before publishing its URL. Never
    # attach a receiver to a port from a failed or previous forward.
    : > "$state/url"
    "$@" forward open -s "$session_id" --url-only "127.0.0.1:$port" >"$state/url" 2>/dev/null &
    fwd_pid=$!
    local_port=""
    attempts=0
    while watching && kill -0 "$fwd_pid" 2>/dev/null; do
      if read -r url < "$state/url"; then
        case "$url" in
          http://localhost:*|http://127.0.0.1:*) local_port=${url##*:} ;;
        esac
        break
      fi
      attempts=$((attempts + 1))
      if [ "$attempts" -ge 100 ]; then break; fi
      sleep 0.1
    done
  fi

  if watching && valid_port "$local_port" && { [ -z "$fwd_pid" ] || kill -0 "$fwd_pid" 2>/dev/null; }; then
    start_receiver "$local_port"
    while watching && kill -0 "$audio_pid" 2>/dev/null; do
      if [ -n "$fwd_pid" ] && ! kill -0 "$fwd_pid" 2>/dev/null; then break; fi
      sleep 0.2
    done
    if [ -z "$fwd_pid" ] || ! kill -0 "$audio_pid" 2>/dev/null; then break; fi
    stop_child "$audio_pid"
    audio_pid=""
  fi
  stop_child "$fwd_pid"
  fwd_pid=""
  if ! watching; then break; fi
  if [ "$retries" -ge 3 ]; then echo "idrex: audio forwarding failed" >&2; exit 1; fi
  retries=$((retries + 1))
  sleep 0.2
done
exit 0
]]

local function is_local_macos_client(ctx)
  if ctx == nil or ctx.client_id == nil then
    return true
  end
  -- Rex only sets ctx.server when a desktop client's local bundled server is
  -- running an action against a remote host. In that case, rex.call("client.list")
  -- routes to the REMOTE server, where the local client_id does not exist.
  -- iOS has no bundled server and always runs on the remote server with ctx.server == nil.
  if ctx.server ~= nil and ctx.server ~= "" then
    return true
  end
  local c = find_client(ctx)
  return c and type(c.info) == "table" and c.info.platform == "macos" and
         type(c.principal) == "table" and c.principal.transport == "unix"
end

local function find_local_audio_bin()
  local home = os.getenv("HOME") or ""
  local candidates = {
    "/opt/homebrew/bin/idrex_audio",
    "/usr/local/bin/idrex_audio",
  }
  if home ~= "" then table.insert(candidates, 1, home .. "/.local/bin/idrex_audio") end
  for _, path in ipairs(candidates) do
    local file = io.open(path, "r")
    if file then
      file:close()
      return path
    end
  end
  return nil
end

-- Older receivers reject the flag before reaching --help. Check on the
-- client before opening a window and detaching the supervisor.
local function check_low_latency(audio_bin)
  local ok, result, err = pcall(function()
    return rex.exec({ audio_bin, "--low-latency", "--help" }, { timeout = 3 })
  end)
  if not ok or not result or result.timed_out then
    error("Cannot check idrex_audio on this Mac. " .. (err or "Try without low_latency=true."), 0)
  end
  if not result.ok then
    error("Update idrex_audio on this Mac to use low_latency=true.", 0)
  end
end

local function start_native_audio_supervisor(audio_bin, ctx, game_block_id, low_latency)
  if not game_block_id or game_block_id == "" then return false end
  if type(rex.exec) ~= "table" or type(rex.exec.start) ~= "function" then
    return false
  end
  local session_id = ctx and ctx.session_id or nil
  if not session_id or session_id == "" then
    local ok, view = pcall(rex.session.view, {})
    if ok and type(view) == "table" and view.session_id then
      session_id = view.session_id
    end
  end
  local h = rex.exec.start({
    "/bin/sh", "-c", native_audio_script, "_",
    audio_bin,
    (ctx and ctx.server) or "",
    session_id or "",
    game_block_id,
    low_latency and "--low-latency" or nil,
  }, { detach = true })
  return h ~= nil
end

local function picker_item(w)
  return {
    id = w.id, title = w.title, subtitle = w.subtitle,
    icon = w.is_pwad and "code" or "package",
    detail = w.is_pwad and "PWAD" or w.filename,
  }
end

local function choose_game(ctx, args)
  -- Commas separate explicit CLI arguments only. A picker result is always
  -- a single path, even if the selected filename contains a comma.
  if (args.wad and args.wad ~= "") or (args.pwad and args.pwad ~= "") then
    local mods = {}
    for entry in (args.pwad or ""):gmatch("[^,]+") do
      local trimmed = entry:match("^%s*(.-)%s*$")
      if trimmed ~= "" then table.insert(mods, trimmed) end
    end
    return args.wad or "", mods
  end

  local wads = discover_wads(ctx)
  if #wads == 0 then return "", {} end
  if #wads == 1 then return wads[1].id, {} end

  local games_by_id, items, bases = {}, {}, {
    {
      id = "__auto__", title = "Auto-detect base IWAD", icon = "star",
      subtitle = "Match Doom 1 or Doom 2 maps, or run a standalone game",
    },
  }
  for _, w in ipairs(wads) do
    games_by_id[w.id] = w
    table.insert(items, picker_item(w))
    if not w.is_pwad and not w.shareware then table.insert(bases, picker_item(w)) end
  end
  local picked = rex.ui.pick{
    title = (args.audio_auto or args.audio_open) and "iDRex (Audio) — Choose Game" or "iDRex — Choose Game",
    placeholder = "Filter games (WADs / PWADs)",
    items = items,
  }
  local chosen = games_by_id[picked]
  if not chosen then return nil end
  if not chosen.is_pwad then return chosen.id, {} end
  local base = rex.ui.pick{
    title = "Base IWAD for " .. chosen.filename,
    placeholder = "Choose base IWAD (or auto-detect)",
    items = bases,
  }
  if not base then return nil end
  if base == "__auto__" then return chosen.id, {} end
  return base, { chosen.id }
end

local function run_idrex_play(ctx, args)
  local wad, pwad_list = choose_game(ctx, args)
  if not wad then return end

  local extra = {}
  if args.fps ~= nil then
    table.insert(extra, "--fps")
    table.insert(extra, tostring(args.fps))
  end

  if args.save_dir and args.save_dir ~= "" then
    table.insert(extra, "--save-dir")
    table.insert(extra, args.save_dir)
  end

  local native_audio = nil
  if args.audio_auto then
    local can_start = type(rex.exec) == "table" and type(rex.exec.start) == "function"
    local audio_bin = can_start and is_local_macos_client(ctx) and find_local_audio_bin() or nil
    if audio_bin then
      if args.low_latency then check_low_latency(audio_bin) end
      native_audio = audio_bin
      table.insert(extra, "--audio")
      table.insert(extra, "--audio-pcm-port")
      table.insert(extra, "auto")
      table.insert(extra, "--audio-ws-port")
      table.insert(extra, "0")
    end
  end
  if not native_audio and (args.audio_open or args.audio_auto) then
    -- Include this explicitly for hosts predating browser-only defaults.
    table.insert(extra, "--audio-open")
    table.insert(extra, "--audio-pcm-port")
    table.insert(extra, "0")
  elseif not native_audio and args.audio then
    table.insert(extra, "--audio")
  end

  if #pwad_list > 0 then
    table.insert(extra, "-file")
    for _, f in ipairs(pwad_list) do
      table.insert(extra, f)
    end
  end

  -- A manual fps stays fixed unless the caller also opts into adaptation.
  local adaptive = args.adaptive
  if adaptive == nil then adaptive = args.fps == nil and is_remote_client(ctx) end
  if adaptive then table.insert(extra, "--adaptive") end

  local run_dir = args.logs and make_run_dir() or ""
  local game_block = shell_block(make_launch_command("idrex", run_dir, wad, extra))

  local layout
  if args.logs then
    layout = rex.layout.horizontal(0.75, game_block, make_log_block(run_dir))
  else
    layout = game_block
  end

  local win, err = rex.session.new_window{
    focus  = true,
    layout = layout,
  }
  if err ~= nil then error(err, 0) end
  if native_audio then
    local started = start_native_audio_supervisor(
      native_audio,
      ctx,
      win.block_ids and win.block_ids[1] or nil,
      args.low_latency
    )
    if not started then error("Game opened but the native audio receiver could not start.", 0) end
  end
  focus_new_window(ctx, win)
  return { window_id = win.window_id, block_ids = win.block_ids }
end

rex.action{
  name        = "idrex",
  title       = "iDRex: Play…",
  description = "Pick a game (WAD) and launch iDRex in a new window",
  category    = "iDRex",
  keywords    = "doom freedoom game idrex wad",
  args        = {
    wad        = "string?",
    pwad       = "string?",
    save_dir   = "string?",
    fps        = "integer?",
    adaptive   = "boolean?",
    logs       = "boolean?",
    audio      = "boolean?",
    audio_open = "boolean?",
  },
  run = function(ctx, args)
    return run_idrex_play(ctx, args)
  end,
}

rex.action{
  name        = "idrex_audio",
  title       = "iDRex: Play with Audio…",
  description = "Pick a game (WAD/PWAD) and launch iDRex with audio (native CoreAudio on Mac, browser fallback on iOS)",
  category    = "iDRex",
  keywords    = "doom freedoom game idrex wad pwad audio sound",
  args        = {
    wad     = "string?",
    pwad    = "string?",
    save_dir = "string?",
    fps     = "integer?",
    adaptive = "boolean?",
    logs    = "boolean?",
    browser = "boolean?",
    low_latency = "boolean?",
  },
  run = function(ctx, args)
    local opts = {}
    for k, v in pairs(args or {}) do
      opts[k] = v
    end
    if args and args.browser then
      opts.audio_open = true
    else
      opts.audio_auto = true
    end
    return run_idrex_play(ctx, opts)
  end,
}

rex.action{
  name        = "idrex_bench",
  title       = "iDRex: Graphics & Input Benchmark",
  description = "Run rex_gfx_bench with a live stats & key-event split pane",
  category    = "iDRex",
  keywords    = "doom kitty benchmark stats idrex",
  args        = {
    burst     = "integer?",
    fps       = "integer?",
    adaptive  = "boolean?",
    halfblock = "boolean?",
    no_zlib   = "boolean?",
  },
  run = function(ctx, args)
    local extra = {}
    if args.burst ~= nil then
      table.insert(extra, "--burst")
      table.insert(extra, tostring(args.burst))
    end
    if args.fps ~= nil then
      table.insert(extra, "--fps")
      table.insert(extra, tostring(args.fps))
    end
    if args.adaptive then
      if args.burst ~= nil then error("Adaptive rendering needs a paced benchmark.", 0) end
      table.insert(extra, "--adaptive")
    end
    if args.halfblock then
      table.insert(extra, "--halfblock")
    end
    if args.no_zlib then
      table.insert(extra, "--no-zlib")
    end

    local run_dir = make_run_dir()
    local bench_block = shell_block(make_launch_command("rex_gfx_bench", run_dir, nil, extra))

    local win, err = rex.session.new_window{
      window_label = "iDRex Bench",
      focus        = true,
      layout       = rex.layout.horizontal(0.68, bench_block, make_log_block(run_dir)),
    }
    if err ~= nil then error(err, 0) end
    focus_new_window(ctx, win)
    return { window_id = win.window_id, block_ids = win.block_ids }
  end,
}

local function basename(path)
  if type(path) ~= "string" or path == "" then
    return nil
  end
  return path:match("([^/]+)$") or path
end

local function is_idrex_proc(p)
  if type(p) ~= "table" then
    return false, nil
  end
  for _, field in ipairs({ "name", "invoked_path", "path", "argv0" }) do
    local c = basename(p[field])
    if c == "idrex" or c == "rex_gfx_bench" then
      return true, c
    end
  end
  return false, nil
end

local function find_running_idrex_blocks(ctx)
  local ok_view, view = pcall(rex.session.view, {})
  if not ok_view or type(view) ~= "table" then
    return {}
  end

  local focused_block_id = (ctx and ctx.block_id) or resolve_block_id(ctx)
  local results = {}

  for _, w in ipairs(view.windows or {}) do
    for _, l in ipairs(w.layers or {}) do
      for _, b in ipairs(l.blocks or {}) do
        local ok_proc, proc = pcall(rex.block.call, "com.superlogical.terminal", "process", {
          block_id = b.block_id,
        })
        local ok_st, st = pcall(rex.block.call, "com.superlogical.terminal", "program_status", {
          block_id = b.block_id,
        })

        local status_msg = nil
        local status_pid = nil
        if ok_st and type(st) == "table" then
          for _, r in ipairs(st.records or {}) do
            if type(r) == "table" and r.app == "idrex" and r.state ~= "done" then
              if r.msg and r.msg ~= "" and not status_msg then
                status_msg = r.msg
              end
              if r.owner and r.owner.pid and not status_pid then
                status_pid = r.owner.pid
              end
            end
          end
        end

        local pid = nil
        local proc_name = nil
        if ok_proc and type(proc) == "table" then
          local is_fg, fg_name = is_idrex_proc(proc.foreground)
          if is_fg and proc.foreground.pid then
            pid = proc.foreground.pid
            proc_name = fg_name
          else
            local is_ch, ch_name = is_idrex_proc(proc.child)
            if is_ch and proc.child.pid then
              pid = proc.child.pid
              proc_name = ch_name
            end
          end
        end

        if not pid and status_pid then
          pid = status_pid
          proc_name = "idrex"
        end

        if pid then
          local label = w.label or "iDRex"
          local ok_title, tres = pcall(rex.block.call, "com.superlogical.terminal", "title", {
            block_id = b.block_id,
          })
          if ok_title and type(tres) == "table" and type(tres.title) == "string" and tres.title ~= "" then
            label = tres.title
          end
          table.insert(results, {
            block_id     = b.block_id,
            window_id    = w.window_id,
            window_label = label,
            pid          = pid,
            proc_name    = proc_name or "idrex",
            status_msg   = status_msg,
            is_focused   = (b.block_id == focused_block_id),
          })
        end
      end
    end
  end

  return results
end

rex.action{
  name        = "idrex_telemetry",
  title       = "iDRex: Open Telemetry Pane",
  description = "Open a live telemetry split pane beside a running iDRex session",
  category    = "iDRex",
  keywords    = "doom idrex telemetry stats logs fps debug",
  args        = {
    block_id = "string?",
    ratio    = "number?",
  },
  run = function(ctx, args)
    local running = find_running_idrex_blocks(ctx)
    local target = nil

    if args.block_id ~= nil and args.block_id ~= "" then
      for _, entry in ipairs(running) do
        if entry.block_id == args.block_id then
          target = entry
          break
        end
      end
      if not target then
        error("Block is not running iDRex", 0)
      end
    else
      for _, entry in ipairs(running) do
        if entry.is_focused then
          target = entry
          break
        end
      end
      if not target and #running == 1 then
        target = running[1]
      elseif not target and #running > 1 then
        local items = {}
        local by_id = {}
        for _, entry in ipairs(running) do
          by_id[entry.block_id] = entry
          table.insert(items, {
            id       = entry.block_id,
            title    = entry.window_label,
            subtitle = entry.status_msg or (entry.proc_name .. " (PID " .. tostring(entry.pid) .. ")"),
            detail   = "PID " .. tostring(entry.pid),
            icon     = "terminal",
          })
        end
        local picked = rex.ui.pick{
          title       = "iDRex — Open Telemetry For…",
          placeholder = "Choose a running iDRex pane",
          items       = items,
        }
        if picked == nil then return end
        target = by_id[picked]
      elseif not target then
        error("No running iDRex session found in this workspace.", 0)
      end
    end

    local ratio = args.ratio or 0.72
    if ratio < 0.2 then ratio = 0.2 end
    if ratio > 0.9 then ratio = 0.9 end

    local split_res, err = rex.session.new_split{
      anchor_id = target.block_id,
      direction = "horizontal",
      side      = "after",
      ratio     = ratio,
      focus     = false,
      layout    = shell_block({ "/bin/sh", "-c", telemetry_script, "_", tostring(target.pid) },
                              "iDRex Telemetry"),
    }
    if err ~= nil then error(err, 0) end

    focus_new_window(ctx, {
      window_id = target.window_id,
      block_ids = { target.block_id },
    })

    return {
      window_id          = target.window_id,
      game_block_id      = target.block_id,
      telemetry_block_id = split_res and split_res.block_ids and split_res.block_ids[1] or nil,
      pid                = target.pid,
    }
  end,
}

return {
  discover_wads             = discover_wads,
  find_running_idrex_blocks = find_running_idrex_blocks,
}
