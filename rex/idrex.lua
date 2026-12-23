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
  ["tnt.wad"]       = "Final Doom: TNT",
  ["plutonia.wad"]  = "Final Doom: Plutonia",
  ["chex.wad"]      = "Chex Quest",
  ["hacx.wad"]      = "Hacx",
}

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
for d in "$IDREX_WAD_DIR" "$DOOMWADDIR" "${XDG_DATA_HOME:-$HOME/.local/share}/idrex/wads" "$HOME/Library/Application Support/idrex/wads" "/opt/homebrew/share/idrex/wads" "/usr/local/share/idrex/wads"; do
  [ -n "$d" ] && [ -d "$d" ] || continue
  for f in "$d"/*.wad "$d"/*.WAD; do
    [ -f "$f" ] && [ -r "$f" ] && printf 'WAD:%s\n' "$f"
  done
done
]]

-- Universal POSIX launcher executed inside the target Rex block so $HOME,
-- binaries, data_dir, and bare WAD names always resolve on the session's host
-- (local OR remote) without leaking client Mac paths.
local launch_script = [[
bin="$1"; shift
log_path="$1"; shift
wad_arg="$1"; shift

data_dir="${XDG_DATA_HOME:-$HOME/.local/share}/idrex"
[ -d "$data_dir" ] && cd "$data_dir"

if [ -n "$log_path" ]; then
  : > "$log_path"
  exec 2> "$log_path"
fi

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

if [ -n "$resolved_wad" ]; then
  exec "$exe" "$@" -iwad "$resolved_wad"
else
  exec "$exe" "$@"
fi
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
      table.insert(info.wads, {
        id       = wad_path,
        filename = filename,
        title    = friendly_titles[filename:lower()] or filename,
        subtitle = dir,
      })
    end
  end

  if not info.bin and path_bin then info.bin = path_bin end

  table.sort(info.wads, function(a, b)
    if a.title ~= b.title then return a.title < b.title end
    return a.id < b.id
  end)

  return info
end

local function make_launch_command(bin_name, log_path, wad_arg, extra_args)
  local cmd = {
    "/bin/sh", "-c", launch_script, "_",
    bin_name,
    log_path or "",
    wad_arg or "",
  }
  if extra_args then
    for _, a in ipairs(extra_args) do
      table.insert(cmd, a)
    end
  end
  return cmd
end

local function make_log_block(log_path)
  return rex.layout.block{
    flavor  = "com.superlogical.terminal.shell",
    options = {
      shell   = "none",
      command = { "/bin/sh", "-c", 'touch "$1" && exec tail -n +1 -F "$1"', "_", log_path },
    },
  }
end

rex.action{
  name        = "idrex",
  title       = "iDRex: Play…",
  description = "Launch iDRex in a new window (auto-discovers WAD on the target host)",
  category    = "iDRex",
  keywords    = "doom freedoom game idrex wad",
  args        = {
    wad  = "string?",
    fps  = "integer?",
    logs = "boolean?",
  },
  run = function(ctx, args)
    local wad = args.wad
    if (wad == nil or wad == "") and has_exec_session() then
      local host = probe_session_host("idrex")
      local wads = host.wads
      if #wads > 1 then
        local items = {}
        for _, w in ipairs(wads) do
          table.insert(items, {
            id       = w.id,
            title    = w.title,
            subtitle = w.subtitle,
            icon     = "package",
            detail   = w.filename,
          })
        end
        local picked = rex.ui.pick{
          title       = "iDRex — Choose WAD",
          placeholder = "Filter WADs",
          items       = items,
        }
        if picked == nil then return end
        wad = picked
      elseif #wads == 1 then
        wad = wads[1].id
      end
    end

    local extra = {}
    if args.fps ~= nil then
      table.insert(extra, "--fps")
      table.insert(extra, tostring(args.fps))
    end

    local log_path = args.logs and "/tmp/idrex.log" or ""
    local game_block = rex.layout.block{
      flavor  = "com.superlogical.terminal.shell",
      options = {
        shell   = "none",
        command = make_launch_command("idrex", log_path, wad, extra),
      },
    }

    local layout
    if args.logs then
      layout = rex.layout.horizontal(0.75, game_block, make_log_block(log_path))
    else
      layout = game_block
    end

    rex.session.new_window{
      window_label = "iDRex",
      focus        = true,
      layout       = layout,
    }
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

    local log_path = "/tmp/idrex_bench.log"
    local bench_block = rex.layout.block{
      flavor  = "com.superlogical.terminal.shell",
      options = {
        shell   = "none",
        command = make_launch_command("rex_gfx_bench", log_path, nil, extra),
      },
    }

    rex.session.new_window{
      window_label = "iDRex Bench",
      focus        = true,
      layout       = rex.layout.horizontal(0.68, bench_block, make_log_block(log_path)),
    }
  end,
}

return {
  discover_wads = function()
    return probe_session_host("idrex").wads
  end,
}
