-- iDRex launcher module for Rex (~/.config/rex/idrex.lua).
-- Enable in ~/.config/rex/init.lua with:
--   require("idrex")
-- Then run:
--   rex config reload

local friendly_titles = {
  ["doom.wad"]      = "Ultimate Doom",
  ["doomu.wad"]     = "Ultimate Doom",
  ["doom1.wad"]     = "Doom Shareware",
  ["doom2.wad"]     = "Doom II",
  ["freedoom1.wad"] = "Freedoom: Phase 1",
  ["freedoom2.wad"] = "Freedoom: Phase 2",
  ["freedm.wad"]    = "FreeDM",
  ["tnt.wad"]       = "Final Doom: TNT",
  ["plutonia.wad"]  = "Final Doom: Plutonia",
  ["chex.wad"]      = "Chex Quest",
  ["hacx.wad"]      = "Hacx",
}

local title_order = {
  ["doom.wad"]      = 1,
  ["doomu.wad"]     = 2,
  ["doom1.wad"]     = 3,
  ["doom2.wad"]     = 4,
  ["tnt.wad"]       = 5,
  ["plutonia.wad"]  = 6,
  ["freedoom1.wad"] = 7,
  ["freedoom2.wad"] = 8,
  ["freedm.wad"]    = 9,
  ["chex.wad"]      = 10,
  ["hacx.wad"]      = 11,
}

local known_iwads = {
  ["doom.wad"]      = true,
  ["doomu.wad"]     = true,
  ["doom1.wad"]     = true,
  ["doom2.wad"]     = true,
  ["tnt.wad"]       = true,
  ["plutonia.wad"]  = true,
  ["freedoom1.wad"] = true,
  ["freedoom2.wad"] = true,
  ["freedm.wad"]    = true,
  ["chex.wad"]      = true,
  ["hacx.wad"]      = true,
}

local shareware_iwads = {
  ["doom1.wad"] = true,
}

