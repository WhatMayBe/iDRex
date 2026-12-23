-- iDRex launcher module for Rex (~/.config/rex/idrex.lua).
-- Enable in ~/.config/rex/init.lua with:
--   require("idrex")
-- Then run:
--   rex config reload

local home = os.getenv("HOME") or ""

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

local function file_readable(path)
  local f = io.open(path, "r")
  if f then
    f:close()
    return true
  end
  return false
end

local function find_binary(name)
  local candidates = {
    home .. "/.local/bin/" .. name,
    "/opt/homebrew/bin/" .. name,
    "/usr/local/bin/" .. name,
  }
  for _, path in ipairs(candidates) do
    if file_readable(path) then
      return path
    end
  end
  return name
end

local function shell_quote_dirs()
  local dirs = {}
  local env_idrex = os.getenv("IDREX_WAD_DIR")
  local env_doom = os.getenv("DOOMWADDIR")
  local env_xdg = os.getenv("XDG_DATA_HOME")

  if env_idrex and env_idrex ~= "" then table.insert(dirs, env_idrex) end
  if env_doom and env_doom ~= "" then table.insert(dirs, env_doom) end
  if env_xdg and env_xdg ~= "" then
    table.insert(dirs, env_xdg .. "/idrex/wads")
  elseif home ~= "" then
    table.insert(dirs, home .. "/.local/share/idrex/wads")
  end
  if home ~= "" then
    table.insert(dirs, home .. "/Library/Application Support/idrex/wads")
  end
  table.insert(dirs, "/opt/homebrew/share/idrex/wads")
  table.insert(dirs, "/usr/local/share/idrex/wads")
  return dirs
end

local function discover_wads()
  local seen = {}
  local wads = {}
  local dirs = shell_quote_dirs()

  for _, dir in ipairs(dirs) do
    local escaped = dir:gsub("'", "'\\''")
    local pipe = io.popen("ls -1 '" .. escaped .. "' 2>/dev/null")
    if pipe then
      for entry in pipe:lines() do
        local lower = entry:lower()
        if lower:match("%.wad$") then
          local full = dir .. "/" .. entry
          if not seen[full] and file_readable(full) then
            seen[full] = true
            table.insert(wads, {
              id = full,
              filename = entry,
              title = friendly_titles[lower] or entry,
              subtitle = dir,
            })
          end
        end
      end
      pipe:close()
    end
  end

  table.sort(wads, function(a, b)
    if a.title ~= b.title then return a.title < b.title end
    return a.id < b.id
  end)
  return wads
end

local function data_cwd()
  local env_xdg = os.getenv("XDG_DATA_HOME")
  if env_xdg and env_xdg ~= "" then
    return env_xdg .. "/idrex"
  end
  if home ~= "" then
    return home .. "/.local/share/idrex"
  end
  return nil
end

rex.action{
  name        = "idrex",
  title       = "iDRex: Play…",
  description = "Launch iDRex in a new window (pick a WAD if multiple are installed)",
  category    = "iDRex",
  keywords    = { "doom", "freedoom", "game", "idrex", "wad" },
  args        = {
    wad  = "string?",
    fps  = "integer?",
    logs = "boolean?",
  },
  run = function(ctx, args)
    local wads = discover_wads()
    local wad = args.wad

    if wad ~= nil and wad ~= "" then
      for _, w in ipairs(wads) do
        if w.filename:lower() == wad:lower() then
          wad = w.id
          break
        end
      end
    elseif #wads > 1 then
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
    else
      wad = nil
    end

    local command = { find_binary("idrex") }
    if args.fps ~= nil then
      table.insert(command, "--fps")
      table.insert(command, tostring(args.fps))
    end
    if wad ~= nil then
      table.insert(command, "-iwad")
      table.insert(command, wad)
    end

    local cwd = data_cwd()
    local path_prepend = { "/opt/homebrew/bin" }
    if home ~= "" then
      table.insert(path_prepend, 1, home .. "/.local/bin")
    end

    local layout
    if args.logs then
      local wrapped = { "/bin/sh", "-c", 'exec "$@" 2> /tmp/idrex.log', "_" }
      for _, arg in ipairs(command) do
        table.insert(wrapped, arg)
      end
      local game_block = rex.layout.block{
        flavor  = "com.superlogical.terminal.shell",
        options = {
          shell        = "none",
          command      = wrapped,
          cwd          = cwd,
          path_prepend = path_prepend,
        },
      }
      local log_block = rex.layout.block{
        flavor  = "com.superlogical.terminal.shell",
        options = {
          shell   = "none",
          command = { "tail", "-F", "/tmp/idrex.log" },
        },
      }
      layout = rex.layout.horizontal(0.75, game_block, log_block)
    else
      layout = rex.layout.block{
        flavor  = "com.superlogical.terminal.shell",
        options = {
          shell        = "none",
          command      = command,
          cwd          = cwd,
          path_prepend = path_prepend,
        },
      }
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
  description = "Run rex_gfx_bench in a new window to inspect Kitty Graphics and keyboard events",
  category    = "iDRex",
  keywords    = { "doom", "kitty", "benchmark", "idrex" },
  run = function(ctx, args)
    rex.session.new_window{
      window_label = "iDRex Bench",
      focus        = true,
      layout       = rex.layout.block{
        flavor  = "com.superlogical.terminal.shell",
        options = {
          shell   = "none",
          command = { find_binary("rex_gfx_bench") },
        },
      },
    }
  end,
}

return {
  discover_wads = discover_wads,
}
