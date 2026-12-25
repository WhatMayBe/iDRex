-- Exercise actions through the registration API without a running Rex server.
local actions, launched, supervisor = {}, nil, nil
local ctx = { block_id = "game", session_id = "session", server = "remote", client_id = "mac" }
local view = { session_id = "session", windows = {
  { window_id = "window", layers = { { blocks = { { block_id = "game" } } } } }
} }
local function capture_supervisor(command, options)
  assert(options.detach)
  supervisor = command
  return {}
end
rex = {
  action = function(def)
    if def.name == "idrex_audio" then assert(def.args.low_latency == "boolean?") end
    actions[def.name] = def.run
  end,
  layout = {
    block = function(spec)
      -- On a Mac, a login can reset HOME and select a different install
      -- even with shell="none". This applies to game and log panes alike.
      assert(spec.options.shell == "none" and spec.options.login == false,
             "command panes must use the session host environment")
      return spec
    end,
    horizontal = function(_, game, log) return { game = game, log = log } end,
  },
  session = {
    view = function() return view end,
    new_window = function(spec)
      launched = spec.layout
      return { window_id = "window", block_ids = { "game" } }
    end,
    new_split = function(spec)
      launched = spec.layout
      return { block_ids = { "telemetry" } }
    end,
    focus_block = function() end,
  },
  block = {
    call = function(_, op, args)
      if op == "process" then return { foreground = { pid = 123, argv0 = "/bin/idrex" } } end
      if op == "list_dir" and args.path == "~/.local/share/idrex/wads" then
        return { status = "ok", path = "/games", entries = {
          { file = true, name = "DOOM2.WAD" }, { file = true, name = "extra.wad" },
          { file = true, name = "ignore.txt" },
        } }
      end
    end,
  },
  exec = { start = capture_supervisor },
  ui = {},
}
local launcher = dofile("rex/idrex.lua")
local wads = launcher.discover_wads(ctx)
assert(#wads == 2 and wads[1].title == "Doom II" and wads[2].is_pwad)
local running = launcher.find_running_idrex_blocks(ctx)
assert(#running == 1 and running[1].pid == 123)
local log = actions.idrex_telemetry(ctx, { block_id = "game" })
assert(log.telemetry_block_id == "telemetry" and launched.label == "iDRex Telemetry")
assert(launched.options.command[5] == "123")

local probe
rex.exec.session = function(command)
  probe = command
  return { ok = true, output = table.concat({
    "PWAD\t/games/mod, one.wad", "IWAD\t/games/pwads/user game.wad",
    "IWAD\t/games/doom1.wad", "PWAD\t/games/mod, one.wad",
  }, "\n") }
end
wads = launcher.discover_wads(ctx)
assert(probe[#probe] == "--list-wads")
assert(#wads == 3 and wads[3].is_pwad and not wads[2].is_pwad)
local picks = 0
rex.ui.pick = function(picker)
  picks = picks + 1
  if picks == 1 then return picker.items[3].id end
  assert(#picker.items == 2) -- automatic base or the non-shareware game
  return picker.items[2].id
end
actions.idrex(ctx, {fps = 25})
local command = launched.options.command
assert(command[7] == "/games/pwads/user game.wad")
assert(table.concat(command, " ", 8) == "--fps 25 -file /games/mod, one.wad")
assert(#command == 11 and command[11] == "/games/mod, one.wad")
local previous = launched
rex.ui.pick = function() return nil end
assert(actions.idrex(ctx, {}) == nil and launched == previous)
rex.exec.session = function() error("old host") end
assert(#launcher.discover_wads(ctx) == 2)

local queued = 0
rex.client = { queue = function() queued = queued + 1 end }
rex.call = function()
  return { clients = { { client_id = "command", info = { kind = "cli" } } } }
end
actions.idrex({ origin = "api", client_id = "command" }, { wad = "doom2.wad" })
assert(queued == 0)
actions.idrex({ origin = "palette", server = "remote" }, { wad = "doom2.wad" })
assert(queued == 1)
local direct = { client_id = "direct", origin = "palette" }
local client = { client_id = "direct", info = { platform = "ios" } }
rex.call = function() return { clients = { client } } end
actions.idrex(direct, { wad = "game.wad" })
assert(launched.options.command[8] == "--adaptive")
client.info = { platform = "macos" }
for _, transport in ipairs({ "tcp", "tailscale", "pairing", "unix", "named_pipe", "unknown" }) do
  client.principal = { transport = transport }
  actions.idrex(direct, { wad = "game.wad" })
  local remote = transport == "tcp" or transport == "tailscale" or transport == "pairing"
  assert((launched.options.command[8] == "--adaptive") == remote)
end
rex.client, rex.call = nil, nil

local original_open = io.open
io.open = function(name)
  if name:match("/idrex_audio$") then return { close = function() end } end
end
-- Separate clients can both make their first request in the same second.
-- Neither client may pick a numbered port before the game binds its socket.
local original_time = os.time
os.time = function() return 1600000000 end
for i = 1, 2 do
  dofile("rex/idrex.lua")
  actions.idrex_audio(ctx, {wad = "doom2.wad"})
  assert(table.concat(launched.options.command, " ", 8) ==
         "--audio --audio-pcm-port auto --audio-ws-port 0 --adaptive")
  assert(supervisor and #supervisor == 8 and supervisor[6] == "remote")
  assert(supervisor[7] == "session" and supervisor[8] == "game")
  supervisor = nil
end
os.time = original_time
actions.idrex_audio({}, {wad = "doom2.wad"})
assert(supervisor and supervisor[6] == "" and supervisor[8] == "game")
assert(launched.options.command[10] == "auto")
-- Run the exact Lua query sent by the supervisor. Other records in the
-- same block (including display text containing numbers) are not endpoints.
local query = assert(supervisor[3]:match("port_lua='(.-)'"))
local records = {
  { app = "idrex", state = "working", msg = "MAP01 · 100 HP · 35 fps" },
  { app = "other", state = "working", id = "pcm.1111" },
  { app = "idrex", state = "done", id = "pcm.2222" },
}
local function status_query(creator, method)
  assert(creator == "com.superlogical.terminal" and method == "program_status")
  return { records = records }
end
local find_port = assert(load(query, "port_query", "t", {
  rex = { block = { call = status_query } }, ipairs = ipairs, tonumber = tonumber,
}))
assert(find_port() == nil)
records[#records + 1] = { app = "idrex", state = "working", id = "pcm.34567" }
assert(find_port() == 34567)

-- Probe only the client receiver, before opening a game with a detached
-- supervisor whose stderr the player cannot see.
local receiver = supervisor[5]
supervisor = nil
previous = launched
local function expect_probe_failure(message)
  local ok, err = pcall(actions.idrex_audio, ctx, {wad = "doom2.wad", low_latency = true})
  assert(not ok and err:find(message, 1, true) and launched == previous and not supervisor)
end
expect_probe_failure("Cannot check idrex_audio")
local probes, supported = 0, false
setmetatable(rex.exec, { __call = function(_, argv, opts)
  assert(argv[1] == receiver and argv[2] == "--low-latency" and argv[3] == "--help")
  assert(opts.timeout > 0)
  probes = probes + 1
  return { ok = supported }
end })
expect_probe_failure("Update idrex_audio")
supported = true
actions.idrex_audio(ctx, {wad = "doom2.wad", low_latency = true})
assert(probes == 2 and supervisor[9] == "--low-latency" and supervisor[5] == receiver)
assert(table.concat(launched.options.command, " ", 8) ==
       "--audio --audio-pcm-port auto --audio-ws-port 0 --adaptive")
actions.idrex_audio(ctx, {wad = "doom2.wad", low_latency = false})
assert(#supervisor == 8 and probes == 2)
supervisor = nil
rex.exec.start = nil
actions.idrex_audio(ctx, {wad = "doom2.wad"})
assert(not supervisor and table.concat(launched.options.command, " ", 8) == "--audio-open --audio-pcm-port 0 --adaptive")
rex.exec.start = capture_supervisor
actions.idrex_audio(ctx, {wad = "doom2.wad", browser = true, low_latency = true})
assert(probes == 2)
assert(not supervisor and table.concat(launched.options.command, " ", 8) == "--audio-open --audio-pcm-port 0 --adaptive")
io.open = original_open

actions.idrex(ctx, {wad = "game.wad", pwad = "a.wad, b c.wad", logs = true})
command = launched.game.options.command
assert(command[6] == launched.log.options.command[6])
assert(command[8] == "-file" and command[9] == "a.wad" and command[10] == "b c.wad")
assert(command[#command] == "--adaptive")
actions.idrex({}, { wad = "game.wad" })
assert(#launched.options.command == 7)
actions.idrex(ctx, { wad = "game.wad", adaptive = false })
assert(#launched.options.command == 7)
actions.idrex({}, { wad = "game.wad", fps = 20, adaptive = true })
assert(table.concat(launched.options.command, " ", 8) == "--fps 20 --adaptive")
actions.idrex_bench(ctx, { adaptive = true, fps = 24, no_zlib = true })
assert(table.concat(launched.game.options.command, " ", 8) == "--fps 24 --adaptive --no-zlib")
assert(not pcall(actions.idrex_bench, ctx, { adaptive = true, burst = 3 }))
print("Rex launcher tests passed")