local function sort_wads(wads)
  table.sort(wads, function(a, b)
    local ap = a.is_pwad and 1 or 0
    local bp = b.is_pwad and 1 or 0
    if ap ~= bp then return ap < bp end
    local ra = title_order[a.filename:lower()] or 100
    local rb = title_order[b.filename:lower()] or 100
    if ra ~= rb then return ra < rb end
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

  local dirs = {
    { path = "~/.local/share/idrex/wads",                 is_pwad_dir = false },
    { path = "~/.local/share/idrex/pwads",                is_pwad_dir = true  },
    { path = "~/Library/Application Support/idrex/wads",  is_pwad_dir = false },
    { path = "~/Library/Application Support/idrex/pwads", is_pwad_dir = true  },
    { path = "/opt/homebrew/share/idrex/wads",            is_pwad_dir = false },
    { path = "/opt/homebrew/share/idrex/pwads",           is_pwad_dir = true  },
    { path = "/usr/local/share/idrex/wads",               is_pwad_dir = false },
    { path = "/usr/local/share/idrex/pwads",              is_pwad_dir = true  },
  }

  local seen = {}
  local wads = {}
  for _, spec in ipairs(dirs) do
    local ok, res = pcall(rex.block.call, "com.superlogical.terminal", "list_dir", {
      block_id = bid,
      path     = spec.path,
      files    = true,
    })
    if ok and res and res.status == "ok" and res.path then
      for _, e in ipairs(res.entries or {}) do
        if e.file and e.name and e.name:lower():match("%.wad$") then
          local full = res.path .. "/" .. e.name
          if not seen[full] then
            seen[full] = true
            local lower = e.name:lower()
            local is_pwad = spec.is_pwad_dir or (not known_iwads[lower])
            table.insert(wads, {
              id       = full,
              filename = e.name,
              title    = friendly_titles[lower] or e.name,
              subtitle = res.path,
              is_pwad  = is_pwad,
            })
          end
        end
      end
    end
  end

  sort_wads(wads)
  return wads
end

local probe_script = [[
bin_name="$1"
for p in "$HOME/.local/bin/$bin_name" "/opt/homebrew/bin/$bin_name" "/usr/local/bin/$bin_name"; do
  if [ -x "$p" ]; then
    printf 'BIN:%s\n' "$p"
    break
  fi
done
if command -v "$bin_name" >/dev/null 2>&1; then
  printf 'PATHBIN:%s\n' "$(command -v "$bin_name")"
fi
data_dir="${XDG_DATA_HOME:-$HOME/.local/share}/idrex"
if [ -d "$data_dir" ]; then
  printf 'CWD:%s\n' "$data_dir"
elif [ -d "$HOME" ]; then
  printf 'CWD:%s\n' "$HOME"
fi
for d in "$IDREX_WAD_DIR" "$DOOMWADDIR" "${XDG_DATA_HOME:-$HOME/.local/share}/idrex/wads" "${XDG_DATA_HOME:-$HOME/.local/share}/idrex/pwads" "$HOME/Library/Application Support/idrex/wads" "$HOME/Library/Application Support/idrex/pwads" "/opt/homebrew/share/idrex/wads" "/opt/homebrew/share/idrex/pwads" "/usr/local/share/idrex/wads" "/usr/local/share/idrex/pwads"; do
  [ -n "$d" ] && [ -d "$d" ] || continue
  for f in "$d"/*.wad "$d"/*.WAD; do
    [ -f "$f" ] && [ -r "$f" ] && printf 'WAD:%s\n' "$f"
  done
done
]]

local run_seq = 0
local function make_run_dir()
  run_seq = run_seq + 1
  return string.format("/tmp/idrex_run_%d_%d", os.time(), run_seq)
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

data_dir="${XDG_DATA_HOME:-$HOME/.local/share}/idrex"
[ -d "$data_dir" ] && cd "$data_dir"

resolved_wad=""
if [ -n "$wad_arg" ]; then
  case "$wad_arg" in
    */*) resolved_wad="$wad_arg" ;;
    *)
      for d in "$IDREX_WAD_DIR" "$DOOMWADDIR" "${XDG_DATA_HOME:-$HOME/.local/share}/idrex/wads" "$HOME/Library/Application Support/idrex/wads" "/opt/homebrew/share/idrex/wads" "/usr/local/share/idrex/wads"; do
        [ -n "$d" ] && [ -f "$d/$wad_arg" ] && { resolved_wad="$d/$wad_arg"; break; }
      done
      [ -z "$resolved_wad" ] && resolved_wad="$wad_arg"
      ;;
  esac
fi

exe="$bin"
for p in "$HOME/.local/bin/$bin" "/opt/homebrew/bin/$bin" "/usr/local/bin/$bin"; do
  if [ -x "$p" ]; then
    exe="$p"
    break
  fi
done

if [ "$bin" = "idrex" ]; then
  wants_audio=0
  for a in "$@"; do
    case "$a" in
      --audio|--audio-open|--audio-pcm-port|--audio-ws-port) wants_audio=1 ;;
    esac
  done
  if [ "$wants_audio" = "1" ]; then
    help_out="$("$exe" --rex-help 2>&1 || true)"
    case "$help_out" in
      *--audio*) ;;
      *)
        printf '\n[iDRex] This host'\''s idrex binary (%s) is older than the Rex launcher\n' "$exe" > /dev/tty
        printf '[iDRex] and does not support --audio yet. Run `make update` (or `git pull && make install`)\n' > /dev/tty
        printf '[iDRex] on this host to upgrade.\n\n' > /dev/tty
        printf 'Press Enter to launch without audio, or Ctrl+C to cancel... ' > /dev/tty
        read -r _ < /dev/tty || exit 1
        ;;
    esac
  fi
fi

if [ -z "$run_dir" ]; then
  if [ -n "$resolved_wad" ]; then
    exec "$exe" "$@" -iwad "$resolved_wad"
  else
    exec "$exe" "$@"
  fi
fi

mkdir -p "$run_dir"
log_file="$run_dir/output.log"
self_pid_file="$run_dir/game.pid"
peer_pid_file="$run_dir/log.pid"
closed_flag="$run_dir/closed"

[ -f "$closed_flag" ] && exit 0
: > "$log_file"
exec 2> "$log_file"
export IDREX_LOG_FILE="$log_file"
echo $$ > "$self_pid_file"

child=""
cleaned=0
cleanup() {
  [ "$cleaned" = "1" ] && return
  cleaned=1
  : > "$closed_flag" 2>/dev/null || true
  if [ -n "$child" ]; then
    kill -TERM "$child" 2>/dev/null || true
    wait "$child" 2>/dev/null || true
  fi
  if [ -f "$peer_pid_file" ]; then
    peer_pid="$(cat "$peer_pid_file" 2>/dev/null)"
    if [ -n "$peer_pid" ]; then
      kill -TERM "$peer_pid" 2>/dev/null || true
    fi
  fi
  rm -f "$self_pid_file"
  if [ ! -f "$peer_pid_file" ]; then
    rm -rf "$run_dir"
  fi
}

trap 'peer_closed=1; cleanup; exit 0' HUP INT TERM
trap 'cleanup' EXIT
peer_closed=0

if [ -n "$resolved_wad" ]; then
  "$exe" "$@" -iwad "$resolved_wad" < /dev/tty &
else
  "$exe" "$@" < /dev/tty &
fi
child=$!

wait "$child"
rc=$?
cleanup
if [ "$peer_closed" = "1" ] || [ "$rc" -eq 0 ]; then
  exit 0
fi
exit "$rc"
]]

local log_script = [[
run_dir="$1"
mkdir -p "$run_dir"
log_file="$run_dir/output.log"
self_pid_file="$run_dir/log.pid"
peer_pid_file="$run_dir/game.pid"
closed_flag="$run_dir/closed"

[ -f "$closed_flag" ] && exit 0
touch "$log_file"
echo $$ > "$self_pid_file"

tail_pid=""
cleaned=0
cleanup() {
  [ "$cleaned" = "1" ] && return
  cleaned=1
  : > "$closed_flag" 2>/dev/null || true
  if [ -n "$tail_pid" ]; then
    kill -TERM "$tail_pid" 2>/dev/null || true
    wait "$tail_pid" 2>/dev/null || true
  fi
  if [ -f "$peer_pid_file" ]; then
    peer_pid="$(cat "$peer_pid_file" 2>/dev/null)"
    if [ -n "$peer_pid" ]; then
      kill -TERM "$peer_pid" 2>/dev/null || true
    fi
  fi
  rm -f "$self_pid_file"
  if [ ! -f "$peer_pid_file" ]; then
    rm -rf "$run_dir"
  fi
}

trap 'cleanup; exit 0' HUP INT TERM
trap 'cleanup' EXIT

tail -n +1 -F "$log_file" &
tail_pid=$!
wait "$tail_pid"
cleanup
exit 0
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

local function has_exec_session()
  return type(rex.exec) == "table" and type(rex.exec.session) == "function"
end

-- Forward-compatible: when running on a Rex version with rex.exec.session,
-- probe WADs on the target host to populate the multi-WAD picker. On Rex 1.0.1
-- (where rex.exec.session is unavailable), return empty so idrex performs its
-- own native IWAD auto-discovery on the target host.
local function probe_session_host(bin_name)
  local info = { bin = nil, cwd = nil, wads = {} }
  if not has_exec_session() then
    return info
  end

  local res = rex.exec.session({ "/bin/sh", "-c", probe_script, "_", bin_name })
  if not res or not res.ok or not res.output then
    return info
  end

  local path_bin = nil
  local seen = {}
  for line in res.output:gmatch("[^\r\n]+") do
    local bin = line:match("^BIN:(.+)$")
    if bin and not info.bin then info.bin = bin end
    local pbin = line:match("^PATHBIN:(.+)$")
    if pbin and not path_bin then path_bin = pbin end
    local cwd = line:match("^CWD:(.+)$")
    if cwd and not info.cwd then info.cwd = cwd end
    local wad_path = line:match("^WAD:(.+)$")
    if wad_path and not seen[wad_path] then
      seen[wad_path] = true
      local dir, filename = wad_path:match("^(.*)/([^/]+)$")
      filename = filename or wad_path
      dir = dir or ""
      local lower = filename:lower()
      local is_pwad_dir = dir:lower():match("/pwads$") ~= nil
      table.insert(info.wads, {
        id       = wad_path,
        filename = filename,
        title    = friendly_titles[lower] or filename,
        subtitle = dir,
        is_pwad  = is_pwad_dir or (not known_iwads[lower]),
      })
    end
  end

  if not info.bin and path_bin then info.bin = path_bin end

  sort_wads(info.wads)

  return info
end

local function discover_wads(ctx)
  if has_exec_session() then
    local wads = probe_session_host("idrex").wads
    if #wads > 0 then
      return wads
    end
  end
  return discover_wads_via_list_dir(ctx)
end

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

local function make_log_block(run_dir)
  return rex.layout.block{
    flavor  = "com.superlogical.terminal.shell",
    options = {
      shell   = "none",
      command = { "/bin/sh", "-c", log_script, "_", run_dir },
    },
  }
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

  local has_client = ctx ~= nil and (
    ctx.client_id ~= nil or ctx.origin == "palette" or ctx.origin == "key"
  )
  if not has_client or not win.window_id then
    return
  end

  if type(rex.client) ~= "table" or type(rex.client.queue) ~= "function" then
    return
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

local audio_port_seq = 0

local native_audio_script = [[
audio_bin="$1"
local_port="$2"
remote_server="$3"
session_id="$4"
remote_port="$5"
game_block_id="$6"

rex_bin="rex"
for p in /opt/homebrew/bin/rex /usr/local/bin/rex "$HOME/.local/bin/rex" /Applications/Rex.app/Contents/MacOS/rex; do
  if [ -x "$p" ]; then rex_bin="$p"; break; fi
done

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

fwd_pid=""
audio_pid=""
watch_pid=""
cleaned=0

cleanup() {
  [ "$cleaned" = "1" ] && return
  cleaned=1
  if [ -n "$watch_pid" ]; then
    kill -TERM "$watch_pid" 2>/dev/null || true
    wait "$watch_pid" 2>/dev/null || true
  fi
  if [ -n "$audio_pid" ]; then
    kill -TERM "$audio_pid" 2>/dev/null || true
    wait "$audio_pid" 2>/dev/null || true
  fi
  if [ -n "$fwd_pid" ]; then
    kill -TERM "$fwd_pid" 2>/dev/null || true
    wait "$fwd_pid" 2>/dev/null || true
  fi
}

trap 'cleanup; exit 0' HUP INT TERM
trap 'cleanup' EXIT

if [ -n "$remote_server" ]; then
  if [ -n "$session_id" ]; then
    "$rex_bin" -S "$remote_server" forward new -s "$session_id" -L "${local_port}:127.0.0.1:${remote_port}" >/dev/null 2>&1 &
  else
    "$rex_bin" -S "$remote_server" forward new -L "${local_port}:127.0.0.1:${remote_port}" >/dev/null 2>&1 &
  fi
  fwd_pid=$!
fi

"$audio_bin" --host 127.0.0.1 --port "$local_port" --buffer-ms 70 --exit-on-eof --connect-timeout 15 >/dev/null 2>&1 &
audio_pid=$!

if [ -n "$game_block_id" ] && [ -n "$session_id" ]; then
  if [ -n "$remote_server" ]; then
    "$rex_bin" -S "$remote_server" do -s "$session_id" -e "$watch_lua" "target=$game_block_id" >/dev/null 2>&1 &
  else
    "$rex_bin" do -s "$session_id" -e "$watch_lua" "target=$game_block_id" >/dev/null 2>&1 &
  fi
  watch_pid=$!
fi

while kill -0 "$audio_pid" 2>/dev/null; do
  if [ -n "$watch_pid" ] && ! kill -0 "$watch_pid" 2>/dev/null; then
    break
  fi
  sleep 0.2
done
cleanup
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
  local ok, res = pcall(rex.call, "client.list", {})
  if not ok or type(res) ~= "table" or type(res.clients) ~= "table" then
    return false
  end
  for _, c in ipairs(res.clients) do
    if c.client_id == ctx.client_id then
      local is_mac = (type(c.info) == "table" and c.info.platform == "macos")
      local is_local = (type(c.principal) == "table" and c.principal.transport == "unix")
      return is_mac and is_local
    end
  end
  return false
end

local function find_local_audio_bin()
  local home = os.getenv("HOME") or ""
  local candidates = {
    home ~= "" and (home .. "/.local/bin/idrex_audio") or nil,
    "/opt/homebrew/bin/idrex_audio",
    "/usr/local/bin/idrex_audio",
  }
  for _, p in ipairs(candidates) do
    if p then
      local f = io.open(p, "r")
      if f then
        f:close()
        return p
      end
    end
  end
  return nil
end

local function alloc_audio_ports(is_remote)
  audio_port_seq = (audio_port_seq + 1) % 60
  local remote_port = 19930 + ((os.time() + audio_port_seq) % 60)
  local local_port = is_remote and (remote_port + 10000) or remote_port
  return local_port, remote_port
end

local function start_native_audio_supervisor(audio_bin, local_port, ctx, remote_port, game_block_id)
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
    tostring(local_port),
    (ctx and ctx.server) or "",
    session_id or "",
    tostring(remote_port),
    game_block_id or "",
  }, { detach = true })
  return h ~= nil
end

-- Resolve which game to run from the action args, asking with rex.ui.pick
-- when several WADs are installed. Returns (wad, pwad_list, title), or nil
-- if the user cancelled a picker.
local function pick_game(ctx, args)
  local wad = args.wad
  local pwad = args.pwad
  local wads_by_id = {}

  if (wad == nil or wad == "") and (pwad == nil or pwad == "") then
    local wads = discover_wads(ctx)
    if #wads > 1 then
      local items = {}
      for _, w in ipairs(wads) do
        wads_by_id[w.id] = w
        table.insert(items, {
          id       = w.id,
          title    = w.title,
          subtitle = w.subtitle,
          icon     = w.is_pwad and "code" or "package",
          detail   = w.is_pwad and "PWAD" or w.filename,
        })
      end
      local picked = rex.ui.pick{
        title       = (args.audio_auto or args.audio_open) and "iDRex (Audio) — Choose Game" or "iDRex — Choose Game",
        placeholder = "Filter games (WADs / PWADs)",
        items       = items,
      }
      if picked == nil then return nil end

      local chosen = wads_by_id[picked]
      if chosen and chosen.is_pwad then
        pwad = chosen.id
        wad = nil
        local base_items = {
          {
            id       = "__auto__",
            title    = "Auto-detect base IWAD",
            subtitle = "Matches Doom 1 / Doom 2 maps (or runs standalone if IWAD)",
            icon     = "star",
          },
        }
        for _, w in ipairs(wads) do
          if not w.is_pwad and not shareware_iwads[w.filename:lower()] then
            table.insert(base_items, {
              id       = w.id,
              title    = w.title,
              subtitle = w.subtitle,
              icon     = "package",
              detail   = w.filename,
            })
          end
        end
        local base = rex.ui.pick{
          title       = "Base IWAD for " .. chosen.filename,
          placeholder = "Choose base IWAD (or auto-detect)",
          items       = base_items,
        }
        if base == nil then return nil end
        if base == "__auto__" then
          -- Let idrex inspect the 4-byte header: run standalone if IWAD,
          -- or auto-promote to -file with a matching non-shareware base IWAD.
          wad = pwad
          pwad = nil
        else
          wad = base
        end
      else
        wad = picked
      end
    elseif #wads == 1 then
      wad = wads[1].id
    end
  end

  local chosen_title = nil
  local pwad_list = {}
  if pwad ~= nil and pwad ~= "" then
    for entry in pwad:gmatch("[^,]+") do
      local trimmed = entry:match("^%s*(.-)%s*$")
      if trimmed ~= "" then
        table.insert(pwad_list, trimmed)
      end
    end
  end

  if #pwad_list > 0 then
    chosen_title = pwad_list[1]:match("([^/]+)$") or pwad_list[1]
  elseif wad ~= nil and wad ~= "" then
    local fname = wad:match("([^/]+)$") or wad
    chosen_title = friendly_titles[fname:lower()] or fname
  end

  return wad or "", pwad_list, chosen_title
end

local function run_idrex_play(ctx, args)
  local wad, pwad_list = pick_game(ctx, args)
  if wad == nil then return end

  local extra = {}
  if args.fps ~= nil then
    table.insert(extra, "--fps")
    table.insert(extra, tostring(args.fps))
  end

  local native_audio = nil
  if args.audio_auto then
    local audio_bin = is_local_macos_client(ctx) and find_local_audio_bin() or nil
    if audio_bin then
      local local_port, remote_port = alloc_audio_ports(ctx ~= nil and ctx.server ~= nil)
      native_audio = {
        audio_bin   = audio_bin,
        local_port  = local_port,
        remote_port = remote_port,
      }
      table.insert(extra, "--audio")
      table.insert(extra, "--audio-pcm-port")
      table.insert(extra, tostring(remote_port))
      table.insert(extra, "--audio-ws-port")
      table.insert(extra, "0")
    else
      table.insert(extra, "--audio-open")
    end
  elseif args.audio_open then
    table.insert(extra, "--audio-open")
  elseif args.audio then
    table.insert(extra, "--audio")
  end

  if #pwad_list > 0 then
    table.insert(extra, "-file")
    for _, f in ipairs(pwad_list) do
      table.insert(extra, f)
    end
  end

  local run_dir = args.logs and make_run_dir() or ""
  local game_block = rex.layout.block{
    flavor  = "com.superlogical.terminal.shell",
    options = {
      shell   = "none",
      command = make_launch_command("idrex", run_dir, wad, extra),
    },
  }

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
    start_native_audio_supervisor(
      native_audio.audio_bin,
      native_audio.local_port,
      ctx,
      native_audio.remote_port,
      win.block_ids and win.block_ids[1] or nil
    )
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
    fps        = "integer?",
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
    fps     = "integer?",
    logs    = "boolean?",
    browser = "boolean?",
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

-- Doom as a Rex block: needs the idrex-block plugin on the session's server
-- (`make install`, then `require("idrex-block")` in that server's init.lua).
local IDREX_BLOCK_FLAVOR = "io.github.whatmaybe.idrex.doom"

local function run_idrex_block(ctx, args)
  local wad, pwad_list = pick_game(ctx, args)
  if wad == nil then return end

  local options = {}
  if wad ~= "" then options.wad = wad end
  if #pwad_list > 0 then options.pwads = pwad_list end
  if args.fps ~= nil then options.fps = args.fps end
  if args.halfblock then options.halfblock = true end

  local win, err = rex.session.new_window{
    focus  = true,
    layout = rex.layout.block{ flavor = IDREX_BLOCK_FLAVOR, options = options },
  }
  if err ~= nil then
    error("Could not create a Doom block (" .. tostring(err) .. "). " ..
          "Is the idrex-block plugin loaded? Run `make install`, add " ..
          "require(\"idrex-block\") to init.lua on the Rex server, and " ..
          "run `rex config reload`.", 0)
  end
  focus_new_window(ctx, win)
  return { window_id = win.window_id, block_ids = win.block_ids }
end

rex.action{
  name        = "idrex_block",
  title       = "iDRex: Play in Block…",
  description = "Pick a game (WAD) and play it in a Doom block (requires the idrex-block plugin)",
  category    = "iDRex",
  keywords    = "doom freedoom game idrex wad block plugin",
  args        = {
    wad       = "string?",
    pwad      = "string?",
    fps       = "integer?",
    halfblock = "boolean?",
  },
  run = function(ctx, args)
    return run_idrex_block(ctx, args)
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
    if args.halfblock then
      table.insert(extra, "--halfblock")
    end
    if args.no_zlib then
      table.insert(extra, "--no-zlib")
    end

    local run_dir = make_run_dir()
    local bench_block = rex.layout.block{
      flavor  = "com.superlogical.terminal.shell",
      options = {
        shell   = "none",
        command = make_launch_command("rex_gfx_bench", run_dir, nil, extra),
      },
    }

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
  local candidates = {
    p.name,
    basename(p.invoked_path),
    basename(p.path),
    basename(p.argv0),
  }
  for _, c in ipairs(candidates) do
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
      layout    = rex.layout.block{
        flavor  = "com.superlogical.terminal.shell",
        label   = "iDRex Telemetry",
        options = {
          shell   = "none",
          command = { "/bin/sh", "-c", telemetry_script, "_", tostring(target.pid) },
        },
      },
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
